// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest GLES contexts, drawing commands and resources to the
// renderer boundary.

#pragma once

#include <array>
#include <boost/container/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "foundation/address_space.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_abi.hpp"
#include "graphics/gles_math.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_program_state.hpp"
#include "graphics/gles_rasterizer.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/opengles_guest_capabilities.hpp"
#include "graphics/frame_work_counters.hpp"
#include "kernel/graphics_call_lease.hpp"

namespace ilemu {

class UserlandHleCall;
class UserlandHleRegistry;
class SceneCoordinator;
class OpenGlesDispatchHle;
class SurfaceStore;
struct KernelSharedState;

// High-level implementation of the public iPhoneOS 1.0 OpenGLES framework
// ABI. It deliberately models EGL/GLES state rather than the PowerVR MBX
// kernel command stream used by Apple's original implementation.
class OpenGlesHle {
public:
    OpenGlesHle(UserlandHleRegistry& registry,
        std::shared_ptr<DisplayState> display,
        std::shared_ptr<SurfaceStore> surfaces = { });
    ~OpenGlesHle();
    void set_surface_clients(const class CoreSurfaceHle& clients) { surface_clients_ = &clients; }
    void set_scanout_query(std::function<bool(std::uint32_t)> query)
    {
        scanout_query_ = std::move(query);
    }
    void enable_fast_draws() noexcept { jit_draws_ = true; }

    void reset();
    void retire_thread(std::size_t processor, AddressSpace& memory);
    [[nodiscard]] bool needs_completion_poll() const noexcept
    {
        return (program_renderer_ && program_renderer_->has_pending_work()) ||
               !pending_frame_draws_.empty() || sync_lease_ != nullptr;
    }
    [[nodiscard]] bool needs_background_poll() const noexcept
    {
        return (program_renderer_ && program_renderer_->has_pending_work()) ||
            !pending_frame_draws_.empty() || (sync_lease_ && sync_lease_->cancelled);
    }
    void service_graphics_completions(bool process_live = true);
    void cancel_pending_work(std::optional<std::size_t> processor = std::nullopt);
    [[nodiscard]] bool fork_preparation_required() const;
    void prepare_fork(UserlandHleCall& call,
        std::function<void(UserlandHleCall&, bool)> completion);
    void inherit_state(const OpenGlesHle& parent,
        std::uint32_t parent_pid, std::uint32_t child_pid,
        std::size_t parent_processor, AddressSpace& memory);
    void set_display(std::shared_ptr<DisplayState> display);
    void set_guest_capabilities(OpenGlesGuestCapabilitySet profile);
    void set_shared_state(std::shared_ptr<KernelSharedState> shared_state);
    void set_scene_coordinator(std::shared_ptr<SceneCoordinator> scenes);
    [[nodiscard]] const GlesResourceStore& resources() const
    {
        return resources_;
    }

private:
    friend class OpenGlesDispatchHle;
    // Retaining identity does not retain the guest object. A replacement with
    // the same numeric name gets a different token; fork copies no observers.
    struct ResourceLifetime { };
    using ResourceIdentity = std::shared_ptr<const ResourceLifetime>;
    struct StencilBufferState {
        std::shared_ptr<GlesAttachmentPixels<std::uint8_t>> storage {
            std::make_shared<GlesAttachmentPixels<std::uint8_t>>()
        };
        std::shared_ptr<std::vector<GlesStencilClear>> clears;
        ResourceIdentity identity { std::make_shared<ResourceLifetime>() };
        std::uint64_t generation { };
        std::uint32_t clear { }, mask { 0xffU };
        std::optional<std::array<std::int32_t, 4>> scissor;
    };
    struct DepthBufferState {
        DepthBufferState(std::uint32_t w, std::uint32_t h)
            : width { w }, height { h }
        {
        }

        std::uint32_t width { }, height { };
        ResourceIdentity identity { std::make_shared<ResourceLifetime>() };
        StencilBufferState stencil;
        std::shared_ptr<GlesAttachmentPixels<float>> storage {
            std::make_shared<GlesAttachmentPixels<float>>()
        };
        std::shared_ptr<std::vector<GlesDepthClear>> clears;
        std::uint64_t clear_generation { };
    };
    struct ThreadState {
        std::uint32_t display { };
        std::uint32_t draw_surface { };
        std::uint32_t read_surface { };
        std::uint32_t context { };
        std::uint32_t gl_error { };
    };
    struct SurfaceState {
        ResourceIdentity identity { std::make_shared<ResourceLifetime>() };
        std::optional<std::uint32_t> backing_identifier;
        std::uint32_t width { };
        std::uint32_t height { };
        std::optional<DepthBufferState> depth;
        std::vector<std::uint32_t> pixels;
        std::uint64_t backing_cpu_generation { };
        std::set<std::uint32_t> refreshed_textures;
        bool dirty { };

