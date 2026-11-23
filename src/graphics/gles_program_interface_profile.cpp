// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Classify conventional compositor shader inputs from their GLSL contract.

#include "graphics/gles_program_interface_profile.hpp"
#include "graphics/gles_clip_position.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <regex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {
namespace {

    struct Declaration {
        std::string_view storage;
        std::string_view type;
        std::string_view name;
    };

    struct LocalAssignment {
        std::string_view name;
        std::size_t expression_begin { };
        std::size_t expression_end { };
    };

    bool identifier_character(char value)
    {
        return std::isalnum(static_cast<unsigned char>(value)) != 0 ||
               value == '_';
    }

    std::vector<std::string_view> tokenize(std::string_view source)
    {
        std::vector<std::string_view> result;
        for (std::size_t offset = 0; offset < source.size();) {
            if (source.substr(offset).starts_with("//") ||
                source[offset] == '#') {
                auto end = source.find('\n', offset);
                while (end != std::string_view::npos && end > offset &&
                       source[end - 1U] == '\\')
                    end = source.find('\n', end + 1U);
                offset =
                    end == std::string_view::npos ? source.size() : end + 1U;
                continue;
            }
            if (source.substr(offset).starts_with("/*")) {
                const auto end = source.find("*/", offset + 2U);
                offset =
                    end == std::string_view::npos ? source.size() : end + 2U;
                continue;
            }
            if (identifier_character(source[offset])) {
                const auto begin = offset++;
                while (offset < source.size() &&
                       identifier_character(source[offset])) {
                    ++offset;
                }
                result.push_back(source.substr(begin, offset - begin));
            } else if (!std::isspace(
                           static_cast<unsigned char>(source[offset]))) {
                result.push_back(source.substr(offset, 1U));
                ++offset;
            } else {
                ++offset;
            }
        }
        return result;
    }

    bool precision(std::string_view token)
    {
        return token == "highp" || token == "mediump" || token == "lowp";
    }

