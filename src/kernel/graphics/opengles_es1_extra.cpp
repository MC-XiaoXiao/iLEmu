// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/opengles_hle.hpp"
#include "opengles_numeric.hpp"

#include "foundation/cpu.hpp"
#include "graphics/gles_sampler_state.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace ilemu {
namespace {
    namespace gl = gles_abi;
    using Vector = std::array<float, 4>;
    constexpr std::array<std::string_view, 8> draw_texture_symbols {
        "_glDrawTexsOES", "_glDrawTexiOES", "_glDrawTexxOES", "_glDrawTexfOES",
        "_glDrawTexsvOES", "_glDrawTexivOES", "_glDrawTexxvOES",
        "_glDrawTexfvOES"
    };

    float real(std::uint32_t word, bool fixed)
    {
        return fixed ? static_cast<float>(static_cast<std::int32_t>(word)) /
                           65536.0F
                     : std::bit_cast<float>(word);
    }

    std::int32_t integer(double value)
    {
        return std::isnan(value)
                   ? 0
                   : static_cast<std::int32_t>(std::clamp(
                         std::round(value), -2147483648.0, 2147483647.0));
    }

    bool read_words(UserlandHleCall& call, std::uint32_t address,
        std::span<std::uint32_t> words)
    {
        return address &&
               call.memory().copy_out(address, std::as_writable_bytes(words));
    }

    bool write_words(UserlandHleCall& call, std::uint32_t address,
        std::span<const std::uint32_t> words)
    {
        const auto bytes = std::as_bytes(words);
        return address &&
               call.memory().accessible(
                   address, bytes.size(), MemoryPermission::Write) &&
               call.memory().copy_to_user(address, bytes);
    }

    Vector eye_plane(const GlesMatrix& matrix, const Vector& plane)
    {
        // Solve M^T * eye = plane with partial pivoting. The column-major
        // storage of M already gives the rows of the transposed system.
        std::array<std::array<double, 5>, 4> rows;
        for (std::size_t i = 0; i < 4; ++i) {
            for (std::size_t j = 0; j < 4; ++j)
                rows[i][j] = matrix.values()[4 * i + j];
            rows[i][4] = plane[i];
        }
        for (std::size_t i = 0; i < 4; ++i) {
            for (auto j = i + 1; j < 4; ++j)
                if (std::abs(rows[j][i]) > std::abs(rows[i][i]))
                    std::swap(rows[i], rows[j]);
            const auto pivot = rows[i][i];
            // A singular modelview leaves the result undefined.
            if (pivot == 0)
                return plane;
            for (auto& value : rows[i])
                value /= pivot;
            for (std::size_t j = 0; j < 4; ++j) {
                if (j == i)
                    continue;
                const double factor = rows[j][i];
                for (auto k = i; k < 5; ++k)
                    rows[j][k] -= factor * rows[i][k];
            }
        }
        Vector result;
        for (std::size_t i = 0; i < 4; ++i)
            result[i] = static_cast<float>(rows[i][4]);
        return result;
    }

    bool texture_parameter(const GlesResourceStore::Texture& texture,
        std::uint32_t target, std::uint32_t name, double& value,
        bool& enumerated)
    {
        const auto& params = texture.parameters;
        const auto sampler = GlesSamplerState::from_parameters(
            params, target == gl::texture_rectangle_apple);
        const auto read = [&](std::uint32_t fallback) {
            const auto it = params.find(name);
            return it == params.end() ? fallback : it->second;
        };
        enumerated = true;
        switch (name) {
        case gl::texture_min_filter:
            value = sampler.min_filter;
            break;
        case gl::texture_mag_filter:
            value = sampler.mag_filter;
            break;
        case gl::texture_wrap_s:
            value = sampler.wrap_s;
            break;
        case gl::texture_wrap_t:
            value = sampler.wrap_t;
            break;
        case 0x8072U:
            value = read(gl::repeat);
            break; // WRAP_R
        case 0x884cU:
            value = read(0);
            break; // COMPARE_MODE
        case 0x884dU:
            value = read(0x0203U);
            break; // COMPARE_FUNC = LEQUAL
        case 0x8e42U:
        case 0x8e43U:
        case 0x8e44U:
        case 0x8e45U:
            value = read(0x1903U + (name - 0x8e42U));
            break;
        default:
            enumerated = false;
            switch (name) {
            case gl::texture_max_anisotropy:
                value = sampler.max_anisotropy;
                break;
            case gl::generate_mipmap:
                value = read(0) != 0;
                break;
            case 0x813cU:
                value = read(0);
                break; // BASE_LEVEL
            case 0x813dU:
                value = read(1000);
                break; // MAX_LEVEL
            case 0x813aU:
            case 0x813bU:
                value = std::bit_cast<float>(read(std::bit_cast<std::uint32_t>(
                    name == 0x813aU ? -1000.0F : 1000.0F)));
                break;
            case 0x912fU: // IMMUTABLE_FORMAT
            case 0x82dfU:
                value = read(0);
                break; // IMMUTABLE_LEVELS
            default:
                return false;
            }
        }
        return true;
    }
} // namespace

