// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define GLES constants shared by guest dispatch and renderer state.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ilemu::gles_abi {

inline constexpr std::uint32_t no_error = 0;
inline constexpr std::uint32_t invalid_enum = 0x0500U;
inline constexpr std::uint32_t invalid_value = 0x0501U;
inline constexpr std::uint32_t invalid_operation = 0x0502U;
inline constexpr std::uint32_t out_of_memory = 0x0505U;

inline constexpr std::uint32_t program_binary_format = 0x494c4533U;
inline constexpr std::uint32_t maximum_3d_size = 256;
inline constexpr std::uint32_t maximum_array_layers = 256;
inline constexpr std::uint32_t uniform_block_bytes = 16384;
inline constexpr bool etc2(std::uint32_t format)
{
    return format >= 0x9270U && format <= 0x9279U;
}
// PVRTC RGB 4/2 bpp, RGBA 4/2 bpp, then EAC and ETC2.
inline constexpr std::array compressed_formats { 0x8c00U, 0x8c01U, 0x8c02U,
    0x8c03U, 0x9270U, 0x9271U, 0x9272U, 0x9273U, 0x9274U, 0x9275U, 0x9276U,
    0x9277U, 0x9278U, 0x9279U };
inline constexpr std::uint32_t dither = 0x0bd0U;
inline constexpr std::uint32_t multisample = 0x809dU;
inline constexpr std::uint32_t texture_cube_map = 0x8513U;
inline constexpr std::uint32_t cube_positive_x = 0x8515U;
inline constexpr std::uint32_t cube_negative_z = 0x851aU;
inline constexpr std::uint32_t texture_binding_cube_map = 0x8514U;
inline constexpr std::uint32_t maximum_cube_map_texture_size = 0x851cU;
inline constexpr std::uint32_t polygon_offset_fill = 0x8037U;
// One mip chain per cube face in the texture's level map.
inline constexpr std::uint32_t cube_face_stride = 32U;
inline constexpr std::uint32_t texture_3d = 0x806fU;
inline constexpr std::uint32_t texture_2d_array = 0x8c1aU;
inline constexpr std::uint32_t texture_crop_rect_oes = 0x8b9dU;
inline constexpr std::uint32_t generate_mipmap = 0x8191U;
inline constexpr std::uint32_t texture_2d = 0x0de1U;
inline constexpr std::uint32_t texture_rectangle_apple = 0x84f5U;
inline constexpr std::uint32_t texture_min_filter = 0x2801U;
inline constexpr std::uint32_t texture_mag_filter = 0x2800U;
inline constexpr std::uint32_t texture_max_anisotropy = 0x84feU;
inline constexpr std::uint32_t maximum_texture_anisotropy = 0x84ffU;
inline constexpr std::uint32_t texture_wrap_s = 0x2802U;
inline constexpr std::uint32_t texture_wrap_t = 0x2803U;
inline constexpr std::uint32_t nearest = 0x2600U;
inline constexpr std::uint32_t linear = 0x2601U;
inline constexpr std::uint32_t nearest_mipmap_nearest = 0x2700U;
inline constexpr std::uint32_t linear_mipmap_nearest = 0x2701U;
inline constexpr std::uint32_t nearest_mipmap_linear = 0x2702U;
inline constexpr std::uint32_t linear_mipmap_linear = 0x2703U;
inline constexpr std::uint32_t repeat = 0x2901U;
inline constexpr std::uint32_t clamp_to_edge = 0x812fU;
inline constexpr std::uint32_t mirrored_repeat = 0x8370U;
inline constexpr std::uint32_t framebuffer = 0x8d40U;
inline constexpr std::uint32_t renderbuffer = 0x8d41U;
inline constexpr std::uint32_t read_framebuffer_apple = 0x8ca8U;
inline constexpr std::uint32_t draw_framebuffer_apple = 0x8ca9U;
inline constexpr std::uint32_t read_framebuffer_binding_apple = 0x8caaU;
inline constexpr std::uint32_t renderbuffer_samples_apple = 0x8cabU;
inline constexpr std::uint32_t framebuffer_incomplete_multisample_apple = 0x8d56U;
inline constexpr std::uint32_t max_samples_apple = 0x8d57U;
inline constexpr std::uint32_t sample_buffers = 0x80a8U;
inline constexpr std::uint32_t samples = 0x80a9U;
inline constexpr std::uint32_t invalid_framebuffer_operation = 0x0506U;
inline constexpr std::uint32_t framebuffer_binding = 0x8ca6U;
inline constexpr std::uint32_t renderbuffer_binding = 0x8ca7U;
inline constexpr std::uint32_t color_attachment0 = 0x8ce0U;
inline constexpr std::uint32_t depth_attachment = 0x8d00U;
inline constexpr std::uint32_t stencil_attachment = 0x8d20U;
inline constexpr std::uint32_t depth_component16 = 0x81a5U;
inline constexpr std::uint32_t depth_component24 = 0x81a6U;
inline constexpr std::uint32_t stencil_index8 = 0x8d48U;
inline constexpr std::uint32_t depth24_stencil8 = 0x88f0U;
inline constexpr std::uint32_t framebuffer_complete = 0x8cd5U;
inline constexpr std::uint32_t framebuffer_incomplete_attachment = 0x8cd6U;
inline constexpr std::uint32_t texture_binding_2d = 0x8069U;
inline constexpr std::uint32_t texture_binding_rectangle_apple = 0x84f6U;
inline constexpr std::uint32_t texture0 = 0x84c0U;
inline constexpr std::uint32_t active_texture = 0x84e0U;
inline constexpr std::uint32_t client_active_texture = 0x84e1U;
inline constexpr std::uint32_t maximum_texture_units = 0x84e2U;
inline constexpr std::uint32_t maximum_texture_image_units = 0x8872U;
inline constexpr std::size_t texture_unit_count = 4;
inline constexpr std::size_t programmable_texture_unit_count = 8;
inline constexpr std::uint32_t fragment_shader = 0x8b30U;
inline constexpr std::uint32_t vertex_shader = 0x8b31U;
inline constexpr std::uint32_t program_binary_retrievable_hint = 0x8257U;
inline constexpr std::uint32_t program_separable_ext = 0x8258U;
inline constexpr std::uint32_t active_program_ext = 0x8259U;
inline constexpr std::uint32_t program_pipeline_binding_ext = 0x825aU;
inline constexpr std::uint32_t delete_status = 0x8b80U;
inline constexpr std::uint32_t compile_status = 0x8b81U;
inline constexpr std::uint32_t link_status = 0x8b82U;
inline constexpr std::uint32_t validate_status = 0x8b83U;
inline constexpr std::uint32_t info_log_length = 0x8b84U;
inline constexpr std::uint32_t attached_shaders = 0x8b85U;
inline constexpr std::uint32_t active_uniforms = 0x8b86U;
inline constexpr std::uint32_t active_uniform_max_length = 0x8b87U;
inline constexpr std::uint32_t active_attribute_max_length = 0x8b8aU;
inline constexpr std::uint32_t active_attributes = 0x8b89U;
inline constexpr std::uint32_t shader_source_length = 0x8b88U;
inline constexpr std::uint32_t shader_type = 0x8b4fU;
inline constexpr std::size_t maximum_vertex_attributes = 16;
inline constexpr std::uint32_t unsigned_int = 0x1405U;
inline constexpr std::uint32_t int_type = 0x1404U;
inline constexpr std::uint32_t half_float = 0x140bU;
inline constexpr std::uint32_t int_2101010 = 0x8d9fU;
inline constexpr std::uint32_t unsigned_int_2101010 = 0x8368U;
inline constexpr std::uint32_t uniform_buffer = 0x8a11U;
inline constexpr std::uint32_t feedback_buffer = 0x8c8eU;
inline constexpr std::uint32_t pixel_pack_buffer = 0x88ebU;
inline constexpr std::uint32_t pixel_unpack_buffer = 0x88ecU;
inline constexpr std::uint32_t uniform_bindings = 24;
inline constexpr std::uint32_t feedback_bindings = 4;
inline constexpr std::uint32_t draw_buffer_count = 8;
inline constexpr std::uint32_t depth_stencil_attachment = 0x821aU;
inline constexpr std::uint32_t map_read = 1U;
inline constexpr std::uint32_t map_write = 2U;
inline constexpr std::uint32_t map_invalidate_range = 4U;
inline constexpr std::uint32_t map_invalidate_buffer = 8U;
inline constexpr std::uint32_t map_flush_explicit = 16U;
inline constexpr std::uint32_t map_unsynchronized = 32U;
inline constexpr std::uint32_t maximum_vertex_attributes_query = 0x8869U;
inline constexpr std::uint32_t maximum_vertex_uniform_vectors = 0x8dfbU;
inline constexpr std::uint32_t maximum_fragment_uniform_vectors = 0x8dfdU;
inline constexpr std::uint32_t maximum_varying_vectors = 0x8dfcU;
inline constexpr std::uint32_t maximum_vertex_texture_image_units = 0x8b4cU;
inline constexpr std::uint32_t maximum_combined_texture_image_units = 0x8b4dU;
inline constexpr std::size_t maximum_shader_strings = 64U;
inline constexpr std::size_t maximum_shader_source_bytes = 256U * 1024U;
inline constexpr std::uint32_t array_buffer = 0x8892U;
inline constexpr std::uint32_t element_array_buffer = 0x8893U;
inline constexpr std::uint32_t array_buffer_binding = 0x8894U;
inline constexpr std::uint32_t element_array_buffer_binding = 0x8895U;
inline constexpr std::uint32_t vertex_array_binding_oes = 0x85b5U;
inline constexpr std::uint32_t buffer_size = 0x8764U;
inline constexpr std::uint32_t buffer_usage = 0x8765U;
inline constexpr std::uint32_t write_only_oes = 0x88b9U;
inline constexpr std::uint32_t buffer_access_oes = 0x88bbU;
inline constexpr std::uint32_t buffer_mapped_oes = 0x88bcU;
inline constexpr std::uint32_t buffer_map_pointer_oes = 0x88bdU;

