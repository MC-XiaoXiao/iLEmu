// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "arm64_perf.hpp"
#include "graphics/gles_rasterizer.hpp"
#include "graphics/gles_pixel_unpack.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/eagl_dispatch_profile.hpp"
#include "graphics/gles_sampler_state.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/arm64_display_resources.hpp"

#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace ilemu {
class AddressSpace64;
class Cpu64;
struct KernelSharedState;
class GlesDepth24Attachment;
class GlesRenderer;
class GlesStencil8Attachment;
class Output;
struct Arm64State;

namespace runtime_detail {

[[nodiscard]] bool install_gles_overrides(Cpu64&, std::span<const std::uint64_t> entries,
    std::uint32_t trap);

class Arm64HostGles {
public:
    Arm64HostGles() = default;
    explicit Arm64HostGles(std::pmr::memory_resource& result_storage) : swap_results_(&result_storage) {}
    ~Arm64HostGles();
    [[nodiscard]] static bool drain_lazy_shared();
    void finish_swap_on_teardown();
    using Functions = EaglContextFirstArm64Profile::Functions;
    static constexpr std::array<std::string_view, 14> base_gl_symbols { "_glClear",
        "_glClearColor", "_glBindFramebuffer", "_glBindRenderbuffer",
        "_glFramebufferRenderbuffer", "_glFramebufferTexture2D",
        "_glCheckFramebufferStatus", "_glRenderbufferStorage",
        "_glRenderbufferStorageMultisampleAPPLE", "_glDeleteFramebuffers",
        "_glDeleteRenderbuffers", "_glEnable", "_glDisable", "_glColorMask" };
    static constexpr std::array<std::string_view, 20> additional_gl_symbols {
        "_glGenFramebuffers", "_glGenRenderbuffers", "_glGetError", "_glFlush",
        "_glFinish", "_glReadPixels", "_glViewport", "_glClearDepthf", "_glDepthMask",
        "_glGetRenderbufferParameteriv", "_glClearStencil", "_glStencilMask",
        "_glStencilMaskSeparate", "_glGetString", "_glGenTextures",
        "_glBindTexture", "_glTexParameteri", "_glDeleteTextures", "_glGetIntegerv",
        "_glScissor"
    };
    static constexpr std::array<std::string_view, 21> programmable_gl_symbols {
        "_glActiveTexture", "_glTexImage2D",
        "_glCreateShader", "_glShaderSource", "_glCompileShader",
        "_glGetShaderiv", "_glGetShaderInfoLog", "_glDeleteShader",
        "_glCreateProgram", "_glAttachShader", "_glLinkProgram",
        "_glGetProgramiv", "_glGetProgramInfoLog", "_glUseProgram",
        "_glDeleteProgram", "_glGetAttribLocation", "_glGetUniformLocation",
        "_glUniform1i", "_glVertexAttribPointer", "_glEnableVertexAttribArray",
        "_glDrawArrays"
    };
    static constexpr std::array<std::string_view, 96> extension_gl_symbols {
        "_glDisableVertexAttribArray", "_glDrawElements", "_glBlendFunc",
        "_glUniform4fv", "_glUniformMatrix4fv", "_glBindAttribLocation",
        "_glFinishObjectAPPLE", "_glFenceSync", "_glIsSync", "_glDeleteSync",
        "_glClientWaitSync", "_glGetSynciv", "_glPixelStorei", "_glUniform2fv",
        "_glUniform3fv", "_glBlendColor", "_glUniformMatrix3fv", "_glUniform4f",
        "_glTexSubImage2D", "_glWaitSync",
        "_glBindBuffer", "_glDeleteBuffers", "_glGenBuffers",
        "_glBufferData", "_glBufferSubData", "_glIsBuffer",
        "_glGetBufferParameteriv", "_glBindVertexArrayOES", "_glDeleteVertexArraysOES",
        "_glGenVertexArraysOES", "_glIsVertexArrayOES", "_glEnableClientState",
        "_glBlendFuncSeparate", "_glBlendEquation", "_glBlendEquationSeparate",
        "_glDepthFunc", "_glLineWidth", "_glPolygonOffset",
        "_glStencilFunc", "_glStencilOp", "_glStencilFuncSeparate",
        "_glStencilOpSeparate", "_glCullFace", "_glFrontFace",
        "_glGetBooleanv", "_glGetFloatv", "_glIsEnabled",
        "_glGetVertexAttribiv", "_glGetVertexAttribPointerv", "_glGetFramebufferAttachmentParameteriv",
        "_glResolveMultisampleFramebufferAPPLE", "_glDiscardFramebufferEXT", "_glGenQueriesEXT",
        "_glDeleteQueriesEXT", "_glBeginQueryEXT", "_glEndQueryEXT",
        "_glGetQueryObjectuivEXT", "_glIsQueryEXT", "_glGetQueryivEXT",
        "_glLabelObjectEXT", "_glGetObjectLabelEXT", "_glPushGroupMarkerEXT",
        "_glPopGroupMarkerEXT", "_glInsertEventMarkerEXT", "_glTexParameterf",
        "_glGenerateMipmap", "_glCompressedTexImage2D", "_glValidateProgram",
        "_glDetachShader", "_glVertexAttrib1f", "_glVertexAttrib2f",
        "_glVertexAttrib3f", "_glVertexAttrib4f", "_glVertexAttrib1fv",
        "_glVertexAttrib2fv", "_glVertexAttrib3fv", "_glVertexAttrib4fv",
        "_glUniform1f", "_glUniform2f", "_glUniform3f",
        "_glUniform1fv", "_glUniform1iv", "_glUniform2iv",
        "_glUniform3iv", "_glUniform4iv", "_glUniformMatrix2fv",
        "_glProgramUniform1iEXT", "_glProgramUniform1fEXT", "_glProgramUniform1ivEXT",
        "_glProgramUniform1fvEXT", "_glProgramUniform2fvEXT", "_glProgramUniform3fvEXT",
        "_glProgramUniform4fvEXT", "_glProgramUniformMatrix2fvEXT", "_glProgramUniformMatrix3fvEXT",
        "_glProgramUniformMatrix4fvEXT"
    };