bool OpenGlesHle::texture_parameter_target(std::uint32_t target)
{
    return target == gl::texture_2d || target == gl::texture_cube_map ||
           target == gl::texture_rectangle_apple || target == gl::texture_3d ||
           target == gl::texture_2d_array;
}

bool OpenGlesHle::continuous_parameter(std::uint32_t name)
{
    return name == gl::texture_max_anisotropy || name == 0x813aU ||
           name == 0x813bU;
}

void OpenGlesHle::set_texture_parameter(
    const StateCall& call, std::uint32_t value)
{
    auto* context = call.context;
    if (!context)
        return set_gl_error(call.processor, gl::invalid_operation);
    const auto target = call.argument(0);
    const auto name = call.argument(1);
    if (!texture_parameter_target(target))
        return set_gl_error(call.processor, gl::invalid_enum);

    switch (name) {
    case gl::texture_min_filter:
        if (value >= gl::nearest_mipmap_nearest &&
            value <= gl::linear_mipmap_linear)
            break;
        [[fallthrough]];
    case gl::texture_mag_filter:
        if (value != gl::nearest && value != gl::linear)
            return set_gl_error(call.processor, gl::invalid_enum);
        break;
    case gl::texture_wrap_s:
    case gl::texture_wrap_t:
    case 0x8072U: // WRAP_R
        if (value != gl::clamp_to_edge && value != gl::repeat &&
            value != gl::mirrored_repeat)
            return set_gl_error(call.processor, gl::invalid_enum);
        break;
    case gl::texture_max_anisotropy:
    case 0x813aU: // MIN_LOD
    case 0x813bU: { // MAX_LOD
        const auto number = std::bit_cast<float>(value);
        if (!std::isfinite(number) ||
            (name == gl::texture_max_anisotropy && number < 1))
            return set_gl_error(call.processor, gl::invalid_value);
        break;
    }
    case gl::generate_mipmap:
        value = value != 0;
        break;
    case 0x813cU: // BASE_LEVEL
    case 0x813dU: // MAX_LEVEL
        if (value > INT32_MAX)
            return set_gl_error(call.processor, gl::invalid_value);
        break;
    case 0x884cU: // COMPARE_MODE
        if (value != 0 && value != 0x884eU)
            return set_gl_error(call.processor, gl::invalid_enum);
        break;
    case 0x884dU: // COMPARE_FUNC
        if (value < gl::never || value > gl::always)
            return set_gl_error(call.processor, gl::invalid_enum);
        break;
    case 0x8e42U:
    case 0x8e43U:
    case 0x8e44U:
    case 0x8e45U:
        if (value > 1 && (value < 0x1903U || value > gl::alpha))
            return set_gl_error(call.processor, gl::invalid_enum);
        break;
    default:
        return set_gl_error(call.processor, gl::invalid_enum);
    }
    const auto error = resources_.set_texture_parameter(
        active_texture(*context, target), name, value);
    if (error != gl::no_error)
        set_gl_error(call.processor, error);
}

void OpenGlesHle::set_tex_parameterx(const StateCall& call)
{
    const auto name = call.argument(1);
    auto word = call.argument(2);
    if (continuous_parameter(name))
        word = std::bit_cast<std::uint32_t>(real(word, true));
    else if (name == 0x813cU || name == 0x813dU)
        word = static_cast<std::uint32_t>(integer(real(word, true)));
    set_texture_parameter(call, word);
}