inline constexpr std::uint32_t pack_alignment = 0x0d05U;
inline constexpr std::uint32_t unpack_alignment = 0x0cf5U;
inline constexpr std::uint32_t unpack_row_length = 0x0cf2U;
inline constexpr std::uint32_t unpack_skip_rows = 0x0cf3U;
inline constexpr std::uint32_t unpack_skip_pixels = 0x0cf4U;
inline constexpr std::uint32_t unpack_row_bytes_apple = 0x8a16U;
inline constexpr std::uint32_t unpack_client_storage_apple = 0x85b2U;

inline constexpr std::uint32_t alpha = 0x1906U;
inline constexpr std::uint32_t rgb = 0x1907U;
inline constexpr std::uint32_t rgba = 0x1908U;
inline constexpr std::uint32_t luminance = 0x1909U;
inline constexpr std::uint32_t luminance_alpha = 0x190aU;
inline constexpr std::uint32_t bgra_apple = 0x80e1U;

inline constexpr std::uint32_t unsigned_byte = 0x1401U;
inline constexpr std::uint32_t byte = 0x1400U;
inline constexpr std::uint32_t short_type = 0x1402U;
inline constexpr std::uint32_t unsigned_short = 0x1403U;
inline constexpr std::uint32_t float_type = 0x1406U;
inline constexpr std::uint32_t fixed = 0x140cU;
inline constexpr std::uint32_t unsigned_short_4_4_4_4 = 0x8033U;
inline constexpr std::uint32_t unsigned_short_5_5_5_1 = 0x8034U;
inline constexpr std::uint32_t unsigned_short_5_6_5 = 0x8363U;