    bool has_helper_functions(const std::vector<std::string_view>& tokens)
    {
        unsigned depth { };
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index] == "{") {
                ++depth;
            } else if (tokens[index] == "}") {
                if (depth != 0U)
                    --depth;
            } else if (depth == 0U && tokens[index] == "(" && index != 0U &&
                       tokens[index - 1U] != "main") {
                auto end = index + 1U;
                while (end < tokens.size() && tokens[end] != ")")
                    ++end;
                if (end + 1U < tokens.size() && tokens[end + 1U] == "{")
                    return true;
            }
        }
        return false;
    }

    std::vector<Declaration> declarations(
        const std::vector<std::string_view>& tokens)
    {
        std::vector<Declaration> result;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            const auto storage = tokens[index];
            if (storage != "attribute" && storage != "uniform" &&
                storage != "varying") {
                continue;
            }
            auto cursor = index + 1U;
            if (cursor < tokens.size() && precision(tokens[cursor]))
                ++cursor;
            if (cursor >= tokens.size())
                continue;
            const auto type = tokens[cursor++];
            while (cursor < tokens.size() && tokens[cursor] != ";") {
                if (tokens[cursor] != "," && tokens[cursor] != "[" &&
                    tokens[cursor] != "]" &&
                    identifier_character(tokens[cursor].front())) {
                    result.push_back({ storage, type, tokens[cursor] });
                    while (cursor + 1U < tokens.size() &&
                           tokens[cursor + 1U] != "," &&
                           tokens[cursor + 1U] != ";") {
                        ++cursor;
                    }
                }
                ++cursor;
            }
            index = cursor;
        }
        return result;
    }

    std::vector<std::string_view> names(const std::vector<Declaration>& values,
        std::string_view storage, std::string_view type = { })
    {
        std::vector<std::string_view> result;
        for (const auto& value : values) {
            if (value.storage == storage &&
                (type.empty() || value.type == type)) {
                result.push_back(value.name);
            }
        }
        return result;
    }

    bool contains_sequence(const std::vector<std::string_view>& tokens,
        std::size_t begin, std::size_t end,
        std::span<const std::string_view> sequence)
    {
        if (sequence.empty() || end - begin < sequence.size())
            return false;
        return std::search(tokens.begin() + static_cast<std::ptrdiff_t>(begin),
                   tokens.begin() + static_cast<std::ptrdiff_t>(end),
                   sequence.begin(), sequence.end()) !=
               tokens.begin() + static_cast<std::ptrdiff_t>(end);
    }

    bool contains_sequence(const std::vector<std::string_view>& tokens,
        std::span<const std::string_view> sequence)
    {
        return contains_sequence(tokens, 0U, tokens.size(), sequence);
    }

    std::vector<LocalAssignment> local_vec4_assignments(
        const std::vector<std::string_view>& tokens)
    {
        std::vector<LocalAssignment> result;
        for (std::size_t index = 0; index + 3U < tokens.size(); ++index) {
            if (tokens[index] != "vec4" || tokens[index + 2U] != "=")
                continue;
            auto end = index + 3U;
            while (end < tokens.size() && tokens[end] != ";")
                ++end;
            result.push_back({ tokens[index + 1U], index + 3U, end });
            index = end;
        }
        return result;
    }

    std::optional<std::string_view> projective_sample_result(
        const std::vector<std::string_view>& tokens, std::string_view sampler,
        std::string_view varying)
    {
        const std::array<std::string_view, 6> call { "texture2DProj", "(",
            sampler, ",", varying, ")" };
        const auto found =
            std::search(tokens.begin(), tokens.end(), call.begin(), call.end());
        if (found == tokens.end())
            return std::nullopt;
        auto index =
            static_cast<std::size_t>(std::distance(tokens.begin(), found));
        while (index != 0U && tokens[index] != "=" && tokens[index] != ";") {
            --index;
        }
        if (tokens[index] != "=" || index == 0U)
            return std::nullopt;
        return tokens[index - 1U];
    }

    std::string_view assigned_from(const std::vector<std::string_view>& tokens,
        const std::vector<LocalAssignment>& assignments,
        std::string_view source)
    {
        for (const auto& assignment : assignments) {
            const std::array sequence { source };
            if (contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, sequence)) {
                return assignment.name;
            }
        }
        return { };
    }

    GlesFragmentOperation classify_fragment_operation(
        const std::vector<std::string_view>& tokens,
        std::string_view color_varying, std::string_view sampled,
        const std::string& fragment)
    {
        const auto assignments = local_vec4_assignments(tokens);
        auto source = assigned_from(tokens, assignments, color_varying);
        if (source.empty()) {
            for (const auto output : { std::string_view { "gl_FragColor" },
                     std::string_view { "gl_FragData" } }) {
                source = assigned_from(tokens, assignments, output);
                if (!source.empty())
                    break;
            }
        }
        const auto destination = assigned_from(tokens, assignments, sampled);
        if (source.empty() || destination.empty())
            return GlesFragmentOperation::TextureEnvironment;

        // Match the complete helper contract, including its parameters and
        // call site. Names are guest supplied; only the expression determines
        // the operation.
        static const std::regex luminance_source_over(
            R"((?:(?:lowp|mediump|highp)\s+)?vec4\s+(\w+)\s*\(\s*(?:(?:lowp|mediump|highp)\s+)?vec4\s+(\w+))"
            R"(\s*,\s*(?:(?:lowp|mediump|highp)\s+)?vec4\s+(\w+)\s*\)\s*\{)"
            R"(\s*(?:(?:lowp|mediump|highp)\s+)?float\s+(\w+)\s*=\s*(1(?:\.0*)?\s*-\s*)?dot\s*\(\s*\3\.rgb\s*,\s*vec3\s*\()"
            R"(\s*0?\.2125\s*,\s*0?\.7154\s*,\s*0?\.0721\s*\)\s*\)\s*;\s*\2\s*=\s*\2\s*\*\s*\(\s*\4\s*\*)"
            R"(\s*\4\s*\)\s*\*\s*\(\s*\4\s*\*\s*\4\s*\)\s*;\s*return\s+\3\s*\*\s*\(\s*1(?:\.0*)?\s*-)"
            R"(\s*\2\.a\s*\)\s*\+\s*\2\s*;\s*\})");
        std::smatch luminance_match;
        if (std::regex_search(
                fragment, luminance_match, luminance_source_over)) {
            const auto function = luminance_match[1].str();
            const std::array call { std::string_view { function },
                std::string_view { "(" }, source, std::string_view { "," },
                destination, std::string_view { ")" } };
            if (contains_sequence(tokens, call))
                return luminance_match[5].matched
                           ? GlesFragmentOperation::InverseLuminanceSourceOver
                           : GlesFragmentOperation::LuminanceSourceOver;
        }

        for (const auto& assignment : assignments) {
            const auto result = assignment.name;
            const auto screen = std::to_array<std::string_view>(
                { destination, "*", "(", "1", ".", "-", source, ".", "a", ")",
                    "+", source, "*", "(", "1", ".", "-", destination, ".", "a",
                    ")", "+", destination, "*", source });
            if (contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, screen))
                return GlesFragmentOperation::Screen;
            const auto linear_light = std::to_array<std::string_view>({ result,
                ".", "rgb", "+", "=", destination, ".", "rgb", "*", source, ".",
                "a", "-", destination, ".", "a", "*", "(", source, ".", "a",
                "-", "2", ".", "*", source, ".", "rgb", ")" });
            const auto alpha_product =
                std::to_array<std::string_view>({ result, ".", "a", "+", "=",
                    destination, ".", "a", "*", source, ".", "a" });
            const auto darken_base =
                std::to_array<std::string_view>({ destination, "*", "(", "1",
                    ".", "-", source, ".", "a", ")", "+", source, "*", "(", "1",
                    ".", "-", destination, ".", "a", ")" });
            const auto darken_rgb =
                std::to_array<std::string_view>({ result, ".", "rgb", "+", "=",
                    "min", "(", destination, ".", "rgb", "*", source, ".", "a",
                    ",", source, ".", "rgb", "*", destination, ".", "a", ")" });
            const auto additive_rgb =
                std::to_array<std::string_view>({ result, ".", "rgb", "+", "=",
                    destination, ".", "rgb", "*", source, ".", "a", "+",
                    source, ".", "rgb", "*", destination, ".", "a" });
            if (contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, darken_base) &&
                contains_sequence(tokens, additive_rgb) &&
                contains_sequence(tokens, alpha_product)) {
                return GlesFragmentOperation::AdditiveSourceOver;
            }
            if (contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, darken_base) &&
                contains_sequence(tokens, darken_rgb) &&
                contains_sequence(tokens, alpha_product)) {
                return GlesFragmentOperation::Darken;
            }
            const auto overlay_expression =
                std::string { result } + ".rgb += mix(2.*" +
                std::string { destination } + ".rgb*" + std::string { source } +
                ".rgb, 2.*(" + std::string { source } + ".rgb*" +
                std::string { destination } + ".a + " +
                std::string { destination } + ".rgb*(" +
                std::string { source } + ".a - " + std::string { source } +
                ".rgb)) - " + std::string { source } + ".a*" +
                std::string { destination } + ".a, step(.5*" +
                std::string { destination } + ".a, " +
                std::string { destination } + ".rgb))";
            const auto overlay_rgb = tokenize(overlay_expression);
            if (contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, darken_base) &&
                contains_sequence(tokens, overlay_rgb) &&
                contains_sequence(tokens, alpha_product)) {
                return GlesFragmentOperation::Overlay;
            }
            if (contains_sequence(tokens, linear_light) &&
                contains_sequence(tokens, alpha_product))
                return GlesFragmentOperation::LinearLight;
            const std::array source_plus_destination { source,
                std::string_view { "+" }, destination };
            const std::array destination_plus_source { destination,
                std::string_view { "+" }, source };
            const auto plus =
                contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, source_plus_destination) ||
                contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, destination_plus_source);
            const std::array complement { result, std::string_view { "." },
                std::string_view { "rgb" }, std::string_view { "=" }, result,
                std::string_view { "." }, std::string_view { "a" },
                std::string_view { "-" }, result, std::string_view { "." },
                std::string_view { "rgb" } };
            const std::array clamp { std::string_view { "clamp" },
                std::string_view { "(" }, result, std::string_view { "," } };
            if (plus && contains_sequence(tokens, complement) &&
                contains_sequence(tokens, clamp)) {
                return GlesFragmentOperation::PlusLighter;
            }

            const std::array dodge { destination, std::string_view { "." },
                std::string_view { "rgb" }, std::string_view { "*" }, source,
                std::string_view { "." }, std::string_view { "a" },
                std::string_view { "*" }, source, std::string_view { "." },
                std::string_view { "a" }, std::string_view { "/" },
                std::string_view { "max" }, std::string_view { "(" }, source,
                std::string_view { "." }, std::string_view { "a" },
                std::string_view { "-" }, source, std::string_view { "." },
                std::string_view { "rgb" } };
            const std::array minimum { result, std::string_view { "." },
                std::string_view { "rgb" }, std::string_view { "=" },
                std::string_view { "min" }, std::string_view { "(" }, result,
                std::string_view { "." }, std::string_view { "rgb" },
                std::string_view { "," }, result, std::string_view { "." },
                std::string_view { "a" } };
            if (contains_sequence(tokens, dodge) &&
                contains_sequence(tokens, minimum)) {
                return GlesFragmentOperation::ColorDodge;
            }
            const auto burn_expression =
                std::string { result } + ".rgb += step(.005, " +
                std::string { source } + ".rgb) * (" +
                std::string { destination } + ".a*" + std::string { source } +
                ".a - " + std::string { source } + ".a*" +
                std::string { source } + ".a*(" + std::string { destination } +
                ".a - " + std::string { destination } + ".rgb)/max(" +
                std::string { source } + ".rgb, .005))";
            const auto burn_rgb = tokenize(burn_expression);
            if (contains_sequence(tokens, assignment.expression_begin,
                    assignment.expression_end, darken_base) &&
                contains_sequence(tokens, burn_rgb) &&
                contains_sequence(tokens, alpha_product) &&
                contains_sequence(tokens, minimum)) {
                return GlesFragmentOperation::ColorBurn;
            }
        }
        return GlesFragmentOperation::TextureEnvironment;
    }

    std::optional<std::string_view> find_position_attribute(
        const std::vector<std::string_view>& tokens,
        const std::vector<std::string_view>& attributes)
    {
        for (std::size_t index = 0; index + 2U < tokens.size(); ++index) {
            if (tokens[index] != "gl_Position" || tokens[index + 1U] != "=")
                continue;
            std::optional<std::string_view> result;
            for (auto cursor = index + 2U;
                cursor < tokens.size() && tokens[cursor] != ";"; ++cursor) {
                if (std::find(attributes.begin(), attributes.end(),
                        tokens[cursor]) == attributes.end()) {
                    continue;
                }
                if (result && *result != tokens[cursor])
                    return std::nullopt;
                result = tokens[cursor];
            }
            return result;
        }
        return std::nullopt;
    }

    GlesProgramInterfaceProfile::MatrixOrder matrix_order_in_statement(
        const std::vector<std::string_view>& tokens, std::string_view input,
        std::string_view matrix)
    {
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index] != input)
                continue;
            auto begin = index;
            while (begin != 0U && tokens[begin - 1U] != ";")
                --begin;
            auto end = index;
            while (end < tokens.size() && tokens[end] != ";")
                ++end;
            const auto matrix_position =
                std::find(tokens.begin() + static_cast<std::ptrdiff_t>(begin),
                    tokens.begin() + static_cast<std::ptrdiff_t>(end), matrix);
            if (matrix_position ==
                tokens.begin() + static_cast<std::ptrdiff_t>(end)) {
                continue;
            }
            const auto matrix_index = static_cast<std::size_t>(
                std::distance(tokens.begin(), matrix_position));
            const auto first = std::min(index, matrix_index);
            const auto last = std::max(index, matrix_index);
            if (std::find(tokens.begin() + static_cast<std::ptrdiff_t>(first),
                    tokens.begin() + static_cast<std::ptrdiff_t>(last), "*") ==
                tokens.begin() + static_cast<std::ptrdiff_t>(last)) {
                continue;
            }
            return index < matrix_index ? GlesProgramInterfaceProfile::
                                              MatrixOrder::VectorTimesMatrix
                                        : GlesProgramInterfaceProfile::
                                              MatrixOrder::MatrixTimesVector;
        }
        return GlesProgramInterfaceProfile::MatrixOrder::None;
    }

    GlesProgramInterfaceProfile::MatrixOrder matrix_order_in_texture_call(
        const std::vector<std::string_view>& tokens, std::string_view sampler,
        std::string_view matrix)
    {
        for (std::size_t index = 0; index + 1U < tokens.size(); ++index) {
            if (tokens[index] != "texture2D" &&
                tokens[index] != "texture2DRect") {
                continue;
            }
            auto end = index + 1U;
            auto depth = 0;
            for (; end < tokens.size(); ++end) {
                if (tokens[end] == "(")
                    ++depth;
                else if (tokens[end] == ")" && --depth == 0)
                    break;
            }
            const auto sampler_position =
                std::find(tokens.begin() + static_cast<std::ptrdiff_t>(index),
                    tokens.begin() + static_cast<std::ptrdiff_t>(end), sampler);
            const auto matrix_position =
                std::find(tokens.begin() + static_cast<std::ptrdiff_t>(index),
                    tokens.begin() + static_cast<std::ptrdiff_t>(end), matrix);
            if (sampler_position ==
                    tokens.begin() + static_cast<std::ptrdiff_t>(end) ||
                matrix_position ==
                    tokens.begin() + static_cast<std::ptrdiff_t>(end)) {
                continue;
            }
            const auto matrix_index = static_cast<std::size_t>(
                std::distance(tokens.begin(), matrix_position));
            const auto star =
                std::find(tokens.begin() + static_cast<std::ptrdiff_t>(index),
                    tokens.begin() + static_cast<std::ptrdiff_t>(end), "*");
            if (star == tokens.begin() + static_cast<std::ptrdiff_t>(end))
                continue;
            return static_cast<std::size_t>(
                       std::distance(tokens.begin(), star)) < matrix_index
                       ? GlesProgramInterfaceProfile::MatrixOrder::
                             VectorTimesMatrix
                       : GlesProgramInterfaceProfile::MatrixOrder::
                             MatrixTimesVector;
        }
        return GlesProgramInterfaceProfile::MatrixOrder::None;
    }

    GlesProgramInterfaceProfile::MatrixOrder wrapped_texture_matrix_order(
        const std::vector<std::string_view>& tokens)
    {
        for (std::size_t index = 0; index + 1U < tokens.size(); ++index) {
            if (tokens[index] != "texture2D" &&
                tokens[index] != "texture2DRect") {
                continue;
            }
            auto end = index + 1U;
            auto depth = 0;
            for (; end < tokens.size(); ++end) {
                if (tokens[end] == "(")
                    ++depth;
                else if (tokens[end] == ")" && --depth == 0)
                    break;
            }
            const auto star =
                std::find(tokens.begin() + static_cast<std::ptrdiff_t>(index),
                    tokens.begin() + static_cast<std::ptrdiff_t>(end), "*");
            if (star == tokens.begin() + static_cast<std::ptrdiff_t>(end))
                continue;
            const auto star_index =
                static_cast<std::size_t>(std::distance(tokens.begin(), star));
            if (star_index > index && tokens[star_index - 1U] == ")") {
                return GlesProgramInterfaceProfile::MatrixOrder::
                    VectorTimesMatrix;
            }
            if (star_index + 1U < end && tokens[star_index + 1U] == "(") {
                return GlesProgramInterfaceProfile::MatrixOrder::
                    MatrixTimesVector;
            }
        }
        return GlesProgramInterfaceProfile::MatrixOrder::None;
    }

} // namespace

