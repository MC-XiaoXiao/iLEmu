// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Classify conventional compositor shader inputs from their GLSL contract.

#include "graphics/gles_program_interface_profile.hpp"
#include "graphics/gles_clip_position.hpp"
#include "gles_shader_scan.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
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
        std::uint32_t array_size { };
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
        std::size_t next_close { };
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index] == "{") {
                ++depth;
            } else if (tokens[index] == "}") {
                if (depth != 0U)
                    --depth;
            } else if (depth == 0U && tokens[index] == "(" && index != 0U &&
                       tokens[index - 1U] != "main") {
                next_close = std::max(next_close, index + 1U);
                while (next_close < tokens.size() && tokens[next_close] != ")")
                    ++next_close;
                if (next_close + 1U < tokens.size() &&
                    tokens[next_close + 1U] == "{")
                    return true;
            }
        }
        return false;
    }

    std::vector<Declaration> declarations(
        const std::vector<std::string_view>& tokens)
    {
        std::vector<Declaration> result;
        unsigned depth = 0;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            const auto storage = tokens[index];
            // Ignore function out parameters and local variables.
            if (storage == "(" || storage == "{")
                ++depth;
            else if (depth && (storage == ")" || storage == "}"))
                --depth;
            if (depth || (storage != "attribute" && storage != "uniform" &&
                             storage != "varying" && storage != "out")) {
                continue;
            }
            auto cursor = index + 1U;
            if (cursor < tokens.size() && precision(tokens[cursor]))
                ++cursor;
            if (cursor >= tokens.size())
                continue;
            const auto type = tokens[cursor++];
            if (cursor < tokens.size() && tokens[cursor] == "{")
                continue;
            while (cursor < tokens.size() && tokens[cursor] != ";") {
                if (tokens[cursor] != "," && tokens[cursor] != "[" &&
                    tokens[cursor] != "]" &&
                    identifier_character(tokens[cursor].front())) {
                    result.push_back({ storage, type, tokens[cursor] });
                    if (cursor + 3U < tokens.size() &&
                        tokens[cursor + 1U] == "[" &&
                        tokens[cursor + 3U] == "]") {
                        const auto size = tokens[cursor + 2U];
                        std::from_chars(size.data(), size.data() + size.size(),
                            result.back().array_size);
                    }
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

    using shader::Cursor;

    bool copy_directives(std::string_view source)
    {
        // The compositor declares these numeric constants even on unfiltered
        // copies. Reject other directives: tokenization cannot expand macros.
        for (auto hash = source.find('#'); hash != source.npos;
            hash = source.find('#')) {
            source.remove_prefix(hash + 1);
            const auto line = source.substr(0, source.find('\n'));
            if (line != "define NOISE_SIZE 32" &&
                line != "define DITHER_SCALE 128.0")
                return false;
        }
        return true;
    }

    bool simple_texture_vertex(const std::vector<std::string_view>& vertex,
        std::string_view vertex_source, bool allow_velocity = false)
    {
        constexpr std::string_view position[] {
            "gl_Position", "=", "vertex_matrix", "*", "vertex_position", ";"
        };
        constexpr std::string_view coordinate[] {
            "texcoord0_0", "=", "vertex_texcoord0", "*", "texmat0", ".",
            "xy", "+", "texmat0", ".", "zw", ";"
        };
        if (!copy_directives(vertex_source) || has_helper_functions(vertex))
            return false;
        // Other outputs may be present but cannot change either input to
        // this fragment. Only permit straight-line assignments, with no
        // side effects in unused expressions.
        auto it = std::ranges::find(vertex, "{");
        if (it == vertex.end())
            return false;
        ++it;
        bool has_position = false, has_coordinate = false;
        while (it != vertex.end() && *it != "}") {
            // A motion vector computed from the same input cannot change
            // coverage. Match the whole block, including the two temporaries.
            if (allow_velocity && *it == "highp") {
                static const auto velocity = tokenize(R"(
                    highp vec4 vp1 = vertex_position;
                    highp vec4 vp0 = vertex_velocity_matrix * vertex_position;
                    velocity = (vp1.xy / vp1.w) - (vp0.xy / vp0.w);
                )");
                if (static_cast<std::size_t>(vertex.end() - it) < velocity.size() ||
                    !std::equal(velocity.begin(), velocity.end(), it))
                    return false;
                it += static_cast<std::ptrdiff_t>(velocity.size());
                continue;
            }
            const auto end = std::find(it, vertex.end(), ";");
            if (end == vertex.end())
                return false;
            const std::span statement { it, end + 1 };
            if (!has_position && std::ranges::equal(statement, position))
                has_position = true;
            else if (!has_coordinate && std::ranges::equal(statement, coordinate))
                has_coordinate = true;
            else {
                constexpr std::string_view unused[] { "color0", "color1",
                    "texcoord1_0", "texcoord2_0", "texcoordD", "texcoordN",
                    "normal" };
                if (statement.size() < 4 || statement[1] != "=" ||
                    std::ranges::find(unused, *it) == std::end(unused))
                    return false;
                for (auto token = it + 2; token != end; ++token) {
                    // Restrict calls in the expanded path to constructors.
                    // Out parameters must never rewrite the clip position.
                    if (allow_velocity && *token == "(" && token[-1] != "vec3" &&
                        token[-1] != "float")
                        return false;
                    if (*token == "=" || *token == "{" || *token == "}" ||
                        ((*token == "+" || *token == "-") && token[1] == *token))
                        return false;
                }
            }
            it = end + 1;
        }
        return has_position && has_coordinate && it != vertex.end() &&
               it + 1 == vertex.end();
    }

    bool unconditional_color_write(const std::vector<std::string_view>& vertex,
        std::string_view vertex_source, const std::vector<std::string_view>& fragment,
        std::string_view fragment_source)
    {
        constexpr std::string_view matrix[] { "uniform", "highp", "mat4", "vertex_matrix", ";" };
        constexpr std::string_view attribute[] { "attribute", "highp", "vec4", "vertex_position", ";" };
        constexpr std::string_view output[] { "gl_FragData", "[", "0", "]", "=" };
        if (!copy_directives(fragment_source) || has_helper_functions(fragment) ||
            !contains_sequence(vertex, matrix) || !contains_sequence(vertex, attribute) ||
            !simple_texture_vertex(vertex, vertex_source, true))
            return false;
        // Require one unconditional assignment to all four components. No
        // branches, early exits, framebuffer fetch, sample mask or other
        // built-ins. This does not restrict how the new color is computed.
        const auto body = std::ranges::find(fragment, "{");
        if (body == fragment.end() || fragment.back() != "}")
            return false;
        for (auto it = body + 1; it != fragment.end() - 1; ++it) {
            if (*it == "{" || *it == "}" || *it == "if" || *it == "for" ||
                *it == "while" || *it == "do" || *it == "switch" || *it == "?" ||
                *it == "return" || *it == "discard" || *it == "inout" ||
                (it->starts_with("gl_") && *it != "gl_FragData"))
                return false;
        }
        const auto write = std::ranges::search(fragment, output);
        return !write.empty() && write.begin() > body && write.end() < fragment.end() - 1 &&
            *write.end() != "=" && (write.begin()[-1] == ";" || write.begin()[-1] == "{") &&
            std::ranges::count(fragment, "gl_FragData") == 1;
    }

    // Match the complete fragment body. Replacing just a vec4 constructor
    // would lose operations such as masking, discard or a second output.
    bool opaque_texture_copy(const std::vector<std::string_view>& vertex,
        std::string_view vertex_source, std::string_view fragment)
    {
        const auto body = fragment.find('{');
        if (body == fragment.npos)
            return false;
        Cursor c { fragment.substr(body + 1) };
        const auto texel = c.typed_name("vec4");
        if (texel.empty() || !c.token("=") || !c.token("texture2D") ||
            !c.token("(") || !c.token("texture0") || !c.token(",") ||
            !c.token("texcoord0_0") || !c.token(")") || !c.token(";"))
            return false;
        const auto color = c.typed_name("vec4");
        if (color.empty() || !c.token("=") || !c.token("vec4") ||
            !c.token("(") || !c.token(texel) || !c.token(".") ||
            !c.token("rgb") || !c.token(",") || !c.number("1") ||
            !c.token(")") || !c.token(";") ||
            !(c.token("gl_FragColor") || (c.take("gl_FragData") &&
                c.token("[") && c.token("0") && c.token("]"))) ||
            !c.token("=") || !c.token(color) || !c.token(";") || !c.token("}"))
            return false;
        c.spaces();
        if (!c.rest.empty())
            return false;
        return copy_directives(fragment) && simple_texture_vertex(vertex, vertex_source);
    }

    void classify_texture_expression(
        GlesProgramInterfaceProfile& profile, std::string_view fragment)
    {
        using Expression = GlesProgramInterfaceProfile::TextureExpression;
        for (std::size_t unit = 0; unit < profile.sampled_textures.size(); ++unit) {
            const auto sampler = "texture" + std::to_string(unit);
            profile.rectangle_textures[unit] =
                fragment.find("sampler2DRect " + sampler) != fragment.npos;
            profile.sampled_textures[unit] = profile.rectangle_textures[unit] ||
                fragment.find("sampler2D " + sampler) != fragment.npos;
        }
        const auto output = fragment.find(profile.fragment_output);
        if (output == fragment.npos)
            return;
        const auto expression = fragment.substr(output);
        const auto color = std::string { profile.color_varying };
        Cursor rhs { expression.substr(profile.fragment_output.size()) };
        if (rhs.token("=") && rhs.token("mix") && rhs.token("(") &&
            rhs.token("s1") && rhs.token(",") && rhs.token("s0") &&
            rhs.token(",") && rhs.token(color) && rhs.token(".") &&
            rhs.token("a") && rhs.token(")") && rhs.token(";"))
            profile.texture_expression = Expression::MixTexturesByVertexAlpha;
        else if (expression.find("mix (s1, s0, function_arg)") != expression.npos)
            profile.texture_expression = Expression::MixTextures;
        else if (expression.find("mix (" + color + ", s0, function_arg)") != expression.npos)
            profile.texture_expression = Expression::MixColor;
        else if (expression.find(color + " * s0 * (1.0 - s1.a)") != expression.npos)
            profile.texture_expression = Expression::InverseMask;
        else if (expression.find(color + " * s0 * s1.a") != expression.npos)
            profile.texture_expression = Expression::Mask;
        else if (expression.find(color + " * s0.a") != expression.npos)
            profile.texture_expression = Expression::Alpha;
        else if (expression.find("= s0") != expression.npos)
            profile.texture_expression = Expression::Replace;
    }

    bool transparent_main(std::string_view text)
    {
        while (true) {
            const auto start = text.find("void");
            if (start == text.npos)
                return false;
            text.remove_prefix(start + 4);
            Cursor c { text };
            if (!c.spaces() || !c.take("main") || !c.token("("))
                continue;
            c.token("void");
            if (!c.token(")") || !c.token("{"))
                continue;
            const auto zero = c.typed_name("vec4");
            if (zero.empty() || !c.token("=") || !c.token("vec4") ||
                !c.token("(") || !c.number("0") || !c.token(")") ||
                !c.token(";"))
                continue;
            if (!c.token("gl_FragColor") &&
                !(c.take("gl_FragData") && c.token("[") && c.token("0") &&
                    c.token("]")))
                continue;
            if (!c.token("="))
                continue;
            c.spaces();
            const auto lhs = c.word();
            if (lhs.empty())
                continue;
            if (c.token("*")) {
                c.spaces();
                const auto rhs = c.word();
                if (rhs.empty() || (lhs != zero && rhs != zero))
                    continue;
            } else if (lhs != zero)
                continue;
            if (c.token(";") && c.token("}"))
                return true;
        }
    }

    struct LuminanceHelper {
        std::string_view function;
        bool inverse;
    };

    std::optional<LuminanceHelper> luminance_helper(std::string_view text)
    {
        while (true) {
            const auto start = text.find("vec4");
            if (start == text.npos)
                return std::nullopt;
            text.remove_prefix(start + 4);
            Cursor c { text };
            if (!c.spaces())
                continue;
            const auto function = c.word();
            if (function.empty() || !c.token("("))
                continue;
            const auto src = c.typed_name("vec4");
            if (src.empty() || !c.token(","))
                continue;
            const auto dst = c.typed_name("vec4");
            if (dst.empty() || !c.token(")") || !c.token("{"))
                continue;
            const auto value = c.typed_name("float");
            if (value.empty() || !c.token("="))
                continue;
            const bool inverse = c.number("1");
            const auto coefficient = [&](std::string_view fraction) {
                c.token("0");
                return c.take(fraction);
            };
            const auto square = [&] {
                return c.token("(") && c.token(value) && c.token("*") &&
                       c.token(value) && c.token(")");
            };
            if ((!inverse || c.token("-")) && c.token("dot") && c.token("(") &&
                c.token(dst) && c.take(".rgb") && c.token(",") &&
                c.token("vec3") && c.token("(") && coefficient(".2125") &&
                c.token(",") && coefficient(".7154") && c.token(",") &&
                coefficient(".0721") && c.token(")") && c.token(")") &&
                c.token(";") && c.token(src) && c.token("=") && c.token(src) &&
                c.token("*") && square() && c.token("*") && square() &&
                c.token(";") && c.token("return") && c.spaces() &&
                c.take(dst) && c.token("*") && c.token("(") && c.number("1") &&
                c.token("-") && c.token(src) && c.take(".a") && c.token(")") &&
                c.token("+") && c.token(src) && c.token(";") && c.token("}"))
                return LuminanceHelper { function, inverse };
        }
    }

    // Recognize a color dodge followed by inverse-luminance source-over.
    // Both stages must use the same unmodulated sample. Match the complete
    // expressions so extra operations or a different fetch keep the GLSL path.
    bool composite_fetch(std::string_view source,
        const std::vector<std::string_view>& tokens)
    {
        const auto helper = luminance_helper(source);
        if (!helper || !helper->inverse)
            return false;
        for (auto hash = source.find('#'); hash != source.npos;
            hash = source.find('#')) {
            source.remove_prefix(hash + 1);
            const auto line = source.substr(0, source.find('\n'));
            if (line != "extension GL_EXT_shader_framebuffer_fetch : require" &&
                line != "define NOISE_SIZE 32" && line != "define DITHER_SCALE 128.0")
                return false;
        }
        // Check the helper and its call as one token stream. Function names
        // and local identifiers are independent of the program's identity.
        const auto begin = std::ranges::find(tokens, helper->function);
        if (begin == tokens.end() || begin - tokens.begin() < 2 ||
            begin[-2] != "lowp" || begin[-1] != "vec4" ||
            std::find(tokens.begin(), begin, "{") != begin)
            return false;
        const auto end = std::find(begin, tokens.end(), "}");
        if (end == tokens.end())
            return false;
        static const auto pattern = tokenize(R"(
            lowp vec4 dodge(lowp vec4 src, lowp vec4 dst) {
                lowp vec4 outColor = dst*(1.-src.a)+src*(1.-dst.a);
                outColor.rgb += mix(src.aaa, dst.rgb*src.a*src.a/max(src.a-src.rgb,.005),
                    step(.005,src.a-src.rgb));
                outColor.a += dst.a*src.a;
                outColor.rgb = min(outColor.rgb,outColor.a);
                return outColor;
            }
            lowp vec4 composite(lowp vec4 texel, lowp vec4 pixel) {
                return lighten(texel*color_lighten,dodge(texel*color_dodge,pixel));
            }
            void main(void) {
                lowp vec4 pixel = gl_LastFragData[0];
                lowp vec4 texel = texture2D(texture0,texcoord0_0);
                gl_FragData[0] = composite(texel,pixel);
            }
        )");
        const std::span body { end + 1, tokens.end() };
        if (body.size() != pattern.size())
            return false;
        constexpr std::string_view variables[] = {
            "lighten", "dodge", "composite", "src", "dst", "outColor", "texel", "pixel"
        };
        std::array<std::string_view, std::size(variables)> names { helper->function };
        for (std::size_t i = 0; i < body.size(); ++i) {
            const auto var = std::ranges::find(variables, pattern[i]);
            if (var == std::end(variables)) {
                if (body[i] != pattern[i])
                    return false;
            } else {
                auto& name = names[static_cast<std::size_t>(var - variables)];
                if (name.empty())
                    name = body[i];
                if (name != body[i])
                    return false;
            }
        }
        return true;
    }

    GlesFragmentOperation classify_fragment_operation(
        const std::vector<std::string_view>& tokens,
        const std::vector<LocalAssignment>& assignments,
        std::string_view color_varying, std::string_view sampled,
        std::string_view fragment)
    {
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
        if (const auto helper = luminance_helper(fragment)) {
            const auto function = helper->function;
            const std::array call { std::string_view { function },
                std::string_view { "(" }, source, std::string_view { "," },
                destination, std::string_view { ")" } };
            if (contains_sequence(tokens, call))
                return helper->inverse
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

    static constexpr std::pair<std::string_view, std::uint32_t> types[] {
        { "float", 0x1406 }, { "vec2", 0x8b50 }, { "vec3", 0x8b51 },
        { "vec4", 0x8b52 }, { "int", 0x1404 }, { "ivec2", 0x8b53 },
        { "ivec3", 0x8b54 }, { "ivec4", 0x8b55 }, { "bool", 0x8b56 },
        { "bvec2", 0x8b57 }, { "bvec3", 0x8b58 }, { "bvec4", 0x8b59 },
        { "mat2", 0x8b5a }, { "mat3", 0x8b5b }, { "mat4", 0x8b5c },
        { "sampler2D", 0x8b5e }, { "samplerCube", 0x8b60 },
        { "sampler2DRect", 0x8b63 }, { "uint", 0x1405 }, { "uvec2", 0x8dc6 },
        { "uvec3", 0x8dc7 }, { "uvec4", 0x8dc8 }, { "mat2x3", 0x8b65 },
        { "mat2x4", 0x8b66 }, { "mat3x2", 0x8b67 }, { "mat3x4", 0x8b68 },
        { "mat2x2", 0x8b5a }, { "mat3x3", 0x8b5b }, { "mat4x4", 0x8b5c },
        { "mat4x2", 0x8b69 }, { "mat4x3", 0x8b6a }, { "sampler3D", 0x8b5f },
        { "sampler2DArray", 0x8dc1 }, { "sampler2DShadow", 0x8b62 },
        { "sampler2DArrayShadow", 0x8dc4 }, { "samplerCubeShadow", 0x8dc5 },
        { "isampler2D", 0x8dca }, { "isampler3D", 0x8dcb },
        { "isamplerCube", 0x8dcc }, { "isampler2DArray", 0x8dcf },
        { "usampler2D", 0x8dd2 }, { "usampler3D", 0x8dd3 },
        { "usamplerCube", 0x8dd4 }, { "usampler2DArray", 0x8dd7 }
    };
    using Tokens = std::vector<std::string_view>;

    unsigned number(std::string_view token)
    {
        unsigned value = 0;
        std::from_chars(token.data(), token.data() + token.size(), value);
        return value;
    }

    // Single separable stages have no host executable. Reflect their std140
    // members here. For a full program the driver's layout supersedes this.
    void reflect_blocks(
        GlesProgramInterfaceProfile& profile, const Tokens& tokens, bool vertex)
    {
        using Block = GlesProgramInterfaceProfile::UniformBlock;
        auto& blocks = profile.uniform_blocks;
        auto& uniforms = profile.uniform_declarations;
        for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
            if (tokens[i] != "uniform" || tokens[i + 2] != "{")
                continue;
            profile.requires_glsl_execution = true;
            const auto name = tokens[i + 1];
            auto end = i + 3;
            while (end < tokens.size() && tokens[end] != "}")
                ++end;
            if (end + 1 >= tokens.size())
                break;
            const auto found = std::ranges::find(blocks, name, &Block::name);
            if (found != blocks.end()) {
                (vertex ? found->vertex : found->fragment) = true;
                i = end;
                continue;
            }
            const bool instance = tokens[end + 1] != ";";
            Block block;
            block.name = name;
            (vertex ? block.vertex : block.fragment) = true;
            bool row_major = false;
            for (auto j = i; j && tokens[j - 1] != ";" && tokens[j - 1] != "}";
                --j)
                if (tokens[j - 1] == "row_major")
                    row_major = true;
            auto cursor = i + 3;
            while (cursor < end) {
                bool row = row_major;
                if (tokens[cursor] == "layout") {
                    while (cursor < end && tokens[cursor] != ")") {
                        if (tokens[cursor] == "row_major")
                            row = true;
                        if (tokens[cursor] == "column_major")
                            row = false;
                        ++cursor;
                    }
                    ++cursor;
                }
                if (cursor < end && precision(tokens[cursor]))
                    ++cursor;
                if (cursor >= end)
                    break;
                const auto type = tokens[cursor++];
                const auto entry = std::ranges::find(types, type,
                    &std::pair<std::string_view, std::uint32_t>::first);
                if (entry == std::end(types))
                    break;
                const bool matrix = type.starts_with("mat");
                const auto columns =
                    matrix ? static_cast<unsigned>(type[3] - '0') : 1U;
                const auto rows =
                    matrix || type.find("vec") != std::string_view::npos
                        ? static_cast<unsigned>(type.back() - '0')
                        : 1U;
                while (cursor < end && tokens[cursor] != ";") {
                    std::string member = instance ? block.name + "." : "";
                    member += tokens[cursor++];
                    const bool array = cursor + 2 < end &&
                                       tokens[cursor] == "[" &&
                                       tokens[cursor + 2] == "]";
                    const auto count = array ? number(tokens[cursor + 1]) : 1U;
                    if (!count || count > gles_abi::uniform_block_bytes / 4)
                        break;
                    if (array) {
                        member += "[0]";
                        cursor += 3;
                    }
                    const auto alignment =
                        matrix || array || rows >= 3 ? 16U : rows * 4;
                    const auto bytes =
                        matrix ? 16U * (row ? rows : columns) : rows * 4;
                    const auto stride = array ? (bytes + 15U) & ~15U : 0U;
                    const auto offset =
                        (block.data_size + alignment - 1) & ~(alignment - 1);
                    block.indices.push_back(
                        static_cast<unsigned>(uniforms.size()));
                    uniforms.push_back({ std::move(member), entry->second,
                        count, static_cast<unsigned>(blocks.size()), offset,
                        stride, matrix ? 16U : 0U, matrix && row });
                    block.data_size = offset + (array ? stride * count : bytes);
                    if (cursor >= end || tokens[cursor] != ",")
                        break;
                    ++cursor;
                }
                ++cursor;
            }
            block.data_size = (block.data_size + 15U) & ~15U;
            blocks.push_back(std::move(block));
            i = end;
        }
    }
} // namespace

std::vector<std::pair<std::string, std::int32_t>>
GlesProgramInterfaceProfile::fragment_outputs(std::string_view source)
{
    const auto tokens = tokenize(source);
    std::vector<std::pair<std::string, std::int32_t>> outputs;
    int depth = 0;
    unsigned location = 0;
    for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
        if (tokens[i] == "{" || tokens[i] == "(")
            ++depth;
        if (tokens[i] == "}" || tokens[i] == ")")
            --depth;
        if (depth || tokens[i] != "out")
            continue;
        for (auto j = i; j && tokens[j - 1] != ";" && tokens[j - 1] != "}"; --j)
            if (tokens[j - 1] == "location" && j + 1 < i && tokens[j] == "=")
                location = number(tokens[j + 1]);
        auto cursor = i + (precision(tokens[i + 1]) ? 3U : 2U);
        while (cursor < tokens.size()) {
            const std::string name { tokens[cursor++] };
            if (cursor + 2 < tokens.size() && tokens[cursor] == "[") {
                const auto count = std::min(
                    number(tokens[cursor + 1]), gles_abi::draw_buffer_count);
                outputs.emplace_back(name, static_cast<int>(location));
                for (auto j = 0U; j < count; ++j)
                    outputs.emplace_back(name + "[" + std::to_string(j) + "]",
                        static_cast<int>(location++));
                cursor += 3;
            } else
                outputs.emplace_back(name, static_cast<int>(location++));
            if (cursor >= tokens.size() || tokens[cursor++] != ",")
                break;
        }
    }
    return outputs;
}

static GlesProgramInterfaceProfile analyze_interface(
    std::string_view vertex, std::string_view fragment)
{
    using MatrixOrder = GlesProgramInterfaceProfile::MatrixOrder;
    GlesProgramInterfaceProfile result;
    const auto uncommented = shader::strip_comments(fragment);
    result.filter = shader::analyze_filter(vertex, uncommented);
    result.transparent_output = transparent_main(uncommented);
    const auto vertex_tokens = tokenize(vertex);
    const auto fragment_tokens = tokenize(fragment);
    result.opaque_texture_copy = opaque_texture_copy(vertex_tokens, vertex, uncommented);
    // Tokenization does not implement preprocessor line splicing. Only
    // prove coverage on unambiguous source, before comment removal.
    const auto plain_source = [](std::string_view source) {
        return source.find('\\') == source.npos && source.find('\0') == source.npos &&
            source.find('\r') == source.npos;
    };
    if (plain_source(vertex) && plain_source(fragment))
        result.unconditional_color_write = unconditional_color_write(
            vertex_tokens, vertex, fragment_tokens, fragment);
    const auto vertex_declarations = declarations(vertex_tokens);
    const auto fragment_declarations = declarations(fragment_tokens);
    // The compositor adapter bypasses host linking. Retain the same typed
    // declarations for uniform queries and sampler validation on this path.
    for (const auto* stage : { &vertex_declarations, &fragment_declarations }) {
        for (const auto& declaration : *stage) {
            const bool output = stage == &vertex_declarations &&
                (declaration.storage == "out" || declaration.storage == "varying");
            if (!output && declaration.storage != "uniform")
                continue;
            const auto type = std::ranges::find(types, declaration.type,
                &std::pair<std::string_view, std::uint32_t>::first);
            if (output) {
                if (type != std::end(types))
                    result.vertex_outputs.push_back({ std::string { declaration.name },
                        type->second, std::max(1U, declaration.array_size) });
                continue;
            }
            if (type == std::end(types)) {
                result.requires_glsl_execution = true;
                continue;
            }
            auto name = std::string { declaration.name };
            if (declaration.array_size)
                name += "[0]";
            if (std::ranges::find(result.uniform_declarations, name,
                    &GlesProgramInterfaceProfile::Variable::name) == result.uniform_declarations.end())
                result.uniform_declarations.push_back({ std::move(name),
                    type->second, std::max(1U, declaration.array_size) });
        }
    }
    reflect_blocks(result, vertex_tokens, true);
    reflect_blocks(result, fragment_tokens, false);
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
    classify_texture_expression(result, uncommented);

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
                    classify_fragment_operation(fragment_tokens, assignments,
                        result.color_varying, *sampled, uncommented);
            }
            break;
        }
    }

    const std::array<std::string_view, 4> fetched_pixel { "gl_LastFragData",
        "[", "0", "]" };
    if (contains_sequence(fragment_tokens, fetched_pixel)) {
        const auto sampled =
            assigned_from(fragment_tokens, assignments, "gl_LastFragData");
        result.fragment_operation = classify_fragment_operation(fragment_tokens,
            assignments, result.color_varying, sampled, uncommented);
        if (result.fragment_operation == GlesFragmentOperation::TextureEnvironment &&
            simple_texture_vertex(vertex_tokens, vertex) &&
            composite_fetch(uncommented, fragment_tokens)) {
            result.fragment_operation = GlesFragmentOperation::ColorDodgeThenInverseLuminance;
            // Link on the host for reflection and for unsupported draw state.
            result.requires_glsl_execution = true;
        }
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

std::shared_ptr<const GlesProgramInterfaceProfile> shader::cached_profile(
    std::string_view vertex, std::string_view fragment)
{
    using Profile = const GlesProgramInterfaceProfile;
    if (vertex.size() > max_source_bytes ||
        fragment.size() > max_source_bytes - vertex.size())
        return std::make_shared<Profile>(analyze_interface(vertex, fragment));

    // Own just one copy of each source pair. A hit also reuses the nested
    // filter. Program bindings and mutable link state never enter the cache.
    struct Entry {
        std::size_t hash;
        std::string vertex, fragment;
        std::shared_ptr<Profile> profile;
    };
    static std::mutex mutex;
    static std::list<Entry> entries;
    const auto hash = std::hash<std::string_view> { }(vertex) * 31U +
                      std::hash<std::string_view> { }(fragment);
    const auto lookup_locked = [&]() -> std::shared_ptr<Profile> {
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->hash == hash && it->vertex == vertex &&
                it->fragment == fragment) {
                entries.splice(entries.begin(), entries, it);
                return it->profile;
            }
        }
        return { };
    };
    {
        std::lock_guard lock { mutex };
        if (auto hit = lookup_locked())
            return hit;
    }
    auto profile =
        std::make_shared<Profile>(analyze_interface(vertex, fragment));
    std::lock_guard lock { mutex };
    if (auto hit = lookup_locked())
        return hit;
    entries.push_front(
        { hash, std::string(vertex), std::string(fragment), profile });
    if (entries.size() > cache_capacity)
        entries.pop_back();
    return profile;
}

GlesProgramInterfaceProfile GlesProgramInterfaceProfile::from_sources(
    std::string_view vertex, std::string_view fragment)
{
    return *shader::cached_profile(vertex, fragment);
}

} // namespace ilemu