void OpenGlesHle::texture_parameter_vector(UserlandHleCall& call)
{
    auto* context = current_context(call);
    if (!context)
        return set_gl_error(call, gl::invalid_operation);
    const auto target = call.argument(0);
    const auto name = call.argument(1);
    if (!texture_parameter_target(target))
        return set_gl_error(call, gl::invalid_enum);
    const bool crop = name == gl::texture_crop_rect_oes;
    std::array<std::uint32_t, 4> raw;
    if (!read_words(
            call, call.argument(2), std::span { raw }.first(crop ? 4U : 1U)))
        return set_gl_error(call, gl::invalid_value);
    const bool fixed = call.symbol() == "_glTexParameterxv";
    const bool integral = call.symbol() == "_glTexParameteriv";
    if (crop) {
        auto* texture = resources_.texture(active_texture(*context, target));
        std::transform(
            raw.begin(), raw.end(), texture->crop_rect.begin(), [=](auto word) {
                return integral ? static_cast<std::int32_t>(word)
                                : integer(real(word, fixed));
            });
        return;
    }
    const std::array words { target, name, raw[0] };
    const StateCall state { call.cpu().processor_id(), context, call.symbol(),
        nullptr, words };
    if (fixed)
        set_tex_parameterx(state);
    else if (integral)
        set_tex_parameteri(state);
    else
        set_tex_parameterf(state);
}