inline constexpr std::uint32_t static_draw = 0x88e4U;
inline constexpr std::uint32_t stream_draw = 0x88e0U;
inline constexpr std::uint32_t dynamic_draw = 0x88e8U;

inline constexpr std::uint32_t points = 0x0000U;
inline constexpr std::uint32_t lines = 0x0001U;
inline constexpr std::uint32_t line_loop = 0x0002U;
inline constexpr std::uint32_t line_strip = 0x0003U;
inline constexpr std::uint32_t triangles = 0x0004U;
inline constexpr std::uint32_t triangle_strip = 0x0005U;
inline constexpr std::uint32_t triangle_fan = 0x0006U;
inline constexpr std::uint32_t depth_buffer_bit = 0x00000100U;
inline constexpr std::uint32_t stencil_buffer_bit = 0x00000400U;
inline constexpr std::uint32_t color_buffer_bit = 0x00004000U;

inline constexpr std::uint32_t vertex_array = 0x8074U;
inline constexpr std::uint32_t current_normal = 0x0b02U;
inline constexpr std::uint32_t lighting = 0x0b50U;
inline constexpr std::uint32_t light_model_two_side = 0x0b52U;
inline constexpr std::uint32_t light_model_ambient = 0x0b53U;
inline constexpr std::uint32_t color_material = 0x0b57U;
inline constexpr std::uint32_t normalize = 0x0ba1U;
inline constexpr std::uint32_t rescale_normal = 0x803aU;
inline constexpr std::uint32_t max_lights = 0x0d31U;
inline constexpr std::uint32_t light0 = 0x4000U;
inline constexpr std::uint32_t light1 = 0x4001U;
inline constexpr std::uint32_t light2 = 0x4002U;
inline constexpr std::uint32_t light3 = 0x4003U;
inline constexpr std::uint32_t light4 = 0x4004U;
inline constexpr std::uint32_t light5 = 0x4005U;
inline constexpr std::uint32_t light6 = 0x4006U;
inline constexpr std::uint32_t light7 = 0x4007U;
inline constexpr std::uint32_t ambient = 0x1200U;
inline constexpr std::uint32_t diffuse = 0x1201U;
inline constexpr std::uint32_t specular = 0x1202U;
inline constexpr std::uint32_t position = 0x1203U;
inline constexpr std::uint32_t spot_direction = 0x1204U;
inline constexpr std::uint32_t spot_exponent = 0x1205U;
inline constexpr std::uint32_t spot_cutoff = 0x1206U;
inline constexpr std::uint32_t constant_attenuation = 0x1207U;
inline constexpr std::uint32_t linear_attenuation = 0x1208U;
inline constexpr std::uint32_t quadratic_attenuation = 0x1209U;
inline constexpr std::uint32_t emission = 0x1600U;
inline constexpr std::uint32_t shininess = 0x1601U;
inline constexpr std::uint32_t ambient_and_diffuse = 0x1602U;
inline constexpr std::uint32_t light_count = 8U;

