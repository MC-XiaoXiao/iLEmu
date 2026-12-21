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
#include "graphics/gles_clip_position.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/host_graphics.hpp"
#if defined(__ANDROID__)
#include "egl_android_program_target.hpp"
#endif

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace ilemu {
namespace {
    constexpr std::uint32_t maximum_draws_per_submission = 16;

    struct ClipPosition {
        GLuint location;
        bool xy_only;
        bool matrix_position;
    };

    std::optional<std::array<std::int32_t, 4>> color_bounds(const GlesProgramDraw& draw,
        GLenum mode, const GlesRasterState& raster, ClipPosition position,
        const DisplayFrame& frame, std::array<GLint, 2> viewport_limit,
        std::span<const float> projection)
    {
        if ((mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN) ||
            raster.viewport_x != 0 || raster.viewport_y != 0 ||
            raster.viewport_width != frame.width || raster.viewport_height != frame.height ||
            frame.width > 16384 || frame.height > 16384 || viewport_limit[0] <= 0 || viewport_limit[1] <= 0 ||
            frame.width > static_cast<std::uint32_t>(viewport_limit[0]) ||
            frame.height > static_cast<std::uint32_t>(viewport_limit[1]))
            return std::nullopt;
        const auto attribute = std::ranges::find(draw.attributes, position.location,
            &GlesProgramDraw::Attribute::location);
        if (attribute == draw.attributes.end() || attribute->size < 2 ||
            attribute->size > 4 || attribute->type != GL_FLOAT ||
            std::find_if(std::next(attribute), draw.attributes.end(), [&](const auto& other) {
                return other.location == position.location;
            }) != draw.attributes.end())
            return std::nullopt;
        const auto bytes = attribute->buffer.empty()
            ? std::span<const std::byte> { attribute->client } : attribute->buffer;
        const auto stride = attribute->stride;
        const auto width = attribute->size * sizeof(float);
        const auto vertices = draw.indices.empty() ? draw.vertex_count
            : std::uint32_t { *std::ranges::max_element(draw.indices) } + 1U;
        if (vertices == 0 || vertices > 4096 || stride < width ||
            std::uint64_t { vertices - 1U } * stride + width > bytes.size())
            return std::nullopt;

        const auto bounded = [](float value) {
            return std::isfinite(value) && std::abs(value) <= 65536.0F;
        };
        if (position.matrix_position &&
            (projection.size() != 16 || !std::ranges::all_of(projection, bounded)))
            return std::nullopt;
        std::array<double, 2> minimum { 1.0, 1.0 }, maximum { -1.0, -1.0 };
        for (std::uint32_t i = 0; i < vertices; ++i) {
            std::array<float, 4> clip { 0.0F, 0.0F, 0.0F, 1.0F };
            std::memcpy(clip.data(), bytes.data() + std::size_t { i } * stride, width);
            std::array<std::pair<double, double>, 4> coordinates;
            if (position.matrix_position) {
                if (!std::ranges::all_of(clip, bounded))
                    return std::nullopt;
                for (std::size_t row = 0; row != 4; ++row) {
                    double sum = 0.0;
                    double magnitude = 0.0;
                    for (std::size_t column = 0; column != 4; ++column) {
                        const auto value = double { projection[column * 4 + row] } * clip[column];
                        sum += value;
                        magnitude += std::abs(value);
                    }
                    // Bound four products and their sum even with minimum
                    // ES100 highp precision (16 relative bits), regardless
                    // of evaluation order, rounding, or fused operations.
                    const auto error = magnitude / 2048.0 + 1.0 / 1048576.0;
                    coordinates[row] = { sum - error, sum + error };
                }
                const auto [lower_w, upper_w] = coordinates[3];
                if (lower_w < 0.03125 || upper_w > 32.0)
                    return std::nullopt;
                for (std::size_t axis = 0; axis != 3; ++axis) {
                    auto& [lower, upper] = coordinates[axis];
                    lower = std::min(lower / lower_w, lower / upper_w);
                    upper = std::max(upper / lower_w, upper / upper_w);
                }
            } else {
                if ((!position.xy_only && (clip[3] != 1.0F || !std::isfinite(clip[2]))) ||
                    !std::isfinite(clip[0]) || !std::isfinite(clip[1]))
                    return std::nullopt;
                for (std::size_t axis = 0; axis != 3; ++axis)
                    coordinates[axis] = { clip[axis], clip[axis] };
                if (position.xy_only)
                    coordinates[2] = { 0.0, 0.0 };
            }
            for (std::size_t axis = 0; axis != 3; ++axis) {
                const auto [lower, upper] = coordinates[axis];
                if (lower < -4.0 || upper > 4.0)
                    return std::nullopt;
                if (axis == 2)
                    continue;
                minimum[axis] = std::min(minimum[axis], std::clamp(lower, -1.0, 1.0));
                maximum[axis] = std::max(maximum[axis], std::clamp(upper, -1.0, 1.0));
            }
        }

        // Every vertex has positive W. Projected interpolation of the
        // clipped primitive stays inside the projected vertex bounds.
        // Pad two pixels for viewport arithmetic and subpixel rasterization.
        const auto edge = [](double coordinate, std::uint32_t extent, bool upper) {
            const auto pixel = (coordinate + 1.0) * 0.5 * extent;
            const auto rounded = upper ? std::ceil(pixel) + 2.0 : std::floor(pixel) - 2.0;
            return static_cast<std::int32_t>(std::clamp(rounded, 0.0, static_cast<double>(extent)));
        };
        const auto left = edge(minimum[0], frame.width, false);
        const auto bottom = edge(minimum[1], frame.height, false);
        const auto right = edge(maximum[0], frame.width, true);
        const auto top = edge(maximum[1], frame.height, true);
        return std::array { left, bottom, right - left, top - bottom };
    }

    std::array<std::int32_t, 4> intersect_color_bounds(
        const std::array<std::int32_t, 4>& a, const std::array<std::int32_t, 4>& b)
    {
        const auto x = std::max(a[0], b[0]);
        const auto y = std::max(a[1], b[1]);
        const auto right = std::min(std::int64_t { a[0] } + a[2], std::int64_t { b[0] } + b[2]);
        const auto top = std::min(std::int64_t { a[1] } + a[3], std::int64_t { b[1] } + b[3]);
        return { x, y, static_cast<std::int32_t>(std::max(right - x, std::int64_t { 0 })),
            static_cast<std::int32_t>(std::max(top - y, std::int64_t { 0 })) };
    }

    // A framebuffer-fetch extension can observe the target through otherwise
    // ordinary fragment outputs. Keep every extension-enabled program on the
    // ordinary synchronized path, including native framebuffer fetch.
    bool deferred_fragment_shader(std::string_view source)
    {
        if (source.find("gl_LastFrag") != std::string_view::npos)
            return false;
        for (auto directive = source.find('#'); directive != std::string_view::npos;
            directive = source.find('#', directive + 1)) {
            const auto keyword = source.find_first_not_of(" \t", directive + 1);
            if (keyword == std::string_view::npos)
                return false;
            const auto remainder = source.substr(keyword);
            // Keep unrecognized directives out, including extensions with
            // comments between the directive marker and keyword.
            if (!remainder.starts_with("define ") && !remainder.starts_with("define\t") &&
                !remainder.starts_with("version 100\n") &&
                !remainder.starts_with("version 100\r\n"))
                return false;
        }
        return true;
    }

    HostRectangle clipped_read_area(const std::array<std::int32_t, 4>& box,
        std::uint32_t width, std::uint32_t height)
    {
        const auto edge = [](std::int64_t coordinate, std::uint32_t extent) {
            return static_cast<std::int32_t>(std::clamp<std::int64_t>(coordinate, 0, extent));
        };
        const auto& [x, y, horizontal, vertical] = box;
        const auto left = edge(x, width);
        const auto bottom = edge(y, height);
        const auto right = edge(std::int64_t { x } + horizontal, width);
        const auto top = edge(std::int64_t { y } + vertical, height);
        if (right <= left || top <= bottom)
            return { };
        return { left, bottom, static_cast<std::uint32_t>(right - left),
            static_cast<std::uint32_t>(top - bottom) };
    }

    HostRectangle unite_read_areas(HostRectangle left, HostRectangle right)
    {
        if (!left.width || !left.height)
            return right;
        if (!right.width || !right.height)
            return left;
        const auto x = std::min(left.x, right.x);
        const auto y = std::min(left.y, right.y);
        const auto xmax = std::max(std::int64_t(left.x) + left.width, std::int64_t(right.x) + right.width);
        const auto ymax = std::max(std::int64_t(left.y) + left.height, std::int64_t(right.y) + right.height);
        return {x, y, static_cast<std::uint32_t>(xmax - x), static_cast<std::uint32_t>(ymax - y)};
    }

    bool compile_bound_shader(GLuint shader, std::string_view source)
    {
        if (!shader || source.size() > static_cast<std::size_t>(std::numeric_limits<GLint>::max()))
            return false;
        const auto* bytes = source.empty() ? "" : source.data();
        const auto size = static_cast<GLint>(source.size());
        glShaderSource(shader, 1, &bytes, &size);
        glCompileShader(shader);
        GLint success { };
        glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
        return success == GL_TRUE;
    }

    struct ScopedShader {
        explicit ScopedShader(GLenum type) : name { glCreateShader(type) } { }
        ~ScopedShader()
        {
            if (name)
                glDeleteShader(name);
        }
        ScopedShader(const ScopedShader&) = delete;
        ScopedShader& operator=(const ScopedShader&) = delete;
        GLuint name;
    };

    std::string compile_log(GLuint shader)
    {
        GLint size { };
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &size);
        if (size <= 1)
            return { };
        size = std::min(size, static_cast<GLint>(GlesProgramRenderer::maximum_compile_log_bytes));
        std::string log(static_cast<std::size_t>(size), '\0');
        GLsizei written { };
        glGetShaderInfoLog(shader, size, &written, log.data());
        log.resize(static_cast<std::size_t>(std::clamp(written, 0, size - 1)));
        return log;
    }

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

    // One root per executor. Direct callers retain independent namespaces.
    struct ShareGroup {
        std::shared_ptr<EglDisplayOwner> owner;
        EGLContext root;
        ShareGroup(std::shared_ptr<EglDisplayOwner> display, const EGLint* attributes)
            : owner(std::move(display)), root(eglCreateContext(owner->display,
                  owner->config, EGL_NO_CONTEXT, attributes)) {}
        ~ShareGroup()
        {
            if (root != EGL_NO_CONTEXT)
                eglDestroyContext(owner->display, root);
        }
    };

    struct SamplingApi {
        PFNGLFENCESYNCPROC fence {};
        PFNGLWAITSYNCPROC wait {};
        PFNGLDELETESYNCPROC release {};
        PFNGLGENSAMPLERSPROC generate {};
        PFNGLBINDSAMPLERPROC bind {};
        PFNGLSAMPLERPARAMETERIPROC parameter {};
        PFNGLDELETESAMPLERSPROC destroy {};

        bool samplers() const { return generate && bind && parameter && destroy; }
        bool cross_context() const { return samplers() && fence && wait && release; }

        void load()
        {
            const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
            if (!version || !std::string_view(version).starts_with("OpenGL ES 3."))
                return;
            fence = reinterpret_cast<decltype(fence)>(eglGetProcAddress("glFenceSync"));
            wait = reinterpret_cast<decltype(wait)>(eglGetProcAddress("glWaitSync"));
            release = reinterpret_cast<decltype(release)>(eglGetProcAddress("glDeleteSync"));
            generate = reinterpret_cast<decltype(generate)>(eglGetProcAddress("glGenSamplers"));
            bind = reinterpret_cast<decltype(bind)>(eglGetProcAddress("glBindSampler"));
            parameter = reinterpret_cast<decltype(parameter)>(eglGetProcAddress("glSamplerParameteri"));
            destroy = reinterpret_cast<decltype(destroy)>(eglGetProcAddress("glDeleteSamplers"));
        }
    };

    class EglProgramRenderer final : public GlesProgramRenderer, public GlesDeferredCpuRenderer
#if defined(__linux__) && !defined(__ANDROID__)
        , public GlesPrivateTargetReuse
#endif
    {
        struct Uniform {
            GLint location;
            GLenum type;
        };
        struct Program {
            GLuint object { };
            std::map<std::string, Uniform, std::less<>> uniforms;
            GLint fetch_sampler { -1 }, fetch_inverse_size { -1 };
            std::optional<ClipPosition> clip_position;
            bool deferred_cpu_compatible { };
        };
        struct DeferredCpuIdentity {
            GlesRenderTargetKey target;
            std::uint64_t sequence;
        };
        struct DeferredCpuBatch {
            GlesRenderTargetKey target;
            std::uint64_t sequence;
            HostRectangle area; // GL coordinates until readback finishes.
            bool poisoned { };
        };
        struct Export final : GlesDeferredTexture {
            EglProgramRenderer* owner {};
            GLuint color {};
            GLsync reader {};
            bool orphan {};
        };
        struct Target {
            std::shared_ptr<Export> exported;
            GLuint framebuffer { }, color { }, depth { };
            std::uint32_t width { }, height { };
            std::uint64_t depth_generation {
                std::numeric_limits<std::uint64_t>::max()
            };
            std::uint64_t last_used { };
            std::uint64_t cpu_frame_sequence { };
            std::optional<std::array<std::int32_t, 4>> color_write_bounds;
            bool inverted_vertical { };
            bool native_argb_readback { };
            EglFramebufferFetch fetch;
            std::unique_ptr<EglProgramTarget> shared_target;
        };
        struct Texture {
            struct Level {
                std::optional<std::uint64_t> revision;
                std::size_t bytes { };
            };
            GLuint object { };
            std::map<std::uint32_t, Level> levels;
            std::size_t bytes { };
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
                if (gles_on_program_executor()) {
                    static thread_local std::weak_ptr<ShareGroup> current;
                    group_ = current.lock();
                    if (!group_) {
                        group_ = std::make_shared<ShareGroup>(display_owner_, context_attributes.data());
                        current = group_;
                    }
                    if (group_->root != EGL_NO_CONTEXT)
                        context_ = eglCreateContext(display_, display_owner_->config,
                            group_->root, context_attributes.data());
                    if (context_ == EGL_NO_CONTEXT) {
                        group_.reset();
                        eglGetError();
                    }
                }
                if (context_ == EGL_NO_CONTEXT)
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
                sampling_.load();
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
                native_framebuffer_fetch_ = extension_list.find(
                    " GL_EXT_shader_framebuffer_fetch ") != std::string::npos;
                uint_indices_ = extension_list.find(
                    " GL_OES_element_index_uint ") != std::string::npos;
                GLint fragment_units {}, combined_units {};
                glGetIntegerv(GL_MAX_VIEWPORT_DIMS, viewport_limit_.data());
                glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &fragment_units);
                glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined_units);
                fetch_texture_unit_ =
                    static_cast<GLint>(gles_abi::programmable_texture_unit_count);
                if (fragment_units <= fetch_texture_unit_ ||
                    combined_units <= fetch_texture_unit_)
                    fetch_texture_unit_ = -1;
                if (std::endian::native == std::endian::little &&
                    gl_extensions &&
                    (std::string { " " } +
                        reinterpret_cast<const char*>(gl_extensions) + " ")
                            .find(" GL_EXT_texture_format_BGRA8888 ") !=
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
                collect_exports();
                if (sampling_.samplers())
                    sampling_.destroy(static_cast<GLsizei>(samplers_.size()), samplers_.data());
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
        std::optional<CompileResult> compile(
            std::uint32_t type, std::string_view source) override
        {
            if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER)
                return std::nullopt;
            std::lock_guard lock { mutex_ };
            Binding binding { *this };
            if (!binding)
                return std::nullopt;
            while (glGetError() != GL_NO_ERROR) { }
            GLboolean compiler { };
            glGetBooleanv(GL_SHADER_COMPILER, &compiler);
            if (compiler != GL_TRUE || glGetError() != GL_NO_ERROR)
                return std::nullopt;

            // The linker uses the same translation for framebuffer fetch.
            EglFramebufferFetchSource fetch;
            if (type == GL_FRAGMENT_SHADER) {
                fetch = EglFramebufferFetchSource::prepare(source, native_framebuffer_fetch_);
                if (!fetch.error.empty())
                    return CompileResult { false, std::move(fetch.error) };
                if (!fetch.sampler.empty() && fetch_texture_unit_ < 0)
                    return CompileResult { false, "host has no spare framebuffer-fetch texture unit" };
                source = fetch.fragment;
            }
            const ScopedShader shader { type };
            if (!shader.name)
                return std::nullopt;
            const auto compiled = compile_bound_shader(shader.name, source);
            if (glGetError() != GL_NO_ERROR)
                return std::nullopt;
            return CompileResult { compiled, compile_log(shader.name) };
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
            const auto compile_stage = [&](GLenum type, std::string_view source) {
                const auto shader = glCreateShader(type);
                if (!shader)
                    return GLuint { 0 };
                if (!compile_bound_shader(shader, source)) {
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
            const auto vs = compile_stage(GL_VERTEX_SHADER, vertex);
            const auto fs = compile_stage(GL_FRAGMENT_SHADER, fetch.fragment);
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
            if (const auto position = gles_clip_position_attribute(vertex)) {
                const auto location = result.attributes.find(position->name);
                if (location != result.attributes.end())
                    program.clip_position = ClipPosition { location->second, position->xy_only,
                        position->matrix_position };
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
            program.deferred_cpu_compatible = fetch.sampler.empty() && deferred_fragment_shader(fragment);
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
            constexpr std::array<GLenum, 7> parameters {
                GL_MAX_VERTEX_ATTRIBS, GL_MAX_VERTEX_UNIFORM_VECTORS,
                GL_MAX_FRAGMENT_UNIFORM_VECTORS, GL_MAX_VARYING_VECTORS,
                GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS,
                GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, GL_MAX_TEXTURE_IMAGE_UNITS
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
            GLboolean compiler { };
            glGetBooleanv(GL_SHADER_COMPILER, &compiler);
            if (glGetError() != GL_NO_ERROR)
                return std::nullopt;
            return Limits { values[0], values[1], values[2], values[3],
                values[4], values[5], values[6], compiler == GL_TRUE };
        }
        bool draw(const DisplayFrame& frame, GlesRenderTargetKey key,
            const GlesProgramDraw& draw, std::uint32_t mode,
            const GlesRasterState& state) override
        {
            return draw_impl(frame, key, draw, mode, state, { });
        }
        bool draw_cpu_frame(const DisplayFrame& frame, GlesRenderTargetKey key,
            const GlesProgramDraw& draw, std::uint32_t mode,
            const GlesRasterState& state, std::uint64_t previous_sequence,
            std::uint64_t sequence) override
        {
            return draw_impl(frame, key, draw, mode, state, { },
                previous_sequence, sequence);
        }
        GlesProgramTarget::Api program_target_api() const override
        {
            return native_program_target_;
        }
        GlesProgramTarget::Identity program_target_identity() const override
        {
            return { native_program_target_, program_device_ };
        }
        bool draw_shared_target(const DisplayFrame& frame,
            GlesRenderTargetKey key, const GlesProgramDraw& draw,
            std::uint32_t mode, const GlesRasterState& state,
            std::shared_ptr<GlesProgramTarget> input) override
        {
            return input->identity() == program_target_identity() &&
                   draw_impl(frame, key, draw, mode, state, std::move(input));
        }
#if defined(__linux__) && !defined(__ANDROID__)
        std::shared_ptr<GlesProgramTarget> reusable_private_target(
            const GlesRenderer& renderer, const HostSurface& surface, bool inverted) override
        {
            const std::lock_guard lock { mutex_ };
            const auto found = targets_.find(surface.key());
            if (found == targets_.end() || found->second.inverted_vertical != inverted)
                return {};
            auto* fd = dynamic_cast<EglFdProgramTarget*>(found->second.shared_target.get());
            return fd ? fd->reusable_input(renderer, surface) : nullptr;
        }
#endif
        GlesDeferredDrawStatus draw_deferred_cpu(const DisplayFrame& frame,
            GlesRenderTargetKey key, const GlesProgramDraw& draw, std::uint32_t mode,
            const GlesRasterState& state, std::uint64_t previous_sequence,
            std::uint64_t sequence) override
        {
            auto result = GlesDeferredDrawStatus::Rejected;
            static_cast<void>(draw_impl(frame, key, draw, mode, state, { }, previous_sequence,
                sequence, &result));
            return result;
        }

        std::shared_ptr<GlesDeferredTexture> lease_texture(
            const GlesDeferredCpuRenderer& consumer, GlesRenderTargetKey key,
            std::uint64_t sequence, std::uint32_t width, std::uint32_t height,
            bool inverted, const GlesProgramDraw& draw) override
        {
            const auto* other = dynamic_cast<const EglProgramRenderer*>(&consumer);
            if (!other || !dedicated_thread_ || !other->dedicated_thread_ ||
                (other != this && (!group_ || group_ != other->group_ ||
                    !sampling_.cross_context() || !other->sampling_.cross_context())))
                return {};
            const std::lock_guard lock(mutex_);
            if (!deferred_cpu_ || deferred_cpu_->poisoned || failed_cpu_draw_ ||
                deferred_cpu_->target != key || deferred_cpu_->sequence != sequence)
                return {};
            auto& target = targets_.at(key);
            if (!target.color || target.shared_target || target.cpu_frame_sequence != sequence ||
                target.width != width || target.height != height || target.inverted_vertical != inverted)
                return {};
            // Deferred admission requires either a full baseline upload or an
            // exact predecessor. The dirty rectangle limits only CPU scatter.
            if (!target.exported) {
                target.exported = std::make_shared<Export>();
                target.exported->owner = this;
                target.exported->color = target.color;
            }
            if (!sampling_.samplers() && std::ranges::any_of(draw.deferred_samples,
                    [&](const auto& sample) { return sample.texture == target.exported; }))
                return {};
            return target.exported;
        }

        bool draw_impl(const DisplayFrame& frame, GlesRenderTargetKey key,
            const GlesProgramDraw& draw, std::uint32_t mode,
            const GlesRasterState& state,
            std::shared_ptr<GlesProgramTarget> input,
            std::uint64_t previous_sequence = 0, std::uint64_t sequence = 0,
            GlesDeferredDrawStatus* deferred = nullptr)
        {
            std::lock_guard lock { mutex_ };
            // Independent private passes do not consume or replace the
            // pending CPU batch. Only its own key requires deferred ordering.
            if (failed_cpu_draw_ || (deferred_cpu_ && !deferred && deferred_cpu_->target == key))
                return false;
            Binding binding { *this };
            if (!binding)
                return false;
            collect_exports();
            const auto program = programs_.find(draw.program);
            if (program == programs_.end() || !draw.state ||
                (!frame.pixels.empty() &&
                    frame.pixels.size() !=
                        static_cast<std::size_t>(frame.width) * frame.height))
                return false;
            if (deferred) {
                if (!sequence || !frame.width || !frame.height ||
                    frame.width > std::uint32_t(std::numeric_limits<GLsizei>::max()) ||
                    frame.height > std::uint32_t(std::numeric_limits<GLsizei>::max()) ||
                    draw.depth_test || !program->second.deferred_cpu_compatible ||
                    (state.scissor_enabled && (state.scissor_box[2] < 0 || state.scissor_box[3] < 0)))
                    return false;
                if (frame.pixels.empty()) {
                    // A version-only hint cannot bootstrap an EGL attachment.
                    // Reject before allocating, trimming or mutating the target.
                    const auto target = targets_.find(key);
                    if (!previous_sequence || target == targets_.end() ||
                        !target->second.framebuffer || !target->second.color || target->second.shared_target ||
                        target->second.width != frame.width || target->second.height != frame.height ||
                        target->second.inverted_vertical != state.render_target_inverted_vertical ||
                        target->second.cpu_frame_sequence != previous_sequence ||
                        target->second.depth_generation != draw.depth_generation)
                        return false;
                }
                if (deferred_cpu_) {
                    const auto target = targets_.find(key);
                    if (deferred_cpu_->poisoned || deferred_cpu_->target != key ||
                        deferred_cpu_->sequence != previous_sequence || target == targets_.end() ||
                        target->second.cpu_frame_sequence != previous_sequence || target->second.shared_target ||
                        target->second.width != frame.width || target->second.height != frame.height ||
                        target->second.inverted_vertical != state.render_target_inverted_vertical ||
                        target->second.depth_generation != draw.depth_generation)
                        return false;
                }
                // From here onward the driver may have touched the target.
                *deferred = GlesDeferredDrawStatus::Failed;
            }
            struct Mutation {
                DeferredCpuBatch* pending;
                GlesDeferredDrawStatus* status;
                std::optional<DeferredCpuIdentity>& failed;
                DeferredCpuIdentity identity;
                ~Mutation()
                {
                    if (!status || *status != GlesDeferredDrawStatus::Failed)
                        return;
                    failed = identity;
                    if (pending)
                        pending->poisoned = true;
                }
            } mutation { deferred_cpu_ ? &*deferred_cpu_ : nullptr, deferred,
                failed_cpu_draw_, { key, sequence } };
            while (glGetError() != GL_NO_ERROR) { }
            if (frame.pixels.empty() && !input && !targets_.contains(key))
                return false;
            auto& target = targets_[key];
            if (target.exported && !prepare_write(target))
                return false;
            const bool replaced =
                target.width != frame.width || target.height != frame.height;
            bool reuse_input = false;
#if defined(__linux__) && !defined(__ANDROID__)
            auto* existing_fd = dynamic_cast<EglFdProgramTarget*>(target.shared_target.get());
            if (input && input->api() == GlesProgramTarget::Api::ExternalMemoryFd &&
                static_cast<const FdProgramTarget&>(*input).imported()) {
                // The capture kept this exact attachment pinned. Never import
                // a second wait on its already consumed capture semaphore.
                reuse_input = !replaced && existing_fd && existing_fd->matches(*input) &&
                    target.inverted_vertical == state.render_target_inverted_vertical;
                if (!reuse_input)
                    return false;
            }
            if (existing_fd)
                existing_fd->begin_draw();
#endif
            const bool captured = input && !reuse_input;
            const bool resident = !replaced && !captured && !target.shared_target &&
                previous_sequence != 0 && target.cpu_frame_sequence == previous_sequence &&
                target.inverted_vertical == state.render_target_inverted_vertical;
            // Any command that could modify the attachment invalidates its
            // contents until the draw succeeds, including commands that fail.
            target.cpu_frame_sequence = 0;
            target.color_write_bounds.reset();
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
                glGenRenderbuffers(1, &target.depth);
                glBindRenderbuffer(GL_RENDERBUFFER, target.depth);
                glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height));
                glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                    GL_RENDERBUFFER, target.depth);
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
            if (captured) {
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, target.color);
#if defined(__ANDROID__)
                target.shared_target =
                    std::make_unique<EglAndroidProgramTarget>(
                        display_, display_owner_, std::move(input));
#elif defined(__linux__)
                // EXT_memory_object textures have immutable storage. A new
                // owned allocation requires a new texture, even at equal size.
                target.shared_target.reset();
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
            glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
                GL_FRAMEBUFFER_COMPLETE)
                return false;
            if (replaced || captured) {
                GLint read_format { }, read_type { };
                glGetIntegerv(
                    GL_IMPLEMENTATION_COLOR_READ_FORMAT, &read_format);
                glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &read_type);
                target.native_argb_readback =
                    std::endian::native == std::endian::little &&
                    read_format == GL_BGRA_EXT && read_type == GL_UNSIGNED_BYTE;
            }
            if (!resident && !frame.pixels.empty()) {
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
            glUseProgram(program->second.object);
            set_enabled(GL_DITHER, draw.dither_enabled);
            glViewport(state.viewport_x, state.viewport_y,
                static_cast<GLsizei>(state.viewport_width),
                static_cast<GLsizei>(state.viewport_height));
            set_enabled(GL_SCISSOR_TEST, state.scissor_enabled);
            glScissor(state.scissor_box[0], state.scissor_box[1],
                state.scissor_box[2], state.scissor_box[3]);
            set_enabled(GL_BLEND, state.blend_enabled);
            glBlendFunc(state.blend_source, state.blend_destination);
            if (blend_constant_ != state.blend_constant) {
                const auto& [r, g, b, a] = state.blend_constant;
                glBlendColor(r, g, b, a);
                blend_constant_ = state.blend_constant;
            }
            set_enabled(GL_CULL_FACE, state.cull_enabled);
            glCullFace(state.cull_mode);
            glFrontFace(state.front_face);
            glColorMask(state.color_mask[0], state.color_mask[1],
                state.color_mask[2], state.color_mask[3]);
            glDepthMask(draw.depth_write);
            glDepthFunc(draw.depth_function);
            set_enabled(GL_DEPTH_TEST, draw.depth_test);
            if (target.depth_generation != draw.depth_generation) {
                glClearDepthf(draw.depth_clear);
                glClear(GL_DEPTH_BUFFER_BIT);
                target.depth_generation = draw.depth_generation;
            }
            std::span<const float> projection;
            const bool use_projection = program->second.clip_position &&
                program->second.clip_position->matrix_position;
            for (const auto& [location, uniform] : draw.state->uniforms) {
                static_cast<void>(location);
                const auto active = program->second.uniforms.find(uniform.name);
                if (active == program->second.uniforms.end())
                    continue;
                upload_uniform(active->second, uniform);
                if (use_projection && uniform.name == "vertex_matrix") {
                    // Certify only the matrix actually uploaded for this draw.
                    projection = active->second.type == GL_FLOAT_MAT4 &&
                            uniform.value_count == 16 && !uniform.integer
                        ? std::span<const float> { uniform.values } : std::span<const float> {};
                }
            }
#if defined(__linux__) && !defined(__ANDROID__)
            struct Snapshot {
                GLuint color {};
                std::unique_ptr<EglFdProgramTarget> imported;
                ~Snapshot() { glDeleteTextures(1, &color); }
            };
            std::vector<Snapshot> snapshots(draw.resident_samples.size());
            for (std::size_t i = 0; i < draw.resident_samples.size(); ++i) {
                const auto& sample = draw.resident_samples[i];
                if (sample.unit >= draw.textures.size() || !sample.renderer || !sample.surface ||
                    sample.surface->pixel_generation() != sample.generation ||
                    sample.renderer->program_target_identity() != program_target_identity() ||
                    native_program_target_ != GlesProgramTarget::Api::ExternalMemoryFd)
                    return false;
                glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(sample.unit));
                auto& snapshot = snapshots[i];
                const auto source = targets_.find(sample.surface->key());
                auto* fd = source != targets_.end() && source->first != key &&
                        source->second.inverted_vertical == sample.inverted_vertical
                    ? dynamic_cast<EglFdProgramTarget*>(source->second.shared_target.get()) : nullptr;
                // publish() already queued the reacquire wait. Both the FD
                // blit and the FBO store GL's bottom row at texture row zero.
                if (fd && fd->current(*sample.renderer, *sample.surface)) {
                    source->second.last_used = use_sequence_;
                    glBindTexture(GL_TEXTURE_2D, source->second.color);
                } else {
                    glGenTextures(1, &snapshot.color);
                    glBindTexture(GL_TEXTURE_2D, snapshot.color);
                    if (sample.surface->key() == key) {
                        // Feedback must see the pre-draw attachment, including
                        // a newly imported Vulkan clear or CPU baseline.
                        if (sample.inverted_vertical != target.inverted_vertical)
                            return false;
                        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0,
                            static_cast<GLsizei>(frame.width), static_cast<GLsizei>(frame.height), 0);
                    } else {
                        // Eviction or a newer Vulkan write. Import a distinct
                        // allocation with its own ready semaphore.
                        auto capture = sample.renderer->capture_program_target(
                            sample.surface, sample.inverted_vertical);
                        if (!capture || capture->identity() != program_target_identity())
                            return false;
                        snapshot.imported = std::make_unique<EglFdProgramTarget>(
                            snapshot.color, std::move(capture));
                    }
                }
                const auto& sampler = sample.sampler;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(sampler.min_filter));
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(sampler.mag_filter));
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(sampler.wrap_s));
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(sampler.wrap_t));
            }