        void resize(std::uint32_t new_width, std::uint32_t new_height)
        {
            if (depth && (width != new_width || height != new_height))
                depth = DepthBufferState { new_width, new_height };
            width = new_width;
            height = new_height;
        }
    };
    using Vec3 = std::array<float, 3>;
    using Vec4 = std::array<float, 4>;
    struct LightState {
        Vec4 ambient { 0, 0, 0, 1 };
        Vec4 diffuse { 0, 0, 0, 1 };
        Vec4 specular { 0, 0, 0, 1 };
        Vec4 position { 0, 0, 1, 0 };
        Vec3 spot_direction { 0, 0, -1 };
        float spot_exponent { };
        float spot_cutoff { 180 };
        float constant_attenuation { 1 };
        float linear_attenuation { };
        float quadratic_attenuation { };
    };
    struct MaterialState {
        Vec4 ambient { 0.2F, 0.2F, 0.2F, 1 };
        Vec4 diffuse { 0.8F, 0.8F, 0.8F, 1 };
        Vec4 specular { 0, 0, 0, 1 };
        Vec4 emission { 0, 0, 0, 1 };
        float shininess { };
    };
    struct ContextState {
        ResourceIdentity identity { std::make_shared<ResourceLifetime>() };
        std::uint32_t client_api { 1U };
        std::uint32_t gpu_priority { 1U };
        bool background_rendering { };
        struct FramebufferState {
            bool created { };
            struct Attachment {
                std::uint32_t texture { }, target { }, level { }, layer { };
                std::uint32_t renderbuffer { };
                [[nodiscard]] std::uint32_t image_level() const
                {
                    const auto face = target >= gles_abi::cube_positive_x &&
                                              target <= gles_abi::cube_negative_z
                                          ? target - gles_abi::cube_positive_x
                                          : layer;
                    return level + face * gles_abi::cube_face_stride;
                }
                bool operator==(const Attachment&) const = default;
            };
            std::array<Attachment, gles_abi::draw_buffer_count> color_attachments { };
            std::array<std::uint32_t, gles_abi::draw_buffer_count> draw_buffers {
                gles_abi::color_attachment0
            };
            std::uint32_t read_buffer { gles_abi::color_attachment0 };
            std::uint32_t apple_parameter { 0x8a7aU };
            void attach(std::uint32_t slot, Attachment image);
            Attachment depth_texture, stencil_texture;
            std::uint32_t depth_renderbuffer { };
            std::uint32_t stencil_renderbuffer { };
        };
        struct RenderbufferState {
            bool created { };
            ResourceIdentity identity { std::make_shared<ResourceLifetime>() };
            std::uint32_t width { };
            std::uint32_t height { };
            std::uint32_t internal_format { };
            std::uint32_t color_texture { };
            std::optional<DepthBufferState> depth;
            std::uint32_t samples { };
            StencilBufferState stencil;
            bool display_oriented { };
            std::optional<DisplayViewport> drawable_viewport;
            std::uint32_t native_window { };
            std::uint32_t pending_drawable_surface { };
            std::optional<std::uint32_t> drawable_surface_id;
        };
        struct ArrayPointer {
            std::uint32_t size { };
            std::uint32_t type { };
            std::uint32_t stride { };
            std::uint32_t pointer { };
            std::uint32_t buffer { };
            bool normalized { };
            bool enabled { };
            bool integer { };
            std::uint32_t divisor { };
        };
        struct VertexArrayState {
            std::uint32_t bound_element_array_buffer { };
            ArrayPointer point_size_array { 1, gles_abi::float_type };
            ArrayPointer matrix_index_array { 1, gles_abi::unsigned_byte };
            ArrayPointer weight_array { 1, gles_abi::float_type };
            ArrayPointer vertex_array { 4, gles_abi::float_type };
            ArrayPointer normal_array { 3, gles_abi::float_type };
            ArrayPointer color_array { 4, gles_abi::float_type };
            std::array<ArrayPointer, gles_abi::programmable_texture_unit_count>
                texture_arrays = [] {
                    std::array<ArrayPointer, gles_abi::programmable_texture_unit_count> arrays;
                    arrays.fill({ 4, gles_abi::float_type });
                    return arrays;
                }();
            std::map<std::uint32_t, ArrayPointer> generic_arrays;
        };
        VertexArrayState& vertex_arrays()
        {
            return bound_vertex_array == 0
                       ? default_vertex_array
                       : *vertex_array_objects.at(bound_vertex_array);
        }
        const VertexArrayState& vertex_arrays() const
        {
            return bound_vertex_array == 0
                       ? default_vertex_array
                       : *vertex_array_objects.at(bound_vertex_array);
        }
        struct TextureUnitState {
            std::uint32_t bound_texture_2d { };
            std::uint32_t bound_texture_cube { };
            std::uint32_t bound_texture_rectangle { };
            std::uint32_t bound_texture_3d { };
            std::uint32_t bound_texture_array { };
            Vec4 current_texcoord { 0, 0, 0, 1 };
            GlesTextureEnvironment texture_environment;
            GlesMatrix texture_matrix;
            std::vector<GlesMatrix> texture_stack;
            bool texture_2d_enabled { };
            bool texture_rectangle_enabled { };
            bool coordinate_replace { };
        };
        std::array<TextureUnitState, gles_abi::programmable_texture_unit_count>
            texture_units;
        std::array<std::uint32_t, gles_abi::programmable_texture_unit_count>
            bound_samplers { };
        // Zero bindings share a default object across units, never across contexts.
        std::uint32_t default_texture_2d { };
        std::uint32_t default_texture_cube { };
        std::uint32_t default_texture_3d { };
        std::uint32_t default_texture_array { };
        std::uint32_t default_texture_rectangle { };
        std::uint32_t texture_2d(const TextureUnitState& unit) const
        {
            return unit.bound_texture_2d ? unit.bound_texture_2d : default_texture_2d;
        }
        std::uint32_t texture_cube(const TextureUnitState& unit) const
        {
            return unit.bound_texture_cube ? unit.bound_texture_cube : default_texture_cube;
        }
        OpenGlesGuestCapabilitySet guest_capabilities {
            OpenGlesGuestCapabilitySet::MbxLiteLegacy
        };
        std::uint32_t bound_array_buffer { };
        std::map<std::uint32_t, std::uint32_t> additional_buffers;
        [[nodiscard]] std::uint32_t additional_binding(std::uint32_t target) const
        {
            const auto it = additional_buffers.find(target);
            return it == additional_buffers.end() ? 0U : it->second;
        }
        struct IndexedBinding {
            std::uint32_t buffer { }, offset { }, size { };
        };
        std::array<IndexedBinding, gles_abi::uniform_bindings> uniform_buffers { };
        std::uint32_t bound_vertex_array { };
        std::uint32_t next_vertex_array { 1 };
        VertexArrayState default_vertex_array;
        // A reserved name acquires vertex array state on its first bind.
        std::map<std::uint32_t, std::optional<VertexArrayState>>
            vertex_array_objects;
        std::uint32_t bound_framebuffer { };
        std::uint32_t read_framebuffer { };
        [[nodiscard]] std::uint32_t framebuffer_binding(std::uint32_t target) const
        {
            return target == gles_abi::read_framebuffer_apple
                       ? read_framebuffer : bound_framebuffer;
        }
        [[nodiscard]] std::uint32_t framebuffer_samples(std::uint32_t name) const;
        [[nodiscard]] bool matching_samples(std::uint32_t name) const;
        [[nodiscard]] std::array<std::int32_t, 4> raster_box(
            std::array<std::int32_t, 4> box) const;
        std::uint32_t bound_renderbuffer { };
        std::map<std::uint32_t, FramebufferState> framebuffers;
        FramebufferState default_framebuffer = [] {
            FramebufferState result;
            result.draw_buffers[0] = result.read_buffer = gles_abi::back;
            return result;
        }();
        FramebufferState& framebuffer_state(std::uint32_t name)
        {
            return name ? framebuffers.at(name) : default_framebuffer;
        }
        const FramebufferState& framebuffer_state(std::uint32_t name) const
        {
            return name ? framebuffers.at(name) : default_framebuffer;
        }
        struct Sharegroup {
            ResourceIdentity identity { std::make_shared<ResourceLifetime>() };
            std::set<std::uint32_t> samplers;
            std::uint32_t object { };
            std::map<std::uint32_t, RenderbufferState> renderbuffers;
            std::map<std::uint32_t, std::uint64_t> syncs;
        };
        std::shared_ptr<Sharegroup> sharegroup { std::make_shared<Sharegroup>() };
        GlesPixelUnpack unpack;
        bool unpack_client_storage { };
        std::uint32_t pack_row_length { };
        std::uint32_t pack_skip_rows { };
        std::uint32_t pack_skip_pixels { };
        std::uint32_t unpack_image_height { };
        std::uint32_t unpack_skip_images { };
        std::uint32_t pack_alignment { gles_abi::default_pixel_alignment };
        std::array<std::int32_t, 4> viewport { };
        std::array<std::int32_t, 4> scissor_box { };
        std::array<float, 4> current_color { 1.0F, 1.0F, 1.0F, 1.0F };
        Vec3 current_normal { 0, 0, 1 };
        Vec4 light_model_ambient { 0.2F, 0.2F, 0.2F, 1 };
        bool light_model_two_side { };
        MaterialState material;
        std::array<LightState, gles_abi::light_count> lights = [] {
            std::array<LightState, gles_abi::light_count> result { };
            result[0].diffuse = result[0].specular = { 1, 1, 1, 1 };
            return result;
        }();
        struct FogState {
            std::uint32_t mode { 0x0800U }; // EXP
            float density { 1.0F };
            float start { };
            float end { 1.0F };
            Vec4 color { };
        } fog;
        std::array<Vec4, 6> clip_planes { };
        std::array<GlesMatrix, 9> palette_matrices;
        std::uint32_t current_palette_matrix { };
        float point_size { 1.0F };
        float point_size_min { };
        float point_size_max { 64.0F };
        float point_fade_threshold { 1.0F };
        Vec3 point_attenuation { 1, 0, 0 };
        float line_width { 1.0F };
        std::array<bool, 4> color_mask { true, true, true, true };
        Vec4 clear_color { };
        std::uint32_t clear_argb { 0xff000000U };
        bool dither { true };
        std::set<std::uint32_t> enabled_capabilities { gles_abi::dither, gles_abi::multisample };
        Vec4 blend_color { };
        float sample_coverage_value { 1.0F };
        bool sample_coverage_invert { };
        std::uint32_t shade_model { 0x1d01U }; // GL_SMOOTH
        std::uint32_t logic_op_mode { 0x1503U }; // GL_COPY
        std::map<std::uint32_t, std::uint32_t> hints;
        std::uint32_t draw_flags { };
        static constexpr std::uint32_t draw_flag(std::uint32_t capability)
        {
            switch (capability) {
            case gles_abi::alpha_test: return 1U;
            case gles_abi::blend: return 2U;
            case gles_abi::cull_face: return 4U;
            case gles_abi::scissor_test: return 8U;
            case 0x0b71U: return 16U; // GL_DEPTH_TEST
            default: return 0U;
            }
        }
        std::optional<std::array<std::uint32_t, 2>> blend_alpha;
        float polygon_factor { };
        float polygon_units { };
        std::uint32_t stencil_clear { };
        std::uint32_t blend_source { gles_abi::one };
        std::uint32_t blend_destination { gles_abi::zero };
        std::uint32_t blend_equation_rgb { gles_abi::func_add };
        std::uint32_t blend_equation_alpha { gles_abi::func_add };
        std::size_t active_texture_unit { };
        std::size_t client_active_texture_unit { };
        std::uint32_t cull_mode { gles_abi::back };
        std::uint32_t front_face { gles_abi::counter_clockwise };
        std::uint32_t stencil_mask { 0xffffffffU };
        std::uint32_t stencil_writemask_back { 0xffffffffU };
        std::uint32_t stencil_func_front { gles_abi::always };
        std::uint32_t stencil_func_back { gles_abi::always };
        std::int32_t stencil_ref_front { };
        std::int32_t stencil_ref_back { };
        std::uint32_t stencil_value_mask_front { 0xffffffffU };
        std::uint32_t stencil_value_mask_back { 0xffffffffU };
        std::uint32_t stencil_fail_front { 0x1e00U }; // GL_KEEP
        std::uint32_t stencil_zfail_front { 0x1e00U };
        std::uint32_t stencil_zpass_front { 0x1e00U };
        std::uint32_t stencil_fail_back { 0x1e00U };
        std::uint32_t stencil_zfail_back { 0x1e00U };
        std::uint32_t stencil_zpass_back { 0x1e00U };
        bool depth_mask { true };
        float depth_range_near { };
        float depth_range_far { 1.0F };
        std::uint32_t depth_function { 0x0201U };
        float depth_clear { 1.0F };
        std::uint64_t depth_generation { };
        std::uint32_t matrix_mode { gles_abi::modelview };
        GlesMatrix modelview_matrix;
        GlesMatrix projection_matrix;
        std::vector<GlesMatrix> modelview_stack;
        std::vector<GlesMatrix> projection_stack;
        std::array<std::array<float, 4>, gles_abi::maximum_vertex_attributes>
            current_generic_attributes = [] {
                std::array<std::array<float, 4>,
                    gles_abi::maximum_vertex_attributes>
                    values;
                values.fill({ 0.0F, 0.0F, 0.0F, 1.0F });
                return values;
            }();
        struct IntegerAttribute {
            std::array<std::uint32_t, 4> words { 0, 0, 0, 1 };
            bool integer { }, unsigned_int { };
        };
        std::array<IntegerAttribute, gles_abi::maximum_vertex_attributes>
            current_integers { };
        struct ProgramPipeline {
            std::uint32_t vertex_program { }, fragment_program { };
            std::uint32_t active_program { };
            bool validated { };
            std::string info_log;
        };
        std::uint32_t next_program_pipeline { 1 }, bound_program_pipeline { };
        // Generated names acquire state on their first bind.
        std::map<std::uint32_t, std::optional<ProgramPipeline>> program_pipelines;
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::string>
            object_labels;
        std::vector<std::string> debug_group_stack;
        std::uint32_t current_program { };
        [[nodiscard]] std::uint32_t uniform_program() const
        {
            if (current_program || !bound_program_pipeline)
                return current_program;
            return program_pipelines.at(bound_program_pipeline)->active_program;
        }
        GlesAlphaTest alpha_test;