inline constexpr std::uint32_t fog = 0x0b60U;
inline constexpr std::uint32_t clip_plane0 = 0x3000U;
inline constexpr std::uint32_t point_sprite_oes = 0x8861U;
inline constexpr std::uint32_t point_size_array_oes = 0x8b9cU;
inline constexpr std::uint32_t matrix_palette_oes = 0x8840U;
inline constexpr std::uint32_t matrix_index_array_oes = 0x8844U;
inline constexpr std::uint32_t weight_array_oes = 0x86adU;
inline constexpr std::uint32_t normal_array = 0x8075U;
inline constexpr std::uint32_t color_array = 0x8076U;
inline constexpr std::uint32_t texture_coord_array = 0x8078U;
inline constexpr std::uint32_t alpha_test = 0x0bc0U;
inline constexpr std::uint32_t alpha_test_function = 0x0bc1U;
inline constexpr std::uint32_t alpha_test_reference = 0x0bc2U;
inline constexpr std::uint32_t blend = 0x0be2U;
inline constexpr std::uint32_t blend_equation_rgb = 0x8009U;
inline constexpr std::uint32_t blend_equation_alpha = 0x883dU;
inline constexpr std::uint32_t cull_face = 0x0b44U;
inline constexpr std::uint32_t scissor_test = 0x0c11U;

inline constexpr std::uint32_t current_color = 0x0b00U;
inline constexpr std::uint32_t line_width_query = 0x0b21U;
inline constexpr std::uint32_t matrix_mode_query = 0x0ba0U;
inline constexpr std::uint32_t depth_range = 0x0b70U;
inline constexpr std::uint32_t viewport_query = 0x0ba2U;
inline constexpr std::uint32_t modelview_matrix_query = 0x0ba6U;
inline constexpr std::uint32_t projection_matrix_query = 0x0ba7U;
inline constexpr std::uint32_t texture_matrix_query = 0x0ba8U;
inline constexpr std::uint32_t scissor_box = 0x0c10U;
inline constexpr std::uint32_t color_write_mask = 0x0c23U;
inline constexpr std::uint32_t front_face_query = 0x0b46U;
inline constexpr std::uint32_t cull_face_mode = 0x0b45U;
inline constexpr std::uint32_t depth_write_mask = 0x0b72U;
inline constexpr std::uint32_t stencil_write_mask = 0x0b98U;
inline constexpr std::uint32_t maximum_texture_size = 0x0d33U;
inline constexpr std::uint32_t maximum_renderbuffer_size = 0x84e8U;
inline constexpr std::uint32_t maximum_viewport_dimensions = 0x0d3aU;
inline constexpr std::uint32_t maximum_rectangle_texture_size_apple = 0x84f8U;

inline constexpr std::uint32_t modelview = 0x1700U;
inline constexpr std::uint32_t projection = 0x1701U;
inline constexpr std::uint32_t texture_matrix = 0x1702U;
inline constexpr std::uint32_t texture_source = 0x1702U;
inline constexpr std::size_t maximum_matrix_stack_depth = 32;

