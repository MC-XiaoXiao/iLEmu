// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "graphics/gles_filter_profile.hpp"
#include "gles_shader_scan.hpp"

#include <charconv>
#include <map>
#include <optional>

namespace ilemu {
namespace {
    using shader::Cursor;
    using std::string_view;

    std::optional<std::size_t> array_index(string_view text)
    {
        std::size_t value { };
        const auto parsed =
            std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc { } ||
            parsed.ptr != text.data() + text.size() || value >= 1024U)
            return std::nullopt;
        return value;
    }

    bool subscript(Cursor& cursor, string_view& index)
    {
        if (!cursor.take("["))
            return false;
        const auto count = cursor.rest.find_first_not_of("0123456789");
        if (!count || count == string_view::npos)
            return false;
        index = cursor.rest.substr(0, count);
        cursor.rest.remove_prefix(count);
        return cursor.take("]");
    }

    std::string compact(string_view text)
    {
        std::string result;
        result.reserve(text.size());
        Cursor cursor { text };
        while (!cursor.rest.empty()) {
            if (cursor.spaces())
                continue;
            auto declaration = cursor;
            declaration.precision();
            if ((declaration.take("vec2") || declaration.take("vec3") ||
                    declaration.take("vec4") || declaration.take("float")) &&
                declaration.spaces()) {
                cursor = declaration;
                continue;
            }
            const auto name = cursor.word();
            if (!name.empty())
                result += name;
            else {
                result += cursor.rest.front();
                cursor.rest.remove_prefix(1);
            }
        }
        return result;
    }

    // Visit only word starts. Failed productions never retry suffixes of
    // long identifiers. Captures borrow the two compact strings until return.
    template <class Visit> void words(string_view text, Visit visit)
    {
        Cursor cursor { text };
        while (!cursor.rest.empty()) {
            const auto name = cursor.word();
            if (name.empty())
                cursor.rest.remove_prefix(1);
            else
                visit(name, cursor);
        }
    }

    bool output(string_view name, Cursor& cursor)
    {
        return (name.ends_with("gl_FragColor") && cursor.take("=")) ||
               (name.ends_with("gl_FragData") && cursor.take("[0]="));
    }

    bool luminance(string_view name, Cursor cursor)
    {
        if (!cursor.take("=dot("))
            return false;
        const auto color = cursor.word();
        return !color.empty() &&
               cursor.take(".rgb,vec3(.2125,.7154,.0721));returnvec4(") &&
               cursor.take(color) && cursor.take(".rgb,") &&
               cursor.take(name) && cursor.take("*") && cursor.take(name) &&
               cursor.take(");");
    }

    string_view matrix(string_view sample, Cursor cursor)
    {
        if (!cursor.take(".r*"))
            return { };
        const auto columns = cursor.word();
        if (columns.empty() || !cursor.take("[0]+") || !cursor.take(sample) ||
            !cursor.take(".g*") || !cursor.take(columns) ||
            !cursor.take("[1]+") || !cursor.take(sample) ||
            !cursor.take(".b*") || !cursor.take(columns) ||
            !cursor.take("[2]+") || !cursor.take(sample) ||
            !cursor.take(".a*") || !cursor.take(columns) ||
            !cursor.take("[3],") || !cursor.take(sample) || !cursor.take(".a)"))
            return { };
        return columns;
    }

    struct Sum {
        string_view first, second, weights, index { "0" }, previous;
        std::size_t component { };

        bool parse(Cursor cursor)
        {
            if (!cursor.take("="))
                return false;
            cursor.take("(");
            first = cursor.word();
            if (first.empty() ||
                (cursor.take("+") && (second = cursor.word()).empty()))
                return false;
            cursor.take(")");
            if (!cursor.take("*") || (weights = cursor.word()).empty())
                return false;
            if (cursor.rest.starts_with("[") && !subscript(cursor, index))
                return false;
            if (!cursor.take(".") || cursor.rest.empty())
                return false;
            component = string_view("xyzw").find(cursor.rest.front());
            cursor.rest.remove_prefix(1);
            if (component == string_view::npos ||
                (cursor.take("+") && (previous = cursor.word()).empty()))
                return false;
            return cursor.take(";");
        }
    };

    struct Offset {
        GlesFilterProfile::Tap tap;
        string_view base, transform, uniform, attribute { };
    };
}