        struct TransformFeedback {
            std::array<IndexedBinding, gles_abi::feedback_bindings> buffers { };
            std::uint32_t mode { }, program { };
            bool active { }, paused { };
            bool capturing() const { return active && !paused; }
        };
        std::uint32_t next_feedback { 1 }, bound_feedback { };
        TransformFeedback default_feedback;
        std::map<std::uint32_t, std::optional<TransformFeedback>> feedback_objects;
        TransformFeedback& feedback()
        {
            return bound_feedback ? *feedback_objects.at(bound_feedback)
                                  : default_feedback;
        }
        const TransformFeedback& feedback() const
        {
            return bound_feedback ? *feedback_objects.at(bound_feedback)
                                  : default_feedback;
        }

        struct Query {
            std::uint32_t target { }, result { };
            std::uint64_t sequence { }, start_ns { };
        };
        std::uint32_t next_query { 1 }, next_fence { 1 };
        std::map<std::uint32_t, Query> queries;
        std::map<std::uint32_t, std::uint32_t> active_queries;
        std::map<std::uint32_t, std::optional<std::uint64_t>> fences;
    };
    [[nodiscard]] bool has_simple_texture_inputs(const ContextState& context,
        const GlesProgramState::Program& program) const;
    [[nodiscard]] bool can_composite_texture(const ContextState& context,
        const GlesProgramState::Program& program) const;
    [[nodiscard]] bool can_rasterize_simple_program(const ContextState& context,
        const GlesProgramState::Program& program) const;
    [[nodiscard]] bool can_copy_opaque_texture(const ContextState& context,
        const GlesProgramState::Program& program) const;
    struct ProgrammableDrawState {
        GlesRasterFilter filter;
        struct TextureMatrix {
            std::array<float, 9> values { 1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F,
                0.0F, 0.0F, 1.0F };
            GlesProgramInterfaceProfile::MatrixOrder order {
                GlesProgramInterfaceProfile::MatrixOrder::None
            };
        };