inline constexpr std::uint32_t zero = 0;
inline constexpr std::uint32_t one = 1;
inline constexpr std::uint32_t never = 0x0200U;
inline constexpr std::uint32_t less = 0x0201U;
inline constexpr std::uint32_t equal = 0x0202U;
inline constexpr std::uint32_t less_or_equal = 0x0203U;
inline constexpr std::uint32_t greater = 0x0204U;
inline constexpr std::uint32_t not_equal = 0x0205U;
inline constexpr std::uint32_t greater_or_equal = 0x0206U;
inline constexpr std::uint32_t always = 0x0207U;
inline constexpr std::uint32_t source_alpha = 0x0302U;
inline constexpr std::uint32_t one_minus_source_alpha = 0x0303U;
inline constexpr std::uint32_t destination_alpha = 0x0304U;
inline constexpr std::uint32_t one_minus_destination_alpha = 0x0305U;
inline constexpr std::uint32_t destination_color = 0x0306U;
inline constexpr std::uint32_t one_minus_destination_color = 0x0307U;
inline constexpr std::uint32_t source_alpha_saturate = 0x0308U;
inline constexpr std::uint32_t func_add = 0x8006U;
inline constexpr std::uint32_t func_subtract = 0x800aU;
inline constexpr std::uint32_t func_reverse_subtract = 0x800bU;

inline constexpr std::uint32_t clockwise = 0x0900U;
inline constexpr std::uint32_t counter_clockwise = 0x0901U;
inline constexpr std::uint32_t front = 0x0404U;
inline constexpr std::uint32_t back = 0x0405U;
inline constexpr std::uint32_t front_and_back = 0x0408U;
inline constexpr std::uint32_t texture_filter_control = 0x8500U;
inline constexpr std::uint32_t texture_lod_bias = 0x8501U;
inline constexpr std::uint32_t max_texture_lod_bias = 0x84fdU;
inline constexpr float texture_lod_bias_limit = 2.0F;
inline constexpr std::uint32_t texture_environment = 0x2300U;
inline constexpr std::uint32_t texture_environment_mode = 0x2200U;
inline constexpr std::uint32_t texture_environment_color = 0x2201U;
inline constexpr std::uint32_t modulate = 0x2100U;
inline constexpr std::uint32_t replace = 0x1e01U;
inline constexpr std::uint32_t decal = 0x2101U;
inline constexpr std::uint32_t add = 0x0104U;
inline constexpr std::uint32_t combine = 0x8570U;
inline constexpr std::uint32_t combine_rgb = 0x8571U;
inline constexpr std::uint32_t combine_alpha = 0x8572U;
inline constexpr std::uint32_t rgb_scale = 0x8573U;
inline constexpr std::uint32_t add_signed = 0x8574U;
inline constexpr std::uint32_t interpolate = 0x8575U;
inline constexpr std::uint32_t constant = 0x8576U;
inline constexpr std::uint32_t primary_color = 0x8577U;
inline constexpr std::uint32_t previous = 0x8578U;
inline constexpr std::uint32_t subtract = 0x84e7U;
inline constexpr std::uint32_t source0_rgb = 0x8580U;
inline constexpr std::uint32_t source1_rgb = 0x8581U;
inline constexpr std::uint32_t source2_rgb = 0x8582U;
inline constexpr std::uint32_t source0_alpha = 0x8588U;
inline constexpr std::uint32_t source1_alpha = 0x8589U;
inline constexpr std::uint32_t source2_alpha = 0x858aU;
inline constexpr std::uint32_t operand0_rgb = 0x8590U;
inline constexpr std::uint32_t operand1_rgb = 0x8591U;
inline constexpr std::uint32_t operand2_rgb = 0x8592U;
inline constexpr std::uint32_t operand0_alpha = 0x8598U;
inline constexpr std::uint32_t operand1_alpha = 0x8599U;
inline constexpr std::uint32_t operand2_alpha = 0x859aU;
inline constexpr std::uint32_t source_color = 0x0300U;
inline constexpr std::uint32_t one_minus_source_color = 0x0301U;
inline constexpr std::uint32_t dot3_rgb = 0x86aeU;
inline constexpr std::uint32_t dot3_rgba = 0x86afU;
inline constexpr std::uint32_t alpha_scale = 0x0d1cU;

inline constexpr std::uint32_t default_pixel_alignment = 4;
inline constexpr std::uint32_t maximum_texture_dimension = 4096;
inline constexpr std::uint64_t maximum_resource_bytes =
    256ULL * 1024ULL * 1024ULL;
inline constexpr std::uint32_t maximum_draw_vertices = 1'000'000U;

inline constexpr std::uint32_t transform_feedback = 0x8e22U;
inline constexpr std::uint32_t interleaved_attribs = 0x8c8cU;
inline constexpr std::uint32_t separate_attribs = 0x8c8dU;
inline constexpr std::uint32_t rasterizer_discard = 0x8c89U;
inline constexpr std::uint32_t feedback_buffer_mode = 0x8c7fU;
inline constexpr std::uint32_t feedback_varyings = 0x8c83U;
inline constexpr std::uint32_t feedback_varying_max_length = 0x8c76U;

} // namespace ilemu::gles_abi