GlesProgramInterfaceProfile GlesProgramInterfaceProfile::from_sources(
    std::string_view vertex, std::string_view fragment)
{
    GlesProgramInterfaceProfile result;
    result.filter = GlesFilterProfile::from_sources(vertex, fragment);
    // A constant zero source is used for empty compositor content. Preserve
    // its transparent output even when the vertex color is opaque. Restrict
    // the contract to a complete main body, so later writes cannot invalidate
    // the constant expression.
    const auto uncommented = std::regex_replace(
        std::string { fragment }, std::regex(R"(/\*[\s\S]*?\*/|//[^\n]*)"), "");
    const std::regex transparent_main(
        R"(void\s+main\s*\(\s*(?:void)?\s*\)\s*\{\s*(?:(?:lowp|mediump|highp)\s+)?vec4\s+(\w+)\s*=)"
        R"(\s*vec4\s*\(\s*0(?:\.0*)?\s*\)\s*;\s*(?:gl_FragColor|gl_FragData\s*\[\s*0\s*\])\s*=\s*(?:\w+)"
        R"(\s*\*\s*\1|\1\s*\*\s*\w+|\1)\s*;\s*\})");
    result.transparent_output =
        std::regex_search(uncommented, transparent_main);
    const auto vertex_tokens = tokenize(vertex);
    const auto fragment_tokens = tokenize(fragment);
    const auto vertex_declarations = declarations(vertex_tokens);
    const auto fragment_declarations = declarations(fragment_tokens);
    const auto attributes = names(vertex_declarations, "attribute");
    if (const auto position =
            find_position_attribute(vertex_tokens, attributes)) {
        result.position_attribute = *position;
    } else if (std::find(attributes.begin(), attributes.end(),
                   "vertex_position") == attributes.end()) {
        result.requires_glsl_execution = true;
    }
    // The compositor adapter executes its vertex_matrix contract. Other
    // position expressions need a real GLSL compiler, including intermediate
    // positions and caller-defined projection uniforms.
    const auto uniforms = names(vertex_declarations, "uniform");
    for (std::size_t index = 0; index + 2U < vertex_tokens.size(); ++index) {
        if (vertex_tokens[index] != "gl_Position" ||
            vertex_tokens[index + 1U] != "=")
            continue;
        for (auto cursor = index + 2U;
            cursor < vertex_tokens.size() && vertex_tokens[cursor] != ";";
            ++cursor) {
            if (vertex_tokens[cursor] != "vertex_matrix" &&
                std::find(uniforms.begin(), uniforms.end(),
                    vertex_tokens[cursor]) != uniforms.end())
                result.requires_glsl_execution = true;
        }
    }

    if (vertex.find("vertex_color0") != std::string_view::npos) {
        result.color_attribute = "vertex_color0";
        result.color_varying = "color0";
    }
    if (fragment.find("gl_FragData[0]") != std::string_view::npos)
        result.fragment_output = "gl_FragData[0]";

    const auto vertex_vec4_uniforms =
        names(vertex_declarations, "uniform", "vec4");
    const auto fragment_varyings = names(fragment_declarations, "varying");
    const auto samplers_2d =
        names(fragment_declarations, "uniform", "sampler2D");
    const auto samplers_rect =
        names(fragment_declarations, "uniform", "sampler2DRect");
    const auto assignments = local_vec4_assignments(fragment_tokens);
    std::size_t alpha_sample_index { };
    for (const auto& sample : assignments) {
        const auto begin = sample.expression_begin;
        if (sample.expression_end - begin != 6U ||
            (fragment_tokens[begin] != "texture2D" &&
                fragment_tokens[begin] != "texture2DRect") ||
            fragment_tokens[begin + 1U] != "(" ||
            fragment_tokens[begin + 3U] != "," ||
            fragment_tokens[begin + 5U] != ")")
            continue;
        const auto sampler = fragment_tokens[begin + 2U];
        // Restrict this lowering to one sampled value used only by the alpha
        // constructor. Other reads or mutations need the original channels.
        if (std::count(fragment_tokens.begin(), fragment_tokens.end(),
                sample.name) != 2 ||
            std::count(
                fragment_tokens.begin(), fragment_tokens.end(), sampler) != 2)
            continue;
        const std::array<std::string_view, 6> alpha_constructor { "vec4", "(",
            sample.name, ".", "a", ")" };
        for (const auto& converted : assignments) {
            if (converted.expression_end - converted.expression_begin !=
                    alpha_constructor.size() ||
                !contains_sequence(fragment_tokens, converted.expression_begin,
                    converted.expression_end, alpha_constructor))
                continue;
            if (alpha_sample_index < result.alpha_sample_samplers.size())
                result.alpha_sample_samplers[alpha_sample_index++] = sampler;
            break;
        }
    }
    std::size_t projected_index { };
    for (std::size_t index = 0;
        index + 5U < fragment_tokens.size() &&
        projected_index < result.projected_texture_inputs.size();
        ++index) {
        if (fragment_tokens[index] != "texture2DProj" ||
            fragment_tokens[index + 1U] != "(" ||
            fragment_tokens[index + 3U] != "," ||
            fragment_tokens[index + 5U] != ")") {
            continue;
        }
        const auto sampler = fragment_tokens[index + 2U];
        const auto varying = fragment_tokens[index + 4U];
        const auto sampler_2d =
            std::find(samplers_2d.begin(), samplers_2d.end(), sampler);
        const auto sampler_rect =
            std::find(samplers_rect.begin(), samplers_rect.end(), sampler);
        if ((sampler_2d == samplers_2d.end() &&
                sampler_rect == samplers_rect.end()) ||
            std::find(fragment_varyings.begin(), fragment_varyings.end(),
                varying) == fragment_varyings.end()) {
            continue;
        }
        for (const auto transform : vertex_vec4_uniforms) {
            const std::array projection { varying, std::string_view { "=" },
                std::string_view { "vec3" }, std::string_view { "(" },
                std::string_view { "gl_Position" }, std::string_view { "." },
                std::string_view { "xy" }, std::string_view { "*" }, transform,
                std::string_view { "." }, std::string_view { "xy" },
                std::string_view { "+" }, transform, std::string_view { "." },
                std::string_view { "zw" }, std::string_view { "*" },
                std::string_view { "gl_Position" }, std::string_view { "." },
                std::string_view { "w" }, std::string_view { "," },
                std::string_view { "gl_Position" }, std::string_view { "." },
                std::string_view { "w" }, std::string_view { ")" } };
            if (!contains_sequence(vertex_tokens, projection))
                continue;
            auto& input = result.projected_texture_inputs[projected_index++];
            input.sampler = sampler;
            input.varying = varying;
            input.transform_uniform = transform;
            input.rectangle = sampler_rect != samplers_rect.end();
            if (const auto sampled = projective_sample_result(
                    fragment_tokens, sampler, varying)) {
                result.fragment_operation =
                    classify_fragment_operation(fragment_tokens,
                        result.color_varying, *sampled, uncommented);
            }
            break;
        }
    }

    const std::array<std::string_view, 4> fetched_pixel { "gl_LastFragData",
        "[", "0", "]" };
    if (contains_sequence(fragment_tokens, fetched_pixel)) {
        const auto assignments = local_vec4_assignments(fragment_tokens);
        const auto sampled =
            assigned_from(fragment_tokens, assignments, "gl_LastFragData");
        result.fragment_operation = classify_fragment_operation(
            fragment_tokens, result.color_varying, sampled, uncommented);
        result.framebuffer_fetch = result.fragment_operation !=
                                   GlesFragmentOperation::TextureEnvironment;
        // An unrecognized destination expression still reads the framebuffer.
        // Execute the complete shader instead of losing that input in the
        // texture-environment adapter.
        if (!result.framebuffer_fetch)
            result.requires_glsl_execution = true;
    }

    auto texture_attributes = attributes;
    std::erase(texture_attributes, result.position_attribute);
    std::erase(texture_attributes, result.color_attribute);
    const auto vertex_matrices = names(vertex_declarations, "uniform", "mat3");
    const auto fragment_matrices =
        names(fragment_declarations, "uniform", "mat3");
    if (texture_attributes.size() == 1U &&
        samplers_2d.size() + samplers_rect.size() == 1U) {
        auto& input = result.matrix_texture_inputs[0];
        input.attribute = texture_attributes.front();
        input.rectangle = samplers_2d.empty();
        input.sampler =
            input.rectangle ? samplers_rect.front() : samplers_2d.front();
        for (const auto matrix : vertex_matrices) {
            const auto order = matrix_order_in_statement(
                vertex_tokens, input.attribute, matrix);
            if (order != MatrixOrder::None) {
                input.vertex_matrix = matrix;
                input.vertex_matrix_order = order;
                break;
            }
        }
        for (const auto matrix : fragment_matrices) {
            auto order = matrix_order_in_texture_call(
                fragment_tokens, input.sampler, matrix);
            if (order == MatrixOrder::None && fragment_matrices.size() == 1U)
                order = wrapped_texture_matrix_order(fragment_tokens);
            if (order != MatrixOrder::None) {
                input.fragment_matrix = matrix;
                input.fragment_matrix_order = order;
                break;
            }
        }
        const auto colors = names(fragment_declarations, "uniform", "vec4");
        if (colors.size() == 1U)
            input.color_uniform = colors.front();
    }
    // Interface declarations alone do not describe computations in helper
    // functions. Preserve recognized fragment operations (including framebuffer
    // fetch), but compile other helpers instead of treating them as simple
    // texture/color operations. Vertex helpers always need GLSL execution.
    if (has_helper_functions(vertex_tokens) ||
        (result.fragment_operation ==
                GlesFragmentOperation::TextureEnvironment &&
            result.filter.operation == GlesFilterProfile::Operation::None &&
            has_helper_functions(fragment_tokens)))
        result.requires_glsl_execution = true;
    // The texture-environment adapter only consumes its declared sampler,
    // coordinate and modulation contracts. A live uniform outside those
    // contracts, or a computed intermediate color, must keep its GLSL math.
    if (result.fragment_operation ==
            GlesFragmentOperation::TextureEnvironment &&
        result.filter.operation == GlesFilterProfile::Operation::None &&
        !result.transparent_output) {
        for (const auto& uniform : fragment_declarations) {
            if (uniform.storage != "uniform" || uniform.type == "sampler2D" ||
                uniform.type == "sampler2DRect" ||
                std::count(fragment_tokens.begin(), fragment_tokens.end(),
                    uniform.name) < 2)
                continue;
            const auto matrix_input =
                std::any_of(result.matrix_texture_inputs.begin(),
                    result.matrix_texture_inputs.end(), [&](const auto& input) {
                        return input.valid() &&
                               (input.fragment_matrix == uniform.name ||
                                   input.color_uniform == uniform.name);
                    });
            const auto interpolation =
                uniform.name == "function_arg" &&
                (uncommented.find("mix (s1, s0, function_arg)") !=
                        std::string::npos ||
                    uncommented.find(
                        "mix (" + std::string { result.color_varying } +
                        ", s0, function_arg)") != std::string::npos);
            if (!matrix_input && !interpolation)
                result.requires_glsl_execution = true;
        }
        for (const auto& assignment : assignments) {
            const auto begin = assignment.expression_begin;
            const auto size = assignment.expression_end - begin;
            const auto texture_sample =
                size == 6U && (fragment_tokens[begin] == "texture2D" ||
                                  fragment_tokens[begin] == "texture2DRect" ||
                                  fragment_tokens[begin] == "texture2DProj");
            const auto alpha_sample =
                size == 6U && fragment_tokens[begin] == "vec4" &&
                fragment_tokens[begin + 3U] == "." &&
                fragment_tokens[begin + 4U] == "a" &&
                std::any_of(result.alpha_sample_samplers.begin(),
                    result.alpha_sample_samplers.end(),
                    [](const auto& sampler) { return !sampler.empty(); });
            if (!texture_sample && !alpha_sample)
                result.requires_glsl_execution = true;
        }
    }
    return result;
}