        ContextState::ArrayPointer position_array;
        ContextState::ArrayPointer color_array;
        std::array<float, 4> current_color { 0.0F, 0.0F, 0.0F, 1.0F };
        std::array<ContextState::ArrayPointer, gles_abi::texture_unit_count>
            texture_arrays;
        GlesMatrix vertex_matrix;
        // Legacy Apple shaders encode a per-unit affine texture transform as
        // (scale.x, scale.y, offset.x, offset.y) in texmatN. Some drivers use
        // the older scale-only texscaleN spelling.
        std::array<std::array<float, 4>, gles_abi::texture_unit_count>
            texture_transforms = [] {
                std::array<std::array<float, 4>, gles_abi::texture_unit_count>
                    transforms;
                transforms.fill({ 1.0F, 1.0F, 0.0F, 0.0F });
                return transforms;
            }();
        std::array<std::array<TextureMatrix, 2>, gles_abi::texture_unit_count>
            texture_matrices;
        std::array<std::array<float, 4>, gles_abi::texture_unit_count>
            projection_transforms;
        std::array<GlesTextureEnvironment, gles_abi::texture_unit_count>
            texture_environments;
        std::array<bool, gles_abi::texture_unit_count> sampled_textures { };
        std::array<bool, gles_abi::texture_unit_count> rectangle_textures { };
        std::array<bool, gles_abi::texture_unit_count> projected_textures { };
        GlesFragmentOperation fragment_operation {
            GlesFragmentOperation::TextureEnvironment
        };
        std::size_t fragment_operation_texture_unit { };
        bool framebuffer_fetch { };
    };
    enum class RenderTargetKind : std::uint8_t {
        Display,
        Pixmap,
        Framebuffer,
    };
    struct RenderTargetBinding {
        RenderTargetKind kind { RenderTargetKind::Display };
        GlesRenderTargetKey key;
        std::optional<std::uint32_t> backing_identifier;
        SurfaceState* pixmap_surface { };
        std::uint32_t framebuffer_texture { };
        std::shared_ptr<HostSurface> host_surface;
        bool inverted_vertical { };
        bool premultiplied { };
        SurfaceState* display_surface { };
        ResourceIdentity surface_identity { };
        std::uint32_t framebuffer_level { };
    };

    struct ResidentProgramTarget {
        RenderTargetBinding binding;
        DisplayGeometry size;
        std::uint64_t last_used, surface_cpu_gen;
        ResourceIdentity writer_group {};
        std::uint64_t first_submission {};
    };
    using TargetKey = GlesRenderTargetKey;
    [[nodiscard]] bool prefer_program_draw(UserlandHleCall&, const ContextState&,
        const GlesProgramState::Program&);
    [[nodiscard]] bool direct_sample(const ResidentProgramTarget&, const GlesResourceStore::Texture*,
        const GlesResourceStore::Sampler*, PublishSource* reason = nullptr) const;
    [[nodiscard]] bool resident_clear(UserlandHleCall&, const ContextState&, TargetKey);
    void submit_program_clear(UserlandHleCall&, TargetKey, std::array<float, 4>,
        std::array<bool, 4>, bool, std::array<std::int32_t, 4>);
    [[nodiscard]] bool samples_target(const RenderTargetBinding&, std::uint32_t name) const;
    [[nodiscard]] std::optional<TargetKey> program_draw_flush(
        const RenderTargetBinding&, GlesProgramDraw& draw, PublishSource* reason = nullptr) const;
    [[nodiscard]] std::optional<TargetKey> boundary_target(UserlandHleCall& call);
    void present_eagl_window_async(UserlandHleCall& call,
        const ContextState& context,
        const std::optional<RenderTargetBinding>& binding);
    [[nodiscard]] std::uint32_t stage_eagl_window_surface(ContextState& context,
        std::uint32_t name, DisplayGeometry pixels, std::uint32_t window,
        std::uint32_t pending_surface);
    void complete_drawable_storage(UserlandHleCall& call,
        ResourceIdentity context, ResourceIdentity renderbuffer,
        std::uint32_t name, DisplayGeometry pixels,
        std::optional<DisplayViewport> viewport, std::uint32_t window,
        std::uint32_t surface, std::uint64_t publication);
    void collect_program_draw_errors();

    [[nodiscard]] ThreadState& thread(UserlandHleCall& call);
    [[nodiscard]] ContextState* current_context(UserlandHleCall& call);
    [[nodiscard]] bool can_batch_state(const ContextState& context);
    [[nodiscard]] ContextState* eagl_context(UserlandHleCall& call);
    [[nodiscard]] ContextState default_context_state(
        std::uint32_t client_api = 1U) const;
    struct StateCall {
        std::size_t processor;
        ContextState* context;
        std::string_view symbol;
        UserlandHleCall* live;
        std::span<const std::uint32_t> words;

