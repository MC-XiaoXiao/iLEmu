// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/eagl_dispatch_profile.hpp"
#include "graphics/gles_sampler_state.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/surface_store.hpp"

#include <array>
#include <bitset>
#include <map>
#include <memory>
#include <set>

namespace ilemu {
class AddressSpace64;
class Arm64DisplayResources;
struct KernelSharedState;
class GlesDepth24Attachment;
class GlesRenderer;
class GlesStencil8Attachment;
class Output;
struct Arm64State;

namespace runtime_detail {

class Arm64HostGles {
public:
    using Functions = EaglContextFirstArm64Profile::Functions;
    static constexpr std::array<std::string_view, 20> additional_gl_symbols {
        "_glGenFramebuffers", "_glGenRenderbuffers", "_glGetError", "_glFlush",
        "_glFinish", "_glReadPixels", "_glViewport", "_glClearDepthf", "_glDepthMask",
        "_glGetRenderbufferParameteriv", "_glClearStencil", "_glStencilMask",
        "_glStencilMaskSeparate", "_glGetString", "_glGenTextures",
        "_glBindTexture", "_glTexParameteri", "_glDeleteTextures", "_glGetIntegerv",
        "_glScissor"
    };

    [[nodiscard]] bool install(AddressSpace64&, const Functions&, std::uint32_t slide,
        Output*);
    [[nodiscard]] bool dispatch(AddressSpace64&, Arm64State&, std::uint32_t svc,
        std::uint32_t pid, Arm64DisplayResources&, bool gpu_denied = false,
        KernelSharedState* = nullptr);
    [[nodiscard]] std::shared_ptr<Arm64HostGles> fork_without_contexts() const;

private:
    enum class Entry : std::size_t { Choose, DestroyFormat, Create, CreateWithShared,
        Destroy, GetInteger, SetInteger, CreateShared, RetainShared, ReleaseShared, Count };
    enum class Gl : std::size_t { Clear, ClearColor, BindFramebuffer, BindRenderbuffer,
        FramebufferRenderbuffer, FramebufferTexture, FramebufferStatus, RenderbufferStorage,
        RenderbufferStorageMultisample, DeleteFramebuffers, DeleteRenderbuffers, Enable,
        Disable, ColorMask, GenFramebuffers, GenRenderbuffers, GetError, Flush,
        Finish, ReadPixels, Viewport, ClearDepth, DepthMask, RenderbufferParameter,
        ClearStencil, StencilMask, StencilMaskSeparate, GetString, GenTextures,
        BindTexture, TexParameter, DeleteTextures, GetIntegerv, Scissor, Count };
    static constexpr auto entry_count = static_cast<std::size_t>(Entry::Count);
    static constexpr auto gl_count = static_cast<std::size_t>(Gl::Count);
    static constexpr auto table_length =
        EaglContextFirstArm64Profile::dispatch_bytes / sizeof(std::uint64_t);

    struct Storage {
        std::shared_ptr<GlesRenderer> renderer;
        HostSurfaceKey key;
        std::shared_ptr<HostSurface> target;
        std::shared_ptr<GlesDepth24Attachment> depth;
        std::shared_ptr<GlesStencil8Attachment> stencil;
        std::optional<SurfaceStore::SharedPages> iosurface;
        std::uint32_t width { }, height { }, internal_format { };
        bool inverted_vertical { };
        ~Storage();
    };
    struct Renderbuffer { std::shared_ptr<Storage> storage; };
    struct Texture {
        std::uint32_t name;
        std::uint32_t target;
        GlesSamplerState sampler;
        std::shared_ptr<Storage> storage;
    };
    struct Framebuffer {
        std::shared_ptr<Renderbuffer> color, depth, stencil;
        std::shared_ptr<Texture> color_texture;
    };
    struct Sharegroup {
        std::map<std::uint32_t, std::shared_ptr<Renderbuffer>> renderbuffers;
        std::map<std::uint32_t, std::shared_ptr<Texture>> textures;
        std::uint32_t context_references { }, external_references { };
        std::uint32_t next_renderbuffer { 1 }, next_texture { 1 };
    };
    struct Context {
        std::uint64_t sharegroup { };
        std::map<std::uint32_t, Framebuffer> framebuffers;
        std::array<std::shared_ptr<Texture>, 2> textures;
        std::uint32_t next_framebuffer { 1 };
        std::uint32_t framebuffer { }, renderbuffer { };
        std::uint32_t color { }, error { };
        float clear_depth { 1.0F };
        std::uint8_t clear_stencil { };
        std::uint32_t stencil_front_mask { ~0U }, stencil_back_mask { ~0U };
        std::array<std::int32_t, 4> viewport { }, scissor_rectangle { };
        std::map<std::uint32_t, std::uint32_t> parameters {
            { eagl_gli::context_priority, 1 },
        };
        std::array<bool, 4> color_mask { true, true, true, true };
        bool scissor { }, depth_mask { true };
    };
    [[nodiscard]] std::uint64_t native(AddressSpace64&, const Arm64State&, Entry,
        std::uint32_t pid, Arm64DisplayResources&, KernelSharedState*);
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
        std::span<const std::uint32_t> pixels = {}) const;
    [[nodiscard]] static std::optional<std::size_t> texture_binding(std::uint32_t target);
    static void set_texture_parameter(Context&, Texture&, std::uint32_t parameter,
        std::uint32_t value);
    void gl(AddressSpace64&, Arm64State&, Context&, Gl, Arm64DisplayResources&);
    [[nodiscard]] std::uint64_t get_string(AddressSpace64&, Context&, std::uint32_t name);
    void get_integerv(AddressSpace64&, Context&, std::uint32_t name, std::uint64_t output);
    static void set_error(Context&, std::uint32_t);
    void report_slot(std::uint32_t pid, std::size_t slot);
    void report_entry(std::uint32_t pid, Entry, std::uint64_t result,
        std::uint32_t parameter);

    std::array<std::uint64_t, entry_count> entries_ { };
    std::array<Gl, table_length> operations_ { };
    std::array<std::uint64_t, 5> string_addresses_ { };
    std::uint64_t gateway_ { }, pixel_format_ { };
    Output* output_ { };
    std::bitset<table_length> reported_slots_;
    std::set<std::pair<Entry, std::uint32_t>> reported_parameters_;
    std::bitset<4> reported_context_results_;
    std::shared_ptr<GlesRenderer> renderer_;
    std::map<std::uint64_t, Context> contexts_;
    std::map<std::uint64_t, Sharegroup> sharegroups_;
};

} // namespace runtime_detail
} // namespace ilemu