    [[nodiscard]] bool install(AddressSpace64&, const Functions&, std::uint32_t slide,
        Output*, Cpu64* cpu = nullptr);
    [[nodiscard]] bool dispatch(AddressSpace64&, Arm64State&, std::uint32_t svc,
        std::uint32_t pid, std::uint32_t thread, Arm64DisplayResources&,
        bool gpu_denied = false, KernelSharedState* = nullptr);
    enum class SliceLocalResult { Declined, Completed, Blocked };
    static constexpr std::uint32_t gateway_svc = 0xa8;
    [[nodiscard]] SliceLocalResult dispatch_slice_local(AddressSpace64&, Arm64State&,
        std::uint32_t svc, std::uint32_t thread, Arm64DisplayResources&, bool gpu_denied,
        bool* check_time_next = nullptr);
    void forget_thread(std::uint32_t thread);
    [[nodiscard]] bool waiting_for_host(std::uint32_t thread) const;
    [[nodiscard]] bool has_pipelined_work() const { return pipeline_tail_ || cpu_prefetch_; }
    [[nodiscard]] auto host_wait_deadline() const
    {
        using Clock = std::chrono::steady_clock;
        if (!host_call_)
            return Clock::time_point::max();
        // Capacity and gate waits can change during another task's poll,
        // after the last FIFO completion. Recheck without spinning or
        // changing the guest's explicit ClientWaitSync deadline.
        if (!host_call_->blocked_on && host_call_->deadline == Clock::time_point::max())
            return Clock::now() + std::chrono::milliseconds(1);
        return host_call_->deadline;
    }
    [[nodiscard]] bool has_pending_host_call() const { return host_call_.has_value(); }
    [[nodiscard]] bool host_call_may_progress() const
    {
        return host_call_ && (!host_call_->blocked_on || host_call_->blocked_on->ready());
    }
    [[nodiscard]] std::vector<std::uint32_t> complete_host_calls();
    [[nodiscard]] std::shared_ptr<Arm64HostGles> fork_without_contexts(Cpu64* cpu = nullptr) const;
    [[nodiscard]] std::uint64_t gateway() const { return gateway_; }
    void remove_overrides(Cpu64&) const;

private:
    friend struct Arm64HostGlesSamplingCheck;
    friend class Arm64GlesBridge;

