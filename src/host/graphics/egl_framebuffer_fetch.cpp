// SPDX-License-Identifier: GPL-3.0-or-later

#include "egl_framebuffer_fetch.hpp"
#include "egl_shader_source.hpp"
#include "graphics/gles_program_renderer.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <regex>
#include <vector>

namespace ilemu {
namespace {

    // Explicit indices are checked separately. For arrays, only vertices
    // belonging to a complete primitive will be converted to indices.
    constexpr bool representable(GLenum mode, std::uint32_t count,
        std::size_t index_count, bool uint_indices)
    {
        if (index_count)
            return index_count <= std::numeric_limits<GLsizei>::max();
        if (count > std::numeric_limits<GLsizei>::max())
            return false;
        if (mode == GL_TRIANGLES)
            count -= count % 3U;
        else if (mode == GL_LINES)
            count -= count % 2U;
        return uint_indices || count <= 65536U;
    }

    static_assert(representable(GL_TRIANGLE_STRIP, 65536, 0, false));
    static_assert(!representable(GL_TRIANGLE_STRIP, 65537, 0, false));
    static_assert(representable(GL_TRIANGLES, 65537, 0, false));
    static_assert(!representable(GL_TRIANGLES, 65538, 0, false));
    static_assert(representable(GL_TRIANGLES, 65538, 65538, false));
    static_assert(representable(GL_TRIANGLES, 65538, 0, true));