void OpenGlesHle::register_es1_extra(UserlandHleRegistry& registry)
{
    const auto add = [this, &registry](std::string_view symbol, auto handler) {
        registry.register_function("/OpenGLES.framework/OpenGLES",
            std::string { symbol }, [this, handler](UserlandHleCall& call) {
                auto* context = current_context(call);
                if (!context)
                    return set_gl_error(call, gl::invalid_operation);
                handler(call, *context);
            });
    };
    const auto parameter = [this](
                               UserlandHleCall& call, ContextState& context) {
        const auto symbol = call.symbol();
        const bool fog = symbol.starts_with("_glFog");
        const bool vector = symbol.ends_with('v');
        const bool fixed = symbol.ends_with('x') || symbol.ends_with("xv");
        const auto name = call.argument(0);
        if (fog ? (name < 0x0b62U || name > 0x0b66U)
                : (name < 0x8126U || name > 0x8129U))
            return set_gl_error(call, gl::invalid_enum);
        const auto count = name == 0x0b66U ? 4U : name == 0x8129U ? 3U : 1U;
        if (!vector && count != 1)
            return set_gl_error(call, gl::invalid_enum);
        std::array<std::uint32_t, 4> raw { call.argument(1) };
        if (vector && !read_words(call, raw[0], std::span { raw }.first(count)))
            return set_gl_error(call, gl::invalid_value);
        if (name == 0x0b65U) {
            const auto mode =
                fixed ? static_cast<double>(raw[0])
                      : static_cast<double>(std::bit_cast<float>(raw[0]));
            if (mode != gl::linear && mode != 0x0800U && mode != 0x0801U)
                return set_gl_error(call, gl::invalid_enum);
            context.fog.mode = static_cast<std::uint32_t>(mode);
            return;
        }
        Vec4 values { };
        for (auto i = 0U; i < count; ++i) {
            values[i] = real(raw[i], fixed);
            if (!std::isfinite(values[i]) ||
                ((!fog || name == 0x0b62U) && values[i] < 0))
                return set_gl_error(call, gl::invalid_value);
        }
        switch (name) {
        case 0x0b62U:
            context.fog.density = values[0];
            break;
        case 0x0b63U:
            context.fog.start = values[0];
            break;
        case 0x0b64U:
            context.fog.end = values[0];
            break;
        case 0x0b66U:
            for (auto& v : values)
                v = std::clamp(v, 0.0F, 1.0F);
            context.fog.color = values;
            break;
        case 0x8126U:
            context.point_size_min = values[0];
            break;
        case 0x8127U:
            context.point_size_max = values[0];
            break;
        case 0x8128U:
            context.point_fade_threshold = values[0];
            break;
        case 0x8129U:
            context.point_attenuation = { values[0], values[1], values[2] };
            break;
        }
    };
    for (auto symbol : { "_glFogf", "_glFogfv", "_glFogx", "_glFogxv",
             "_glPointParameterf", "_glPointParameterfv", "_glPointParameterx",
             "_glPointParameterxv" })
        add(symbol, parameter);

    const auto plane = [this](UserlandHleCall& call, ContextState& context) {
        const auto index = call.argument(0) - gl::clip_plane0;
        if (index >= context.clip_planes.size())
            return set_gl_error(call, gl::invalid_enum);
        const auto address = call.argument(1);
        const bool fixed = call.symbol().ends_with('x');
        auto& equation = context.clip_planes[index];
        std::array<std::uint32_t, 4> words;
        if (call.symbol().starts_with("_glGet")) {
            for (std::size_t i = 0; i < words.size(); ++i)
                words[i] = encode_gles_real(equation[i], fixed);
            if (!write_words(call, address, words))
                set_gl_error(call, gl::invalid_value);
        } else {
            if (!read_words(call, address, words))
                return set_gl_error(call, gl::invalid_value);
            Vec4 input;
            for (std::size_t i = 0; i < words.size(); ++i)
                input[i] = real(words[i], fixed);
            equation = eye_plane(context.modelview_matrix, input);
        }
    };
    for (auto symbol : { "_glClipPlanef", "_glClipPlanex", "_glGetClipPlanef",
             "_glGetClipPlanex" })
        add(symbol, plane);

    const auto size = [this](UserlandHleCall& call, ContextState& context) {
        const float value =
            real(call.argument(0), call.symbol().ends_with('x'));
        if (!(value > 0) || !std::isfinite(value))
            return set_gl_error(call, gl::invalid_value);
        context.point_size = value;
    };
    add("_glPointSize", size);
    add("_glPointSizex", size);

    const auto pointer = [this](UserlandHleCall& call, ContextState& context) {
        const bool point = call.symbol() == "_glPointSizePointerOES";
        const bool indices = call.symbol() == "_glMatrixIndexPointerOES";
        const auto components = point ? 1U : call.argument(0);
        const auto type = call.argument(point ? 0U : 1U);
        const auto stride = call.argument(point ? 1U : 2U);
        const auto address = call.argument(point ? 2U : 3U);
        if (!components || components > 4 || stride > INT32_MAX)
            return set_gl_error(call, gl::invalid_value);
        if (indices ? type != gl::unsigned_byte
                    : type != gl::float_type && type != gl::fixed)
            return set_gl_error(call, gl::invalid_enum);
        if (context.bound_vertex_array && !context.bound_array_buffer &&
            address)
            return set_gl_error(call, gl::invalid_operation);
        auto& arrays = context.vertex_arrays();
        auto& array = point     ? arrays.point_size_array
                      : indices ? arrays.matrix_index_array
                                : arrays.weight_array;
        array = { components, type, stride, address, context.bound_array_buffer,
            false, array.enabled };
    };
    add("_glPointSizePointerOES", pointer);
    add("_glMatrixIndexPointerOES", pointer);
    add("_glWeightPointerOES", pointer);

    add("_glCurrentPaletteMatrixOES",
        [this](UserlandHleCall& call, ContextState& context) {
            if (call.argument(0) >= context.palette_matrices.size())
                return set_gl_error(call, gl::invalid_value);
            context.current_palette_matrix = call.argument(0);
        });
    add("_glLoadPaletteFromModelViewMatrixOES",
        [](UserlandHleCall&, ContextState& context) {
            context.palette_matrices[context.current_palette_matrix] =
                context.modelview_matrix;
        });

    const auto coords = [this](UserlandHleCall& call, ContextState& context) {
        const auto unit = call.argument(0) - gl::texture0;
        const auto limit =
            context.client_api >= 2U
                ? gl::programmable_texture_unit_count
                : open_gles_guest_capabilities(context.guest_capabilities)
                      .texture_units;
        if (unit >= limit)
            return set_gl_error(call, gl::invalid_enum);
        auto& value = context.texture_units[unit].current_texcoord;
        for (std::size_t i = 0; i < value.size(); ++i)
            value[i] = real(call.argument(i + 1), call.symbol().ends_with('x'));
    };
    add("_glMultiTexCoord4f", coords);
    add("_glMultiTexCoord4x", coords);
    add("_glPolygonOffsetx", [](UserlandHleCall& call, ContextState& context) {
        context.polygon_factor = real(call.argument(0), true);
        context.polygon_units = real(call.argument(1), true);
    });
    add("_glTexEnviv", [this](UserlandHleCall& call, ContextState& context) {
        set_tex_envfv(
            { call.cpu().processor_id(), &context, call.symbol(), &call, { } });
    });
    add("_glTexParameterxv", [this](UserlandHleCall& call, ContextState&) {
        texture_parameter_vector(call);
    });

    const auto get_texture = [this](
                                 UserlandHleCall& call, ContextState& context) {
        const auto target = call.argument(0);
        const auto name = call.argument(1);
        if (!texture_parameter_target(target))
            return set_gl_error(call, gl::invalid_enum);
        const auto* texture =
            resources_.texture(active_texture(context, target));
        const bool fixed = call.symbol() == "_glGetTexParameterxv";
        const bool integral = call.symbol() == "_glGetTexParameteriv";
        const bool crop = name == gl::texture_crop_rect_oes;
        std::array<std::uint32_t, 4> words;
        const auto count = crop ? 4U : 1U;
        for (auto i = 0U; i < count; ++i) {
            double value = 0;
            bool enumerated = false;
            if (crop)
                value = texture->crop_rect[i];
            else if (!texture_parameter(
                         *texture, target, name, value, enumerated))
                return set_gl_error(call, gl::invalid_enum);
            words[i] = integral || (fixed && enumerated)
                           ? static_cast<std::uint32_t>(integer(value))
                           : encode_gles_real(static_cast<float>(value), fixed);
        }
        if (!write_words(
                call, call.argument(2), std::span { words }.first(count)))
            set_gl_error(call, gl::invalid_value);
    };
    for (auto symbol : { "_glGetTexParameterfv", "_glGetTexParameteriv",
             "_glGetTexParameterxv" })
        add(symbol, get_texture);
    for (auto symbol : draw_texture_symbols)
        add(symbol, [this](UserlandHleCall& call, ContextState&) {
            draw(call, false);
        });
}