#else
            if (!draw.resident_samples.empty())
                return false;
#endif
            SampleBindings bindings { *this, draw };
            if (!bindings.bind())
                return false;
            for (std::size_t unit = 0; unit < draw.textures.size(); ++unit) {
                if (std::ranges::find(draw.deferred_samples, unit,
                        &GlesProgramDraw::DeferredSample::unit) != draw.deferred_samples.end())
                    continue;
                if (std::ranges::find(draw.resident_samples, unit,
                        &GlesProgramDraw::ResidentSample::unit) != draw.resident_samples.end())
                    continue;
                glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
                const auto* texture =
                    state.resources
                        ? state.resources->texture(draw.textures[unit])
                        : nullptr;
                if (!texture) {
                    glBindTexture(GL_TEXTURE_2D, 0);
                    continue;
                }
                auto& host = textures_[texture->name];
                host.last_used = use_sequence_;
                if (!host.object)
                    glGenTextures(1, &host.object);
                glBindTexture(GL_TEXTURE_2D, host.object);
                for (const auto& [level, image] : texture->levels) {
                    if (image.pixels().size() !=
                        static_cast<std::size_t>(image.width) * image.height)
                        return false;
                    auto& cached_level = host.levels.try_emplace(level).first->second;
                    if (cached_level.revision == image.revision)
                        continue;
                    const auto* pixels = upload_pixels(image.pixels(),
                        texture_rgba_, image.width, image.height, false);
                    glTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(level),
                        static_cast<GLint>(texture_format_),
                        static_cast<GLsizei>(image.width),
                        static_cast<GLsizei>(image.height), 0, texture_format_,
                        GL_UNSIGNED_BYTE, pixels);
                    if (glGetError() != GL_NO_ERROR) {
                        cached_level.revision.reset();
                        return false;
                    }
                    const auto bytes = image.pixels().size() * sizeof(std::uint32_t);
                    host.bytes = host.bytes - cached_level.bytes + bytes;
                    texture_bytes_ = texture_bytes_ - cached_level.bytes + bytes;
                    cached_level = { image.revision, bytes };
                }
                for (const auto parameter :
                    { GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER,
                        GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T }) {
                    const auto value = texture->parameters.find(
                        static_cast<std::uint32_t>(parameter));
                    if (value != texture->parameters.end())
                        glTexParameteri(GL_TEXTURE_2D,
                            static_cast<GLenum>(parameter),
                            static_cast<GLint>(value->second));
                }
            }
            attributes_.clear();
            std::uint32_t enabled_arrays { };
            for (const auto& attribute : draw.attributes) {
                if (attribute.location >= gles_abi::maximum_vertex_attributes)
                    return false;
                if (attribute.size)
                    enabled_arrays |= std::uint32_t { 1 } << attribute.location;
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
            // Array enables belong to this EGL context. Readback and target
            // changes leave them intact.
            auto arrays_to_disable = enabled_vertex_arrays_ & ~enabled_arrays;
            while (arrays_to_disable) {
                const auto index =
                    static_cast<GLuint>(std::countr_zero(arrays_to_disable));
                glDisableVertexAttribArray(index);
                arrays_to_disable &= ~(std::uint32_t { 1 } << index);
            }
            std::size_t offset { };
            for (const auto& attribute : draw.attributes) {
                if (!attribute.size) {
                    glVertexAttrib4fv(
                        attribute.location, attribute.value.data());
                    continue;
                }
                const auto bytes =
                    attribute.buffer.empty()
                        ? std::span<const std::byte> { attribute.client }
                        : attribute.buffer;
                if (!(enabled_vertex_arrays_ & (std::uint32_t { 1 } << attribute.location)))
                    glEnableVertexAttribArray(attribute.location);
                glVertexAttribPointer(attribute.location,
                    static_cast<GLint>(attribute.size), attribute.type,
                    attribute.normalized ? GL_TRUE : GL_FALSE,
                    static_cast<GLsizei>(attribute.stride),
                    reinterpret_cast<const void*>(offset));
                offset = (offset + bytes.size() + 3U) & ~std::size_t { 3U };
            }
            enabled_vertex_arrays_ = enabled_arrays;
            bindings.issued = true;
            if (program->second.fetch_sampler >= 0) {
                glUniform1i(program->second.fetch_sampler, fetch_texture_unit_);
                glUniform2f(program->second.fetch_inverse_size,
                    1.0F / static_cast<float>(frame.width),
                    1.0F / static_cast<float>(frame.height));
                if (!target.fetch.draw(mode, draw.vertex_count, draw.indices,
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
            if (!bindings.finish() || glGetError() != GL_NO_ERROR)
                return false;
            // Drivers without release control previously submitted every
            // call. Keep their GPU fed without detaching the worker context.
            if (dedicated_thread_ && flush_on_release_ &&
                ++draws_since_flush_ == maximum_draws_per_submission) {
                glFlush();
                draws_since_flush_ = 0;
            }
            target.cpu_frame_sequence = sequence;
            if (sequence && !input && (!frame.pixels.empty() || deferred) &&
                program->second.clip_position && program->second.fetch_sampler < 0) {
                // color_bounds uses the logical extent, vertices and shader
                // projection. A preflighted resident-only draw has all three.
                target.color_write_bounds = color_bounds(draw, mode, state,
                    *program->second.clip_position, frame, viewport_limit_, projection);
            }
            trim_caches(key);
            if (deferred) {
                auto box = state.scissor_enabled ? state.scissor_box :
                    std::array<std::int32_t, 4> { 0, 0,
                        static_cast<std::int32_t>(frame.width), static_cast<std::int32_t>(frame.height) };
                if (target.color_write_bounds)
                    box = intersect_color_bounds(box, *target.color_write_bounds);
                const auto area = clipped_read_area(box, frame.width, frame.height);
                if (!deferred_cpu_) {
                    deferred_cpu_.emplace(DeferredCpuBatch { key, sequence, area });
                } else {
                    deferred_cpu_->area = unite_read_areas(deferred_cpu_->area, area);
                    deferred_cpu_->sequence = sequence;
                }
                *deferred = GlesDeferredDrawStatus::Drawn;
            }
            return true;
        }
        bool readback_deferred_cpu(DisplayFrame& frame, GlesRenderTargetKey key,
            std::uint64_t sequence, HostRectangle& area) override
        {
            std::lock_guard lock { mutex_ };
            if (!deferred_cpu_ || deferred_cpu_->target != key ||
                deferred_cpu_->sequence != sequence || deferred_cpu_->poisoned)
                return false;
            Binding binding { *this };
            if (!binding)
                return false;
            const auto target = targets_.find(key);
            if (target == targets_.end() || target->second.shared_target ||
                target->second.cpu_frame_sequence != sequence)
                return false;
            const auto gl_area = deferred_cpu_->area;
            if (!read_pixels(frame, target->second, gl_area))
                return false;
            area = gl_area;
            if (!target->second.inverted_vertical && area.height)
                area.y = static_cast<std::int32_t>(target->second.height) - area.y -
                    static_cast<std::int32_t>(area.height);
            deferred_cpu_.reset();
            return true;
        }
        bool discard_deferred_cpu(GlesRenderTargetKey key, std::uint64_t sequence) override
        {
            std::lock_guard lock { mutex_ };
            // A failed first draw may already have installed or modified an
            // FBO. Later failures leave both the old batch and the failed
            // sequence. An explicitly abandoned readback matches its live batch.
            if (failed_cpu_draw_) {
                if (failed_cpu_draw_->target != key || failed_cpu_draw_->sequence != sequence)
                    return false;
            } else if (!deferred_cpu_ || deferred_cpu_->target != key ||
                       deferred_cpu_->sequence != sequence) {
                return false;
            }
            Binding binding { *this };
            if (!binding)
                return false;
            if (const auto target = targets_.find(key); target != targets_.end()) {
                destroy(target->second);
                targets_.erase(target);
            }
            deferred_cpu_.reset();
            failed_cpu_draw_.reset();
            return glGetError() == GL_NO_ERROR;
        }
        bool readback(DisplayFrame& frame, GlesRenderTargetKey key) override
        {
            return readback_target(frame, key, nullptr, nullptr);
        }
        bool readback_scissored(DisplayFrame& frame, GlesRenderTargetKey key,
            const std::array<std::int32_t, 4>& scissor,
            std::optional<HostRectangle>& region) override
        {
            region.reset();
            return readback_target(frame, key, &scissor, &region);
        }
        bool readback_target(DisplayFrame& frame, GlesRenderTargetKey key,
            const std::array<std::int32_t, 4>* scissor,
            std::optional<HostRectangle>* region)
        {
            std::lock_guard lock { mutex_ };
            if ((deferred_cpu_ && deferred_cpu_->target == key) || failed_cpu_draw_)
                return false;
            Binding binding { *this };
            if (!binding)
                return false;
            const auto found = targets_.find(key);
            if (found == targets_.end())
                return false;
            draws_since_flush_ = 0;
            const auto& target = found->second;
            frame.width = target.width;
            frame.height = target.height;
            if (target.shared_target)
                return target.shared_target->publish(frame);
            HostRectangle area { 0, 0, target.width, target.height };
            if (scissor) {
                const auto box = target.color_write_bounds
                    ? intersect_color_bounds(*scissor, *target.color_write_bounds)
                    : *scissor;
                area = clipped_read_area(box, target.width, target.height);
                const auto crop_pixels = std::uint64_t { area.width } * area.height;
                const auto target_pixels = std::uint64_t { target.width } * target.height;
                // The CPU still merges compact rows. Near-full rectangles can
                // cost more than an ordinary full readback and row flip.
                if (crop_pixels <= target_pixels / 2U) {
                    if (!area.width || !area.height)
                        area = {};
                    auto cpu_area = area;
                    if (!target.inverted_vertical && area.height)
                        cpu_area.y = static_cast<std::int32_t>(target.height) - area.y -
                            static_cast<std::int32_t>(area.height);
                    *region = cpu_area;
                } else {
                    area = { 0, 0, target.width, target.height };
                }
            }
            return read_pixels(frame, target, area);
        }

        bool read_pixels(DisplayFrame& frame, const Target& target, HostRectangle area)
        {
            draws_since_flush_ = 0;
            frame.width = area.width;
            frame.height = area.height;
            if (!area.width || !area.height) {
                // A readback ordinarily waits for completion. Preserve that
                // boundary even when the scissor has no pixels to transfer.
                glFinish();
                return glGetError() == GL_NO_ERROR;
            }
            frame.pixels.resize(std::size_t { frame.width } * frame.height);
            glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
            if (target.native_argb_readback) {
                glReadPixels(area.x, area.y, static_cast<GLsizei>(frame.width),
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
            glReadPixels(area.x, area.y, static_cast<GLsizei>(frame.width),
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

    private:
        // The executor alone touches GL names and fences. The renderer retains
        // the last reference, even if a prepared packet is cancelled off-thread.
        void wait_reader(Export& image)
        {
            if (image.reader) {
                sampling_.wait(image.reader, 0, GL_TIMEOUT_IGNORED);
                sampling_.release(std::exchange(image.reader, nullptr));
            }
        }

        void collect_exports()
        {
            std::erase_if(retired_, [&](const auto& image) {
                if (image.use_count() != 1)
                    return false;
                wait_reader(*image);
                glDeleteTextures(1, &image->color);
                return true;
            });
        }

        bool prepare_write(Target& target)
        {
            wait_reader(*target.exported);
            if (target.exported.use_count() == 1 && !target.exported->orphan) {
                target.exported.reset();
                return true;
            }
            // A prepared reader has not necessarily reached the FIFO yet.
            // Preserve its exact incarnation, including untouched baseline rows.
            GLuint fresh {};
            glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
            glGenTextures(1, &fresh);
            glBindTexture(GL_TEXTURE_2D, fresh);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(texture_format_),
                static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height), 0,
                texture_format_, GL_UNSIGNED_BYTE, nullptr);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height));
            if (glGetError() != GL_NO_ERROR) {
                glDeleteTextures(1, &fresh);
                return false;
            }
            retired_.push_back(std::move(target.exported));
            target.color = fresh;
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                GL_TEXTURE_2D, fresh, 0);
            return glGetError() == GL_NO_ERROR;
        }

        struct SampleBindings {
            EglProgramRenderer& renderer;
            const GlesProgramDraw& draw;
            std::size_t bound {};
            bool issued {};

            bool bind()
            {
                auto& api = renderer.sampling_;
                for (const auto& sample : draw.deferred_samples) {
                    auto* image = dynamic_cast<Export*>(sample.texture.get());
                    if (!image || sample.unit >= draw.textures.size())
                        return false;
                    auto& source = *image->owner;
                    if (&source != &renderer) {
                        // Fence only on actual cross-context use. Release-none
                        // contexts require an explicit flush AFTER the fence.
                        if (!renderer.group_ || renderer.group_ != source.group_ ||
                            !api.cross_context() || !Binding(source))
                            return false;
                        auto ready = api.fence(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                        glFlush();
                        if (!Binding(renderer)) {
                            if (ready)
                                api.release(ready);
                            return false;
                        }
                        if (!ready)
                            return false;
                        api.wait(ready, 0, GL_TIMEOUT_IGNORED);
                        api.release(ready);
                    }
                    const auto unit = static_cast<GLuint>(sample.unit);
                    glActiveTexture(GL_TEXTURE0 + unit);
                    glBindTexture(GL_TEXTURE_2D, image->color);
                    auto& object = renderer.samplers_[unit];
                    if (api.samplers()) {
                        if (!object)
                            api.generate(1, &object);
                        api.bind(unit, object);
                    }
                    ++bound;
                    const auto set = [&](GLenum name, GLenum value) {
                        if (api.samplers())
                            api.parameter(object, name, static_cast<GLint>(value));
                        else
                            glTexParameteri(GL_TEXTURE_2D, name, static_cast<GLint>(value));
                    };
                    set(GL_TEXTURE_MIN_FILTER, sample.sampler.min_filter);
                    set(GL_TEXTURE_MAG_FILTER, sample.sampler.mag_filter);
                    set(GL_TEXTURE_WRAP_S, sample.sampler.wrap_s);
                    set(GL_TEXTURE_WRAP_T, sample.sampler.wrap_t);
                }
                return true;
            }

            bool finish()
            {
                auto& api = renderer.sampling_;
                bool ok = true;
                bool flush = false;
                while (bound) {
                    const auto& sample = draw.deferred_samples[--bound];
                    auto& image = static_cast<Export&>(*sample.texture);
                    const auto unit = static_cast<GLuint>(sample.unit);
                    glActiveTexture(GL_TEXTURE0 + unit);
                    if (api.samplers()) {
                        api.bind(unit, 0);
                    } else {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                    }
                    glBindTexture(GL_TEXTURE_2D, 0);
                    if (issued && image.owner != &renderer) {
                        // Chain readers only after issuing the draw. A failed
                        // preparation must not lose the previous dependency.
                        renderer.wait_reader(image);
                        image.reader = api.fence(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                        flush = true;
                        if (!image.reader) {
                            image.orphan = true;
                            ok = false;
                        }
                    }
                }
                if (flush)
                    glFlush();
                return ok;
            }
            ~SampleBindings() { finish(); }
        };

        void trim_caches(GlesRenderTargetKey drawing)
        {
            constexpr std::size_t maximum_targets = 8U;
            constexpr std::size_t texture_budget = 64U * 1024U * 1024U;
            while (targets_.size() > maximum_targets) {
                auto oldest = targets_.end();
                for (auto entry = targets_.begin(); entry != targets_.end(); ++entry) {
                    // A private pass can run between two draws to the pending
                    // IOSurface. Neither attachment is evictable during that pass.
                    if (entry->first == drawing || (deferred_cpu_ && deferred_cpu_->target == entry->first))
                        continue;
#if defined(__linux__) && !defined(__ANDROID__)
                    const auto* fd = dynamic_cast<const EglFdProgramTarget*>(entry->second.shared_target.get());
                    if (fd && fd->pinned())
                        continue;
#endif
                    if (oldest == targets_.end() || entry->second.last_used < oldest->second.last_used)
                        oldest = entry;
                }
                if (oldest == targets_.end())
                    break;
                destroy(oldest->second);
                targets_.erase(oldest);
            }
            while (texture_bytes_ > texture_budget && textures_.size() > 1U) {
                const auto oldest = std::min_element(textures_.begin(),
                    textures_.end(), [](const auto& a, const auto& b) {
                        return a.second.last_used < b.second.last_used;
                    });
                texture_bytes_ -= oldest->second.bytes;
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
        void destroy(Target& target)
        {
            if (target.exported) {
                wait_reader(*target.exported);
                if (target.exported.use_count() > 1) {
                    retired_.push_back(std::move(target.exported));
                    target.color = 0;
                }
                target.exported.reset();
            }
            target.fetch.release();
            if (target.framebuffer)
                glDeleteFramebuffers(1, &target.framebuffer);
            if (target.color)
                glDeleteTextures(1, &target.color);
            if (target.depth)
                glDeleteRenderbuffers(1, &target.depth);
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
            case GL_BOOL_VEC2:
                glUniform2fv(
                    active.location, static_cast<GLsizei>(count / 2U), data);
                break;
            case GL_FLOAT_VEC3:
            case GL_BOOL_VEC3:
                glUniform3fv(
                    active.location, static_cast<GLsizei>(count / 3U), data);
                break;
            case GL_FLOAT_VEC4:
            case GL_BOOL_VEC4:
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
        std::shared_ptr<ShareGroup> group_;
        SamplingApi sampling_;
        std::array<GLuint, gles_abi::programmable_texture_unit_count> samplers_ {};
        std::vector<std::shared_ptr<Export>> retired_;
        std::shared_ptr<EglDisplayOwner> display_owner_;
        EGLDisplay display_ { EGL_NO_DISPLAY };
        EGLContext context_ { EGL_NO_CONTEXT };
        EGLSurface surface_ { EGL_NO_SURFACE };
        GLuint attribute_buffer_ { };
        GLuint index_buffer_ { };
        static_assert(gles_abi::maximum_vertex_attributes <=
            std::numeric_limits<std::uint32_t>::digits);
        std::uint32_t enabled_vertex_arrays_ { };
        GLenum texture_format_ { GL_RGBA };
        bool native_framebuffer_fetch_ {}, uint_indices_ {};
        GLint fetch_texture_unit_ { -1 };
        std::string name_;
        mutable std::mutex mutex_;
        std::map<std::uint32_t, Program> programs_;
        std::map<std::uint32_t, Texture> textures_;
        std::size_t texture_bytes_ { };
        std::map<GlesRenderTargetKey, Target> targets_;
        std::optional<DeferredCpuBatch> deferred_cpu_;
        std::optional<DeferredCpuIdentity> failed_cpu_draw_;
        std::array<GLint, 2> viewport_limit_ { };
        GlesProgramTarget::Api native_program_target_ {
            GlesProgramTarget::Api::None
        };
        GlesProgramTarget::DeviceIdentity program_device_ { };
        bool dedicated_thread_ { };
        std::array<float, 4> blend_constant_ {};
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