    std::size_t preamble_end(std::string_view masked)
    {
        std::size_t offset { };
        while (offset < masked.size()) {
            if (std::isspace(static_cast<unsigned char>(masked[offset]))) {
                ++offset;
                continue;
            }
            if (masked[offset] != '#')
                break;
            const auto directive = masked.find_first_not_of(" \t", offset + 1);
            if (directive != std::string_view::npos &&
                (masked.substr(directive).starts_with("if") ||
                    masked.substr(directive).starts_with("else")))
                break;
            offset += egl_shader::line_end(masked.substr(offset));
        }
        return offset;
    }

} // namespace

EglFramebufferFetchSource EglFramebufferFetchSource::prepare(
    std::string_view source, bool native_fetch)
{
    EglFramebufferFetchSource result;
    result.fragment = source;
    if (native_fetch)
        return result;
    if (source.find("GL_EXT_shader_framebuffer_fetch") == std::string_view::npos &&
        source.find("gl_LastFragData") == std::string_view::npos)
        return result;
    auto masked = egl_shader::mask_comments(source);
    static const std::regex extension(
        R"(#[ \t]*extension[ \t]+GL_EXT_shader_framebuffer_fetch[ \t]*:[ \t]*(?:require|enable|warn|disable)\b)");
    for (auto it =
             std::sregex_iterator(masked.begin(), masked.end(), extension);
        it != std::sregex_iterator(); ++it) {
        const auto offset = static_cast<std::size_t>(it->position());
        const auto length = static_cast<std::size_t>(it->length());
        result.fragment.replace(offset, length, length, ' ');
    }
    // A host without the extension also lacks its predefined macro.
    // Resolve the guest guards without defining a reserved GL_ name. Keep
    // positions stable until the gl_LastFragData replacements below.
    static const std::regex guard(
        R"((#[ \t]*if(n?)def[ \t]+|\bdefined[ \t]*\([ \t]*|\bdefined[ \t]+)GL_EXT_shader_framebuffer_fetch\b)");
    for (auto it = std::sregex_iterator(masked.begin(), masked.end(), guard);
        it != std::sregex_iterator(); ++it) {
        const auto offset = static_cast<std::size_t>(it->position());
        auto end = offset + static_cast<std::size_t>(it->length());
        if ((*it)[1].str().find('(') != std::string::npos) {
            end = masked.find_first_not_of(" \t", end);
            if (end == std::string::npos || masked[end] != ')')
                continue;
            ++end;
        }
        const std::string_view value = masked[offset] == '#'
            ? ((*it)[2].length() ? "#if 0" : "#if 1") : "1";
        result.fragment.replace(offset, end - offset, end - offset, ' ');
        result.fragment.replace(offset, value.size(), value);
    }
    static const std::regex identifier(R"(\bgl_LastFragData\b)");
    static const std::regex access(R"(gl_LastFragData\s*\[\s*0\s*\])");
    std::vector<std::pair<std::size_t, std::size_t>> reads;
    for (auto it =
             std::sregex_iterator(masked.begin(), masked.end(), identifier);
        it != std::sregex_iterator(); ++it) {
        const auto offset = static_cast<std::size_t>(it->position());
        std::smatch match;
        if (!std::regex_search((*it)[0].first, masked.cend(), match,
                access, std::regex_constants::match_continuous)) {
            result.error =
                "host framebuffer fetch requires color attachment zero";
            return result;
        }
        reads.emplace_back(offset, static_cast<std::size_t>(match.length()));
    }
    if (reads.empty())
        return result;
    std::string prefix { "ilemu_framebuffer_fetch" };
    while (masked.find(prefix) != std::string::npos)
        prefix += '_';
    result.sampler = prefix + "_color";
    result.inverse_size = prefix + "_inverse_size";
    const auto expression = "texture2D(" + result.sampler +
                            ", gl_FragCoord.xy * " + result.inverse_size + ")";
    for (auto it = reads.rbegin(); it != reads.rend(); ++it)
        result.fragment.replace(it->first, it->second, expression);
    const auto declarations = "\nuniform mediump sampler2D " + result.sampler +
                              ";\nuniform highp vec2 " + result.inverse_size +
                              ";\n";
    result.fragment.insert(
        preamble_end(egl_shader::mask_comments(result.fragment)), declarations);
    return result;
}

void EglFramebufferFetch::release()
{
    if (texture_)
        glDeleteTextures(1, &texture_);
    texture_ = 0;
    width_ = height_ = 0;
}

static bool draw_fetch(GLuint& texture_, std::uint32_t& width_, std::uint32_t& height_,
    bool disjoint, GLenum mode, std::uint32_t count,
    std::span<const std::uint16_t> indices,
    std::span<const std::uint32_t> indices_u32, GLuint index_buffer,
    GLuint texture_unit, std::uint32_t width, std::uint32_t height,
    bool scissor_enabled, const std::array<std::int32_t, 4>& scissor,
    bool uint_indices)
{
    // Reject the entire draw before any primitive can change the target.
    const auto index_count = indices_u32.empty() ? indices.size() : indices_u32.size();
    if (!representable(mode, count, index_count, uint_indices) ||
        (!uint_indices && std::ranges::any_of(indices_u32,
            [](auto index) { return index > 65535U; })))
        return false;
    glActiveTexture(GL_TEXTURE0 + texture_unit);
    if (!texture_)
        glGenTextures(1, &texture_);
    glBindTexture(GL_TEXTURE_2D, texture_);
    if (width_ != width || height_ != height) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width),
            static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
            nullptr);
        width_ = width;
        height_ = height;
    }
    const auto left =
        scissor_enabled ? std::clamp<std::int64_t>(scissor[0], 0, width) : 0;
    const auto bottom =
        scissor_enabled ? std::clamp<std::int64_t>(scissor[1], 0, height) : 0;
    const auto right =
        scissor_enabled
            ? std::clamp<std::int64_t>(
                  std::int64_t { scissor[0] } + scissor[2], 0, width)
            : width;
    const auto top =
        scissor_enabled
            ? std::clamp<std::int64_t>(
                  std::int64_t { scissor[1] } + scissor[3], 0, height)
            : height;
    if (right <= left || top <= bottom)
        return true;
    const auto vertex = [&](std::uint32_t index) -> std::uint32_t {
        if (!indices_u32.empty())
            return indices_u32[index];
        return indices.empty() ? index : indices[index];
    };
    if (!indices_u32.empty())
        count = static_cast<std::uint32_t>(indices_u32.size());
    else if (!indices.empty())
        count = static_cast<std::uint32_t>(indices.size());
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, index_buffer);
    const auto snapshot = [&] {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(left),
            static_cast<GLint>(bottom), static_cast<GLint>(left),
            static_cast<GLint>(bottom), static_cast<GLsizei>(right - left),
            static_cast<GLsizei>(top - bottom));
    };
    if (disjoint) {
        snapshot();
        if (!index_count) {
            glDrawArrays(mode, 0, static_cast<GLsizei>(count));
        } else {
            const bool wide = !indices_u32.empty();
            glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                static_cast<GLsizeiptr>(wide ? indices_u32.size_bytes() : indices.size_bytes()),
                wide ? static_cast<const void*>(indices_u32.data())
                     : static_cast<const void*>(indices.data()), GL_STREAM_DRAW);
            glDrawElements(mode, static_cast<GLsizei>(count),
                wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, nullptr);
        }
        return true;
    }
    const auto primitive = [&](GLenum topology,
                               std::initializer_list<std::uint32_t> corners) {
        std::array<std::uint32_t, 3> wide { };
        std::array<std::uint16_t, 3> narrow { };
        bool needs_wide { };
        std::size_t index { };
        for (const auto corner : corners) {
            const auto value = vertex(corner);
            wide[index] = value;
            narrow[index++] = static_cast<std::uint16_t>(value);
            needs_wide |= value > 65535U;
        }
        snapshot();
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
            static_cast<GLsizeiptr>(index * (needs_wide ? 4U : 2U)),
            needs_wide ? static_cast<const void*>(wide.data())
                       : static_cast<const void*>(narrow.data()),
            GL_STREAM_DRAW);
        glDrawElements(topology, static_cast<GLsizei>(index),
            needs_wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, nullptr);
    };
    if (mode == GL_TRIANGLES) {
        for (std::uint32_t i = 0; i + 2U < count; i += 3U)
            primitive(GL_TRIANGLES, { i, i + 1U, i + 2U });
    } else if (mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN) {
        for (std::uint32_t i = 2; i < count; ++i) {
            const auto a = mode == GL_TRIANGLE_FAN ? 0U : i - 2U;
            const auto b = i - 1U;
            const auto odd = mode == GL_TRIANGLE_STRIP && (i & 1U);
            primitive(GL_TRIANGLES, { odd ? b : a, odd ? a : b, i });
        }
    } else if (mode == GL_LINES || mode == GL_LINE_STRIP ||
               mode == GL_LINE_LOOP) {
        for (std::uint32_t i = 0; i + 1U < count;
            i += mode == GL_LINES ? 2U : 1U)
            primitive(GL_LINES, { i, i + 1U });
        if (mode == GL_LINE_LOOP && count > 1U)
            primitive(GL_LINES, { count - 1U, 0U });
    } else {
        return false;
    }
    // The renderer checks GL errors after restoring all draw bindings.
    return true;
}