std::optional<GlesClipPositionAttribute> gles_clip_position_attribute(std::string_view source)
{
    // Only these literal preprocessor lines can occur in a proven shader.
    // The stock numeric macros affect varying calculations only and cannot
    // rewrite the declarations or the position expression.
    if (source.size() > 64U * 1024U || source.find('\\') != std::string_view::npos ||
        source.find('\0') != std::string_view::npos)
        return std::nullopt;
    // The tokenizer ends line comments and directives at LF. A bare CR
    // can terminate a line for the GLSL compiler and expose another write.
    for (auto cr = source.find('\r'); cr != std::string_view::npos;
            cr = source.find('\r', cr + 1U)) {
        if (cr + 1U == source.size() || source[cr + 1U] != '\n')
            return std::nullopt;
    }
    for (auto hash = source.find('#'); hash != std::string_view::npos;
            hash = source.find('#', hash + 1U)) {
        const auto first = source.rfind('\n', hash);
        const auto prior = source.substr(first == std::string_view::npos ? 0 : first + 1U,
            first == std::string_view::npos ? hash : hash - first - 1U);
        const auto newline = source.find('\n', hash);
        auto directive = source.substr(hash, newline - hash);
        const auto last = directive.find_last_not_of(" \t\r");
        directive = directive.substr(0, last + 1U);
        if (prior.find_first_not_of(" \t\r") != std::string_view::npos ||
            (directive != "#version 100" && directive != "#define NOISE_SIZE 32" &&
                directive != "#define DITHER_SCALE 128.0"))
            return std::nullopt;
    }
    const auto tokens = tokenize(source);
    const auto block = std::ranges::find(tokens, "{");
    const auto end = std::ranges::find(tokens, "}");
    if (block == tokens.end() || end == tokens.end() || end != tokens.end() - 1 ||
        std::ranges::count(tokens, "{") != 1 || block - tokens.begin() < 4)
        return std::nullopt;
    const auto main = std::span { tokens.begin(), block };
    constexpr std::array<std::string_view, 4> main_signature { "void", "main", "(", ")" };
    constexpr std::array<std::string_view, 5> main_void_signature { "void", "main", "(", "void", ")" };
    if (!std::ranges::equal(main.last(4), main_signature) &&
        (main.size() < 5 || !std::ranges::equal(main.last(5), main_void_signature)))
        return std::nullopt;
    // No control flow can skip the single, unconditional position write.
    constexpr std::array<std::string_view, 7> control_flow {
        "if", "else", "for", "while", "do", "return", "switch"
    };
    if (std::ranges::any_of(control_flow, [&](auto word) {
            return std::ranges::find(tokens, word) != tokens.end();
        }))
        return std::nullopt;
    const auto output = std::ranges::find(tokens, "gl_Position");
    if (output == tokens.end() || output <= block || output + 1 >= end ||
        (*(output - 1) != "{" && *(output - 1) != ";") || *(output + 1) != "=")
        return std::nullopt;
    const auto value_begin = output + 2;
    const auto statement_end = std::find(value_begin, end, ";");
    if (statement_end == end)
        return std::nullopt;
    const auto value = std::span { value_begin, statement_end };
    std::string_view name;
    bool xy_only = false;
    bool matrix_position = false;
    if (value.size() == 1) {
        name = value.front();
    } else if (value.size() == 3 && value[0] == "vertex_matrix" &&
        value[1] == "*" && value[2] == "vertex_position") {
        name = value[2];
        matrix_position = true;
    } else if (value.size() == 12) {
        const std::array<std::string_view, 12> construct {
            "vec4", "(", value[2], ",", "0", ".", "0", ",", "1", ".", "0", ")"
        };
        if (!std::ranges::equal(value, construct))
            return std::nullopt;
        name = value[2];
        xy_only = true;
    } else {
        return std::nullopt;
    }
    // Later statements may read the position in a varying expression.
    // Only constructors and arithmetic are allowed in such expressions,
    // with no second assignment, out argument, or increment.
    for (auto begin = statement_end + 1; begin != end;) {
        const auto next = std::find(begin, end, ";");
        if (std::find(begin, next, "gl_Position") != next) {
            const auto equal = std::find(begin, next, "=");
            if (equal == next || std::find(begin, equal, "gl_Position") != equal)
                return std::nullopt;
            for (auto it = equal + 1; it != next; ++it) {
                if (*it == "=" || *it == "?" || *it == ":" ||
                    ((*it == "+" || *it == "-") && it + 1 != next && *it == *(it + 1)))
                    return std::nullopt;
                if (*it != "(" || it == equal + 1)
                    continue;
                const auto previous = *(it - 1);
                if (identifier_character(previous.front()) && previous != "vec2" &&
                    previous != "vec3" && previous != "vec4" && previous != "float")
                    return std::nullopt;
            }
        }
        begin = next == end ? end : next + 1;
    }
    // Before the certified assignment, each input name appears only in
    // its global declaration. A local cannot shadow it at the assignment.
    const auto declaration = std::find(tokens.begin(), block, name);
    if (declaration == block || declaration - tokens.begin() < 2 ||
        *(declaration + 1) != ";" ||
        std::count(tokens.begin(), statement_end, name) != 2)
        return std::nullopt;
    const auto type = xy_only ? "vec2" : "vec4";
    if (*(declaration - 1) != type)
        return std::nullopt;
    const bool explicit_highp = *(declaration - 2) == "highp";
    if (explicit_highp && declaration - tokens.begin() < 3)
        return std::nullopt;
    const auto storage = explicit_highp ? declaration - 3 : declaration - 2;
    if (*storage != "attribute" ||
        (!explicit_highp && std::ranges::find(tokens, "precision") != tokens.end()))
        return std::nullopt;
    if (matrix_position) {
        const auto uniform = std::find(tokens.begin(), block, "vertex_matrix");
        constexpr std::array<std::string_view, 5> declaration_tokens {
            "uniform", "highp", "mat4", "vertex_matrix", ";"
        };
        if (!explicit_highp || uniform == block || uniform - tokens.begin() < 3 ||
            std::count(tokens.begin(), statement_end, "vertex_matrix") != 2 ||
            !std::ranges::equal(std::span { uniform - 3, uniform + 2 }, declaration_tokens))
            return std::nullopt;
    }
    return GlesClipPositionAttribute { name, xy_only, matrix_position };
}

} // namespace ilemu