    enum class Entry : std::size_t { Choose, DestroyFormat, Create, CreateWithShared,
        Destroy, GetInteger, SetInteger, CreateShared, RetainShared, ReleaseShared, BindView, PresentView, GetVersion, Count };
    enum class Gl : std::size_t { Clear, ClearColor, BindFramebuffer, BindRenderbuffer,
        FramebufferRenderbuffer, FramebufferTexture, FramebufferStatus, RenderbufferStorage,
        RenderbufferStorageMultisample, DeleteFramebuffers, DeleteRenderbuffers, Enable,
        Disable, ColorMask, GenFramebuffers, GenRenderbuffers, GetError, Flush,
        Finish, ReadPixels, Viewport, ClearDepth, DepthMask, RenderbufferParameter,
        ClearStencil, StencilMask, StencilMaskSeparate, GetString, GenTextures,
        BindTexture, TexParameter, DeleteTextures, GetIntegerv, Scissor,
        ActiveTexture, TexImage2D, CreateShader, ShaderSource, CompileShader,
        GetShaderIv, GetShaderInfoLog, DeleteShader, CreateProgram, AttachShader,
        LinkProgram, GetProgramIv, GetProgramInfoLog, UseProgram, DeleteProgram,
        GetAttribLocation, GetUniformLocation, Uniform1i, VertexAttribPointer,
        EnableVertexAttribArray, DrawArrays,
        DisableVertexAttribArray, DrawElements, BlendFunc,
        Uniform4fv, UniformMatrix4fv, BindAttribLocation,
        FinishObjectApple, FenceSync, IsSync, DeleteSync, ClientWaitSync, GetSyncIv,
        PixelStore, Uniform2fv, Uniform3fv, BlendColor, UniformMatrix3fv, Uniform4f, TexSubImage2D,
        WaitSync,
        BindBuffer, DeleteBuffers, GenBuffers, BufferData,
        BufferSubData, IsBuffer, GetBufferParameteriv, BindVertexArrayOES,
        DeleteVertexArraysOES, GenVertexArraysOES, IsVertexArrayOES, EnableClientState,
        BlendFuncSeparate, BlendEquation, BlendEquationSeparate, DepthFunc,
        LineWidth, PolygonOffset, StencilFunc, StencilOp,
        StencilFuncSeparate, StencilOpSeparate, CullFace, FrontFace,
        GetBooleanv, GetFloatv, IsEnabled, GetVertexAttribiv,
        GetVertexAttribPointerv, GetFramebufferAttachmentParameteriv, ResolveMultisampleFramebufferAPPLE, DiscardFramebufferEXT,
        GenQueriesEXT, DeleteQueriesEXT, BeginQueryEXT, EndQueryEXT,
        GetQueryObjectuivEXT, IsQueryEXT, GetQueryivEXT, LabelObjectEXT,
        GetObjectLabelEXT, PushGroupMarkerEXT, PopGroupMarkerEXT, InsertEventMarkerEXT,
        TexParameterf, GenerateMipmap, CompressedTexImage2D, ValidateProgram,
        DetachShader, VertexAttrib1f, VertexAttrib2f, VertexAttrib3f,
        VertexAttrib4f, VertexAttrib1fv, VertexAttrib2fv, VertexAttrib3fv,
        VertexAttrib4fv, Uniform1f, Uniform2f, Uniform3f,
        Uniform1fv, Uniform1iv, Uniform2iv, Uniform3iv,
        Uniform4iv, UniformMatrix2fv, ProgramUniform1iEXT, ProgramUniform1fEXT,
        ProgramUniform1ivEXT, ProgramUniform1fvEXT, ProgramUniform2fvEXT, ProgramUniform3fvEXT,
        ProgramUniform4fvEXT, ProgramUniformMatrix2fvEXT, ProgramUniformMatrix3fvEXT, ProgramUniformMatrix4fvEXT, Count };
    static constexpr auto entry_count = static_cast<std::size_t>(Entry::Count);
    static constexpr auto gl_count = static_cast<std::size_t>(Gl::Count);
    static constexpr auto fixed_gl_count = static_cast<std::size_t>(Gl::ActiveTexture);
    static constexpr auto extension_gl_start = static_cast<std::size_t>(Gl::DisableVertexAttribArray);
    static Arm64PerfDetail::Gl& perf_gl(std::size_t operation);
    static constexpr auto table_length =
        EaglContextFirstArm64Profile::dispatch_bytes / sizeof(std::uint64_t);