        std::uint32_t argument(std::size_t index) const;
        bool null_input(std::size_t index) const;
        std::optional<std::uint32_t> input_word(
            std::size_t pointer, std::size_t index) const;
    };
    using StateSetter = void (OpenGlesHle::*)(const StateCall&);
    StateCall state_call(UserlandHleCall& call);
    // Bind the member at compile time. The registry only needs to store
    // the task pointer, even on ABIs with two-word member pointers.
    template<StateSetter Apply>
    UserlandHleRegistry::Handler setter()
    {
        return [this](UserlandHleCall& call) { (this->*Apply)(state_call(call)); };
    }
    struct GuestFrontend {
        struct Command {
            std::string_view symbol;
            std::uint32_t words;
            StateSetter apply;
        };
        // The original single-page setter queue is a prefix of the
        // extended producer directory. Draw capture needs its own shadow.
        static const Command gli_commands[95];
        static std::span<const std::uint8_t> gli_image();
        static const Command commands[63];
        static const Command extensions[13];
        static constexpr auto command_count = std::size(commands) + std::size(extensions);
        static const Command& command(std::size_t opcode)
        {
            return opcode < std::size(commands) ? commands[opcode] :
                extensions[opcode - std::size(commands)];
        }
        static std::span<const std::uint8_t> image();
        static constexpr std::uint32_t header_size = 32;
        static constexpr std::uint32_t draw_header_size = 648;
        std::array<std::uint16_t, std::size(gli_commands)> registrations {};
        bool extended {}, gli {};
        std::uint32_t code_size { AddressSpace::page_size };
        std::uint32_t owner_context {}, owner_host_context {}, owner_tls {}, owner_stack_page {};
        std::array<std::uint32_t, 3> index_pages {}, vertex_pages {};
        static constexpr std::uint32_t gli_header_size = 468;
        std::uint32_t record_start() const { return gli ? gli_header_size : extended ? draw_header_size : header_size; }
        std::uint32_t capacity() const { return extended ? ring_size : AddressSpace::page_size; }
        static constexpr std::uint32_t ring_size = 16 * AddressSpace::page_size;
        static constexpr std::uint32_t max_payload = 1024;
        std::uint32_t generation {};
        std::array<std::byte, draw_header_size> last_header_ {};
        std::uint32_t last_header_size_ {}, last_owner_tls_ {}, last_owner_context_ {}, last_enabled_ {};
        bool last_header_valid_ {};
        std::vector<std::uint32_t> last_guarded_pages_;
        boost::container::vector<std::uint32_t> records;
        std::size_t pending_offset {};
        UserlandHleCall::HostWait pending {};
        std::weak_ptr<void> waiting;
        std::uint32_t data {}, host_read_offset { header_size };
        std::size_t owner_processor {};
        bool attempted {}, owner_retired {};
        AddressSpace::MappingObservation mapping;
        AddressSpace::MappingObservation header_guard;
        std::vector<UserlandHleCall::ArmFrontendPatch> patches;
        std::string_view install(UserlandHleCall& call,
            std::span<const std::uint8_t> code);
        void observe(AddressSpace& memory);
        void guard_producer(AddressSpace& memory) const;
        void disable_draws(AddressSpace& memory) const;
        void disarm(AddressSpace& memory);
    };
    std::optional<GuestFrontend> guest_;
    bool guest_skip_logged_ {};
    std::vector<std::uint32_t> retired_guest_programs_;
    bool guest_frontend_active() const
    {
        return guest_ && (guest_->mapping.valid() || !guest_->records.empty());
    }
    ContextState* guest_context();
    bool has_linked_program(const ContextState* context) const;
    void bind_guest_frontend(UserlandHleCall& call, std::uint32_t context,
        std::span<const std::uint8_t> code = GuestFrontend::image());
    [[nodiscard]] bool retire_guest_frontend(UserlandHleCall& call);
    void sync_guest_frontend(AddressSpace& memory);
    void finish_guest_call(UserlandHleCall& call);
    using Handler = UserlandHleRegistry::Handler;
    // Borrow the caller's handler while draining synchronously. Only a wait
    // needs to own its continuation and, for a live GL call, re-enter the gate.
    struct GuestRetry {
        const Handler* handler;
        bool through_gate;
        [[nodiscard]] Handler retain(OpenGlesHle& owner) const;
    };
    [[nodiscard]] bool drain_guest_records(AddressSpace& memory, UserlandHleCall* call,
        GuestRetry retry = {}, bool* idle_owner = nullptr);
    [[nodiscard]] bool replay_guest_records(AddressSpace& memory,
        UserlandHleCall* call, GuestRetry retry);
    struct GuestDraw {
        struct Input {
            std::uint32_t pointer, stride, width;
            std::span<const std::byte> bytes;
        };
        std::array<Input, 27> inputs;
        std::size_t count {};
        std::uint32_t first {};
        std::uint32_t indexed_vertices {};
        // Set only while the validated DrawArrays/DrawElements record
        // owns the nested call. Clear and other nested setters leave it empty.
        std::span<const std::uint32_t> arguments;
        std::span<const std::byte> indices;
        bool decode(const ContextState& context, bool indexed,
            std::span<const std::uint32_t> words, bool gli = false);
        std::span<const std::byte> vertex(const ContextState::ArrayPointer& array,
            std::uint32_t index, std::uint32_t width, std::uint32_t vertices = 1) const;
    };
    const GuestDraw* guest_draw_ {};
    std::size_t draw_issuer(UserlandHleCall& call) const;
    void inherit_guest_frontend(const OpenGlesHle& parent,
        std::size_t parent_processor, AddressSpace& memory);
    void set_gl_error(std::size_t processor, std::uint32_t error);
    void alpha_function(const StateCall& call, float reference);
    void set_parameter(const StateCall& call);
    void matrix_data(const StateCall& call);
    void transform(const StateCall& call);
    void projection(const StateCall& call);
    void set_texture_parameter(const StateCall& call, std::uint32_t value);
    bool set_texture_environment(const StateCall& call, float parameter);
    void set_client_array(const StateCall& call);
    void set_depth_func(const StateCall& call);
    void set_use_program(const StateCall& call);
    void set_attribute_enabled(const StateCall& call);
    void set_attribute_pointer(const StateCall& call);
    void set_current_attribute(const StateCall& call);
    void set_blend_equation(const StateCall& call);
    void set_load_identity(const StateCall& call);
    void set_push_matrix(const StateCall& call);
    void set_pop_matrix(const StateCall& call);
    void set_active_texture(const StateCall& call);
    void set_client_active_texture(const StateCall& call);
    void set_enable(const StateCall& call);
    void set_disable(const StateCall& call);
    void set_matrix_mode(const StateCall& call);
    void set_depth_mask(const StateCall& call);
    void set_front_face(const StateCall& call);
    void set_cull_face(const StateCall& call);
    void set_bind_texture(const StateCall& call);
    void set_bind_renderbuffer(const StateCall& call);
    void set_bind_framebuffer(const StateCall& call);
    void set_blend_func(const StateCall& call);
    void set_pixel_storei(const StateCall& call);
    void set_bind_buffer(const StateCall& call);
    void set_alpha_func(const StateCall& call);
    void set_tex_parameteri(const StateCall& call);
    void set_tex_parameterf(const StateCall& call);
    void set_tex_envi(const StateCall& call);
    void set_tex_envf(const StateCall& call);
    void set_normal_pointer(const StateCall& call);
    void set_clear_color(const StateCall& call);
    void set_viewport(const StateCall& call);
    void set_scissor(const StateCall& call);
    void set_color_mask(const StateCall& call);
    void set_color4f(const StateCall& call);
    void set_color4ub(const StateCall& call);
    void set_vertex_pointer(const StateCall& call);
    void set_color_pointer(const StateCall& call);
    void set_tex_coord_pointer(const StateCall& call);
    void set_tex_envfv(const StateCall& call);
    void set_line_width(const StateCall& call);
    void set_stencil_mask(const StateCall& call);
    void set_alpha_funcx(const StateCall& call);
    void set_tex_parameterx(const StateCall& call);
    void set_tex_envx(const StateCall& call);
    bool destroy_context(UserlandHleCall& call, std::uint32_t handle);
    [[nodiscard]] std::uint32_t active_texture(
        ContextState& context, std::uint32_t target);
    void set_gl_error(UserlandHleCall& call, std::uint32_t error);
    void set_array_pointer(const StateCall& call, std::uint32_t array);
    [[nodiscard]] GlesMatrix* current_matrix(ContextState& context);
    [[nodiscard]] std::vector<GlesMatrix>* current_matrix_stack(
        ContextState& context);
    void multiply_current_matrix(const StateCall& call, GlesMatrix matrix);
    struct VertexInputs;
    [[nodiscard]] bool read_array(UserlandHleCall& call,
        const ContextState::ArrayPointer& array, std::uint32_t index,
        std::span<float> destination, bool normalized,
        std::span<const std::byte> cached, std::uint32_t first_cached) const;
    void register_es1_extra(UserlandHleRegistry& registry);
    static bool is_draw_texture(std::string_view symbol);
    using DrawTexCoords = std::array<float, 5>;
    bool read_draw_texture(UserlandHleCall& call, DrawTexCoords& coords);
    void draw_texture_quad(const ContextState& context,
        const DrawTexCoords& coords, const DisplayFrame& target,
        GlesRasterState& state, std::vector<GlesRasterVertex>& vertices) const;
    void texture_parameter_vector(UserlandHleCall& call);
    static bool texture_parameter_target(std::uint32_t target);
    static bool continuous_parameter(std::uint32_t name);
    void register_lighting(UserlandHleRegistry& registry);
    struct LightingDraw {
        explicit LightingDraw(const ContextState& context, std::uint32_t mode);
        void shade(GlesRasterVertex& vertex, Vec3 normal);
        void select_faces(std::vector<GlesRasterVertex>& vertices,
            std::uint32_t& mode, bool eye_space) const;

