// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/opengles_hle.hpp"
#include "opengles_numeric.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <sstream>
#include <type_traits>

namespace ilemu {
namespace {
    namespace gl = gles_abi;
    constexpr std::uint32_t uniform_bindings = gl::uniform_bindings;
    constexpr std::uint32_t feedback_bindings = gl::feedback_bindings;
    constexpr std::uint32_t draw_buffers = gl::draw_buffer_count;
    constexpr std::uint32_t uniform_block_bytes = gl::uniform_block_bytes;
    constexpr std::uint32_t stage_blocks = 12U;

    enum class Getter { Boolean, Integer, Integer64, Float, Fixed };
    // Keep the source's native C++ type until the final conversion. Enums
    // and normalized reals have additional GLES conversion rules.
    enum class Conversion { Numeric, Enum, Normalized };

    template <class Integer, class T>
    Integer query_integer(T value, Conversion conversion)
    {
        if constexpr (std::is_floating_point_v<T>) {
            using Limits = std::numeric_limits<Integer>;
            if (std::isnan(value))
                return 0;
            auto number = static_cast<double>(value);
            if (conversion == Conversion::Normalized) {
                if (number <= -1.0)
                    return Limits::min();
                number *= static_cast<double>(Limits::max());
            }
            if (number >= static_cast<double>(Limits::max()))
                return Limits::max();
            if (number <= static_cast<double>(Limits::min()))
                return Limits::min();
            return static_cast<Integer>(std::round(number));
        } else if constexpr (std::is_same_v<T, std::int64_t> &&
                             sizeof(Integer) < sizeof(T)) {
            return static_cast<Integer>(
                std::clamp<T>(value, std::numeric_limits<Integer>::min(),
                    std::numeric_limits<Integer>::max()));
        } else {
            // Preserve all bits of unsigned names and stencil masks.
            return static_cast<Integer>(value);
        }
    }

    template <class T, std::size_t N>
    bool write_query(UserlandHleCall& call, std::uint32_t address,
        Getter getter, const std::array<T, N>& values, Conversion conversion)
    {
        const auto write = [&](auto convert) {
            std::array<decltype(convert(T { })), N> result;
            std::transform(
                values.begin(), values.end(), result.begin(), convert);
            const auto bytes = std::as_bytes(std::span { result });
            return address &&
                   call.memory().accessible(
                       address, bytes.size(), MemoryPermission::Write) &&
                   call.memory().copy_to_user(address, bytes);
        };
        switch (getter) {
        case Getter::Boolean:
            return write(
                [](T v) { return static_cast<std::uint8_t>(v != T { }); });
        case Getter::Integer:
            return write([=](T v) {
                return query_integer<std::int32_t>(v, conversion);
            });
        case Getter::Integer64:
            return write([=](T v) {
                return query_integer<std::int64_t>(v, conversion);
            });
        case Getter::Float:
            return write([](T v) { return static_cast<float>(v); });
        case Getter::Fixed:
            return write([=](T v) {
                if (conversion == Conversion::Enum)
                    return static_cast<std::uint32_t>(v);
                if constexpr (std::is_same_v<T, std::uint32_t>)
                    return encode_gles_real(
                        static_cast<float>(static_cast<std::int32_t>(v)), true);
                return encode_gles_real(static_cast<float>(v), true);
            });
        }
        return false;
    }

    template <class T>
    bool write_query(UserlandHleCall& call, std::uint32_t address,
        Getter getter, T value, Conversion conversion = Conversion::Numeric)
    {
        return write_query(
            call, address, getter, std::array { value }, conversion);
    }

    bool hint_target(std::uint32_t target)
    {
        switch (target) {
        case 0x8192U: // GENERATE_MIPMAP_HINT
        case 0x8b8bU: // FRAGMENT_SHADER_DERIVATIVE_HINT
        case 0x0c50U: // PERSPECTIVE_CORRECTION_HINT
        case 0x0c51U: // POINT_SMOOTH_HINT
        case 0x0c52U: // LINE_SMOOTH_HINT
        case 0x0c54U: // FOG_HINT
            return true;
        default: return false;
        }
    }

    std::vector<std::string> extensions(
        OpenGlesGuestCapabilitySet profile, std::uint32_t api)
    {
        std::istringstream stream { open_gles_extensions(profile, api) };
        std::vector<std::string> names;
        for (std::string name; stream >> name;)
            names.push_back(std::move(name));
        return names;
    }