    struct Storage {
        std::shared_ptr<GlesRenderer> renderer;
        HostSurfaceKey key;
        std::shared_ptr<HostSurface> target;
        std::shared_ptr<GlesDepth24Attachment> depth;
        std::shared_ptr<GlesStencil8Attachment> stencil;
        std::optional<SurfaceStore::SharedPages> iosurface;
        std::shared_ptr<Arm64DisplayResources::DeferredSurface> deferred;
        std::shared_ptr<std::atomic<std::uint32_t>> seed() const
        {
            return deferred ? std::shared_ptr<std::atomic<std::uint32_t>>(deferred, &deferred->seed) : nullptr;
        }
        std::weak_ptr<const DisplayFrame> resident_cpu_frame;
        std::optional<std::uint64_t> resident_surface_generation;
        std::vector<std::uint64_t> resident_page_generations;
        std::uint64_t resident_draw_sequence { };
        std::uint64_t sampled_cpu_generation { }, sampled_level_revision { };
        std::optional<std::uint64_t> sampled_iosurface_generation;
        std::vector<std::uint64_t> sampled_page_generations;
        std::uint64_t sampled_iosurface_publication { };
        std::uint32_t width { }, height { }, internal_format { };
        bool inverted_vertical { };
        bool sampled_iosurface_inverted { };
        // Only the session accesses this observer. Native readers and clears
        // execute on the same FIFO; a CPU subimage overwrite must wait for it.
        std::weak_ptr<const GlesWorkCompletion> last_sample;
        // Reaping releases the result credit, but a failed producer must
        // remain visible to future samplers until a write supersedes it.
        std::shared_ptr<const GlesWorkCompletion> private_writer;
        // IOSurface pages are authoritative. A HostSurface is optional until
        // an ordinary CPU publication needs to retain a baseline.
        [[nodiscard]] bool has_color() const { return target || iosurface.has_value(); }
        [[nodiscard]] bool ensure_publication_target();
        ~Storage();
    };
    struct Renderbuffer {
        std::shared_ptr<Storage> storage;
        // A window with exchanged axes needs a logical render target.
        // Ordinary windows render straight into their IOSurface view.
        std::shared_ptr<Storage> transposed_surface;
        std::uint64_t window {}, window_context {}, window_generation {};
        bool retained {};
        std::uint32_t samples {};
        std::shared_ptr<std::vector<GlesDepthClear>> depth_clears;
        std::shared_ptr<std::vector<GlesStencilClear>> stencil_clears;

        // The physical view belongs to exactly one logical target. A rebind
        // also supersedes any acquire still running in a guest callback.
        void replace_storage(std::shared_ptr<Storage> image,
            std::shared_ptr<Storage> physical = {})
        {
            ++window_generation;
            transposed_surface = std::move(physical);
            storage = std::move(image);
        }
    };
    struct Buffer {
        std::uint32_t name, usage { 0x88e4 };
        std::vector<std::byte> bytes;
    };
    struct Query {
        std::uint32_t target {};
        std::shared_ptr<std::atomic<bool>> passed;
        std::shared_ptr<const GlesWorkCompletion> completion;
    };
    struct Texture {
        std::uint32_t name;
        std::uint32_t target;
        GlesSamplerState sampler;
        std::shared_ptr<Storage> storage;
    };
    struct Framebuffer {
        std::shared_ptr<Renderbuffer> color, depth, stencil;
        std::shared_ptr<Texture> color_texture;
        [[nodiscard]] std::shared_ptr<Storage> color_storage() const
        {
            return color_texture ? color_texture->storage : color ? color->storage : nullptr;
        }
    };
    struct PendingPrivateDraw {
        std::uint64_t context_id;
        std::shared_ptr<Storage> target;
        std::shared_ptr<GlesWorkResult> result;
        std::uint64_t error_sequence;
        std::shared_ptr<GlesProgramWorker> worker {};
    };
    // A memory observer can settle a deferred draw concurrently with the
    // session. Only error publication and consumption need this lock.
    struct ErrorState {
        void record(std::uint64_t order, std::uint32_t value, bool gpu_failure = false);
        void record_gpu_failure(std::uint64_t order, std::uint32_t value = gles_abi::invalid_operation)
        {
            record(order, value, true);
        }
        [[nodiscard]] std::uint32_t take();
        [[nodiscard]] std::uint32_t load() const;
        [[nodiscard]] bool failed_work() const;