        const ContextState& context;
        using NormalMatrix = std::array<Vec3, 3>;
        static NormalMatrix make_normal_matrix(const GlesMatrix& matrix,
            bool rescale);
        NormalMatrix normal_matrix;
        std::array<NormalMatrix, 9> palette_normals;
        bool normalize;
        bool color_material;
        bool two_side;
        struct ActiveLight {
            const LightState* light;
            Vec3 position;
            Vec3 direction;
            float cutoff;
            bool specular;
        };
        std::array<ActiveLight, gles_abi::light_count> active;
        std::size_t count { };
        std::vector<Vec4> back_colors;
    };
    struct Es1Draw {
        Es1Draw(const ContextState& context, std::uint32_t mode, bool fixed);
        bool fog, palette, points;
        std::array<Vec4, 6> planes;
        std::size_t plane_count { };
        std::vector<float> sizes;
        void clip(std::vector<GlesRasterVertex>& vertices,
            std::uint32_t& mode, const GlesMatrix& projection) const;
        void expand_points(const ContextState& context,
            std::vector<GlesRasterVertex>& vertices, GlesRasterState& state) const;
    };
    bool transform_es1_vertex(UserlandHleCall& call, const ContextState& context,
        std::uint32_t index, GlesRasterVertex& vertex, Vec3 normal,
        LightingDraw* lighting, Es1Draw& draw_state) const;
    [[nodiscard]] std::optional<GlesRasterVertex> read_vertex(
        UserlandHleCall& call, const ContextState& context, std::uint32_t index,
        const VertexInputs& inputs, LightingDraw* lighting, Es1Draw& draw_state) const;
    [[nodiscard]] std::optional<ProgrammableDrawState> programmable_draw_state(
        const ContextState& context) const;
    [[nodiscard]] std::optional<std::uint32_t> core_surface_identifier(
        UserlandHleCall& call, std::uint32_t surface) const;
    [[nodiscard]] SurfaceState* current_pixmap_surface(UserlandHleCall& call);
    // A synchronous gate borrows the caller's closure. Only a suspended
    // operation may retain it, by making its own owning copy.
    class GraphicsHandler {
    public:
        template<class F>
        explicit GraphicsHandler(const F& fn)
            : target_ { &fn }, copy_ { [](const void* target) -> UserlandHleRegistry::Handler {
                return *static_cast<const F*>(target);
            } } { }
        GraphicsHandler(const GraphicsHandler&) = delete;
        [[nodiscard]] UserlandHleRegistry::Handler retain() const { return copy_(target_); }
    private:
        const void* target_;
        UserlandHleRegistry::Handler (*copy_)(const void*);
    };
    [[nodiscard]] bool prepare_pixmap_surface(UserlandHleCall& call,
        const GraphicsHandler& handler);
    [[nodiscard]] const GlesResourceStore::TextureLevel*
    current_framebuffer_level(const ContextState& context) const
    {
        return framebuffer_level(context, context.bound_framebuffer);
    }
    [[nodiscard]] const GlesResourceStore::TextureLevel* framebuffer_level(
        const ContextState& context, std::uint32_t name,
        std::uint32_t color_index = 0) const;
    [[nodiscard]] bool framebuffer_complete(const ContextState& context,
        std::uint32_t name) const;
    void resolve_multisample(UserlandHleCall& call);
    [[nodiscard]] DepthBufferState* current_depth_buffer(
        UserlandHleCall& call, ContextState& context, bool read = false);
    [[nodiscard]] StencilBufferState* current_stencil_buffer(
        UserlandHleCall& call, ContextState& context, bool read = false);
    static void record_stencil_clear(StencilBufferState& stencil,
        std::uint32_t value, std::uint32_t mask,
        std::optional<std::array<std::int32_t, 4>> scissor);
    void record_depth_clear(DepthBufferState& depth, const ContextState& context, float value);
    [[nodiscard]] std::uint32_t ensure_renderbuffer_storage(
        ContextState& context, std::uint32_t name, std::uint32_t width,
        std::uint32_t height, std::uint32_t internal_format,
        std::uint32_t samples = 0);
    [[nodiscard]] bool attach_eagl_window_surface(UserlandHleCall& call,
        ContextState& context, std::uint32_t renderbuffer, std::uint32_t window,
        std::uint32_t surface);
    [[nodiscard]] bool should_wait_for_target_allocation(UserlandHleCall& call);
    struct TextureTargetInput;
    [[nodiscard]] bool prepare_texture_target(UserlandHleCall& call,
        const GraphicsHandler& handler);
    void await_texture_target(UserlandHleCall& call,
        std::shared_ptr<TextureTargetInput> pending,
        UserlandHleRegistry::Handler handler);
    [[nodiscard]] std::optional<RenderTargetBinding> resolve_render_target(
        UserlandHleCall& call, ContextState& context, bool writable = false,
        std::optional<std::uint32_t> framebuffer_name = std::nullopt,
        std::uint32_t color_index = 0);
    [[nodiscard]] GlesRenderTargetKey render_target_key(
        std::uint32_t surface) const;
    void release_renderer_resources();
    void reload_surface_async(UserlandHleCall& call, std::uint32_t surface,
        std::function<void(UserlandHleCall&, bool)> completed);
    void flush_surface_frame_async(UserlandHleCall& call, std::uint32_t surface,
        std::function<void(UserlandHleCall&, bool)> completed);
    void flush_surface_async(UserlandHleCall& call, std::uint32_t surface,
        std::function<void(UserlandHleCall&, bool)> completed);
    [[nodiscard]] std::optional<DisplayFrame> render_target(
        UserlandHleCall& call, const RenderTargetBinding& binding);
    [[nodiscard]] bool commit_render_target(UserlandHleCall& call,
        const RenderTargetBinding& binding, DisplayFrame frame);
    void present_display_surface_async(UserlandHleCall& call,
        ResourceIdentity context, ResourceIdentity renderbuffer,
        std::uint32_t renderbuffer_name, const RenderTargetBinding& binding,
        std::optional<DisplayViewport> drawable_viewport);
    [[nodiscard]] std::shared_ptr<HostSurface> acquire_compatibility_surface(
        HostSurfaceDescriptor descriptor);
    struct FrameDrawPredecessor {
        RenderTargetBinding binding;
        std::shared_ptr<const GlesWorkCompletion> completion;
    };
    void draw(UserlandHleCall& call, bool indexed,
        const FrameDrawPredecessor* predecessor = nullptr);
    [[nodiscard]] std::optional<FrameDrawPredecessor> frame_draw_predecessor(
        UserlandHleCall& call);
    void clear_frame_async(UserlandHleCall& call,
        const RenderTargetBinding& binding, std::uint32_t color,
        std::array<bool, 4> color_mask,
        std::optional<std::array<std::int32_t, 4>> scissor);
    struct NativeClear;
    void write_native_async(UserlandHleCall& call,
        const RenderTargetBinding& binding, HostRectangle rectangle,
        std::uint32_t color, const RenderTargetBinding* source = nullptr);
    void await_native_clear(
        UserlandHleCall& call, std::shared_ptr<NativeClear> pending);
    void draw_frame_async(UserlandHleCall& call,
        const ContextState& context, const RenderTargetBinding& binding,
        const DisplayFrame& frame,
        std::vector<GlesRasterVertex>&& vertices, std::uint32_t mode,
        const GlesRasterState& raster, bool indexed,
        std::shared_ptr<const GlesWorkCompletion> predecessor);
    struct FrameDraw;
    static constexpr std::size_t max_pending_frame_draws = 32;
    std::deque<std::shared_ptr<FrameDraw>> pending_frame_draws_;
    bool jit_draws_ { };
    // Retain only two small scratch buffers. Large meshes remain one-shot.
    static constexpr std::size_t scratch_limit = 512;
    std::vector<std::uint32_t> decoded_scratch_;
    std::array<std::vector<GlesRasterVertex>, 2> vertex_scratch_;
    void recycle_vertices(FrameDraw& draw);
    void service_frame_draw(bool process_live);
    void cancel_frame_draw(std::optional<std::size_t> processor);
    [[nodiscard]] std::shared_ptr<const GlesWorkCompletion>
    frame_draw_dependency() const;
    void await_frame_draw(
        UserlandHleCall& call, std::shared_ptr<FrameDraw> pending);
    [[nodiscard]] bool prepare_program_attributes(UserlandHleCall& call,
        const ContextState& context, std::uint32_t first,
        GlesProgramDraw& draw) const;
    void execute_program_draw(UserlandHleCall& call,
        const RenderTargetBinding& binding, DisplayFrame frame,
        GlesProgramDraw&& draw, std::uint32_t mode,
        const GlesRasterState& state, bool indexed);
    void prepare_program_inputs(UserlandHleCall& call,
        const RenderTargetBinding& binding, DisplayGeometry dimensions,
        std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared);
    void submit_program_draw(UserlandHleCall& call,
        const RenderTargetBinding& binding, DisplayGeometry dimensions,
        std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared,
        bool fused = false);
    void enter_graphics_call(
        UserlandHleCall& call, const UserlandHleRegistry::Handler& handler);
    template<class F>
    void await_graphics_call(UserlandHleCall& call, const F& handler)
    {
        if (graphics_call_ready(call, GraphicsHandler { handler }))
            handler(call);
    }
    [[nodiscard]] bool graphics_call_ready(UserlandHleCall& call,
        const GraphicsHandler& handler);
    void await_program_flush(UserlandHleCall& call, UserlandHleRegistry::Handler handler,
        std::optional<TargetKey> target = {}, PublishSource reason = PublishSource::Other);
    void discard_replaced_targets(UserlandHleCall& call);
    void fail_program_flush(UserlandHleCall& call,
        const UserlandHleRegistry::Handler& handler, std::uint32_t error);
    const class CoreSurfaceHle* surface_clients_ {};
    std::function<bool(std::uint32_t)> scanout_query_;
    bool program_flush_failed_ { };
    void finish_async(UserlandHleCall& call, bool finish);
    using HostCompletion = std::function<void(UserlandHleCall&,
        const std::shared_ptr<GlesWorkResult>&)>;
    void submit_host_work_async(UserlandHleCall& call, std::size_t bytes,
        std::function<bool(DisplayFrame&)> execute, HostCompletion completed,
        std::function<void()> complete_core = { },
        std::shared_ptr<HostSurface> read_source = { },
        std::shared_ptr<HostSurface> write_target = { });
    void submit_renderer_async(UserlandHleCall& call, GlesRenderTargetKey key,
        bool finish, std::shared_ptr<void> lifetime,
        std::function<void(UserlandHleCall&, bool)> completed);
    void create_surface(UserlandHleCall& call);
    void publish_created_surface(
        UserlandHleCall& call, std::optional<SurfaceState> state);
    void create_pixmap_surface(
        UserlandHleCall& call, std::uint32_t id, bool depth);
    void make_current(UserlandHleCall& call);
    void complete_make_current(UserlandHleCall& call);
    void destroy_surface_after_flush(
        UserlandHleCall& call, std::uint32_t surface, bool succeeded);
    using FramebufferRead =
        std::function<void(UserlandHleCall&, const DisplayFrame&, bool)>;
    void read_framebuffer_pixels(
        UserlandHleCall& call, FramebufferRead completed);
    void framebuffer_texture(UserlandHleCall& call);
    [[nodiscard]] std::optional<std::pair<std::uint32_t, std::uint32_t>>
    texture_image(
        UserlandHleCall& call, ContextState& context, std::int32_t level);
    [[nodiscard]] std::optional<std::uint32_t> buffer_binding(
        UserlandHleCall& call, std::size_t argument = 0);
    void map_buffer(UserlandHleCall& call);
    void get_vertex_attribute(UserlandHleCall& call);
    void renderbuffer_storage(UserlandHleCall& call);
    void clear_buffer(UserlandHleCall& call);
    void blit_framebuffer(UserlandHleCall& call);
    void write_framebuffer_colors(UserlandHleCall& call,
        std::optional<std::uint32_t> slot, std::optional<std::uint32_t> clear);
    void clear_depth_stencil(UserlandHleCall& call, ContextState& context,
        std::uint32_t mask, float depth, std::uint32_t stencil);
    static bool es3_draw(std::string_view symbol);
    static bool es3_framebuffer_access(std::string_view symbol);
    struct ReadPixelsOutput;
    [[nodiscard]] std::shared_ptr<ReadPixelsOutput> capture_read_pixels_output(
        UserlandHleCall& call);
    void read_pixels(
        UserlandHleCall& call, std::shared_ptr<ReadPixelsOutput> output = { });
    void write_read_pixels(UserlandHleCall& call, const DisplayFrame& frame,
        bool inverted, const ReadPixelsOutput& output);
    [[nodiscard]] bool binding_live(const RenderTargetBinding& binding) const;
    [[nodiscard]] bool native_target_live(
        const RenderTargetBinding& binding) const;
    [[nodiscard]] std::shared_ptr<void> retain_native_target(
        const RenderTargetBinding& binding) const;
    using SyncLease = GraphicsCallLease;
    void delete_names(UserlandHleCall& call);
    void commit_texture_deletion(std::span<const std::uint32_t> names);
    std::shared_ptr<SyncLease> sync_lease_;
    using ProgramCompletion = std::function<void(UserlandHleCall&, bool)>;
    [[nodiscard]] std::shared_ptr<SyncLease> program_wait(
        UserlandHleCall& call);
    void park_program_job(UserlandHleCall& call,
        std::shared_ptr<SyncLease> lease,
        UserlandHleRegistry::Handler completion);
    void with_program_renderer(
        UserlandHleCall& call, ProgramCompletion completion);
    void with_program_limits(
        UserlandHleCall& call, ProgramCompletion completion);
    void enqueue_program_link(UserlandHleCall& call, std::uint32_t name,
        bool restore, ProgramCompletion completion);
    void link_program(UserlandHleCall& call);
    void delete_program(UserlandHleCall& call);
    void change_program_binding(std::uint32_t& binding, std::uint32_t name,
        std::vector<std::uint32_t>& retired);
    void erase_host_programs(UserlandHleCall& call,
        std::vector<std::uint32_t> names,
        UserlandHleRegistry::Handler completion = { });
    void shader_precision(UserlandHleCall& call);
    void restore_program_for_draw(UserlandHleCall& call, bool indexed);
    std::string program_renderer_error_;