bool EglFramebufferFetch::draw(GLenum mode, std::uint32_t count,
    std::span<const std::uint16_t> indices,
    std::span<const std::uint32_t> indices_u32, GLuint index_buffer,
    GLuint texture_unit, std::uint32_t width, std::uint32_t height,
    bool scissor_enabled, const std::array<std::int32_t, 4>& scissor,
    bool uint_indices)
{
    return draw_fetch(texture_, width_, height_, false, mode, count, indices, indices_u32,
        index_buffer, texture_unit, width, height, scissor_enabled, scissor, uint_indices);
}

// The linker's restricted position parser must first prove a direct attribute
// write. Index order alone cannot prove that a strip or fan does not fold.
static bool disjoint_pair(const GlesProgramDraw& draw, GLenum mode, GLuint location, bool xy_only)
{
    const auto count = !draw.indices_u32.empty() ? draw.indices_u32.size()
        : !draw.indices.empty() ? draw.indices.size() : draw.vertex_count;
    if (!((mode == GL_TRIANGLES && count == 6) ||
            ((mode == GL_TRIANGLE_FAN || mode == GL_TRIANGLE_STRIP) && count == 4)))
        return false;
    const auto attribute = std::ranges::find(draw.attributes, location,
        &GlesProgramDraw::Attribute::location);
    if (attribute == draw.attributes.end() || attribute->type != GL_FLOAT ||
        attribute->size < 2 || attribute->size > 4 || attribute->integer || attribute->divisor ||
        std::ranges::count(draw.attributes, location, &GlesProgramDraw::Attribute::location) != 1)
        return false;
    const auto bytes = draw.bytes_for(*attribute);
    const auto size = attribute->size * sizeof(float);
    const auto stride = attribute->stride ? attribute->stride : size;
    using Point = std::array<float, 2>;
    std::array<Point, 6> points;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto corner = mode == GL_TRIANGLES || i < 3 ? i
            : i == 3 && mode == GL_TRIANGLE_FAN ? 0 : i - 2;
        const auto index = !draw.indices_u32.empty() ? draw.indices_u32[corner]
            : !draw.indices.empty() ? draw.indices[corner] : corner;
        if (size > bytes.size() || index > (bytes.size() - size) / stride)
            return false;
        std::array<float, 4> position { 0, 0, 0, 1 };
        std::memcpy(position.data(), bytes.data() + index * stride, size);
        if (!(std::abs(position[0]) <= 1 && std::abs(position[1]) <= 1) ||
            (!xy_only && (position[2] != 0 || position[3] != 1)))
            return false;
        points[i] = { position[0], position[1] };
    }
    // Disjoint extents or two complementary halves of the same axis-aligned
    // rectangle. The exact shared diagonal obeys the GL shared-edge rule.
    bool same_bounds = true;
    for (unsigned axis = 0; axis < 2; ++axis) {
        const auto [a, b] = std::minmax({ points[0][axis], points[1][axis], points[2][axis] });
        const auto [c, d] = std::minmax({ points[3][axis], points[4][axis], points[5][axis] });
        if (b <= c || d <= a)
            return true;
        same_bounds &= a == c && b == d;
    }
    if (!same_bounds)
        return false;
    const auto left = std::min({ points[0][0], points[1][0], points[2][0] });
    const auto right = std::max({ points[0][0], points[1][0], points[2][0] });
    const auto bottom = std::min({ points[0][1], points[1][1], points[2][1] });
    const auto top = std::max({ points[0][1], points[1][1], points[2][1] });
    unsigned masks[2] {};
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto [x, y] = points[i];
        if ((x != left && x != right) || (y != bottom && y != top))
            return false;
        masks[i / 3] |= 1U << ((x == right ? 1U : 0U) + (y == top ? 2U : 0U));
    }
    const auto shared = masks[0] & masks[1];
    return (masks[0] | masks[1]) == 15 && (shared == 9 || shared == 6);
}

bool draw_program_fetch(std::array<GLuint, 3>& storage, const GlesProgramDraw& draw,
    GLenum mode, GLuint index_buffer, GLuint unit, std::uint32_t width, std::uint32_t height,
    const GlesRasterState& raster, bool uint_indices, std::optional<GLuint> position, bool xy_only)
{
    const bool disjoint = position && (draw.indices_u32.empty() || uint_indices) &&
        disjoint_pair(draw, mode, *position, xy_only);
    return draw_fetch(storage[0], storage[1], storage[2], disjoint, mode, draw.vertex_count,
        draw.indices, draw.indices_u32, index_buffer, unit, width, height, raster.scissor_enabled,
        raster.scissor_box, uint_indices);
}
} // namespace ilemu