    private:
        mutable std::mutex mutex;
        std::uint64_t sequence {};
        std::uint32_t code {};
        bool failed {};
    };
    struct Sharegroup {
        std::map<std::uint32_t, std::shared_ptr<Buffer>> buffers;
        std::uint32_t next_buffer { 1 };
        std::map<std::uint32_t, std::shared_ptr<Renderbuffer>> renderbuffers;
        std::map<std::uint32_t, std::shared_ptr<Texture>> textures;
        std::map<std::uint64_t, std::shared_ptr<const GlesWorkCompletion>> syncs;
        std::uint32_t context_references { }, external_references { };
        std::uint32_t next_renderbuffer { 1 }, next_texture { 1 };
        GlesProgramState programs;
        // Cache only locations. Values, texture bindings and vertex data
        // still come from the issuing context at draw time.
        struct DrawLayout {
            struct Sampler {
                std::uint32_t type, size;
                std::optional<std::int32_t> location;
            };
            std::uint32_t name {};
            std::size_t locations {};
            std::vector<Sampler> samplers;
            std::vector<std::uint32_t> attributes;
        };
        std::array<DrawLayout, 8> layouts;
        const DrawLayout& draw_layout(std::uint32_t name, const GlesProgramState::Program&);
        void forget_layout(std::uint32_t name)
        {
            auto& layout = layouts[name % layouts.size()];
            if (layout.name == name)
                layout = {};
        }
        // Staging preserves the previous value on a partial guest read.
        std::vector<float> uniform_scratch;
        GlesResourceStore sampled_textures;
        std::map<std::uint32_t, std::string> shader_logs;
        std::map<std::uint32_t, std::string> compiled_shader_sources;
        std::map<std::uint32_t, std::map<std::string, std::uint32_t, std::less<>>>
            attribute_bindings;
        std::uint32_t next_shader_or_program { 1 };
        std::shared_ptr<GlesProgramWorker> worker;
        std::optional<GlesProgramWorker::Limits> limits;
        std::deque<PendingPrivateDraw> pending_private_draws;
        [[nodiscard]] bool writing(const Storage* image) const
        {
            for (const auto& entry : pending_private_draws)
                if (image && entry.target.get() == image)
                    return true;
            return false;
        }
        bool probed_programs { };
        bool shared_targets {}, fd_targets {};
        [[nodiscard]] bool programmable() const { return limits.has_value(); }
    };
    struct Context {
        struct VertexArray {
            std::uint64_t address { };
            std::shared_ptr<Buffer> buffer;
            std::uint32_t size { 4 }, stride {}, type { gles_abi::float_type };
            bool enabled { }, normalized { };
        };
        std::uint64_t id {}, sharegroup { };
        std::map<std::uint32_t, Framebuffer> framebuffers;
        std::array<std::array<std::shared_ptr<Texture>, 2>,
            gles_abi::programmable_texture_unit_count> texture_units;
        std::size_t active_unit { };
        struct Vao {
            std::array<VertexArray, gles_abi::maximum_vertex_attributes> vertices;
            std::shared_ptr<Buffer> elements;
            bool bound {};
        };
        Vao default_vao;
        std::map<std::uint32_t, Vao> vaos;
        std::uint32_t vao_name {}, next_vao { 1 };
        Vao& vao() { return vao_name ? vaos.at(vao_name) : default_vao; }
        std::shared_ptr<Buffer> array;
        std::array<std::array<float, 4>, gles_abi::maximum_vertex_attributes> constants = [] {
            std::array<std::array<float, 4>, gles_abi::maximum_vertex_attributes> result {};
            for (auto& v : result) v[3] = 1;
            return result;
        }();
        std::uint32_t read_framebuffer {}, next_query { 1 }, active_query {};
        std::map<std::uint32_t, Query> queries;
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::string> labels;
        std::vector<std::string> debug_groups;
        GlesRasterState raster;
        bool polygon_offset {};
        std::optional<bool> enabled(std::uint32_t cap) const;
        std::uint32_t program { };
        GlesPixelUnpack unpack;
        std::uint32_t pack_alignment { gles_abi::default_pixel_alignment };
        [[nodiscard]] auto& bindings() { return texture_units[active_unit]; }
        std::uint32_t next_framebuffer { 1 };
        std::uint32_t framebuffer { }, renderbuffer { };
        std::uint32_t color { };
        // Only the session assigns sequence numbers. A worker or observer
        // receives the submission order, never a reference to the counter.
        std::shared_ptr<const GlesWorkCompletion> server_wait;
        std::deque<std::pair<std::shared_ptr<const GlesWorkCompletion>, std::uint64_t>> program_flushes;
        std::weak_ptr<Storage> last_shared_write;
        std::uint64_t next_error_sequence { 1 };
        std::shared_ptr<ErrorState> error { std::make_shared<ErrorState>() };
        float clear_depth { 1.0F };
        std::uint8_t clear_stencil { };
        std::uint32_t stencil_front_mask { ~0U }, stencil_back_mask { ~0U };
        std::array<std::int32_t, 4> viewport { }, scissor_rectangle { };
        std::map<std::uint32_t, std::uint32_t> parameters {
            { eagl_gli::context_priority, 1 },
        };
        std::array<bool, 4> color_mask { true, true, true, true };
        std::array<float, 4> blend_constant {};
        std::uint32_t blend_source { gles_abi::one }, blend_destination { gles_abi::zero };
        bool blend_enabled { }, scissor { }, depth_mask { true };
        bool dither_enabled { true };
    };
    struct SyncWaitResult { std::optional<std::uint32_t> result; };
    struct PendingHostCall {
        std::optional<std::uint32_t> thread;
        std::function<bool()> complete;
        Arm64Phase phase { Arm64Phase::OtherGl };
        bool retry_instruction {};
        std::uint8_t operation { gl_count };
        std::chrono::steady_clock::time_point deadline { std::chrono::steady_clock::time_point::max() };
        // Only set for a necessary, exact FIFO prerequisite. Admission,
        // timed waits and multi-source waits must remain independently pollable.
        std::shared_ptr<const GlesWorkCompletion> blocked_on {};
    };
    [[nodiscard]] std::uint64_t native(AddressSpace64&, Arm64State&, Entry,
        std::uint32_t pid, Arm64DisplayResources&, KernelSharedState*, std::uint32_t thread);
    [[nodiscard]] std::uint32_t choose_pixel_format(AddressSpace64&,
        std::uint64_t output, std::uint64_t attributes, std::uint32_t pid);
    [[nodiscard]] std::uint32_t create_context(AddressSpace64&,
        const Arm64State&, bool shared_is_context);
    [[nodiscard]] std::uint64_t create_sharegroup(AddressSpace64&);
    void retire_sharegroup(AddressSpace64&, std::uint64_t handle);
    [[nodiscard]] std::uint32_t set_integer(AddressSpace64&, Context&,
        std::uint32_t parameter, std::uint64_t values,
        std::uint32_t pid, Arm64DisplayResources&, KernelSharedState*);
    [[nodiscard]] std::shared_ptr<Storage>* bound_image(
        Context&, std::uint32_t target);
    [[nodiscard]] std::shared_ptr<Storage> make_storage(
        std::uint32_t width, std::uint32_t height, std::uint32_t format,
        std::span<const std::uint32_t> pixels = {},
        std::optional<SurfaceStore::SharedPages> shared = {}) const;
    [[nodiscard]] static std::optional<std::size_t> texture_binding(std::uint32_t target);
    static void set_texture_parameter(Context&, Texture&, std::uint32_t parameter,
        std::uint32_t value);
    static bool needs_gpu(Gl);
    static Arm64Phase gl_phase(Gl);
    // True when the guest must retry the instruction after the wait.
    bool dispatch_gl(AddressSpace64&, Arm64State&, Context&, Gl, std::uint32_t thread,
        Arm64DisplayResources&);
    void gl(AddressSpace64&, Arm64State&, Context&, Gl, std::uint32_t thread,
        Arm64DisplayResources&);
    [[nodiscard]] bool initialize_programs(Context&, std::uint32_t thread);
    void wait_for_program(std::uint32_t thread, Context&, std::function<bool()> complete);
    [[nodiscard]] bool continuation_ready(const std::shared_ptr<GlesWorkResult>& result);
    void program_gl(AddressSpace64&, Arm64State&, Context&, Gl, std::uint32_t thread,
        Arm64DisplayResources&);
    [[nodiscard]] std::optional<std::uint32_t> bitmap_row_bytes(
        const AddressSpace64&, const Arm64State&, std::uint64_t pixels, std::uint32_t level,
        std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t type) const;
    [[nodiscard]] bool sync_gles(
        AddressSpace64&, Arm64State&, Context&, Gl, std::uint32_t thread);
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_render_completion(Context&);
    void queue_server_wait(Context&, std::uint32_t, std::shared_ptr<const GlesWorkCompletion>);
    template<class Submit>
    bool pipeline_private(Sharegroup&, Context&, const std::shared_ptr<Storage>&, Submit&&);
    void clear_private(Context&, std::uint32_t thread, const std::shared_ptr<Storage>&,
        HostRectangle, const GlesAttachmentClear&);
    bool defer_clear(Context&, std::uint32_t thread, Arm64DisplayResources&,
        const std::shared_ptr<Storage>&, HostRectangle, const GlesAttachmentClear&);
    bool submit_scanout(Sharegroup&, Context&, std::uint32_t thread, Arm64DisplayResources&, SurfacePublicationGate*,
        const std::shared_ptr<Storage>&, const GlesProgramDraw&, const GlesRasterState&, std::uint32_t mode);
    void draw_program(AddressSpace64&, Arm64State&, Context&, std::uint32_t thread,
        Arm64DisplayResources&, const std::shared_ptr<Storage>& target, bool indexed);
    [[nodiscard]] bool has_pending_deferred_draw(const Context&) const;
    [[nodiscard]] bool settle_pending_deferred_flush(Context&, std::uint32_t thread, bool wait);
    [[nodiscard]] bool settle_pending_private_draw(Sharegroup&, Context&, std::uint32_t thread,
        bool issuer_only = false);
    void settle_pending_private_sync(Sharegroup&);
    void reap_completed_pipelined_work();
    void prefetch_cpu_image(const Context&);
    bool wait_for_context_images(Context&, std::uint32_t thread);
    void reap_private(Sharegroup&);
    bool needs_private_barrier(AddressSpace64&, const Arm64State&, Context&, Sharegroup&, Gl) const;
    void delete_unused_program(Sharegroup&, std::uint32_t name,
        std::uint32_t thread, Context&);
    struct LazySharedBatch;
    struct LazySharedStream;
    bool preserve_sample(Context&, std::uint32_t thread, Arm64DisplayResources&,
        const std::shared_ptr<LazySharedBatch>&);
    bool wait_for_publication(Context&, std::uint32_t thread, const std::shared_ptr<LazySharedBatch>&);
    bool wait_for_image(Context&, std::uint32_t thread, const std::shared_ptr<Storage>&);
    [[nodiscard]] static LazySharedStream& lazy_shared_stream();
    [[nodiscard]] static bool drain_lazy_shared(
        const Storage* drawing_target, const Context* observing_context = nullptr,
        bool failed_only = false, const GlesProgramWorker* worker = nullptr);
    static bool set_image_orientation(const std::shared_ptr<Storage>&, bool inverted);
    static bool publish_image(const std::shared_ptr<Storage>&);
    static bool retire_image_view(const std::shared_ptr<Storage>&);
    static bool publish_context(const Context&, bool failed_only = false);
    struct SwapPublication {
        std::shared_ptr<LazySharedBatch> producer;
        std::shared_ptr<const GlesWorkCompletion> private_tail;
        const SurfaceStore* surfaces {};
        bool reserved {};
        SwapPublication() = default;
        SwapPublication(const SwapPublication&) = delete;
        ~SwapPublication();
        void reserve(const Context&);
        [[nodiscard]] std::shared_ptr<const GlesWorkCompletion> pending();
        [[nodiscard]] bool publish_native() const;
        [[nodiscard]] bool publish(const Context&) const;
    };
    struct SwapInvocation {
        std::uint32_t thread;
        std::uint64_t pc, sp, link, context, arguments;
        bool operator==(const SwapInvocation&) const = default;
    };
    struct SwapResult {
        SwapInvocation invocation;
        std::uint32_t status;
    };
    struct PendingSwap {
        SwapInvocation invocation;
        Context& context;
        KernelSharedState& kernel;
        std::array<std::uint32_t, 3> words;
        SwapPublication publication {};
    };
    [[nodiscard]] static SwapInvocation swap_invocation(const Arm64State&, std::uint32_t thread);
    [[nodiscard]] std::uint32_t start_swap(AddressSpace64&, Context&, const Arm64State&,
        std::uint32_t thread, KernelSharedState*);
    [[nodiscard]] std::uint32_t finish_swap();
    void cancel_pending_swap();
    [[nodiscard]] bool refresh_sampled_texture(Sharegroup&, const Texture&);
    [[nodiscard]] std::uint64_t get_string(AddressSpace64&, Context&, std::uint32_t name);
    void get_integerv(AddressSpace64&, Context&, std::uint32_t name, std::uint64_t output, Gl kind = Gl::GetIntegerv);
    static void set_error(Context&, std::uint32_t);
    static void record_gpu_failure(Context&, std::uint32_t error = gles_abi::invalid_operation);
    bool wait_before_cpu_access(Context&, std::uint32_t thread);
    bool wait_before_surface_write(Context&, std::uint32_t thread, const std::shared_ptr<Storage>&);
    void report_slot(std::uint32_t pid, std::size_t slot);
    void report_entry(std::uint32_t pid, Entry, std::uint64_t result,
        std::uint32_t parameter);