    [[nodiscard]] bool display_write_allowed(UserlandHleCall& call) const;
    EaglContextAbi eagl_context_abi(UserlandHleCall& call);
    void register_eagl(UserlandHleRegistry& registry);
    void register_egl(UserlandHleRegistry& registry);
    void register_gles(UserlandHleRegistry& registry);
    void register_vertex_arrays(UserlandHleRegistry& registry,
        const std::array<const char*, 4>& symbols);
    void register_framebuffers(UserlandHleRegistry& registry);
    void register_programmable_gles(UserlandHleRegistry& registry);
    void register_queries(UserlandHleRegistry& registry);
    void register_es2_extra(UserlandHleRegistry& registry);
    void register_es3_core(UserlandHleRegistry& registry);
    void register_es3_textures_uniforms(UserlandHleRegistry& registry);
    void copy_texture(UserlandHleCall& call);
    void get_uniform(UserlandHleCall& call);
    void set_current_uniform(UserlandHleCall& call,
        GlesProgramState::Scalar scalar, std::uint32_t columns,
        std::uint32_t rows, bool vector);
    void program_binary(UserlandHleCall& call);
    void finish_program_link(UserlandHleCall& call,
        std::shared_ptr<const GlesProgramState::BinaryState> saved = { });
    void reflect_uniforms(UserlandHleCall& call);
    void register_program_queries(UserlandHleRegistry& registry);
    void register_ext_sso_debug(UserlandHleRegistry& registry);
    void set_uniform(const StateCall& call, std::uint32_t program,
        std::size_t location_arg, GlesProgramState::Scalar scalar,
        std::uint32_t columns, std::uint32_t rows, bool vector);
    [[nodiscard]] std::optional<std::uint32_t> program_integer_limit(
        std::uint32_t parameter) const;
    void unsupported(UserlandHleCall& call);