namespace {
    double distance_to_plane(const Vector& plane, const Vector& position)
    {
        double distance = 0;
        for (std::size_t i = 0; i < 4; ++i)
            distance += static_cast<double>(plane[i]) * position[i];
        return distance;
    }

    GlesRasterVertex intersection(const GlesRasterVertex& a,
        const GlesRasterVertex& b, double da, double db)
    {
        const auto t = static_cast<float>(da / (da - db));
        GlesRasterVertex result;
        const auto mix = [t](auto& out, const auto& from, const auto& to) {
            for (std::size_t i = 0; i < out.size(); ++i)
                out[i] = std::lerp(from[i], to[i], t);
        };
        mix(result.position, a.position, b.position);
        mix(result.color, a.color, b.color);
        for (std::size_t i = 0; i < result.texture.size(); ++i)
            mix(result.texture[i], a.texture[i], b.texture[i]);
        return result;
    }

    void apply_fog(const auto& fog, float distance, Vector& color)
    {
        float factor;
        if (fog.mode == gl::linear) {
            factor = fog.end == fog.start
                         ? (distance < fog.end ? 1.0F : 0.0F)
                         : (fog.end - distance) / (fog.end - fog.start);
        } else {
            const float d = fog.density * distance;
            factor = std::exp(fog.mode == 0x0801U ? -d * d : -d);
        }
        factor = std::clamp(factor, 0.0F, 1.0F);
        for (std::size_t i = 0; i < 3; ++i)
            color[i] = std::lerp(fog.color[i], color[i], factor);
    }

    // Corners are ordered lower left, lower right, upper left, upper right.
    void append_quad(std::vector<GlesRasterVertex>& output,
        const std::array<GlesRasterVertex, 4>& corners)
    {
        for (auto i : { 0U, 1U, 2U, 2U, 1U, 3U })
            output.push_back(corners[i]);
    }
} // namespace