    std::array<std::uint64_t, entry_count> entries_ { };
    std::array<Gl, table_length> operations_ { };
    std::optional<EaglContextFirstArm64Profile::QuartzCoreBitmap> quartzcore_bitmap_;
    std::array<std::array<std::uint64_t, 6>, 2> string_addresses_ { };
    std::uint64_t gateway_ { }, pixel_format_ { }, surface_id_ {};
    struct WindowCall {
        enum class Step { Attach, Properties, Acquire, Identify, Swap, Fail, Release };
        Step step;
        std::uint64_t context, link, window;
        std::shared_ptr<Renderbuffer> buffer;
        bool retained;
        std::uint32_t format, properties {};
        std::uint64_t retry_pc {}, generation {};
        std::array<std::uint64_t, 8> arguments {};
        std::optional<std::vector<std::uint32_t>> retained_pixels {};
    };
    std::map<std::uint32_t, std::vector<WindowCall>> windows_;
    bool window_call(AddressSpace64&, Arm64State&, WindowCall&, WindowCall::Step);
    bool publish_window(Renderbuffer&, Arm64DisplayResources&);
    void resume_window(AddressSpace64&, Arm64State&, std::uint32_t, std::uint32_t, Arm64DisplayResources&);
    bool release_window(AddressSpace64&, Arm64State&, std::uint32_t, const std::shared_ptr<Renderbuffer>&);
    std::uint32_t attach_surface(Context&, std::uint32_t, Arm64DisplayResources&,
        const std::array<std::uint32_t, 9>&);
    void state_gl(AddressSpace64&, Arm64State&, Context&, Gl, std::uint32_t, Arm64DisplayResources&);
    Output* output_ { };
    std::bitset<table_length> reported_slots_;
    std::set<std::pair<Entry, std::uint32_t>> reported_parameters_;
    std::bitset<4> reported_context_results_;
    std::shared_ptr<GlesRenderer> renderer_;
    bool programmable_slots_ { };
    std::optional<PendingHostCall> host_call_;
    std::uint8_t dispatch_operation_ { gl_count };
    Arm64Phase dispatch_phase_ { Arm64Phase::OtherGl };
    std::set<std::uint32_t> host_waiters_;
    std::map<std::uint32_t, std::shared_ptr<SyncWaitResult>> sync_waits_;
    // Normally a single return, reused every frame. A signal handler or
    // another guest thread can finish a nested call before it is consumed.
    std::pmr::vector<SwapResult> swap_results_;
    std::optional<PendingSwap> pending_swap_;
    // Prefetch has no Mach transaction. Its sealed readback owns the pixels.
    std::shared_ptr<LazySharedBatch> cpu_prefetch_;
    std::uint64_t next_sync_name_ { 1 };
    // Keep this task on completion polling without parking a guest thread.
    std::optional<std::weak_ptr<const GlesWorkCompletion>> pipeline_tail_;
    std::map<std::uint64_t, Context> contexts_;
    std::map<std::uint64_t, Sharegroup> sharegroups_;
};

} // namespace runtime_detail
} // namespace ilemu