    std::uint32_t framebuffer_bits(const auto& context, std::uint32_t name,
        const GlesResourceStore::TextureLevel* level)
    {
        const auto framebuffer =
            context.framebuffers.find(context.bound_framebuffer);
        if (framebuffer == context.framebuffers.end())
            return name == 0x0d56U ? 24U : 8U;
        const auto& attachments = framebuffer->second;
        const auto format = [&](std::uint32_t buffer) {
            const auto& buffers = context.sharegroup->renderbuffers;
            const auto it = buffers.find(buffer);
            return it == buffers.end() ? 0U : it->second.internal_format;
        };
        if (name == 0x0d56U) {
            const auto depth = format(attachments.depth_renderbuffer);
            return depth == gl::depth_component16 ? 16U : depth ? 24U : 0U;
        }
        if (name == 0x0d57U)
            return format(attachments.stencil_renderbuffer) ? 8U : 0U;
        if (!attachments.color_attachments[0].texture &&
            !attachments.color_attachments[0].renderbuffer)
            return 0U;
        const auto color =
            attachments.color_attachments[0].renderbuffer
                ? format(attachments.color_attachments[0].renderbuffer)
            : level ? level->internal_format
                    : 0U;
        switch (color) {
        case 0x8056U: return 4U; // RGBA4
        case 0x8057U: return name == 0x0d55U ? 1U : 5U; // RGB5_A1
        case 0x8d62U: // RGB565
            return name == 0x0d55U ? 0U : name == 0x0d53U ? 6U : 5U;
        case gl::rgb:
        case 0x8051U: return name == 0x0d55U ? 0U : 8U; // RGB8
        default: return 8U;
        }
    }
} // namespace

void OpenGlesHle::register_queries(UserlandHleRegistry& registry)
{
    const auto add = [&registry](std::string symbol,
                         UserlandHleRegistry::Handler handler) {
        const auto abi = symbol == "_glBlendColor" ? UserlandHleRegistry::StateAbi::Words4
                                                   : UserlandHleRegistry::StateAbi::None;
        registry.register_state_function("/OpenGLES.framework/OpenGLES",
            std::move(symbol), std::move(handler), abi);
    };
    const auto query = [this](UserlandHleCall& call, Getter getter) {
        const auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        const auto& state = *context;
        const auto name = call.argument(0);
        const auto address = call.argument(1);
        if (!address)
            return set_gl_error(call, gl::invalid_value);
        const auto send = [&](const auto& values,
                              Conversion mode = Conversion::Numeric) {
            if (!write_query(call, address, getter, values, mode))
                set_gl_error(call, gl::invalid_value);
        };
        const auto enumerated = [&](std::uint32_t value) {
            send(value, Conversion::Enum);
        };
        const auto normalized = [&](const auto& values) {
            send(values, Conversion::Normalized);
        };
        const auto& profile =
            open_gles_guest_capabilities(state.guest_capabilities);
        const auto& unit = state.texture_units[state.active_texture_unit];
        const auto buffer_binding_value = [&](std::uint32_t target) {
            const auto it = state.additional_buffers.find(target);
            return send(it == state.additional_buffers.end() ? 0U : it->second);
        };
        const auto& arrays = state.vertex_arrays();
        const auto& coords =
            arrays.texture_arrays[state.client_active_texture_unit];
        if (hint_target(name)) {
            const auto it = state.hints.find(name);
            return enumerated(it == state.hints.end() ? 0x1100U : it->second);
        }
        if ((name >= gl::light0 && name <= gl::light7) ||
            (name >= 0x3000U && name <= 0x3005U)) // CLIP_PLANE0..5
            return send(state.enabled_capabilities.contains(name));
        if (name >= 0x8825U && name < 0x8825U + draw_buffers) // DRAW_BUFFERi
            return enumerated(state.framebuffer_state(state.bound_framebuffer)
                    .draw_buffers[name - 0x8825U]);
        switch (name) {
        case 0x821bU: return send(state.client_api); // MAJOR_VERSION
        case 0x821cU:
            return send(state.client_api == 1U ? 1U : 0U); // MINOR_VERSION
        case 0x821dU: // NUM_EXTENSIONS
            return send(
                extensions(state.guest_capabilities, state.client_api).size());
        case 0x86a2U: return send(gl::compressed_formats.size());
        case 0x86a3U: return send(gl::compressed_formats, Conversion::Enum);
        case 0x8dfaU: return send(true); // SHADER_COMPILER
        case 0x8df9U:
            return send(0); // NUM_SHADER_BINARY_FORMATS
        case 0x8df8U:
            return; // SHADER_BINARY_FORMATS
        case 0x87feU:
            return send(1);
        case 0x87ffU:
            return enumerated(gl::program_binary_format);
        case 0x8b8dU: return send(state.current_program);
        case gl::program_pipeline_binding_ext:
            return send(state.bound_program_pipeline);
        case gl::viewport_query: return send(state.viewport);
        case gl::scissor_box: return send(state.scissor_box);
        case gl::color_write_mask: return send(state.color_mask);
        case 0x0c22U: return normalized(state.clear_color);
        case gl::current_color: return normalized(state.current_color);
        case gl::current_normal: return normalized(state.current_normal);
        case 0x0b03U:
            return send(unit.current_texcoord); // CURRENT_TEXTURE_COORDS
        case gl::front_face_query: return enumerated(state.front_face);
        case gl::cull_face_mode: return enumerated(state.cull_mode);
        case gl::line_width_query: return send(state.line_width);
        case 0x8038U: return send(state.polygon_factor);
        case 0x2a00U: return send(state.polygon_units);
        case 0x0b12U: // SMOOTH_POINT_SIZE_RANGE
        case 0x846dU:
            return send(std::array { 1.0F, 64.0F }); // ALIASED_POINT_SIZE_RANGE
        case 0x0b22U: // SMOOTH_LINE_WIDTH_RANGE
        case 0x846eU:
            return send(std::array { 1.0F, 1.0F }); // ALIASED_LINE_WIDTH_RANGE
        case 0x0b11U: return send(state.point_size);
        case 0x8128U: return send(state.point_fade_threshold);
        case 0x8126U: return send(state.point_size_min);
        case 0x8127U: return send(state.point_size_max);
        case 0x8129U: return send(state.point_attenuation);
        case gl::dither: return send(state.dither);
        case gl::blend:
        case gl::cull_face:
        case gl::scissor_test:
        case gl::polygon_offset_fill:
        case gl::lighting:
        case gl::color_material:
        case gl::normalize:
        case gl::rescale_normal:
        case gl::multisample:
        case gl::texture_cube_map:
        case 0x0b10U: // POINT_SMOOTH
        case 0x0b20U: // LINE_SMOOTH
        case 0x0b60U: // FOG
        case 0x0b71U: // DEPTH_TEST
        case 0x0b90U: // STENCIL_TEST
        case 0x0bf2U: // COLOR_LOGIC_OP
        case 0x809eU: // SAMPLE_ALPHA_TO_COVERAGE
        case 0x809fU: // SAMPLE_ALPHA_TO_ONE
        case 0x80a0U: // SAMPLE_COVERAGE
        case 0x8840U: // MATRIX_PALETTE_OES
        case 0x8861U: // POINT_SPRITE_OES
        case gl::rasterizer_discard:
        case 0x8d69U: // PRIMITIVE_RESTART_FIXED_INDEX
            return send(state.enabled_capabilities.contains(name));
        case gl::texture_2d: return send(unit.texture_2d_enabled);
        case gl::texture_rectangle_apple:
            return send(unit.texture_rectangle_enabled);
        case gl::alpha_test:
        case gl::alpha_test_function:
        case gl::alpha_test_reference:
            if (state.client_api != 1U)
                return set_gl_error(call, gl::invalid_enum);
            if (name == gl::alpha_test)
                return send(state.enabled_capabilities.contains(name));
            if (name == gl::alpha_test_function)
                return enumerated(state.alpha_test.function);
            return send(state.alpha_test.reference);
        case 0x0be1U: // BLEND_SRC
        case 0x80c9U: return enumerated(state.blend_source);
        case 0x0be0U: // BLEND_DST
        case 0x80c8U: return enumerated(state.blend_destination);
        case 0x80cbU:
            return enumerated(state.blend_alpha ? (*state.blend_alpha)[0]
                                                : state.blend_source);
        case 0x80caU:
            return enumerated(state.blend_alpha ? (*state.blend_alpha)[1]
                                                : state.blend_destination);
        case gl::blend_equation_rgb:
            return enumerated(state.blend_equation_rgb);
        case gl::blend_equation_alpha:
            return enumerated(state.blend_equation_alpha);
        case 0x8005U: return normalized(state.blend_color);
        case 0x80aaU: return send(state.sample_coverage_value);
        case 0x80abU: return send(state.sample_coverage_invert);
        case gl::depth_range:
            return normalized(
                std::array { state.depth_range_near, state.depth_range_far });
        case gl::depth_write_mask: return send(state.depth_mask);
        case 0x0b73U: return send(state.depth_clear);
        case 0x0b74U: return enumerated(state.depth_function);
        case 0x0b91U:
            return send(static_cast<std::int32_t>(state.stencil_clear));
        case 0x0b92U: return enumerated(state.stencil_func_front);
        case 0x0b93U: return send(state.stencil_value_mask_front);
        case 0x0b94U: return enumerated(state.stencil_fail_front);
        case 0x0b95U: return enumerated(state.stencil_zfail_front);
        case 0x0b96U: return enumerated(state.stencil_zpass_front);
        case 0x0b97U: return send(state.stencil_ref_front);
        case gl::stencil_write_mask: return send(state.stencil_mask);
        case 0x8800U: return enumerated(state.stencil_func_back);
        case 0x8801U: return enumerated(state.stencil_fail_back);
        case 0x8802U: return enumerated(state.stencil_zfail_back);
        case 0x8803U: return enumerated(state.stencil_zpass_back);
        case 0x8ca3U: return send(state.stencil_ref_back);
        case 0x8ca4U: return send(state.stencil_value_mask_back);
        case 0x8ca5U: return send(state.stencil_writemask_back);

        // Fixed-function lighting, fog and matrix stacks.
        case 0x0b55U:
            return enumerated(gl::front_and_back); // COLOR_MATERIAL_FACE
        case 0x0b56U:
            return enumerated(
                gl::ambient_and_diffuse); // COLOR_MATERIAL_PARAMETER
        case gl::max_lights: return send(gl::light_count);
        case gl::light_model_two_side: return send(state.light_model_two_side);
        case gl::light_model_ambient:
            return normalized(state.light_model_ambient);
        case 0x0b54U: return enumerated(state.shade_model);
        case 0x0bf0U: return enumerated(state.logic_op_mode);
        case 0x0b62U: return send(state.fog.density);
        case 0x0b63U: return send(state.fog.start);
        case 0x0b64U: return send(state.fog.end);
        case 0x0b65U: return enumerated(state.fog.mode);
        case 0x0b66U: return normalized(state.fog.color);
        case 0x0d32U: return send(state.clip_planes.size());
        case 0x0d36U: // MAX_MODELVIEW_STACK_DEPTH
        case 0x0d38U: // MAX_PROJECTION_STACK_DEPTH
        case 0x0d39U: return send(gl::maximum_matrix_stack_depth);
        case 0x0ba3U: return send(state.modelview_stack.size() + 1U);
        case 0x0ba4U: return send(state.projection_stack.size() + 1U);
        case 0x0ba5U: return send(unit.texture_stack.size() + 1U);
        case gl::matrix_mode_query: return enumerated(state.matrix_mode);
        case gl::modelview_matrix_query:
            return send(state.modelview_matrix.values());
        case gl::projection_matrix_query:
            return send(state.projection_matrix.values());
        case gl::texture_matrix_query:
            return send(unit.texture_matrix.values());
        case 0x898dU: // MODELVIEW_MATRIX_FLOAT_AS_INT_BITS_OES
        case 0x898eU: // PROJECTION_MATRIX_FLOAT_AS_INT_BITS_OES
        case 0x898fU: { // TEXTURE_MATRIX_FLOAT_AS_INT_BITS_OES
            const auto& matrix = name == 0x898dU   ? state.modelview_matrix
                                 : name == 0x898eU ? state.projection_matrix
                                                   : unit.texture_matrix;
            return send(
                std::bit_cast<std::array<std::int32_t, 16>>(matrix.values()));
        }

        // Client arrays are VAO state. Texture coordinates use the client unit.
        case gl::vertex_array: return send(arrays.vertex_array.enabled);
        case 0x807aU: return send(arrays.vertex_array.size);
        case 0x807bU: return enumerated(arrays.vertex_array.type);
        case 0x807cU: return send(arrays.vertex_array.stride);
        case 0x8896U: return send(arrays.vertex_array.buffer);
        case gl::normal_array: return send(arrays.normal_array.enabled);
        case 0x807eU: return enumerated(arrays.normal_array.type);
        case 0x807fU: return send(arrays.normal_array.stride);
        case 0x8897U: return send(arrays.normal_array.buffer);
        case gl::color_array: return send(arrays.color_array.enabled);
        case 0x8081U: return send(arrays.color_array.size);
        case 0x8082U: return enumerated(arrays.color_array.type);
        case 0x8083U: return send(arrays.color_array.stride);
        case 0x8898U: return send(arrays.color_array.buffer);
        case gl::texture_coord_array: return send(coords.enabled);
        case 0x8088U: return send(coords.size);
        case 0x8089U: return enumerated(coords.type);
        case 0x808aU: return send(coords.stride);
        case 0x889aU: return send(coords.buffer);
        case 0x8842U: return send(state.palette_matrices.size());
        case 0x86a4U: return send(4); // MAX_VERTEX_UNITS_OES
        case 0x8843U: return send(state.current_palette_matrix);
        case gl::matrix_index_array_oes: return send(arrays.matrix_index_array.enabled);
        case 0x8846U: return send(arrays.matrix_index_array.size);
        case 0x8847U: return enumerated(arrays.matrix_index_array.type);
        case 0x8848U: return send(arrays.matrix_index_array.stride);
        case 0x8b9eU: return send(arrays.matrix_index_array.buffer);
        case gl::weight_array_oes: return send(arrays.weight_array.enabled);
        case 0x86abU: return send(arrays.weight_array.size);
        case 0x86a9U: return enumerated(arrays.weight_array.type);
        case 0x86aaU: return send(arrays.weight_array.stride);
        case 0x889eU: return send(arrays.weight_array.buffer);
        case gl::point_size_array_oes: return send(arrays.point_size_array.enabled);
        case 0x898aU: return enumerated(arrays.point_size_array.type);
        case 0x898bU: return send(arrays.point_size_array.stride);
        case 0x8b9fU: return send(arrays.point_size_array.buffer);

        case gl::pack_alignment: return send(state.pack_alignment);
        case 0x0d02U: return send(state.pack_row_length);
        case 0x0d03U: return send(state.pack_skip_rows);
        case 0x0d04U: return send(state.pack_skip_pixels);
        case gl::unpack_alignment: return send(state.unpack.alignment);
        case gl::unpack_row_length: return send(state.unpack.row_length);
        case gl::unpack_skip_pixels: return send(state.unpack.skip_pixels);
        case gl::unpack_skip_rows: return send(state.unpack.skip_rows);
        case gl::unpack_row_bytes_apple: return send(state.unpack.row_bytes);
        case gl::unpack_client_storage_apple:
            return send(state.unpack_client_storage);
        case 0x806dU: return send(state.unpack_skip_images);
        case 0x806eU: return send(state.unpack_image_height);
        case 0x8b9aU:
            return enumerated(
                gl::unsigned_byte); // IMPLEMENTATION_COLOR_READ_TYPE
        case 0x8b9bU:
            return enumerated(gl::rgba); // IMPLEMENTATION_COLOR_READ_FORMAT
        case 0x0d50U: return send(4); // SUBPIXEL_BITS
        case 0x0d52U: // RED_BITS
        case 0x0d53U: // GREEN_BITS
        case 0x0d54U: // BLUE_BITS
        case 0x0d55U: // ALPHA_BITS
        case 0x0d56U: // DEPTH_BITS
        case 0x0d57U:
            return send(framebuffer_bits(
                state, name, current_framebuffer_level(state))); // STENCIL_BITS
        case gl::samples:
            return send(state.framebuffer_samples(state.bound_framebuffer));
        case gl::sample_buffers:
            return send(
                state.framebuffer_samples(state.bound_framebuffer) ? 1 : 0);
        case 0x0c02U:
            return enumerated(
                state.framebuffer_state(state.read_framebuffer).read_buffer);
        case gl::framebuffer_binding: return send(state.bound_framebuffer);
        case gl::read_framebuffer_binding_apple:
            return send(state.read_framebuffer);
        case gl::renderbuffer_binding: return send(state.bound_renderbuffer);
        case gl::vertex_array_binding_oes:
            return send(state.bound_vertex_array);
        case gl::array_buffer_binding: return send(state.bound_array_buffer);
        case gl::element_array_buffer_binding:
            return send(arrays.bound_element_array_buffer);
        case gl::texture_binding_2d:
            return send(guest_texture_name(unit.bound_texture_2d));
        case gl::texture_binding_cube_map:
            return send(guest_texture_name(unit.bound_texture_cube));
        case gl::texture_binding_rectangle_apple:
            return send(guest_texture_name(unit.bound_texture_rectangle));
        case 0x806aU: return send(guest_texture_name(unit.bound_texture_3d));
        case 0x8c1dU: return send(guest_texture_name(unit.bound_texture_array));
        case 0x8919U:
            return send(state.active_texture_unit < state.bound_samplers.size()
                            ? state.bound_samplers[state.active_texture_unit]
                            : 0U);
        case gl::active_texture:
            return enumerated(gl::texture0 + static_cast<std::uint32_t>(
                                                 state.active_texture_unit));
        case gl::client_active_texture:
            return enumerated(
                gl::texture0 +
                static_cast<std::uint32_t>(state.client_active_texture_unit));
        case 0x8a28U:
            return buffer_binding_value(0x8a11U);
        case 0x8f36U:
        case 0x8f37U:
            return buffer_binding_value(name);
        case 0x88edU:
            return buffer_binding_value(0x88ebU);
        case 0x88efU:
            return buffer_binding_value(0x88ecU);
        case 0x8c8fU:
            return buffer_binding_value(0x8c8eU);
        // Targets without a backing store retain their initial bindings.
        case 0x8a15U: // PACK_ROW_BYTES_APPLE
        case 0x8d67U: return send(0); // TEXTURE_BINDING_EXTERNAL_OES
        case 0x8fbbU: return send(false); // GPU_DISJOINT_EXT
        case 0x8e25U: return send(state.bound_feedback);
        case 0x8e23U: return send(state.feedback().paused);
        case 0x8e24U: return send(state.feedback().active);

        case gl::maximum_texture_units: return send(profile.texture_units);
        case gl::maximum_texture_image_units:
            return send(state.client_api >= 2U
                            ? gl::programmable_texture_unit_count
                            : profile.texture_units);
        case gl::maximum_cube_map_texture_size:
        case gl::maximum_texture_size:
        case gl::maximum_renderbuffer_size:
        case gl::maximum_rectangle_texture_size_apple:
            return send(profile.maximum_texture_dimension);
        case gl::maximum_viewport_dimensions:
            return send(std::array { profile.maximum_viewport_dimension,
                profile.maximum_viewport_dimension });
        case gl::max_texture_lod_bias: return send(gl::texture_lod_bias_limit);
        case gl::maximum_texture_anisotropy:
            if (!profile.maximum_texture_anisotropy)
                return set_gl_error(call, gl::invalid_enum);
            return send(profile.maximum_texture_anisotropy);
        case gl::maximum_vertex_attributes_query:
        case gl::maximum_vertex_uniform_vectors:
        case gl::maximum_fragment_uniform_vectors:
        case gl::maximum_varying_vectors:
        case gl::maximum_vertex_texture_image_units:
        case gl::maximum_combined_texture_image_units:
            if (state.client_api < 2U)
                return set_gl_error(call, gl::invalid_enum);
            return with_program_limits(
                call, [this, getter, name, address](
                          UserlandHleCall& resumed, bool ready) {
                    const auto limit =
                        ready ? program_integer_limit(name) : std::nullopt;
                    if (!limit)
                        set_gl_error(resumed, gl::invalid_operation);
                    else if (!write_query(resumed, address, getter, *limit))
                        set_gl_error(resumed, gl::invalid_value);
                });

        // Guest ES 3 limits, independent of the host graphics driver.
        case 0x8073U:
            return send(gl::maximum_3d_size); // MAX_3D_TEXTURE_SIZE
        case 0x88ffU:
            return send(gl::maximum_array_layers); // MAX_ARRAY_TEXTURE_LAYERS
        case 0x8cdfU: // MAX_COLOR_ATTACHMENTS
        case 0x8824U: return send(draw_buffers); // MAX_DRAW_BUFFERS
        case gl::max_samples_apple: return send(4);
        case 0x80e8U: // MAX_ELEMENTS_VERTICES
        case 0x80e9U:
            return send(gl::maximum_draw_vertices); // MAX_ELEMENTS_INDICES
        case 0x8a2fU: return send(uniform_bindings);
        case 0x8a30U: return send(std::int64_t { uniform_block_bytes });
        case 0x8a34U: return send(256); // UNIFORM_BUFFER_OFFSET_ALIGNMENT
        case 0x8a2bU: // MAX_VERTEX_UNIFORM_BLOCKS
        case 0x8a2dU: return send(stage_blocks); // MAX_FRAGMENT_UNIFORM_BLOCKS
        case 0x8a2eU:
            return send(2U * stage_blocks); // MAX_COMBINED_UNIFORM_BLOCKS
        case 0x8b4aU: // MAX_VERTEX_UNIFORM_COMPONENTS
        case 0x8b49U: return send(1024); // MAX_FRAGMENT_UNIFORM_COMPONENTS
        case 0x8a31U: // MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS
        case 0x8a33U: // MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS
            return send(std::int64_t {
                stage_blocks * (uniform_block_bytes / 4U) + 1024U });
        case 0x8b4bU: return send(60); // MAX_VARYING_COMPONENTS
        case 0x9122U: return send(64); // MAX_VERTEX_OUTPUT_COMPONENTS
        case 0x9125U: return send(60); // MAX_FRAGMENT_INPUT_COMPONENTS
        case 0x8c8aU:
            return send(64); // MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS
        case 0x8c8bU: return send(feedback_bindings);
        case 0x8c80U:
            return send(4); // MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS
        case 0x9111U:
            return send(std::int64_t { 0 }); // MAX_SERVER_WAIT_TIMEOUT
        case 0x8d6bU:
            return send(std::int64_t { 0xffffffffU }); // MAX_ELEMENT_INDEX
        case 0x8904U: return send(-8); // MIN_PROGRAM_TEXEL_OFFSET
        case 0x8905U: return send(7); // MAX_PROGRAM_TEXEL_OFFSET
        default: return set_gl_error(call, gl::invalid_enum);
        }
    };
    const auto general = [query, &add](const char* symbol, Getter getter) {
        add(symbol,
            [query, getter](UserlandHleCall& call) { query(call, getter); });
    };
    general("_glGetBooleanv", Getter::Boolean);
    general("_glGetIntegerv", Getter::Integer);
    general("_glGetInteger64v", Getter::Integer64);
    general("_glGetInteger64vAPPLE", Getter::Integer64);
    general("_glGetFloatv", Getter::Float);
    general("_glGetFixedv", Getter::Fixed);

    const auto indexed = [this](UserlandHleCall& call) {
        if (!current_context(call))
            return set_gl_error(call, gl::invalid_operation);
        std::uint32_t count { };
        switch (call.argument(0)) {
        case 0x8a28U: // UNIFORM_BUFFER_BINDING
        case 0x8a29U: // UNIFORM_BUFFER_START
        case 0x8a2aU: // UNIFORM_BUFFER_SIZE
            count = uniform_bindings;
            break;
        case 0x8c8fU: // TRANSFORM_FEEDBACK_BUFFER_BINDING
        case 0x8c84U: // TRANSFORM_FEEDBACK_BUFFER_START
        case 0x8c85U: // TRANSFORM_FEEDBACK_BUFFER_SIZE
            count = feedback_bindings;
            break;
        default: return set_gl_error(call, gl::invalid_enum);
        }
        if (call.argument(1) >= count)
            return set_gl_error(call, gl::invalid_value);
        const auto getter = call.symbol() == "_glGetIntegeri_v"
                                ? Getter::Integer
                                : Getter::Integer64;
        const auto& state = *current_context(call);
        const auto index = call.argument(1);
        const auto& binding = count == uniform_bindings
                                  ? state.uniform_buffers[index]
                                  : state.feedback().buffers[index];
        const auto pname = call.argument(0);
        const auto value = pname == 0x8a29U || pname == 0x8c84U ? binding.offset
                           : pname == 0x8a2aU || pname == 0x8c85U
                               ? binding.size
                               : binding.buffer;
        if (!write_query(call, call.argument(2), getter, value))
            set_gl_error(call, gl::invalid_value);
    };
    add("_glGetIntegeri_v", indexed);
    add("_glGetInteger64i_v", indexed);
    add("_glGetPointerv", [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        const auto& arrays = context->vertex_arrays();
        std::uint32_t pointer { };
        switch (call.argument(0)) {
        case 0x808eU: pointer = arrays.vertex_array.pointer; break;
        case 0x808fU: pointer = arrays.normal_array.pointer; break;
        case 0x8090U: pointer = arrays.color_array.pointer; break;
        case 0x8092U:
            pointer = arrays.texture_arrays[context->client_active_texture_unit]
                          .pointer;
            break;
        case 0x898cU: pointer = arrays.point_size_array.pointer; break;
        case 0x8849U: pointer = arrays.matrix_index_array.pointer; break;
        case 0x86acU: pointer = arrays.weight_array.pointer; break;
        default: return set_gl_error(call, gl::invalid_enum);
        }
        if (!write_query(call, call.argument(1), Getter::Integer, pointer))
            set_gl_error(call, gl::invalid_value);
    });
    add("_glGetStringi", [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        const auto index = call.argument(1);
        if (!context || call.argument(0) != 0x1f03U) {
            set_gl_error(
                call, context ? gl::invalid_enum : gl::invalid_operation);
            call.set_return(0U);
            return;
        }
        const auto names =
            extensions(context->guest_capabilities, context->client_api);
        if (index >= names.size()) {
            set_gl_error(call, gl::invalid_value);
            call.set_return(0U);
            return;
        }
        call.set_return(call.intern_string(names[index]));
    });

    add("_glHint", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        const auto target = call.argument(0);
        const auto mode = call.argument(1);
        if (!hint_target(target) || mode < 0x1100U || mode > 0x1102U)
            return set_gl_error(call, gl::invalid_enum);
        context->hints[target] = mode;
    });
    const auto coverage = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        const auto raw = call.argument(0);
        const auto value =
            call.symbol() == "_glSampleCoveragex"
                ? static_cast<float>(static_cast<std::int32_t>(raw)) / 65536.0F
                : std::bit_cast<float>(raw);
        context->sample_coverage_value = std::clamp(value, 0.0F, 1.0F);
        context->sample_coverage_invert = call.argument(1) != 0U;
    };
    add("_glSampleCoverage", coverage);
    add("_glSampleCoveragex", coverage);
    add("_glShadeModel", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        const auto model = call.argument(0);
        if (model != 0x1d00U && model != 0x1d01U)
            return set_gl_error(call, gl::invalid_enum);
        context->shade_model = model;
    });
    add("_glLogicOp", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        const auto mode = call.argument(0);
        if (mode < 0x1500U || mode > 0x150fU)
            return set_gl_error(call, gl::invalid_enum);
        context->logic_op_mode = mode;
    });
    const auto stencil = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        const auto symbol = call.symbol();
        const auto first = symbol.ends_with("Separate") ? 1U : 0U;
        const auto face = first ? call.argument(0) : gl::front_and_back;
        if (face != gl::front && face != gl::back && face != gl::front_and_back)
            return set_gl_error(call, gl::invalid_enum);
        const auto a = call.argument(first);
        if (symbol == "_glStencilMaskSeparate") {
            if (face != gl::back)
                context->stencil_mask = a;
            if (face != gl::front)
                context->stencil_writemask_back = a;
            return;
        }
        const auto b = call.argument(first + 1U);
        const auto c = call.argument(first + 2U);
        if (symbol.starts_with("_glStencilFunc")) {
            if (a < gl::never || a > gl::always)
                return set_gl_error(call, gl::invalid_enum);
            const auto reference =
                std::clamp(static_cast<std::int32_t>(b), 0, 255);
            if (face != gl::back) {
                context->stencil_func_front = a;
                context->stencil_ref_front = reference;
                context->stencil_value_mask_front = c;
            }
            if (face != gl::front) {
                context->stencil_func_back = a;
                context->stencil_ref_back = reference;
                context->stencil_value_mask_back = c;
            }
            return;
        }
        const auto valid = [](std::uint32_t op) {
            return op == gl::zero || (op >= 0x1e00U && op <= 0x1e03U) ||
                   op == 0x150aU || op == 0x8507U || op == 0x8508U;
        };
        if (!valid(a) || !valid(b) || !valid(c))
            return set_gl_error(call, gl::invalid_enum);
        if (face != gl::back) {
            context->stencil_fail_front = a;
            context->stencil_zfail_front = b;
            context->stencil_zpass_front = c;
        }
        if (face != gl::front) {
            context->stencil_fail_back = a;
            context->stencil_zfail_back = b;
            context->stencil_zpass_back = c;
        }
    };
    for (const auto* symbol : { "_glStencilMaskSeparate", "_glStencilFunc",
             "_glStencilFuncSeparate", "_glStencilOp", "_glStencilOpSeparate" })
        add(symbol, stencil);
    add("_glBlendColor", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context)
            return set_gl_error(call, gl::invalid_operation);
        for (std::size_t i = 0; i < context->blend_color.size(); ++i)
            context->blend_color[i] =
                std::clamp(std::bit_cast<float>(call.argument(i)), 0.0F, 1.0F);
    });
}

} // namespace ilemu