OpenGlesHle::Es1Draw::Es1Draw(
    const ContextState& context, std::uint32_t mode, bool fixed)
    : fog(fixed && context.enabled_capabilities.contains(gl::fog))
    , palette(fixed &&
              context.enabled_capabilities.contains(gl::matrix_palette_oes))
    , points(fixed && mode == gl::points)
{
    if (fixed)
        for (auto i = 0U; i < planes.size(); ++i)
            if (context.enabled_capabilities.contains(gl::clip_plane0 + i))
                planes[plane_count++] = context.clip_planes[i];
}

bool OpenGlesHle::transform_es1_vertex(UserlandHleCall& call,
    const ContextState& context, std::uint32_t index, GlesRasterVertex& vertex,
    Vec3 normal, LightingDraw* lighting, Es1Draw& draw_state) const
{
    const auto& arrays = context.vertex_arrays();
    if (draw_state.palette) {
        const auto& weights = arrays.weight_array;
        const auto& indices = arrays.matrix_index_array;
        Vec4 w, ids;
        if (!weights.enabled || !indices.enabled ||
            weights.size != indices.size ||
            !read_array(call, weights, index, w, false, { }, 0) ||
            !read_array(call, indices, index, ids, false, { }, 0))
            return false;
        Vec4 position { };
        Vec3 blended { };
        for (auto i = 0U; i < weights.size; ++i) {
            const auto id = static_cast<std::size_t>(ids[i]);
            if (id >= context.palette_matrices.size())
                return false;
            const auto p =
                context.palette_matrices[id].transform(vertex.position);
            for (std::size_t j = 0; j < 4; ++j)
                position[j] += w[i] * p[j];
            if (lighting) {
                const auto& matrix = lighting->palette_normals[id];
                for (std::size_t j = 0; j < 3; ++j)
                    for (std::size_t k = 0; k < 3; ++k)
                        blended[j] += w[i] * matrix[k][j] * normal[k];
            }
        }
        vertex.position = position;
        normal = blended;
    } else {
        vertex.position = context.modelview_matrix.transform(vertex.position);
    }
    if (lighting)
        lighting->shade(vertex, normal);
    const auto& eye = vertex.position;
    if (draw_state.fog) {
        apply_fog(context.fog, std::abs(eye[2]), vertex.color);
        if (lighting && lighting->two_side)
            apply_fog(
                context.fog, std::abs(eye[2]), lighting->back_colors.back());
    }
    if (draw_state.points) {
        auto size = context.point_size;
        if (arrays.point_size_array.enabled &&
            !read_array(call, arrays.point_size_array, index, { &size, 1 },
                false, { }, 0))
            return false;
        const auto [a, b, c] = context.point_attenuation;
        const auto d = std::hypot(eye[0], eye[1], eye[2]);
        const auto attenuation = a + d * (b + d * c);
        size = attenuation > 0 ? size / std::sqrt(attenuation)
                               : context.point_size_max;
        size = std::min(
            context.point_size_max, std::max(context.point_size_min, size));
        for (std::size_t i = 0; i < draw_state.plane_count; ++i)
            if (distance_to_plane(draw_state.planes[i], eye) < 0)
                size = 0;
        draw_state.sizes.push_back(size);
    }
    // Lines and polygons with user planes stay in eye space until clipping.
    if (!draw_state.plane_count || draw_state.points)
        vertex.position = context.projection_matrix.transform(eye);
    return true;
}

