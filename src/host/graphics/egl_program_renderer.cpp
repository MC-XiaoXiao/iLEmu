// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "egl_program_renderer.hpp"
#include "egl_framebuffer_fetch.hpp"
#include "egl_program_target.hpp"
#if defined(__linux__) && !defined(__ANDROID__)
#include "egl_fd_program_target.hpp"
#endif
#include "graphics/display.hpp"
#include "graphics/gles_resources.hpp"
#if defined(__ANDROID__)
#include "egl_android_program_target.hpp"
#endif

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <tuple>

namespace ilemu {
namespace {
    constexpr std::uint32_t maximum_draws_per_submission = 16;

    struct EglDisplayOwner {
        EGLDisplay display { EGL_NO_DISPLAY };
        EGLConfig config { };
        EglDisplayOwner()
        {
#if defined(__ANDROID__)
            // Android's default display supports the same pbuffer context;
            // the Mesa surfaceless platform is a desktop-only extension.
            display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
#else
            display = eglGetPlatformDisplay(
                EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
#endif
            if (display == EGL_NO_DISPLAY ||
                !eglInitialize(display, nullptr, nullptr))
                throw std::runtime_error {
                    "cannot initialize surfaceless EGL"
                };
            const EGLint attributes[] { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8,
                EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                EGL_NONE };
            EGLint count { };
            if (!eglChooseConfig(display, attributes, &config, 1, &count) ||
                count == 0) {
                eglTerminate(display);
                throw std::runtime_error { "no host GLES2 configuration" };
            }
        }
        ~EglDisplayOwner() { eglTerminate(display); }
    };

    std::shared_ptr<EglDisplayOwner> shared_display()
    {
        static std::mutex mutex;
        static std::weak_ptr<EglDisplayOwner> current;
        std::lock_guard lock { mutex };
        auto display = current.lock();
        if (!display) {
            display = std::make_shared<EglDisplayOwner>();
            current = display;
        }
        return display;
    }