GlesFilterProfile shader::analyze_filter(
    string_view vertex_source, string_view uncommented)
{
    using Operation = GlesFilterProfile::Operation;
    GlesFilterProfile result;
    const auto fragment = compact(uncommented);
    std::map<string_view, string_view> samples;
    std::map<string_view, std::size_t> weights;
    string_view accumulator;
    bool invalid_samples = false, invalid_sum = false, squared = false;
    words(fragment, [&](string_view name, Cursor cursor) {
        if (invalid_samples)
            return;
        if (cursor.take("=texture2D(")) {
            const auto sampler = cursor.word();
            if (sampler.empty() || !cursor.take(","))
                return;
            const auto coord = cursor.word();
            if (coord.empty() || !cursor.take(");"))
                return;
            if (!result.sampler.empty() && result.sampler != sampler) {
                invalid_samples = true;
                return;
            }
            result.sampler = sampler;
            samples.emplace(name, coord);
            invalid_samples = samples.size() > GlesFilterProfile::maximum_taps;
            return;
        }
        squared |= luminance(name, cursor);
        Sum sum;
        if (invalid_sum || !sum.parse(cursor))
            return;
        const auto index = array_index(sum.index);
        if (!index || sum.previous != accumulator ||
            (!accumulator.empty() &&
                (name != accumulator || result.weights != sum.weights))) {
            invalid_sum = true;
            return;
        }
        accumulator = name;
        result.weights = sum.weights;
        for (auto term : { sum.first, sum.second }) {
            if (!term.empty() &&
                (!weights.emplace(term, *index * 4 + sum.component).second ||
                    weights.size() > GlesFilterProfile::maximum_taps))
                invalid_sum = true;
        }
    });
    if (invalid_samples || samples.empty())
        return { };
    if (samples.size() == 1) {
        result.weights.clear();
        const auto sample = samples.begin()->first;
        bool divide = false, over = false;
        words(fragment, [&](string_view name, Cursor cursor) {
            if (name.ends_with(sample) && result.color_matrix.empty())
                result.color_matrix = matrix(sample, cursor);
            if (!output(name, cursor))
                return;
            auto quotient = cursor;
            divide |= quotient.take(sample) && quotient.take("/") &&
                      quotient.take(sample) && quotient.take(".a;");
            over |= cursor.take("vec4(color0.rgb+") && cursor.take(sample) &&
                    cursor.take(".rgb*(1.0-color0.a),color0.a+") &&
                    cursor.take(sample) && cursor.take(".a*(1.0-color0.a));");
        });
        if (!result.color_matrix.empty())
            result.operation = Operation::ColorMatrix;
        else if (squared)
            result.operation = Operation::LuminanceAlpha;
        else if (divide)
            result.operation = Operation::Unpremultiply;
        else if (over)
            result.operation = Operation::PremultipliedColorOverSample;
        else
            return { };
        return result;
    }
    if (invalid_sum || accumulator.empty() || weights.size() != samples.size())
        return { };
    bool written = false;
    words(fragment, [&](string_view name, Cursor cursor) {
        written |= output(name, cursor) && cursor.take(accumulator) &&
                   cursor.take(";");
    });
    if (!written)
        return { };

    // Only retain offsets for sampled varyings. Validate every matched
    // subscript even for unused offsets, as required by the filter contract.
    const auto vertex = compact(strip_comments(vertex_source));
    std::map<string_view, Offset> offsets;
    for (const auto& [sample, varying] : samples) {
        if (!weights.contains(sample))
            return { };
        offsets.try_emplace(varying);
    }
    bool invalid_offset = false;
    words(vertex, [&](string_view name, Cursor cursor) {
        if (!cursor.take("="))
            return;
        const auto base = cursor.word();
        const bool negative = cursor.take("-");
        if (base.empty() || (!negative && !cursor.take("+")))
            return;
        const auto uniform = cursor.word();
        string_view digits;
        if (uniform.empty() || !subscript(cursor, digits) || !cursor.take("*"))
            return;
        const auto transform = cursor.word();
        if (transform.empty() || !cursor.take(".xy;"))
            return;
        const auto index = array_index(digits);
        if (!index)
            invalid_offset = true;
        else if (auto it = offsets.find(name);
            it != offsets.end() && it->second.base.empty())
            it->second = { { *index, negative ? -1.0F : 1.0F, 0 }, base,
                transform, uniform };
    });
    if (invalid_offset)
        return { };
    words(vertex, [&](string_view name, Cursor cursor) {
        if (!cursor.take("="))
            return;
        const auto attribute = cursor.word();
        if (attribute.empty() || !cursor.take("*"))
            return;
        const auto transform = cursor.word();
        if (transform.empty() || !cursor.take(".xy+") ||
            !cursor.take(transform) || !cursor.take(".zw;"))
            return;
        for (auto& [varying, offset] : offsets)
            if (offset.attribute.empty() && name.ends_with(offset.base) &&
                transform == offset.transform)
                offset.attribute = attribute;
    });
    for (const auto& [sample, varying] : samples) {
        const auto& input = offsets.at(varying);
        if (input.attribute.empty() ||
            (!result.offsets.empty() &&
                (result.offsets != input.uniform ||
                    result.coordinate_transform != input.transform ||
                    result.coordinate_attribute != input.attribute)))
            return { };
        result.offsets = input.uniform;
        result.coordinate_transform = input.transform;
        result.coordinate_attribute = input.attribute;
        auto tap = input.tap;
        tap.weight_index = weights.at(sample);
        result.taps.push_back(tap);
    }
    result.operation = Operation::WeightedSamples;
    return result;
}

GlesFilterProfile GlesFilterProfile::from_sources(
    string_view vertex, string_view fragment)
{
    return shader::analyze_filter(vertex, shader::strip_comments(fragment));
}
} // namespace ilemu