void OpenGlesHle::Es1Draw::clip(std::vector<GlesRasterVertex>& vertices,
    std::uint32_t& mode, const GlesMatrix& projection) const
{
    std::vector<GlesRasterVertex> output;
    output.reserve(vertices.size());
    const auto enabled = std::span { planes }.first(plane_count);
    if (mode == gl::lines || mode == gl::line_loop || mode == gl::line_strip) {
        const auto segment = [&](GlesRasterVertex a, GlesRasterVertex b) {
            for (const auto& plane : enabled) {
                const auto da = distance_to_plane(plane, a.position);
                const auto db = distance_to_plane(plane, b.position);
                if (da < 0 && db < 0)
                    return;
                if (da < 0)
                    a = intersection(a, b, da, db);
                else if (db < 0)
                    b = intersection(a, b, da, db);
            }
            output.push_back(a);
            output.push_back(b);
        };
        for (std::size_t i = 0; i + 1 < vertices.size();
            i += mode == gl::lines ? 2U : 1U)
            segment(vertices[i], vertices[i + 1]);
        if (mode == gl::line_loop && vertices.size() >= 2)
            segment(vertices.back(), vertices.front());
        mode = gl::lines;
    } else {
        // Reuse both polygon buffers across primitives and clipping passes.
        std::vector<GlesRasterVertex> polygon, next;
        polygon.reserve(3 + plane_count);
        next.reserve(3 + plane_count);
        for (std::size_t i = 0; i + 2 < vertices.size();
            i += mode == gl::triangles ? 3U : 1U) {
            polygon.resize(3);
            polygon[0] = vertices[mode == gl::triangle_fan ? 0 : i];
            polygon[1] = vertices[i + 1];
            polygon[2] = vertices[i + 2];
            if (mode == gl::triangle_strip && (i & 1U))
                std::swap(polygon[0], polygon[1]);
            for (const auto& plane : enabled) {
                next.clear();
                auto previous = polygon.size() - 1;
                auto da = distance_to_plane(plane, polygon[previous].position);
                for (std::size_t j = 0; j < polygon.size(); ++j) {
                    const auto db =
                        distance_to_plane(plane, polygon[j].position);
                    if ((da < 0 && db > 0) || (da > 0 && db < 0))
                        next.push_back(intersection(
                            polygon[previous], polygon[j], da, db));
                    if (db >= 0)
                        next.push_back(polygon[j]);
                    previous = j;
                    da = db;
                }
                polygon.swap(next);
                if (polygon.size() < 3)
                    break;
            }
            for (std::size_t j = 2; j < polygon.size(); ++j) {
                output.push_back(polygon[0]);
                output.push_back(polygon[j - 1]);
                output.push_back(polygon[j]);
            }
        }
        mode = gl::triangles;
    }
    for (auto& vertex : output)
        vertex.position = projection.transform(vertex.position);
    vertices.swap(output);
}

void OpenGlesHle::Es1Draw::expand_points(const ContextState& context,
    std::vector<GlesRasterVertex>& vertices, GlesRasterState& state) const
{
    std::vector<GlesRasterVertex> output;
    output.reserve(vertices.size() * 6);
    const bool sprites =
        points && context.enabled_capabilities.contains(gl::point_sprite_oes);
    const float scale =
        context.framebuffer_samples(context.bound_framebuffer) ? 2.0F : 1.0F;
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& center = vertices[i];
        const auto& p = center.position;
        const auto w = p[3];
        const auto size = points ? sizes[i] : 1.0F;
        if (!(w > 0) || !(size > 0) || std::abs(p[0]) > w ||
            std::abs(p[1]) > w || std::abs(p[2]) > w)
            continue;
        const float diameter = std::clamp(std::round(size), 1.0F, 64.0F);
        // Aliased odd sizes are centered on a pixel, even sizes on a pixel
        // edge.
        const auto edge = [&](std::size_t axis, std::uint32_t extent) {
            const auto length = static_cast<float>(extent) / scale;
            const auto center_px = (p[axis] / w + 1) * length * 0.5F;
            return std::floor(center_px - diameter * 0.5F + 0.5F);
        };
        const auto left = edge(0, state.viewport_width);
        const auto bottom = edge(1, state.viewport_height);
        std::array<GlesRasterVertex, 4> corners;
        for (auto j = 0U; j < corners.size(); ++j) {
            auto& vertex = corners[j];
            vertex = center;
            const float x = (j & 1U) ? 1.0F : 0.0F;
            const float y = (j & 2U) ? 1.0F : 0.0F;
            vertex.position[0] =
                (2 * scale * (left + x * diameter) /
                        static_cast<float>(state.viewport_width) -
                    1) *
                w;
            vertex.position[1] =
                (2 * scale * (bottom + y * diameter) /
                        static_cast<float>(state.viewport_height) -
                    1) *
                w;
            if (sprites)
                for (std::size_t unit = 0; unit < vertex.texture.size(); ++unit)
                    if (context.texture_units[unit].coordinate_replace)
                        vertex.texture[unit] = { x, 1.0F - y };
        }
        append_quad(output, corners);
    }
    state.cull_enabled = false;
    state.polygon_factor = state.polygon_units = 0;
    vertices.swap(output);
}