    class EglProgramRenderer final : public GlesProgramRenderer {
        struct Uniform {
            GLint location;
            GLenum type;
        };
        struct Program {
            GLuint object { };
            std::map<std::string, Uniform, std::less<>> uniforms;
            GLint fetch_sampler { -1 }, fetch_inverse_size { -1 };
            std::uint64_t uniform_revision { };
        };
        struct Attachment {
            GLuint object {};
            std::uint32_t width {}, height {};
            std::uint64_t depth_generation {}, stencil_generation {};
            std::weak_ptr<GlesDepthStorage> depth;
            std::shared_ptr<GlesDepthStorage::Writer> writer;
            std::uint64_t revision {};
            std::weak_ptr<const void> stencil;
            std::uint64_t last_used {};
            bool texture {}, packed {}, depth_initialized {}, stencil_initialized {};
            bool rasterized {}, modified {};
        };
        struct Target {
            GLuint framebuffer { }, color { };
            std::uint32_t width { }, height { };
            bool usable {};
            std::uint64_t last_used { };
            bool inverted_vertical { };
            bool native_argb_readback { };
            bool dirty { };
            EglFramebufferFetch fetch;
            std::unique_ptr<EglProgramTarget> shared_target;
        };
        struct Texture {
            GLuint object { };
            std::map<std::uint32_t, std::uint64_t> revisions;
            std::map<std::uint32_t, std::size_t> sizes;
            std::uint64_t last_used { };
        };
        class Binding {
        public:
            explicit Binding(EglProgramRenderer& renderer)
                : renderer_ { renderer }
            {
                valid_ =
                    eglGetCurrentContext() == renderer_.context_ ||
                    eglMakeCurrent(renderer_.display_, renderer_.surface_,
                        renderer_.surface_, renderer_.context_) == EGL_TRUE;
            }
            ~Binding()
            {
                if (valid_ && !renderer_.dedicated_thread_)
                    eglMakeCurrent(renderer_.display_, EGL_NO_SURFACE,
                        EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            explicit operator bool() const { return valid_; }

        private:
            EglProgramRenderer& renderer_;
            bool valid_ { };
        };

    public:
        EglProgramRenderer()
            : display_owner_ { shared_display() }
        {
            try {
                display_ = display_owner_->display;
                eglBindAPI(EGL_OPENGL_ES_API);
                std::vector<EGLint> context_attributes {
                    EGL_CONTEXT_CLIENT_VERSION, 2
                };
                const auto* extensions =
                    eglQueryString(display_, EGL_EXTENSIONS);
                if (extensions &&
                    (std::string { " " } + extensions + " ")
                            .find(" EGL_KHR_context_flush_control ") !=
                        std::string::npos) {
                    // Direct callers can migrate contexts between threads.
                    // Their binding scopes need not submit GPU work when
                    // explicit boundaries already synchronize the stream.
                    context_attributes.insert(context_attributes.end(),
                        { EGL_CONTEXT_RELEASE_BEHAVIOR_KHR,
                            EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR });
                    flush_on_release_ = false;
                }
                context_attributes.push_back(EGL_NONE);
                const EGLint surface_attributes[] { EGL_WIDTH, 1, EGL_HEIGHT, 1,
                    EGL_NONE };
                context_ = eglCreateContext(display_, display_owner_->config,
                    EGL_NO_CONTEXT, context_attributes.data());
                surface_ = eglCreatePbufferSurface(
                    display_, display_owner_->config, surface_attributes);
                if (context_ == EGL_NO_CONTEXT || surface_ == EGL_NO_SURFACE)
                    throw std::runtime_error {
                        "cannot create host GLES2 context"
                    };
                Binding binding { *this };
                if (!binding)
                    throw std::runtime_error {
                        "cannot bind host GLES context"
                    };
                const auto* renderer = glGetString(GL_RENDERER);
                name_ = renderer ? reinterpret_cast<const char*>(renderer)
                                 : "host GLES2";
                const auto* gl_extensions = glGetString(GL_EXTENSIONS);
#if defined(__ANDROID__)
                native_program_target_ =
                    EglAndroidProgramTarget::supported(display_)
                        ? GlesProgramTarget::Api::AndroidHardwareBuffer
                        : GlesProgramTarget::Api::None;
#elif defined(__linux__)
                if (const auto device = EglFdProgramTarget::supported()) {
                    native_program_target_ =
                        GlesProgramTarget::Api::ExternalMemoryFd;
                    program_device_ = *device;
                }
#endif
                const auto extension_list = std::string { " " } +
                    (gl_extensions
                        ? reinterpret_cast<const char*>(gl_extensions) : "") +
                    " ";
                const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
                es3_ = version && std::string_view { version }.starts_with("OpenGL ES 3.");
                read_depth_ = extension_list.find(" GL_NV_read_depth ") != std::string::npos;
                const bool packed = es3_ || extension_list.find(" GL_OES_packed_depth_stencil ") != std::string::npos;
                const bool textures = es3_ || extension_list.find(" GL_OES_depth_texture ") != std::string::npos;
                GLint range[2] {}, precision {};
                glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &precision);
                highp_depth_ = precision >= 23 && range[1] >= 24;
                // Float point comparisons can recover D16 exactly, but
                // cannot distinguish every adjacent D24 value. Keep the
                // same precision even when a clear-only stencil is attached.
                depth_texture_ = packed && textures && (read_depth_ || highp_depth_) &&
                                 probe_depth(true);
                packed_depth_ = depth_texture_ || (packed && read_depth_ && probe_depth(false));
                native_framebuffer_fetch_ = extension_list.find(
                    " GL_EXT_shader_framebuffer_fetch ") != std::string::npos;
                uint_indices_ = extension_list.find(
                    " GL_OES_element_index_uint ") != std::string::npos;
                GLint fragment_units {}, combined_units {};
                glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &fragment_units);
                glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined_units);
                fetch_texture_unit_ =
                    static_cast<GLint>(gles_abi::programmable_texture_unit_count);
                if (fragment_units <= fetch_texture_unit_ ||
                    combined_units <= fetch_texture_unit_)
                    fetch_texture_unit_ = -1;
                if (std::endian::native == std::endian::little &&
                    extension_list.find(" GL_EXT_texture_format_BGRA8888 ") !=
                        std::string::npos) {
                    texture_format_ = GL_BGRA_EXT;
                }
                glGenBuffers(1, &attribute_buffer_);
                glGenBuffers(1, &index_buffer_);
            } catch (...) {
                if (surface_ != EGL_NO_SURFACE)
                    eglDestroySurface(display_, surface_);
                if (context_ != EGL_NO_CONTEXT)
                    eglDestroyContext(display_, context_);
                throw;
            }
        }
        ~EglProgramRenderer() override
        {
            if (context_ != EGL_NO_CONTEXT && surface_ != EGL_NO_SURFACE &&
                eglMakeCurrent(display_, surface_, surface_, context_)) {
                for (const auto& [key, program] : programs_) {
                    static_cast<void>(key);
                    glDeleteProgram(program.object);
                }
                for (const auto& [key, texture] : textures_) {
                    static_cast<void>(key);
                    glDeleteTextures(1, &texture.object);
                }
                for (auto& [key, target] : targets_) {
                    static_cast<void>(key);
                    destroy(target);
                }
                for (const auto& [key, attachment] : attachments_)
                    destroy(attachment);
                if (depth_copy_)
                    glDeleteProgram(depth_copy_);
                glDeleteBuffers(1, &attribute_buffer_);
                glDeleteBuffers(1, &index_buffer_);
                eglMakeCurrent(
                    display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            if (surface_ != EGL_NO_SURFACE)
                eglDestroySurface(display_, surface_);
            if (context_ != EGL_NO_CONTEXT)
                eglDestroyContext(display_, context_);
        }
        LinkResult link(std::uint32_t name, std::string_view vertex,
            std::string_view fragment,
            const std::map<std::string, std::uint32_t, std::less<>>& bindings)
            override
        {
            std::lock_guard lock { mutex_ };
            LinkResult result;
            Binding binding { *this };
            if (!binding) {
                result.log = "cannot bind host GLES context";
                return result;
            }
            erase_bound(name);
            const auto fetch = EglFramebufferFetchSource::prepare(
                fragment, native_framebuffer_fetch_);
            if (!fetch.error.empty()) {
                result.log = fetch.error;
                return result;
            }
            if (!fetch.sampler.empty() && fetch_texture_unit_ < 0) {
                result.log = "host has no spare framebuffer-fetch texture unit";
                return result;
            }
            const auto compile = [&](GLenum type, std::string_view source) {
                const auto shader = glCreateShader(type);
                const auto* bytes = source.data();
                const auto size = static_cast<GLint>(source.size());
                glShaderSource(shader, 1, &bytes, &size);
                glCompileShader(shader);
                GLint success { };
                glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
                if (!success) {
                    GLint length { };
                    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
                    std::string log(
                        static_cast<std::size_t>(std::max(length, 1)), '\0');
                    glGetShaderInfoLog(shader, length, nullptr, log.data());
                    result.log += log;
                    glDeleteShader(shader);
                    return GLuint { 0 };
                }
                return shader;
            };
            const auto vs = compile(GL_VERTEX_SHADER, vertex);
            const auto fs = compile(GL_FRAGMENT_SHADER, fetch.fragment);
            if (!vs || !fs) {
                if (vs)
                    glDeleteShader(vs);
                if (fs)
                    glDeleteShader(fs);
                return result;
            }
            Program program;
            program.object = glCreateProgram();
            glAttachShader(program.object, vs);
            glAttachShader(program.object, fs);
            for (const auto& [attribute, location] : bindings)
                glBindAttribLocation(
                    program.object, location, attribute.c_str());
            glLinkProgram(program.object);
            glDeleteShader(vs);
            glDeleteShader(fs);
            GLint linked { };
            glGetProgramiv(program.object, GL_LINK_STATUS, &linked);
            if (!linked) {
                GLint length { };
                glGetProgramiv(program.object, GL_INFO_LOG_LENGTH, &length);
                result.log.resize(
                    static_cast<std::size_t>(std::max(length, 1)));
                glGetProgramInfoLog(
                    program.object, length, nullptr, result.log.data());
                glDeleteProgram(program.object);
                return result;
            }
            if (!fetch.sampler.empty()) {
                program.fetch_sampler =
                    glGetUniformLocation(program.object, fetch.sampler.c_str());
                program.fetch_inverse_size = glGetUniformLocation(
                    program.object, fetch.inverse_size.c_str());
            }
            GLint maximum { }, active { };
            glGetProgramiv(
                program.object, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &maximum);
            glGetProgramiv(program.object, GL_ACTIVE_ATTRIBUTES, &active);
            std::string identifier(
                static_cast<std::size_t>(std::max(maximum, 1)), '\0');
            for (GLint index = 0; index < active; ++index) {
                GLsizei length { };
                GLint size { };
                GLenum type { };
                glGetActiveAttrib(program.object, static_cast<GLuint>(index),
                    maximum, &length, &size, &type, identifier.data());
                result.active_attributes.push_back(
                    { identifier.substr(0, static_cast<std::size_t>(length)),
                        type, static_cast<std::uint32_t>(size) });
                const auto location =
                    glGetAttribLocation(program.object, identifier.c_str());
                if (location >= 0)
                    result.attributes.emplace(
                        identifier.substr(0, static_cast<std::size_t>(length)),
                        static_cast<std::uint32_t>(location));
            }
            glGetProgramiv(
                program.object, GL_ACTIVE_UNIFORM_MAX_LENGTH, &maximum);
            glGetProgramiv(program.object, GL_ACTIVE_UNIFORMS, &active);
            identifier.resize(static_cast<std::size_t>(std::max(maximum, 1)));
            for (GLint index = 0; index < active; ++index) {
                GLsizei length { };
                GLint size { };
                GLenum type { };
                glGetActiveUniform(program.object, static_cast<GLuint>(index),
                    maximum, &length, &size, &type, identifier.data());
                const auto location =
                    glGetUniformLocation(program.object, identifier.c_str());
                auto key =
                    identifier.substr(0, static_cast<std::size_t>(length));
                // Host-only uniforms must not change the guest program's
                // reflection, locations or upload behavior.
                if (key == fetch.sampler || key == fetch.inverse_size)
                    continue;
                result.active_uniforms.push_back(
                    { key, type, static_cast<std::uint32_t>(size) });
                if (key.ends_with("[0]"))
                    key.resize(key.size() - 3U);
                program.uniforms.emplace(
                    std::move(key), Uniform { location, type });
            }
            programs_.emplace(name, std::move(program));
            result.linked = true;
            return result;
        }
        bool erase(std::uint32_t name) override
        {
            std::lock_guard lock { mutex_ };
            Binding binding { *this };
            if (!binding)
                return false;
            erase_bound(name);
            return glGetError() == GL_NO_ERROR;
        }
        bool contains(std::uint32_t name) const override
        {
            std::lock_guard lock { mutex_ };
            return programs_.contains(name);
        }
        std::optional<std::array<std::int32_t, 3>> precision(
            std::uint32_t shader, std::uint32_t type) override
        {
            std::lock_guard lock { mutex_ };
            Binding binding { *this };
            if (!binding)
                return std::nullopt;
            GLint range[2] { }, bits { };
            while (glGetError() != GL_NO_ERROR) { }
            glGetShaderPrecisionFormat(shader, type, range, &bits);
            if (glGetError() != GL_NO_ERROR)
                return std::nullopt;
            return std::array<std::int32_t, 3> { range[0], range[1], bits };
        }
        std::optional<Limits> limits() override
        {
            std::lock_guard lock { mutex_ };
            Binding binding { *this };
            if (!binding)
                return std::nullopt;
            constexpr std::array<GLenum, 6> parameters {
                GL_MAX_VERTEX_ATTRIBS, GL_MAX_VERTEX_UNIFORM_VECTORS,
                GL_MAX_FRAGMENT_UNIFORM_VECTORS, GL_MAX_VARYING_VECTORS,
                GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS,
                GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS
            };
            std::array<std::uint32_t, parameters.size()> values { };
            while (glGetError() != GL_NO_ERROR) { }
            for (std::size_t index = 0; index < parameters.size(); ++index) {
                GLint value { };
                glGetIntegerv(parameters[index], &value);
                if (value < 0 || glGetError() != GL_NO_ERROR)
                    return std::nullopt;
                values[index] = static_cast<std::uint32_t>(value);
            }
            return Limits { values[0], values[1], values[2], values[3],
                values[4], values[5] };
        }
        bool draw(const DisplayFrame& frame, GlesRenderTargetKey key,
            const GlesProgramDraw& draw, std::uint32_t mode,
            const GlesRasterState& state) override
        {
            return draw_impl(frame, key, draw, mode, state, { });
        }
        GlesProgramTarget::Api program_target_api() const override
        {
            return native_program_target_;
        }
        GlesProgramTarget::Identity program_target_identity() const override
        {
            return { native_program_target_, program_device_ };
        }
        bool reuse_shared_target(const GlesRenderer& renderer,
            const std::shared_ptr<HostSurface>& surface, bool inverted_vertical,
            bool, AttachmentInitMode init) override
        {
            std::lock_guard lock { mutex_ };
            const auto found = targets_.find(surface->key());
            if (found == targets_.end())
                return false;
            const auto& target = found->second;
            const auto dimensions = surface->descriptor();
            return target.usable && target.framebuffer && target.color &&
                   target.width && target.height && target.width == dimensions.width &&
                   target.height == dimensions.height && target.shared_target &&
                   target.inverted_vertical == inverted_vertical &&
                   target.shared_target->input().surface() == surface &&
                   (init == AttachmentInitMode::Clear ||
                       target.shared_target->input().reusable_by(
                           renderer, *surface, gles_executing_work_sequence()));
        }
        bool draw_shared_target(const DisplayFrame& frame,
            GlesRenderTargetKey key, const GlesProgramDraw& draw,
            std::uint32_t mode, const GlesRasterState& state,
            std::shared_ptr<GlesProgramTarget> input) override
        {
            return input->identity() == program_target_identity() &&
                   draw_impl(frame, key, draw, mode, state, std::move(input));
        }
        bool draw_impl(const DisplayFrame& frame, GlesRenderTargetKey key,
            const GlesProgramDraw& draw, std::uint32_t mode,
            const GlesRasterState& state,
            std::shared_ptr<GlesProgramTarget> input)
        {
            if (state.depth.attachment && !state.depth.attachment->synchronize(this))
                return false;
            std::lock_guard lock { mutex_ };
            Binding binding { *this };
            if (!binding)
                return false;
            const auto program = programs_.find(draw.program);
            if (program == programs_.end() || !draw.frozen_uniforms ||
                (!frame.pixels.empty() &&
                    frame.pixels.size() !=
                        static_cast<std::size_t>(frame.width) * frame.height))
                return false;
            while (glGetError() != GL_NO_ERROR) { }
            const bool clear = draw.init == AttachmentInitMode::Clear;
            if (!clear && frame.pixels.empty() && !input && !targets_.contains(key))
                return false;
            if (!frame.width || !frame.height || !reserve_target(key, frame.width, frame.height,
                    state.depth.attachment, draw.stencil_identity))
                return false;
            auto& target = targets_[key];
            const bool replaced = !target.usable || target.width != frame.width ||
                                  target.height != frame.height;
            const bool captured = static_cast<bool>(input);
            // An empty continuation relies on the existing color storage.
            if (replaced && !clear && !captured && frame.pixels.empty())
                return false;
            if (target.shared_target) {
                target.shared_target->input().invalidate_publication();
                if (!replaced && !input && frame.pixels.empty()) {
                    target.usable = false;
                    target.shared_target->acquire();
                    target.usable = true;
                }
            }
            target.inverted_vertical = state.render_target_inverted_vertical;
            target.last_used = ++use_sequence_;
            if (replaced) {
                destroy(target);
                target = { };
                target.last_used = use_sequence_;
                target.width = frame.width;
                target.height = frame.height;
                target.inverted_vertical =
                    state.render_target_inverted_vertical;
                glGenFramebuffers(1, &target.framebuffer);
                glGenTextures(1, &target.color);
                glBindTexture(GL_TEXTURE_2D, target.color);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                if (!input)
                    glTexImage2D(GL_TEXTURE_2D, 0,
                        static_cast<GLint>(texture_format_),
                        static_cast<GLsizei>(frame.width),
                        static_cast<GLsizei>(frame.height), 0, texture_format_,
                        GL_UNSIGNED_BYTE, nullptr);
                glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
            }
            const auto replace_color = [&] {
                glDeleteTextures(1, &target.color);
                glGenTextures(1, &target.color);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, target.color);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
            };
            if (input) {
                target.usable = false;
                // Construction may throw. Never leave the previous import
                // installed as the result of this capture.
                target.shared_target.reset();
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, target.color);
#if defined(__ANDROID__)
                target.shared_target =
                    std::make_unique<EglAndroidProgramTarget>(
                        display_, display_owner_, std::move(input), draw.init);
#elif defined(__linux__)
                // EXT_memory_object textures have immutable storage. A new
                // owned allocation requires a new texture, even at equal size.
                replace_color();
                target.shared_target = std::make_unique<EglFdProgramTarget>(
                    target.color, std::move(input));
#endif
            } else if (!frame.pixels.empty() && target.shared_target) {
                const bool immutable =
                    target.shared_target->immutable_storage();
                target.shared_target.reset();
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, target.color);
                if (immutable)
                    replace_color();
                glTexImage2D(GL_TEXTURE_2D, 0,
                    static_cast<GLint>(texture_format_),
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), 0, texture_format_,
                    GL_UNSIGNED_BYTE, nullptr);
            }
            if (!allocation_succeeded())
                return false;
            auto* planes = attachment(state.depth.attachment, draw.stencil_identity,
                frame.width, frame.height);
            if ((state.depth.attachment || draw.stencil_identity) && !planes)
                return false;
            auto* depth = state.depth.attachment ? planes : nullptr;
            // Stencil is clear-only in the guest. With no packed format
            // its history remains authoritative alongside a D16-only pass.
            auto* stencil = draw.stencil_identity && (!depth || planes->packed) ? planes : nullptr;
            glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
            // Leave no hidden FBO references pinning retired storage.
            struct Detach {
                bool depth, stencil;
                ~Detach()
                {
                    if (depth)
                        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
                    if (stencil)
                        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
                }
            } detach { depth != nullptr, stencil != nullptr };
            if (depth)
                attach_plane(GL_DEPTH_ATTACHMENT, *depth);
            if (stencil)
                attach_plane(GL_STENCIL_ATTACHMENT, *stencil);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
                GL_FRAMEBUFFER_COMPLETE)
                return false;
            target.usable = true;
            if (replaced || captured) {
                GLint read_format { }, read_type { };
                glGetIntegerv(
                    GL_IMPLEMENTATION_COLOR_READ_FORMAT, &read_format);
                glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &read_type);
                target.native_argb_readback =
                    std::endian::native == std::endian::little &&
                    read_format == GL_BGRA_EXT && read_type == GL_UNSIGNED_BYTE;
            }
            if (!frame.pixels.empty()) {
                const auto* pixels =
                    upload_pixels(frame.pixels, rgba_, frame.width,
                        frame.height, !state.render_target_inverted_vertical);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, target.color);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), texture_format_,
                    GL_UNSIGNED_BYTE, pixels);
            }
            if (clear) {
                // The draw may have different tests and masks from glClear.
                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                const auto channel = [argb = draw.clear.argb](unsigned shift) {
                    return static_cast<float>((argb >> shift) & 255U) / 255.0F;
                };
                glClearColor(channel(16), channel(8), channel(0), channel(24));
                glClear(GL_COLOR_BUFFER_BIT);
                if (glGetError() != GL_NO_ERROR)
                    return false;
                performance_counters().record_gles_sync(PerfGlesSync::ClearElidedExport);
                // A texture consumer may request initialization alone.
                if (!draw.vertex_count) {
                    target.dirty = true;
                    return true;
                }
            }
            // Clear records belong to the attached storage. Replacing or
            // evicting color storage must not consume their history.
            const auto set_box = [](const auto& box) {
                set_enabled(GL_SCISSOR_TEST, box.has_value());
                if (box)
                    glScissor((*box)[0], (*box)[1], (*box)[2], (*box)[3]);
            };
            if (depth && !depth->depth_initialized) {
                glDisable(GL_SCISSOR_TEST);
                glDepthMask(GL_TRUE);
                const auto& image = state.depth.attachment->snapshot;
                if (image) {
                    restore_depth(*image, frame.width, frame.height);
                    depth->depth_generation = image->generation;
                    depth->rasterized = true;
                } else {
                    glClearDepthf(1.F);
                    glClear(GL_DEPTH_BUFFER_BIT);
                }
                if (!allocation_succeeded())
                    return false;
                depth->depth_initialized = true;
            }
            if (depth && state.depth.clears) {
                bool reset = false;
                state.depth.clears->replay(depth->depth_generation, [&](const auto& record) {
                    reset |= !record.scissor;
                    set_box(record.scissor);
                    glDepthMask(GL_TRUE);
                    glClearDepthf(record.value);
                    glClear(GL_DEPTH_BUFFER_BIT);
                });
                if (glGetError() != GL_NO_ERROR)
                    return false;
                depth->depth_generation = state.depth.clears->back().generation;
                if (reset) {
                    depth->rasterized = depth->modified = false;
                    auto& plane = *state.depth.attachment;
                    plane.publish({});
                    plane.writer.reset();
                    plane.revision = depth->revision = 0;
                }
            }
            if (stencil && !stencil->stencil_initialized) {
                glDisable(GL_SCISSOR_TEST);
                glStencilMask(255U);
                glClearStencil(0);
                glClear(GL_STENCIL_BUFFER_BIT);
                if (glGetError() != GL_NO_ERROR)
                    return false;
                stencil->stencil_initialized = true;
            }
            if (stencil && draw.stencil_clears) {
                draw.stencil_clears->replay(stencil->stencil_generation, [&](const auto& record) {
                    set_box(record.scissor);
                    glStencilMask(record.mask);
                    glClearStencil(static_cast<GLint>(record.value));
                    glClear(GL_STENCIL_BUFFER_BIT);
                });
                if (glGetError() != GL_NO_ERROR)
                    return false;
                stencil->stencil_generation = draw.stencil_clears->back().generation;
            }
            glUseProgram(program->second.object);
            glViewport(state.viewport_x, state.viewport_y,
                static_cast<GLsizei>(state.viewport_width),
                static_cast<GLsizei>(state.viewport_height));
            set_enabled(GL_SCISSOR_TEST, state.scissor_enabled);
            glScissor(state.scissor_box[0], state.scissor_box[1],
                state.scissor_box[2], state.scissor_box[3]);
            set_enabled(GL_BLEND, state.blend_enabled);
            const auto alpha = state.blend_alpha.value_or(
                std::array { state.blend_source, state.blend_destination });
            glBlendFuncSeparate(state.blend_source, state.blend_destination,
                alpha[0], alpha[1]);
            set_enabled(GL_POLYGON_OFFSET_FILL,
                state.polygon_factor != 0 || state.polygon_units != 0);
            glPolygonOffset(state.polygon_factor, state.polygon_units);
            glBlendEquationSeparate(
                state.blend_equation_rgb, state.blend_equation_alpha);
            set_enabled(GL_CULL_FACE, state.cull_enabled);
            glCullFace(state.cull_mode);
            glFrontFace(state.front_face);
            glColorMask(state.color_mask[0], state.color_mask[1],
                state.color_mask[2], state.color_mask[3]);
            glDepthRangef(state.depth.range_near, state.depth.range_far);
            glDepthMask(depth && draw.depth_write);
            glDepthFunc(draw.depth_function);
            set_enabled(GL_DEPTH_TEST, depth && draw.depth_test);
            if (!draw.uniform_revision || program->second.uniform_revision != draw.uniform_revision) {
                program->second.uniform_revision = 0;
                for (const auto& [location, uniform] : *draw.frozen_uniforms) {
                    static_cast<void>(location);
                    const auto active = program->second.uniforms.find(uniform.name);
                    if (active != program->second.uniforms.end())
                        upload_uniform(active->second, uniform);
                }
            }
            for (std::size_t unit = 0; unit < draw.textures.size(); ++unit) {
                constexpr auto units =
                    gles_abi::programmable_texture_unit_count;
                if (!draw.samplers.test(unit))
                    continue;
                const bool cube = unit >= units;
                const GLenum texture_target =
                    cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
                glActiveTexture(
                    GL_TEXTURE0 + static_cast<GLenum>(unit % units));
                const auto sample = std::ranges::find(draw.resident_samples, unit,
                    &GlesProgramDraw::ResidentSample::unit);
                if (sample != draw.resident_samples.end()) {
                    // Both draws execute on this GL context in FIFO order.
                    // Binding a different FBO orders the earlier color writes
                    // before these texture fetches. No cross-API fence is needed.
                    const auto source = targets_.find(sample->key);
                    if (cube || sample->key == key || source == targets_.end() ||
                        !source->second.usable || !source->second.dirty || !source->second.inverted_vertical)
                        return false;
                    source->second.last_used = ++use_sequence_;
                    glBindTexture(GL_TEXTURE_2D, source->second.color);
                    const auto& sampler = sample->sampler;
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        static_cast<GLint>(sampler.min_filter));
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                        static_cast<GLint>(sampler.mag_filter));
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                        static_cast<GLint>(sampler.wrap_s));
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                        static_cast<GLint>(sampler.wrap_t));
                    performance_counters().record_gles_sync(PerfGlesSync::ResidentSample);
                    continue;
                }
                const auto* texture =
                    state.resources
                        ? state.resources->texture(draw.textures[unit])
                        : nullptr;
                if (!texture) {
                    glBindTexture(texture_target, 0);
                    continue;
                }
                if (!textures_.contains(texture->name))
                    trim_caches(1);
                auto& host = textures_[texture->name];
                host.last_used = use_sequence_;
                if (!host.object)
                    glGenTextures(1, &host.object);
                glBindTexture(texture_target, host.object);
                for (const auto& [level, image] : texture->levels) {
                    if (image.pixels().size() !=
                        static_cast<std::size_t>(image.width) * image.height)
                        return false;
                    const auto previous = host.revisions.find(level);
                    if (previous != host.revisions.end() &&
                        previous->second == image.revision)
                        continue;
                    const auto* pixels = upload_pixels(image.pixels(),
                        texture_rgba_, image.width, image.height, false);
                    const auto face =
                        cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X +
                                   level / gles_abi::cube_face_stride
                             : GL_TEXTURE_2D;
                    const auto mip =
                        cube ? level % gles_abi::cube_face_stride : level;
                    glTexImage2D(face, static_cast<GLint>(mip),
                        static_cast<GLint>(texture_format_),
                        static_cast<GLsizei>(image.width),
                        static_cast<GLsizei>(image.height), 0, texture_format_,
                        GL_UNSIGNED_BYTE, pixels);
                    if (const auto error = glGetError(); error != GL_NO_ERROR) {
                        glDeleteTextures(1, &host.object);
                        textures_.erase(texture->name);
                        if (error == GL_OUT_OF_MEMORY)
                            throw std::bad_alloc {};
                        return false;
                    }
                    host.revisions[level] = image.revision;
                    host.sizes[level] =
                        image.pixels().size() * sizeof(std::uint32_t);
                }
                for (const auto parameter :
                    { GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER,
                        GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T }) {
                    const auto value = texture->parameters.find(
                        static_cast<std::uint32_t>(parameter));
                    if (value != texture->parameters.end())
                        glTexParameteri(texture_target, static_cast<GLenum>(parameter),
                            static_cast<GLint>(value->second));
                }
            }
            attributes_.clear();
            std::size_t packed_size = 0;
            for (const auto& attribute : draw.attributes) {
                const auto size = attribute.buffer.empty()
                    ? attribute.client.size() : attribute.buffer.size();
                packed_size += (size + 3U) & ~std::size_t { 3U };
            }
            attributes_.reserve(packed_size);
            for (const auto& attribute : draw.attributes) {
                const auto bytes =
                    attribute.buffer.empty()
                        ? std::span<const std::byte> { attribute.client }
                        : attribute.buffer;
                attributes_.insert(
                    attributes_.end(), bytes.begin(), bytes.end());
                attributes_.resize(
                    (attributes_.size() + 3U) & ~std::size_t { 3U });
            }
            glBindBuffer(GL_ARRAY_BUFFER, attribute_buffer_);
            glBufferData(GL_ARRAY_BUFFER,
                static_cast<GLsizeiptr>(attributes_.size()), attributes_.data(),
                GL_STREAM_DRAW);
            for (GLuint index = 0; index < gles_abi::maximum_vertex_attributes;
                ++index)
                glDisableVertexAttribArray(index);
            std::size_t offset { };
            for (const auto& attribute : draw.attributes) {
                if (attribute.location >= gles_abi::maximum_vertex_attributes)
                    return false;
                if (!attribute.size) {
                    glVertexAttrib4fv(
                        attribute.location, attribute.value.data());
                    continue;
                }
                const auto bytes =
                    attribute.buffer.empty()
                        ? std::span<const std::byte> { attribute.client }
                        : attribute.buffer;
                glEnableVertexAttribArray(attribute.location);
                glVertexAttribPointer(attribute.location,
                    static_cast<GLint>(attribute.size), attribute.type,
                    attribute.normalized ? GL_TRUE : GL_FALSE,
                    static_cast<GLsizei>(attribute.stride),
                    reinterpret_cast<const void*>(offset));
                offset = (offset + bytes.size() + 3U) & ~std::size_t { 3U };
            }
            if (program->second.fetch_sampler >= 0) {
                glUniform1i(program->second.fetch_sampler, fetch_texture_unit_);
                glUniform2f(program->second.fetch_inverse_size,
                    1.0F / static_cast<float>(frame.width),
                    1.0F / static_cast<float>(frame.height));
                if (!target.fetch.draw(mode, draw.vertex_count,
                        { draw.indices.data(), draw.indices.size() },
                        index_buffer_, static_cast<GLuint>(fetch_texture_unit_),
                        frame.width, frame.height, state.scissor_enabled,
                        state.scissor_box, uint_indices_))
                    return false;
            } else if (draw.indices.empty()) {
                glDrawArrays(mode, 0, static_cast<GLsizei>(draw.vertex_count));
            } else {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, index_buffer_);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                    static_cast<GLsizeiptr>(
                        draw.indices.size() * sizeof(draw.indices.front())),
                    draw.indices.data(), GL_STREAM_DRAW);
                glDrawElements(mode, static_cast<GLsizei>(draw.indices.size()),
                    GL_UNSIGNED_SHORT, nullptr);
            }
            if (!allocation_succeeded())
                return false;
            if (depth && draw.depth_test && draw.depth_write && draw.depth_function != GL_NEVER) {
                depth->rasterized = depth->modified = true;
                depth->revision = state.depth.attachment->written(depth->writer);
            }
            // An oversized depth plane cannot outlive its transient color.
            if (planes && std::uint64_t { frame.width } * frame.height * 4U > gles_target_budget) {
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
                detach.depth = detach.stencil = false;
                if (!spill(*planes))
                    return false;
                destroy(*planes);
                const auto identity = state.depth.attachment ? state.depth.attachment : draw.stencil_identity;
                attachments_.erase(attachments_.find(identity));
            }
            // Drivers without release control previously submitted every
            // call. Keep their GPU fed without detaching the worker context.
            if (dedicated_thread_ && flush_on_release_ &&
                ++draws_since_flush_ == maximum_draws_per_submission) {
                glFlush();
                draws_since_flush_ = 0;
            }
            program->second.uniform_revision = draw.uniform_revision;
            target.dirty = true;
            trim_caches();
            return true;
        }
        void acknowledge_target(GlesRenderTargetKey key) override
        {
            std::lock_guard lock { mutex_ };
            if (const auto found = targets_.find(key); found != targets_.end())
                found->second.dirty = false;
        }
        void discard_target(GlesRenderTargetKey key) override
        {
            std::lock_guard lock { mutex_ };
            const auto found = targets_.find(key);
            if (found == targets_.end())
                return;
            auto& target = found->second;
            // Even when EGL cannot be bound, forbid reuse and force a
            // complete rebuild when this context becomes available again.
            if (target.shared_target)
                target.shared_target->input().invalidate_publication();
            target.usable = false;
            target.dirty = false;
            Binding binding { *this };
            if (binding) {
                destroy(target);
                targets_.erase(found);
            }
        }
        bool readback(DisplayFrame& frame, GlesRenderTargetKey key) override
        {
            std::lock_guard lock { mutex_ };
            Binding binding { *this };
            if (!binding)
                return false;
            const auto found = targets_.find(key);
            if (found == targets_.end() || !found->second.usable || !found->second.width)
                return false;
            draws_since_flush_ = 0;
            auto& target = found->second;
            // A CPU readback stays pinned until the core commits its pixels.
            // A cancelled observer can therefore repeat the same readback.
            frame.width = target.width;
            frame.height = target.height;
            if (target.shared_target) {
                if (!target.shared_target->publish(frame))
                    return false;
                target.shared_target->input().published();
                target.dirty = false;
                return true;
            }
            frame.pixels.resize(
                static_cast<std::size_t>(frame.width) * frame.height);
            glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
            if (target.native_argb_readback) {
                glReadPixels(0, 0, static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), GL_BGRA_EXT,
                    GL_UNSIGNED_BYTE, frame.pixels.data());
                if (glGetError() != GL_NO_ERROR)
                    return false;
                if (!target.inverted_vertical) {
                    const auto pixels = std::span { frame.pixels };
                    for (std::uint32_t y = 0; y < frame.height / 2U; ++y) {
                        auto row = pixels.subspan(
                            static_cast<std::size_t>(y) * frame.width,
                            frame.width);
                        auto opposite = pixels.subspan(
                            static_cast<std::size_t>(frame.height - 1U - y) *
                                frame.width,
                            frame.width);
                        std::swap_ranges(
                            row.begin(), row.end(), opposite.begin());
                    }
                }
                return true;
            }
            rgba_.resize(frame.pixels.size() * 4U);
            glReadPixels(0, 0, static_cast<GLsizei>(frame.width),
                static_cast<GLsizei>(frame.height), GL_RGBA, GL_UNSIGNED_BYTE,
                rgba_.data());
            if (glGetError() != GL_NO_ERROR)
                return false;
            for (std::uint32_t y = 0; y < frame.height; ++y) {
                const auto source_y =
                    target.inverted_vertical ? y : frame.height - 1U - y;
                for (std::uint32_t x = 0; x < frame.width; ++x) {
                    const auto offset_bytes =
                        (static_cast<std::size_t>(source_y) * frame.width + x) *
                        4U;
                    frame
                        .pixels[static_cast<std::size_t>(y) * frame.width + x] =
                        (static_cast<std::uint32_t>(rgba_[offset_bytes + 3U])
                            << 24U) |
                        (static_cast<std::uint32_t>(rgba_[offset_bytes])
                            << 16U) |
                        (static_cast<std::uint32_t>(rgba_[offset_bytes + 1U])
                            << 8U) |
                        rgba_[offset_bytes + 2U];
                }
            }
            return true;
        }
        std::string_view name() const override { return name_; }
        void use_dedicated_thread() override { dedicated_thread_ = true; }
        bool flush() override
        {
            std::lock_guard lock { mutex_ };
            Binding binding { *this };
            if (!binding)
                return false;
            glFlush();
            draws_since_flush_ = 0;
            return glGetError() == GL_NO_ERROR;
        }

    private:
        static void attach_plane(GLenum point, const Attachment& storage)
        {
            if (storage.texture)
                glFramebufferTexture2D(GL_FRAMEBUFFER, point, GL_TEXTURE_2D, storage.object, 0);
            else
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, point, GL_RENDERBUFFER, storage.object);
        }

        // Verify the exact combination used by real passes. Some ES2
        // implementations expose the two extensions but cannot combine them.
        static bool probe_depth(bool texture)
        {
            GLuint framebuffer {}, color {};
            glGenFramebuffers(1, &framebuffer);
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
            glGenRenderbuffers(1, &color);
            glBindRenderbuffer(GL_RENDERBUFFER, color);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, 1, 1);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
            Attachment test;
            test.width = test.height = 1;
            test.texture = texture;
            test.packed = true;
            allocate_depth(test, nullptr);
            attach_plane(GL_DEPTH_ATTACHMENT, test);
            attach_plane(GL_STENCIL_ATTACHMENT, test);
            const auto status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            // Some drivers expose D24S8 but compare at higher precision.
            // Rasterized 1/4 must equal its nearest restored D24 code or
            // spilling to a 24-bit snapshot would change GL_EQUAL results.
            GLuint pass {};
            if (status == GL_FRAMEBUFFER_COMPLETE) {
                if (const auto program = create_depth_program(false)) {
                    glUseProgram(program);
                    glViewport(0, 0, 1, 1);
                    glClearDepthf(4194304.F / 16777215.F);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    glEnable(GL_DEPTH_TEST);
                    glDepthFunc(GL_EQUAL);
                    glVertexAttrib3f(0, 0.F, 0.F, -0.5F);
                    glDrawArrays(GL_POINTS, 0, 1);
                    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pass);
                    glDisable(GL_DEPTH_TEST);
                    glDepthFunc(GL_LESS);
                    glClearDepthf(1.F);
                    glVertexAttrib3f(0, 0.F, 0.F, 0.F);
                    glUseProgram(0);
                    glDeleteProgram(program);
                }
                if (!texture) {
                    GLuint value {};
                    glReadPixels(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &value);
                }
            }
            glDeleteFramebuffers(1, &framebuffer);
            glDeleteRenderbuffers(1, &color);
            destroy(test);
            const auto error = glGetError();
            while (glGetError() != GL_NO_ERROR) {}
            return pass == 0xffffffffU && error == GL_NO_ERROR;
        }

        static void destroy(const Attachment& storage)
        {
            if (storage.texture)
                glDeleteTextures(1, &storage.object);
            else
                glDeleteRenderbuffers(1, &storage.object);
        }
        static bool allocation_succeeded()
        {
            const auto error = glGetError();
            if (error == GL_OUT_OF_MEMORY)
                throw std::bad_alloc {};
            return error == GL_NO_ERROR;
        }

        static GLuint create_depth_program(bool texture)
        {
            // Texture spills encode 24 bits in RGB. Renderbuffer spills
            // only need a pass/fail bit from the fixed-function depth test.
            const auto program = glCreateProgram();
            const auto attach = [program](GLenum type, const char* source) {
                const auto shader = glCreateShader(type);
                glShaderSource(shader, 1, &source, nullptr);
                glCompileShader(shader);
                glAttachShader(program, shader);
                glDeleteShader(shader);
            };
            attach(GL_VERTEX_SHADER, R"(
                attribute vec3 pos;
                void main() { gl_Position = vec4(pos, 1.); gl_PointSize = 1.; }
            )");
            attach(GL_FRAGMENT_SHADER, texture ? R"(
                precision highp float;
                uniform highp sampler2D image;
                uniform vec3 scale;
                void main() {
                    vec2 uv = (gl_FragCoord.xy + vec2(0., scale.z)) * scale.xy;
                    float d = texture2D(image, uv).r * 16777215.;
                    d = floor(d) + step(0.5, fract(d));
                    gl_FragColor = vec4(floor(d / 65536.), mod(floor(d / 256.), 256.),
                                        mod(d, 256.), 0.) / 255.;
                }
            )" : "void main() { gl_FragColor = vec4(1.); }");
            glBindAttribLocation(program, 0, "pos");
            glLinkProgram(program);
            GLint linked {};
            glGetProgramiv(program, GL_LINK_STATUS, &linked);
            if (!linked) {
                glDeleteProgram(program);
                return 0;
            }
            return program;
        }

        // Core ES2 has no depth readback or renderbuffer sampling API.
        // Recover UNORM bits by comparing one point per pixel against the
        // untouched attachment. Limit CPU scratch to one strip at a time.
        bool read_renderbuffer(const Attachment& storage, GlesDepthStorage::Snapshot& image)
        {
            const auto width = static_cast<GLsizei>(storage.width);
            const auto height = static_cast<GLsizei>(storage.height);
            attach_plane(GL_DEPTH_ATTACHMENT, storage);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                return false;
            glViewport(0, 0, width, height);
            glDepthRangef(0.F, 1.F);
            glDepthFunc(GL_LEQUAL);
            glDepthMask(GL_FALSE);
            glEnable(GL_DEPTH_TEST);
            glEnable(GL_SCISSOR_TEST);
            glClearColor(0.F, 0.F, 0.F, 0.F);
            constexpr unsigned maximum = 0xffffU;
            const auto rows = std::min(height, 64);
            const auto capacity = static_cast<std::size_t>(rows) * storage.width;
            std::vector<std::array<GLfloat, 3>> points(capacity);
            std::vector<std::uint32_t> passed(capacity);
            for (GLsizei row = 0; row < height; row += rows) {
                const auto count = std::min(rows, height - row);
                const auto size = static_cast<std::size_t>(count) * storage.width;
                auto* pixels = image.pixels.data() + static_cast<std::size_t>(row) * storage.width;
                glScissor(0, row, width, count);
                for (std::size_t i = 0; i < size; ++i) {
                    points[i][0] = static_cast<float>((2. * double(i % storage.width) + 1.) / width - 1.);
                    points[i][1] = static_cast<float>((2. * (row + double(i / storage.width)) + 1.) / height - 1.);
                }
                for (auto bit = (maximum + 1U) >> 1U; bit; bit >>= 1U) {
                    for (std::size_t i = 0; i < size; ++i)
                        points[i][2] = static_cast<float>(2. * (pixels[i] | bit) / maximum - 1.);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(size * sizeof(points[0])),
                        points.data(), GL_STREAM_DRAW);
                    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
                    glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(size));
                    glReadPixels(0, row, width, count, GL_RGBA, GL_UNSIGNED_BYTE, passed.data());
                    if (!allocation_succeeded())
                        return false;
                    for (std::size_t i = 0; i < size; ++i)
                        if (passed[i])
                            pixels[i] |= bit;
                }
            }
            for (auto& pixel : image.pixels)
                pixel *= 65537U;
            return true;
        }

        bool spill(Attachment& storage)
        {
            const auto owner = storage.depth.lock();
            if (!owner || !storage.modified || owner->revision != storage.revision ||
                owner->writer.lock() != storage.writer)
                return true;
            auto image = std::make_shared<GlesDepthStorage::Snapshot>(
                static_cast<std::size_t>(storage.width) * storage.height);
            image->generation = storage.depth_generation;
            const auto width = static_cast<GLsizei>(storage.width);
            const auto height = static_cast<GLsizei>(storage.height);
            struct Transfer {
                GLuint framebuffer {}, color {};
                ~Transfer()
                {
                    glDeleteFramebuffers(1, &framebuffer);
                    glDeleteTextures(1, &color);
                }
            } transfer;
            glGenFramebuffers(1, &transfer.framebuffer);
            glBindFramebuffer(GL_FRAMEBUFFER, transfer.framebuffer);
            if (read_depth_) {
                attach_plane(GL_DEPTH_ATTACHMENT, storage);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                    glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT,
                        image->pixels.data());
                    if (allocation_succeeded()) {
                        owner->publish(std::move(image));
                        storage.modified = false;
                        return true;
                    }
                }
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            }
            if ((storage.packed && !storage.texture) || (storage.texture && !highp_depth_))
                return false;
            if (!depth_copy_)
                depth_copy_ = create_depth_program(storage.texture);
            if (!depth_copy_)
                return false;
            const auto rows = storage.texture ? std::min(height, 32) : height;
            glActiveTexture(GL_TEXTURE0);
            glGenTextures(1, &transfer.color);
            glBindTexture(GL_TEXTURE_2D, transfer.color);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, transfer.color, 0);
            if (!allocation_succeeded() || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                return false;
            glUseProgram(depth_copy_);
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_CULL_FACE);
            glDisable(GL_BLEND);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glBindBuffer(GL_ARRAY_BUFFER, attribute_buffer_);
            for (GLuint i = 1; i < gles_abi::maximum_vertex_attributes; ++i)
                glDisableVertexAttribArray(i);
            glEnableVertexAttribArray(0);
            if (!storage.texture) {
                if (!read_renderbuffer(storage, *image))
                    return false;
                owner->publish(std::move(image));
                storage.modified = false;
                return true;
            }
            glBindTexture(GL_TEXTURE_2D, storage.object);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_DITHER);
            constexpr GLfloat triangle[] { -1, -1, 3, -1, -1, 3 };
            glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle, GL_STREAM_DRAW);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
            const auto scale = glGetUniformLocation(depth_copy_, "scale");
            for (GLsizei row = 0; row < height; row += rows) {
                const auto count = std::min(rows, height - row);
                glViewport(0, 0, width, count);
                glUniform3f(scale, 1.F / static_cast<float>(width), 1.F / static_cast<float>(height),
                    static_cast<float>(row));
                glDrawArrays(GL_TRIANGLES, 0, 3);
                glReadPixels(0, 0, width, count, GL_RGBA, GL_UNSIGNED_BYTE,
                    image->pixels.data() + static_cast<std::size_t>(row) * storage.width);
            }
            glEnable(GL_DITHER);
            if (!allocation_succeeded())
                return false;
            for (auto& value : image->pixels) {
                const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
                value = (std::uint32_t { bytes[0] } << 24U) |
                        (std::uint32_t { bytes[1] } << 16U) |
                        (std::uint32_t { bytes[2] } << 8U) | bytes[0];
            }
            owner->publish(std::move(image));
            storage.modified = false;
            return true;
        }

        // ES2 renderbuffers have no upload API. Restore equal runs with
        // scissored clears in guest coordinates, without a color readback.
        static void restore_depth(const GlesDepthStorage::Snapshot& image,
            std::uint32_t width, std::uint32_t height)
        {
            glEnable(GL_SCISSOR_TEST);
            for (std::uint32_t y = 0; y < height; ++y) {
                const auto base = static_cast<std::size_t>(y) * width;
                for (std::uint32_t x = 0; x < width;) {
                    auto end = x + 1U;
                    while (end < width && image.pixels[base + end] == image.pixels[base + x])
                        ++end;
                    glScissor(static_cast<GLint>(x), static_cast<GLint>(y),
                        static_cast<GLsizei>(end - x), 1);
                    glClearDepthf(image.value(base + x));
                    glClear(GL_DEPTH_BUFFER_BIT);
                    x = end;
                }
            }
        }

        static void allocate_depth(Attachment& storage, const std::uint32_t* pixels)
        {
            const auto width = static_cast<GLsizei>(storage.width);
            const auto height = static_cast<GLsizei>(storage.height);
            if (!storage.texture) {
                glGenRenderbuffers(1, &storage.object);
                glBindRenderbuffer(GL_RENDERBUFFER, storage.object);
                glRenderbufferStorage(GL_RENDERBUFFER,
                    storage.packed ? GL_DEPTH24_STENCIL8_OES : GL_DEPTH_COMPONENT16, width, height);
                return;
            }
            glGenTextures(1, &storage.object);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, storage.object);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_STENCIL_OES, width, height, 0,
                GL_DEPTH_STENCIL_OES, GL_UNSIGNED_INT_24_8_OES, pixels);
        }

        Attachment* attachment(const std::shared_ptr<GlesDepthStorage>& depth,
            const std::shared_ptr<const void>& stencil, std::uint32_t width, std::uint32_t height)
        {
            const std::shared_ptr<const void> identity = depth ? depth : stencil;
            if (!identity)
                return nullptr;
            auto [it, inserted] = attachments_.try_emplace(identity);
            auto& storage = it->second;
            // The format is fixed for the lifetime of the depth incarnation.
            // Stencil attachment changes only change the framebuffer bindings.
            if (!inserted && (bool(storage.writer) != bool(depth) ||
                    (depth && storage.revision != depth->revision))) {
                if (!spill(storage))
                    return nullptr;
                destroy(storage);
                storage = {};
            }
            if (!storage.object) {
                storage.width = width;
                storage.height = height;
                storage.depth = depth;
                storage.texture = depth && depth_texture_;
                storage.packed = depth && packed_depth_;
                try {
                    if (depth) {
                        storage.writer = std::make_shared<GlesDepthStorage::Writer>();
                        storage.writer->backend = this;
                        storage.writer->save = [this, weak = storage.depth] {
                            std::lock_guard lock { mutex_ };
                            Binding binding { *this };
                            const auto found = attachments_.find(weak);
                            return binding && found != attachments_.end() && spill(found->second);
                        };
                        storage.revision = depth->revision;
                        const auto& image = depth->snapshot;
                        const bool upload = storage.texture && es3_ && image && !image->floating;
                        allocate_depth(storage, upload ? image->pixels.data() : nullptr);
                        if (upload) {
                            storage.depth_generation = image->generation;
                            storage.depth_initialized = storage.rasterized = true;
                        }
                    } else {
                        glGenRenderbuffers(1, &storage.object);
                        glBindRenderbuffer(GL_RENDERBUFFER, storage.object);
                        glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8,
                            static_cast<GLsizei>(width), static_cast<GLsizei>(height));
                    }
                    if (!allocation_succeeded() || !storage.object) {
                        destroy(storage);
                        attachments_.erase(it);
                        return nullptr;
                    }
                } catch (...) {
                    destroy(storage);
                    attachments_.erase(it);
                    throw;
                }
            }
            // Guest stencil has only clear writers. Rebuild it from the
            // selected stencil incarnation whenever the depth partner changes.
            if (stencil && storage.stencil.lock() != stencil) {
                storage.stencil = stencil;
                storage.stencil_generation = 0;
                storage.stencil_initialized = false;
            }
            storage.last_used = ++use_sequence_;
            return &storage;
        }
        static std::uint64_t color_bytes(std::uint32_t width, std::uint32_t height)
        {
            // RGBA8 plus the optional framebuffer-fetch copy.
            return std::uint64_t { width } * height * 8U;
        }
        bool reserve_target(GlesRenderTargetKey key, std::uint32_t width,
            std::uint32_t height, const std::shared_ptr<const void>& depth,
            const std::shared_ptr<const void>& stencil)
        {
            const auto& active = depth ? depth : stencil;
            const auto plane_bytes = [](const Attachment& storage) {
                return std::uint64_t { storage.width } * storage.height * 4U;
            };
            // Match frontend admission: at most one 4-byte plane allocation
            // for this draw, even with two different guest renderbuffers.
            auto bytes = color_bytes(width, height) +
                (active ? std::uint64_t { width } * height * 4U : 0U);
            std::erase_if(attachments_, [&](const auto& entry) {
                if (entry.first.expired()) {
                    destroy(entry.second);
                    return true;
                }
                if (entry.first.lock() != active)
                    bytes += plane_bytes(entry.second);
                return false;
            });
            const auto added = std::size_t(active && !attachments_.contains(active));
            std::size_t count = 1;
            for (const auto& [other, target] : targets_) {
                if (other == key)
                    continue;
                ++count;
                bytes += color_bytes(target.width, target.height);
            }
            // A single transient may exceed the pool but cannot bring any
            // inactive storage with it.
            const auto limit = gles_target_bytes(width, height) > gles_target_budget
                ? color_bytes(width, height) + (active ? std::uint64_t { width } * height * 4U : 0U)
                : gles_target_budget;
            while (count > gles_target_count || attachments_.size() + added > gles_target_count ||
                   bytes > limit) {
                auto oldest = targets_.end();
                for (auto it = targets_.begin(); it != targets_.end(); ++it) {
                    if (it->first != key && !it->second.dirty &&
                        (oldest == targets_.end() ||
                            it->second.last_used < oldest->second.last_used))
                        oldest = it;
                }
                auto plane = attachments_.end();
                for (auto it = attachments_.begin(); it != attachments_.end(); ++it) {
                    const auto rank = [](const Attachment& a) {
                        return std::tuple { a.modified, a.rasterized, a.last_used };
                    };
                    if (it->first.lock() != active &&
                        (plane == attachments_.end() || rank(it->second) < rank(plane->second)))
                        plane = it;
                }
                if (plane != attachments_.end() && count <= gles_target_count &&
                    (attachments_.size() + added > gles_target_count ||
                        oldest == targets_.end() || !plane->second.modified)) {
                    if (!spill(plane->second))
                        return false;
                    bytes -= plane_bytes(plane->second);
                    destroy(plane->second);
                    attachments_.erase(plane);
                    continue;
                }
                if (oldest == targets_.end())
                    return false;
                bytes -= color_bytes(oldest->second.width, oldest->second.height);
                --count;
                destroy(oldest->second);
                targets_.erase(oldest);
            }
            return true;
        }
        void trim_caches(std::size_t incoming = 0)
        {
            constexpr std::size_t object_limit = 256;
            constexpr std::size_t texture_budget = 64U * 1024U * 1024U;
            std::size_t bytes { };
            for (const auto& [name, texture] : textures_) {
                static_cast<void>(name);
                for (const auto& [level, size] : texture.sizes) {
                    static_cast<void>(level);
                    bytes += size;
                }
            }
            while ((bytes > texture_budget || textures_.size() + incoming > object_limit) &&
                textures_.size() > 1U) {
                const auto oldest = std::min_element(textures_.begin(),
                    textures_.end(), [](const auto& a, const auto& b) {
                        return a.second.last_used < b.second.last_used;
                    });
                for (const auto& [level, size] : oldest->second.sizes) {
                    static_cast<void>(level);
                    bytes -= size;
                }
                glDeleteTextures(1, &oldest->second.object);
                textures_.erase(oldest);
            }
        }
        static void set_enabled(GLenum capability, bool enabled)
        {
            if (enabled)
                glEnable(capability);
            else
                glDisable(capability);
        }
        static void destroy(Target& target)
        {
            target.fetch.release();
            if (target.framebuffer)
                glDeleteFramebuffers(1, &target.framebuffer);
            if (target.color)
                glDeleteTextures(1, &target.color);
            target.shared_target.reset();
        }
        void erase_bound(std::uint32_t name)
        {
            const auto found = programs_.find(name);
            if (found != programs_.end()) {
                glDeleteProgram(found->second.object);
                programs_.erase(found);
            }
        }
        const void* upload_pixels(std::span<const std::uint32_t> pixels,
            std::vector<std::uint8_t>& output, std::uint32_t width,
            std::uint32_t height, bool flip) const
        {
            if (texture_format_ == GL_BGRA_EXT && !flip)
                return pixels.data();
            output.resize(pixels.size_bytes());
            if (texture_format_ == GL_BGRA_EXT) {
                const auto row_bytes = static_cast<std::size_t>(width) * 4U;
                for (std::uint32_t y = 0; y < height; ++y)
                    std::memcpy(
                        output.data() + static_cast<std::size_t>(y) * row_bytes,
                        pixels.data() +
                            static_cast<std::size_t>(height - 1U - y) * width,
                        row_bytes);
            } else {
                convert(pixels, output, width, height, flip);
            }
            return output.data();
        }
        static void convert(std::span<const std::uint32_t> pixels,
            std::vector<std::uint8_t>& output, std::uint32_t width,
            std::uint32_t height, bool flip)
        {
            for (std::uint32_t y = 0; y < height; ++y) {
                const auto row = flip ? height - 1U - y : y;
                for (std::uint32_t x = 0; x < width; ++x) {
                    const auto pixel =
                        pixels[static_cast<std::size_t>(row) * width + x];
                    const auto index =
                        (static_cast<std::size_t>(y) * width + x) * 4U;
                    output[index] = static_cast<std::uint8_t>(pixel >> 16U);
                    output[index + 1U] = static_cast<std::uint8_t>(pixel >> 8U);
                    output[index + 2U] = static_cast<std::uint8_t>(pixel);
                    output[index + 3U] =
                        static_cast<std::uint8_t>(pixel >> 24U);
                }
            }
        }
        static void upload_uniform(
            const Uniform& active, const GlesProgramState::Uniform& value)
        {
            if (!value.integers.empty()) {
                const auto count = static_cast<GLsizei>(value.integers.size() / value.integer_components);
                const auto* data = value.integers.data();
                switch (value.integer_components) {
                case 1: glUniform1iv(active.location, count, data); break;
                case 2: glUniform2iv(active.location, count, data); break;
                case 3: glUniform3iv(active.location, count, data); break;
                case 4: glUniform4iv(active.location, count, data); break;
                }
                return;
            }
            if (value.integer) {
                glUniform1i(active.location, *value.integer);
                return;
            }
            if (value.values.empty())
                return;
            const auto* data = value.values.data();
            const auto count = value.value_count;
            switch (active.type) {
            case GL_FLOAT:
                glUniform1fv(
                    active.location, static_cast<GLsizei>(count), data);
                break;
            case GL_FLOAT_VEC2:
                glUniform2fv(
                    active.location, static_cast<GLsizei>(count / 2U), data);
                break;
            case GL_FLOAT_VEC3:
                glUniform3fv(
                    active.location, static_cast<GLsizei>(count / 3U), data);
                break;
            case GL_FLOAT_VEC4:
                glUniform4fv(
                    active.location, static_cast<GLsizei>(count / 4U), data);
                break;
            case GL_FLOAT_MAT2:
                glUniformMatrix2fv(active.location,
                    static_cast<GLsizei>(count / 4U), GL_FALSE, data);
                break;
            case GL_FLOAT_MAT3:
                glUniformMatrix3fv(active.location,
                    static_cast<GLsizei>(count / 9U), GL_FALSE, data);
                break;
            case GL_FLOAT_MAT4:
                glUniformMatrix4fv(active.location,
                    static_cast<GLsizei>(count / 16U), GL_FALSE, data);
                break;
            default:
                break;
            }
        }
        std::shared_ptr<EglDisplayOwner> display_owner_;
        EGLDisplay display_ { EGL_NO_DISPLAY };
        EGLContext context_ { EGL_NO_CONTEXT };
        EGLSurface surface_ { EGL_NO_SURFACE };
        GLuint depth_copy_ {};
        GLuint attribute_buffer_ { };
        GLuint index_buffer_ { };
        GLenum texture_format_ { GL_RGBA };
        bool native_framebuffer_fetch_ {}, uint_indices_ {}, read_depth_ {};
        bool es3_ {}, packed_depth_ {}, depth_texture_ {}, highp_depth_ {};
        GLint fetch_texture_unit_ { -1 };
        std::string name_;
        mutable std::mutex mutex_;
        std::map<std::uint32_t, Program> programs_;
        std::map<std::uint32_t, Texture> textures_;
        std::map<GlesRenderTargetKey, Target> targets_;
        std::map<std::weak_ptr<const void>, Attachment, std::owner_less<>> attachments_;
        GlesProgramTarget::Api native_program_target_ {
            GlesProgramTarget::Api::None
        };
        GlesProgramTarget::DeviceIdentity program_device_ { };
        bool dedicated_thread_ { };
        bool flush_on_release_ { true };
        std::uint32_t draws_since_flush_ { };
        std::vector<std::uint8_t> rgba_, texture_rgba_;
        std::vector<std::byte> attributes_;
        std::uint64_t use_sequence_ { };
    };

} // namespace
std::unique_ptr<GlesProgramRenderer> create_egl_program_renderer(
    std::string* error)
{
    try {
        return std::make_unique<EglProgramRenderer>();
    } catch (const std::exception& exception) {
        if (error)
            *error = exception.what();
        return { };
    }
}
} // namespace ilemu