    std::map<std::size_t, ThreadState> threads_;
    std::map<std::uint32_t, ContextState> contexts_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t>
        eagl_contexts_;
    std::optional<EaglContextAbi> eagl_context_abi_;
    std::unique_ptr<OpenGlesDispatchHle> dispatch_hle_;
    std::map<std::uint32_t, SurfaceState> surfaces_;
    SurfaceState compatibility_display_surface_;
    std::uint32_t compatibility_display_process_id_ { };
    // Guest texture names and private renderbuffer backing images share the
    // resource store, but only guest names may be bound or deleted by GL.
    std::map<std::uint32_t, std::uint32_t> texture_names_;
    std::uint32_t next_texture_name_ { 1 };
    [[nodiscard]] std::uint32_t guest_texture_name(std::uint32_t image) const;
    GlesResourceStore resources_;
    GlesProgramState programs_;
    std::unique_ptr<GlesProgramWorker> program_renderer_;
    std::optional<GlesProgramRenderer::Limits> program_limits_;
#if defined(__ANDROID__)
    static constexpr std::size_t max_resident_program_targets = 32;
    static constexpr std::uint64_t resident_program_pixel_budget = 48ULL * 1024 * 1024 / sizeof(std::uint32_t);
#else
    static constexpr std::size_t max_resident_program_targets = 16;
#endif
    std::map<TargetKey, ResidentProgramTarget> pending_program_targets_;
    std::uint64_t program_target_clock_ { };
    std::uint32_t next_context_ { 0x00010001U };
    std::uint32_t next_surface_ { 0x00020001U };
    std::uint32_t egl_error_ { 0x3000U };
    std::uint64_t frame_count_ { };
    std::size_t unsupported_trace_count_ { };
    std::shared_ptr<DisplayState> display_;
    std::shared_ptr<SurfaceStore> surface_store_;
    std::uint64_t renderer_owner_ { };
    std::vector<std::shared_ptr<HostSurface>> compatibility_surfaces_;
    std::size_t compatibility_surface_index_ { };
    std::uint64_t next_compatibility_surface_ { };
    std::shared_ptr<GlesRenderer> renderer_;
    std::shared_ptr<GlesRendererOwner> renderer_lifetime_;
    std::unique_ptr<CommandEncoder> command_encoder_;
    OpenGlesGuestCapabilitySet default_guest_capabilities_ {
        OpenGlesGuestCapabilitySet::MbxLiteLegacy
    };
    std::shared_ptr<KernelSharedState> shared_state_;
    std::shared_ptr<SceneCoordinator> scene_coordinator_;

    void register_es3_sync_tf_queries(UserlandHleRegistry& registry);
    static void record_draw_queries(ContextState& context, std::uint32_t mode,
        std::uint32_t count, std::uint32_t instance_count);
    void record_submitted_draw(UserlandHleCall& call, GlesRenderTargetKey key);
    void write_active_variable(UserlandHleCall& call,
        const std::vector<GlesProgramState::ActiveVariable>& variables);
    struct GpuTimeline {
        std::uint64_t submitted { }, finished { }, polling { };
        GlesRenderTargetKey target { };
        std::shared_ptr<const GlesWorkCompletion> completion;
        struct Fence {
            std::uint64_t sequence { };
            // Release the captured submission before its Vulkan device.
            std::shared_ptr<GlesRenderer> renderer;
            GlesRenderer::FenceProbe probe;
            std::shared_ptr<const GlesWorkCompletion> issued;
        };
        std::deque<std::shared_ptr<Fence>> fences;
        std::shared_ptr<Fence> covering(std::uint64_t sequence) const;
        bool signaled(std::uint64_t sequence);
        void submit(GlesRenderTargetKey key)
        {
            target = key;
            ++submitted;
        }
    } gpu_;
    std::uint32_t next_sync_ { 1 };
    [[nodiscard]] bool has_pending_program_target_through(std::uint64_t sequence) const;
    void insert_gpu_fence();
    bool poll_gpu(std::uint64_t sequence, bool wait = false);
    void await_gpu(UserlandHleCall& call, std::uint64_t sequence,
        UserlandHleRegistry::Handler completed);
};

} // namespace ilemu