bool OpenGlesHle::is_draw_texture(std::string_view symbol)
{
    return symbol.starts_with("_glDrawTex") &&
           std::ranges::find(draw_texture_symbols, symbol) !=
               draw_texture_symbols.end();
}

bool OpenGlesHle::read_draw_texture(
    UserlandHleCall& call, DrawTexCoords& coords)
{
    const auto suffix =
        call.symbol().substr(std::string_view("_glDrawTex").size());
    const auto type = suffix.front();
    const bool vector = suffix[1] == 'v';
    std::array<std::uint32_t, 5> raw;
    if (vector && type == 's') {
        std::array<std::int16_t, 5> shorts;
        if (!call.argument(0) ||
            !call.memory().copy_out(call.argument(0),
                std::as_writable_bytes(std::span { shorts }))) {
            set_gl_error(call, gl::invalid_value);
            return false;
        }
        std::copy(shorts.begin(), shorts.end(), coords.begin());
    } else {
        if (vector && !read_words(call, call.argument(0), raw)) {
            set_gl_error(call, gl::invalid_value);
            return false;
        }
        for (std::size_t i = 0; i < coords.size(); ++i) {
            const auto word = vector ? raw[i] : call.argument(i);
            coords[i] =
                type == 's'
                    ? static_cast<float>(static_cast<std::int16_t>(word))
                : type == 'i'
                    ? static_cast<float>(static_cast<std::int32_t>(word))
                    : real(word, type == 'x');
        }
    }
    if (!(coords[3] > 0 && coords[4] > 0) ||
        !std::ranges::all_of(
            coords, [](float x) { return std::isfinite(x); })) {
        set_gl_error(call, gl::invalid_value);
        return false;
    }
    return true;
}

void OpenGlesHle::draw_texture_quad(const ContextState& context,
    const DrawTexCoords& coords, const DisplayFrame& target,
    GlesRasterState& state, std::vector<GlesRasterVertex>& vertices) const
{
    // DrawTex uses absolute window coordinates, independent of the viewport.
    state.viewport_x = state.viewport_y = 0;
    state.viewport_width = target.width;
    state.viewport_height = target.height;
    state.cull_enabled = false;
    state.polygon_factor = state.polygon_units = 0;
    const float scale =
        context.framebuffer_samples(context.bound_framebuffer) ? 2.0F : 1.0F;
    const auto [x, y, z, width, height] = coords;
    // The normal depth-range transform maps this NDC z to near + z*(far-near).
    const float depth = 2 * std::clamp(z, 0.0F, 1.0F) - 1;
    const auto xmax = static_cast<float>(target.width) / scale;
    const auto ymax = static_cast<float>(target.height) / scale;
    const auto left = std::max(0.0F, x), right = std::min(xmax, x + width);
    const auto bottom = std::max(0.0F, y), top = std::min(ymax, y + height);
    if (left >= right || bottom >= top)
        return;

    std::array<GlesRasterVertex, 4> corners;
    for (auto i = 0U; i < corners.size(); ++i) {
        auto& vertex = corners[i];
        vertex.position = { 2 * ((i & 1U) ? right : left) / xmax - 1,
            2 * ((i & 2U) ? top : bottom) / ymax - 1, depth, 1 };
        vertex.color = context.current_color;
    }
    for (std::size_t j = 0; j < corners[0].texture.size(); ++j) {
        const auto& unit = context.texture_units[j];
        if (!unit.texture_2d_enabled)
            continue;
        const auto* texture = resources_.texture(context.texture_2d(unit));
        if (!texture || !texture->levels.contains(0))
            continue;
        const auto& base = texture->levels.at(0);
        if (!base.width || !base.height)
            continue;
        const auto& r = texture->crop_rect;
        for (auto i = 0U; i < corners.size(); ++i) {
            const float u = (((i & 1U) ? right : left) - x) / width;
            const float v = (((i & 2U) ? top : bottom) - y) / height;
            corners[i].texture[j] = { (static_cast<float>(r[0]) +
                                          u * static_cast<float>(r[2])) /
                                          static_cast<float>(base.width),
                (static_cast<float>(r[1]) + v * static_cast<float>(r[3])) /
                    static_cast<float>(base.height) };
        }
    }
    append_quad(vertices, corners);
}
} // namespace ilemu
