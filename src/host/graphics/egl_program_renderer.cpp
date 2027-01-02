// SPDX-License-Identifier: GPL-3.0-or-later

#include "vulkan_program_transfer.hpp"
#include "egl_program_renderer.hpp"
#include "egl_rectangle.hpp"
#include "egl_shader_source.hpp"
#include "readback_pixels.hpp"
#include "egl_framebuffer_fetch.hpp"
#include "egl_program_target.hpp"
#if defined(__linux__) && !defined(__ANDROID__)
#include "egl_fd_program_target.hpp"
#endif
#include "graphics/display.hpp"
#include "graphics/gles_clip_position.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/gles_texture_formats.hpp"
#if defined(__ANDROID__)
#include "egl_android_program_target.hpp"
#include "egl_pending_samples.hpp"
#include "graphics/surface_store.hpp"
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#endif

#include "graphics/gles_vertex_format.hpp"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

namespace ilemu {
bool draw_program_fetch(std::array<GLuint, 3>& storage, const GlesProgramDraw& draw,
    GLenum mode, GLuint index_buffer, GLuint unit, std::uint32_t width, std::uint32_t height,
    const GlesRasterState& raster, bool uint_indices, std::optional<GLuint> position, bool xy_only);

namespace {
#if defined(__ANDROID__)
    // A native fence already flushes at every published AHB. Avoid breaking
    // a tiled pass into eight submissions on release-flush drivers.
    constexpr std::uint32_t maximum_draws_per_submission = 128;
#else
    constexpr std::uint32_t maximum_draws_per_submission = 16;
#endif

    // Ordinary EGL contexts do not guarantee KHR_debug error delivery.
    // Check each operation and leave no error flags for the next issuer.
    bool drain_gl_errors()
    {
        bool clean = true;
        while (glGetError() != GL_NO_ERROR)
            clean = false;
        return clean;
    }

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
        const auto bytes = draw.bytes_for(*attribute);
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
        const auto ordered = egl_shader::order_directives(source);
        if (!ordered.empty())
            source = ordered;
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
        ScopedShader() = default;
        ~ScopedShader()
        {
            if (name)
                glDeleteShader(name);
        }
        ScopedShader(const ScopedShader&) = delete;
        ScopedShader& operator=(const ScopedShader&) = delete;
        GLuint name {};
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

    // Android exposes GLES 3 through the EGL dispatch table. Keep the
    // application link interface compatible with GLESv2-only devices.
    struct Es3Functions {
        PFNGLDRAWARRAYSINSTANCEDPROC DrawArraysInstanced { };
        PFNGLDRAWELEMENTSINSTANCEDPROC DrawElementsInstanced { };
        PFNGLVERTEXATTRIBDIVISORPROC VertexAttribDivisor { };
        PFNGLVERTEXATTRIBIPOINTERPROC VertexAttribIPointer { };
        PFNGLVERTEXATTRIBI4IVPROC VertexAttribI4iv { };
        PFNGLVERTEXATTRIBI4UIVPROC VertexAttribI4uiv { };
        PFNGLUNIFORM1UIVPROC Uniform1uiv { };
        PFNGLUNIFORM2UIVPROC Uniform2uiv { };
        PFNGLUNIFORM3UIVPROC Uniform3uiv { };
        PFNGLUNIFORM4UIVPROC Uniform4uiv { };
        PFNGLUNIFORMMATRIX2X3FVPROC UniformMatrix2x3fv { };
        PFNGLUNIFORMMATRIX3X2FVPROC UniformMatrix3x2fv { };
        PFNGLUNIFORMMATRIX2X4FVPROC UniformMatrix2x4fv { };
        PFNGLUNIFORMMATRIX4X2FVPROC UniformMatrix4x2fv { };
        PFNGLUNIFORMMATRIX3X4FVPROC UniformMatrix3x4fv { };
        PFNGLUNIFORMMATRIX4X3FVPROC UniformMatrix4x3fv { };
        PFNGLDRAWBUFFERSPROC DrawBuffers { };
        PFNGLREADBUFFERPROC ReadBuffer { };
        PFNGLBLITFRAMEBUFFERPROC BlitFramebuffer { };
        PFNGLCLEARBUFFERIVPROC ClearBufferiv { };
        PFNGLCLEARBUFFERUIVPROC ClearBufferuiv { };
        PFNGLCLEARBUFFERFVPROC ClearBufferfv { };
        PFNGLCLEARBUFFERFIPROC ClearBufferfi { };
        PFNGLBINDBUFFERBASEPROC BindBufferBase { };
        PFNGLBINDBUFFERRANGEPROC BindBufferRange { };
        PFNGLGETUNIFORMBLOCKINDEXPROC GetUniformBlockIndex { };
        PFNGLUNIFORMBLOCKBINDINGPROC UniformBlockBinding { };
        PFNGLGETACTIVEUNIFORMBLOCKIVPROC GetActiveUniformBlockiv { };
        PFNGLGETACTIVEUNIFORMBLOCKNAMEPROC GetActiveUniformBlockName { };
        PFNGLGETUNIFORMINDICESPROC GetUniformIndices { };
        PFNGLGETACTIVEUNIFORMSIVPROC GetActiveUniformsiv { };
        PFNGLGETFRAGDATALOCATIONPROC GetFragDataLocation { };
        PFNGLTEXIMAGE3DPROC TexImage3D { };
        PFNGLTEXSUBIMAGE3DPROC TexSubImage3D { };
        PFNGLGENQUERIESPROC GenQueries {};
        PFNGLDELETEQUERIESPROC DeleteQueries {};
        PFNGLBEGINQUERYPROC BeginQuery {};
        PFNGLENDQUERYPROC EndQuery {};
        PFNGLGETQUERYOBJECTUIVPROC GetQueryObjectuiv {};

        bool queries() const
        {
            return GenQueries && DeleteQueries && BeginQuery && EndQuery && GetQueryObjectuiv;
        }
        void load_queries(bool ext)
        {
            GenQueries = reinterpret_cast<PFNGLGENQUERIESPROC>(eglGetProcAddress(ext ? "glGenQueriesEXT" : "glGenQueries"));
            DeleteQueries = reinterpret_cast<PFNGLDELETEQUERIESPROC>(eglGetProcAddress(ext ? "glDeleteQueriesEXT" : "glDeleteQueries"));
            BeginQuery = reinterpret_cast<PFNGLBEGINQUERYPROC>(eglGetProcAddress(ext ? "glBeginQueryEXT" : "glBeginQuery"));
            EndQuery = reinterpret_cast<PFNGLENDQUERYPROC>(eglGetProcAddress(ext ? "glEndQueryEXT" : "glEndQuery"));
            GetQueryObjectuiv = reinterpret_cast<PFNGLGETQUERYOBJECTUIVPROC>(eglGetProcAddress(ext ? "glGetQueryObjectuivEXT" : "glGetQueryObjectuiv"));
        }
        PFNGLGENSAMPLERSPROC GenSamplers { };
        PFNGLDELETESAMPLERSPROC DeleteSamplers { };
        PFNGLBINDSAMPLERPROC BindSampler { };
        PFNGLSAMPLERPARAMETERIPROC SamplerParameteri { };
        PFNGLSAMPLERPARAMETERFPROC SamplerParameterf { };
        PFNGLBUFFERSTORAGEEXTPROC BufferStorageEXT {};
        PFNGLFENCESYNCPROC FenceSync {};
        PFNGLCLIENTWAITSYNCPROC ClientWaitSync {};
        PFNGLDELETESYNCPROC DeleteSync {};
        PFNGLMAPBUFFERRANGEPROC MapBufferRange { };
        PFNGLUNMAPBUFFERPROC UnmapBuffer { };
        PFNGLPROGRAMPARAMETERIPROC ProgramParameteri {};
        PFNGLGETPROGRAMBINARYPROC GetProgramBinary {};
        PFNGLPROGRAMBINARYPROC ProgramBinary {};

        void load()
        {
            const auto resolve = []<class T>(T& entry, const char* symbol) {
                entry = reinterpret_cast<T>(eglGetProcAddress(symbol));
            };
            resolve(DrawArraysInstanced, "glDrawArraysInstanced");
            resolve(DrawElementsInstanced, "glDrawElementsInstanced");
            resolve(VertexAttribDivisor, "glVertexAttribDivisor");
            resolve(VertexAttribIPointer, "glVertexAttribIPointer");
            resolve(VertexAttribI4iv, "glVertexAttribI4iv");
            resolve(VertexAttribI4uiv, "glVertexAttribI4uiv");
            resolve(Uniform1uiv, "glUniform1uiv");
            resolve(Uniform2uiv, "glUniform2uiv");
            resolve(Uniform3uiv, "glUniform3uiv");
            resolve(Uniform4uiv, "glUniform4uiv");
            resolve(UniformMatrix2x3fv, "glUniformMatrix2x3fv");
            resolve(UniformMatrix3x2fv, "glUniformMatrix3x2fv");
            resolve(UniformMatrix2x4fv, "glUniformMatrix2x4fv");
            resolve(UniformMatrix4x2fv, "glUniformMatrix4x2fv");
            resolve(UniformMatrix3x4fv, "glUniformMatrix3x4fv");
            resolve(UniformMatrix4x3fv, "glUniformMatrix4x3fv");
            resolve(DrawBuffers, "glDrawBuffers");
            resolve(ReadBuffer, "glReadBuffer");
            resolve(BlitFramebuffer, "glBlitFramebuffer");
            resolve(ClearBufferiv, "glClearBufferiv");
            resolve(ClearBufferuiv, "glClearBufferuiv");
            resolve(ClearBufferfv, "glClearBufferfv");
            resolve(ClearBufferfi, "glClearBufferfi");
            resolve(BindBufferBase, "glBindBufferBase");
            resolve(BindBufferRange, "glBindBufferRange");
            resolve(GetUniformBlockIndex, "glGetUniformBlockIndex");
            resolve(UniformBlockBinding, "glUniformBlockBinding");
            resolve(GetActiveUniformBlockiv, "glGetActiveUniformBlockiv");
            resolve(GetActiveUniformBlockName, "glGetActiveUniformBlockName");
            resolve(GetUniformIndices, "glGetUniformIndices");
            resolve(GetActiveUniformsiv, "glGetActiveUniformsiv");
            resolve(GetFragDataLocation, "glGetFragDataLocation");
            resolve(TexImage3D, "glTexImage3D");
            resolve(TexSubImage3D, "glTexSubImage3D");
            resolve(GenSamplers, "glGenSamplers");
            resolve(DeleteSamplers, "glDeleteSamplers");
            resolve(BindSampler, "glBindSampler");
            resolve(SamplerParameteri, "glSamplerParameteri");
            resolve(SamplerParameterf, "glSamplerParameterf");
            resolve(BufferStorageEXT, "glBufferStorageEXT");
            resolve(FenceSync, "glFenceSync");
            resolve(ClientWaitSync, "glClientWaitSync");
            resolve(DeleteSync, "glDeleteSync");
            resolve(MapBufferRange, "glMapBufferRange");
            resolve(UnmapBuffer, "glUnmapBuffer");
            resolve(ProgramParameteri, "glProgramParameteri");
            resolve(GetProgramBinary, "glGetProgramBinary");
            resolve(ProgramBinary, "glProgramBinary");
        }
    };

    // Cache driver binaries only. Every link gets a fresh object and runs
    // ordinary reflection, including the host-only fetch and rectangle uniforms.
    class ProgramBinaryCache {
        struct Binary {
            GLenum format {};
            std::vector<std::byte> bytes;
        };
        struct Entry {
            std::shared_ptr<const Binary> binary;
            std::uint64_t stamp;
        };
        static constexpr GLint maximum_binary = 4 * 1024 * 1024;
        static constexpr std::size_t budget = 64U * 1024U * 1024U;
        std::mutex mutex_;
        std::unordered_map<std::string, Entry> entries_;
        std::size_t bytes_ {};
        std::uint64_t clock_ {};

    public:
        static ProgramBinaryCache& instance()
        {
            static ProgramBinaryCache cache;
            return cache;
        }

        static std::string key(std::string_view driver, std::string_view vertex,
            std::string_view fragment,
            const std::map<std::string, std::uint32_t, std::less<>>& bindings)
        {
            std::string result;
            result.reserve(driver.size() + vertex.size() + fragment.size() + 32);
            const auto append = [&](std::string_view field) {
                result += std::to_string(field.size());
                result += ':';
                result += field;
            };
            append(driver);
            append(vertex);
            append(fragment);
            for (const auto& [attribute, location] : bindings) {
                append(attribute);
                append(std::to_string(location));
            }
            return result;
        }

        GLuint load(const Es3Functions& api, const std::string& key)
        {
            std::shared_ptr<const Binary> binary;
            {
                const std::lock_guard lock { mutex_ };
                const auto it = entries_.find(key);
                if (it == entries_.end())
                    return 0;
                it->second.stamp = ++clock_;
                binary = it->second.binary;
            }
            const auto object = glCreateProgram();
            if (!object)
                return 0;
            api.ProgramBinary(object, binary->format, binary->bytes.data(),
                static_cast<GLsizei>(binary->bytes.size()));
            GLint linked {};
            glGetProgramiv(object, GL_LINK_STATUS, &linked);
            if (drain_gl_errors() && linked)
                return object;
            glDeleteProgram(object);
            // A driver may reject a previously valid binary. Retry from source.
            const std::lock_guard lock { mutex_ };
            const auto it = entries_.find(key);
            if (it != entries_.end() && it->second.binary == binary) {
                bytes_ -= it->first.size() + binary->bytes.capacity();
                entries_.erase(it);
            }
            return 0;
        }

        void store(const Es3Functions& api, std::string key, GLuint object)
        {
            GLint length {};
            glGetProgramiv(object, GL_PROGRAM_BINARY_LENGTH, &length);
            if (!drain_gl_errors() || length <= 0 || length > maximum_binary)
                return;
            auto binary = std::make_shared<Binary>();
            binary->bytes.resize(static_cast<std::size_t>(length));
            GLsizei written {};
            api.GetProgramBinary(object, length, &written, &binary->format, binary->bytes.data());
            if (!drain_gl_errors() || written <= 0 || written > length)
                return;
            binary->bytes.resize(static_cast<std::size_t>(written));
            const auto size = key.size() + binary->bytes.capacity();
            const std::lock_guard lock { mutex_ };
            if (size > budget || entries_.contains(key))
                return;
            while (entries_.size() >= 256 || bytes_ + size > budget) {
                const auto oldest = std::ranges::min_element(entries_, {},
                    [](const auto& item) { return item.second.stamp; });
                bytes_ -= oldest->first.size() + oldest->second.binary->bytes.capacity();
                entries_.erase(oldest);
            }
            entries_.emplace(std::move(key), Entry { std::move(binary), ++clock_ });
            bytes_ += size;
        }
    };

    // One root per executor. Direct callers retain independent namespaces.
    struct ShareGroup {
        std::shared_ptr<EglDisplayOwner> owner;
        EGLContext root;
        ShareGroup(std::shared_ptr<EglDisplayOwner> display, EGLConfig config, const EGLint* attributes)
            : owner(std::move(display)), root(eglCreateContext(owner->display,
                  config, EGL_NO_CONTEXT, attributes)) {}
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
#if defined(__linux__) || defined(__ANDROID__)
        , public GlesPrivateTargetReuse
#endif
    {
        struct UniformHash {
            using is_transparent = void;
            std::size_t operator()(std::string_view name) const noexcept
            {
                return std::hash<std::string_view> {}(name);
            }
        };
        struct Uniform {
            GLint location;
            GLenum type;
        };
        struct CachedUniform {
            std::string name;
            Uniform host { };
            bool valid { };
            std::uint64_t uploaded_revision {};
            // CA frequently restores a previous transform or blur kernel
            // before drawing. Compare up to a full mat4, including -0 and
            // NaN payloads. Larger arrays still use the revision check.
            std::array<std::uint32_t, 16> bits {};
            std::uint32_t type {};
            std::uint8_t size {};
            bool integer {};

            bool changed(const GlesProgramState::UniformValue& value)
            {
                const bool integral = value.integer || !value.integers.empty();
                const auto data = integral ? std::as_bytes(std::span { value.integers }) :
                    !value.values.empty() ? std::as_bytes(std::span { value.values }) :
                                            std::as_bytes(std::span { value.unsigned_values });
                if (data.empty() || data.size() > sizeof(bits) ||
                    (!value.type && (integral ? value.integers.size() != 1 ||
                        value.integer != value.integers.front() : value.value_count != value.values.size()))) {
                    size = 0;
                    return true;
                }
                if (size == data.size() && integer == integral && type == value.type &&
                    std::memcmp(bits.data(), data.data(), data.size()) == 0)
                    return false;
                size = static_cast<std::uint8_t>(data.size());
                integer = integral;
                type = value.type;
                std::memcpy(bits.data(), data.data(), data.size());
                return true;
            }
        };
        // Cache successful, immutable stages by the exact driver input. A
        // family of blur variants often shares one vertex shader. Keep the
        // stages separate so compiling the fragment cannot evict its vertex.
        struct Stage {
            std::string source;
            GLuint object {};
            std::uint64_t used {};
            bool empty_log {};
        };
        std::array<std::array<Stage, 12>, 2> stages_ {};
        std::uint64_t stage_clock_ {};

        GLuint compile_stage(GLenum type, std::string_view source, ScopedShader& temporary,
            Stage** retained = nullptr)
        {
            auto& stages = stages_[type == GL_VERTEX_SHADER ? 0U : 1U];
            const bool cache = dedicated_thread_ && source.size() <= 64U * 1024U;
            if (cache) {
                for (auto& stage : stages) {
                    if (stage.object && stage.source == source) {
                        stage.used = ++stage_clock_;
                        if (retained)
                            *retained = &stage;
                        return stage.object;
                    }
                }
            }
            const GlesWorkTrace trace { "EGL shader compilation" };
            temporary.name = glCreateShader(type);
            if (!temporary.name || !compile_bound_shader(temporary.name, source))
                return 0;
            if (!cache)
                return temporary.name;
            auto& victim = *std::ranges::min_element(stages, {}, &Stage::used);
            try {
                victim.source.assign(source);
            } catch (const std::bad_alloc&) {
                return temporary.name;
            }
            if (victim.object)
                glDeleteShader(victim.object);
            victim.object = std::exchange(temporary.name, 0U);
            victim.used = ++stage_clock_;
            victim.empty_log = false;
            if (retained)
                *retained = &victim;
            return victim.object;
        }

        // A repeated link still creates a fresh GL program and resets uniforms.
        // Key the pure translation by both post-fetch stages.
        struct RectangleLink {
            std::string vertex, fragment;
            EglRectangleSource metadata;
            std::string lowered_vertex, lowered_fragment;

            RectangleLink(std::string_view vs, std::string_view fs)
                : vertex(vs), fragment(fs), metadata(vs, fs),
                  lowered_vertex(metadata.lower(vs)), lowered_fragment(metadata.lower(fs)) {}
        };
        std::optional<RectangleLink> rectangle_link_;
        // Compile and link normally see the same fragment back to back.
        // Keep one bounded translation for emulated framebuffer fetch so
        // both calls need only one comment scan and regex rewrite.
        struct FetchTranslation {
            std::string source;
            EglFramebufferFetchSource result;
        };
        std::optional<FetchTranslation> last_fetch_;

        const EglFramebufferFetchSource& prepare_fetch(
            std::string_view source, EglFramebufferFetchSource& scratch)
        {
            if (last_fetch_ && last_fetch_->source == source)
                return last_fetch_->result;
            scratch = EglFramebufferFetchSource::prepare(source, native_framebuffer_fetch_);
            constexpr std::size_t limit = 64U * 1024U;
            if (native_framebuffer_fetch_ || source.size() > limit || scratch.fragment.size() > limit ||
                !scratch.error.empty() || scratch.fragment == source)
                return scratch;
            try {
                last_fetch_.emplace(FetchTranslation { std::string { source }, std::move(scratch) });
                return last_fetch_->result;
            } catch (const std::bad_alloc&) {
                return scratch;
            }
        }

        struct Rectangle {
            std::string name;
            GLint location;
            std::size_t index, unit {};
            std::uint32_t width {}, height {};
        };
        struct Program {
            std::vector<Rectangle> rectangles;
            std::vector<CachedUniform> locations;
            std::unordered_map<std::int32_t, CachedUniform> sparse_locations;
            std::uint64_t uploaded_uniforms_revision {};
            GLuint object { };
            std::unordered_map<std::string, Uniform, UniformHash, std::equal_to<>> uniforms;
            std::optional<ClipPosition> clip_position;
            bool deferred_cpu_compatible { };
            GLint fetch_sampler { -1 }, fetch_inverse_size { -1 };
            std::uint32_t fetch_width {}, fetch_height {};
        };
        struct Parameters {
            GlesResourceStore::Sampler sampler;
            std::uint32_t base, maximum;
            std::array<std::uint32_t, 4> swizzle;
            bool operator==(const Parameters&) const = default;
        };
        struct FlippedRows {
            GLuint texture {}, framebuffer {};
            std::uint64_t generation {};
        };
        struct DeferredCpuBatch {
            GlesRenderTargetKey target;
            std::uint64_t sequence;
            HostRectangle area; // GL coordinates until readback finishes.
        };
        struct Export final : GlesDeferredTexture {
            EglProgramRenderer* owner {};
            GLuint color {};
            GLsync reader {};
            bool orphan {};
        };
#if defined(__ANDROID__)
        // A zero-filled private texture has no external producer to wait on.
        // Keep its native owner for publication, without acquiring an AHB.
        struct PrivateColor final : GlesProgramTarget {
            PrivateColor(std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface,
                bool covered) : GlesProgramTarget(std::move(owner), std::move(surface)), overwrite(covered) {}
            Api api() const override { return Api::None; }
            std::shared_ptr<GlesProgramTarget> acquire() const
            {
                return owner_->capture_program_target(surface_, true, GlesRenderer::ProgramTargetLoad::Overwrite);
            }
            bool overwrite;
        };
#endif
        struct Target {
            std::uint64_t failed_sequence {};
            std::shared_ptr<Export> exported;
            std::uint64_t cpu_frame_sequence { };
            std::optional<std::array<std::int32_t, 4>> color_write_bounds;
            FlippedRows flipped;
            std::uint64_t write_generation {};
            bool dirty { };
            std::optional<Parameters> sample_parameters;
            GLuint framebuffer { }, color { }, depth { };
            std::uint32_t width { }, height { };
            bool stencil { };
            std::weak_ptr<const void> stencil_identity, depth_identity;
            std::uint64_t stencil_generation { };
            std::uint64_t depth_generation {
                std::numeric_limits<std::uint64_t>::max()
            };
            std::uint64_t last_used { };
            bool inverted_vertical { };
            bool native_argb_readback { };
            bool published { };
            bool complete { false };
#if defined(__ANDROID__)
            // A FIFO target often alternates between two or three AHBs. Keys
            // are EGLImage lifetimes, never recyclable GL names or raw handles.
            // Weak entries cannot pin a reader or keep a pool allocation live.
            std::array<std::weak_ptr<void>, 3> validated_images {};
            std::weak_ptr<AndroidProgramTarget> native_input;
            std::shared_ptr<PrivateColor> private_color;
            bool discarded {};
            bool private_spare {};
#endif
            void invalidate_attachments()
            {
                complete = false;
#if defined(__ANDROID__)
                validated_images = {};
#endif
            }
            std::array<GLuint, 3> fetch {}; // texture, allocated width and height
            std::unique_ptr<EglProgramTarget> shared_target;
        };
        // Indexed bindings survive both glUseProgram and framebuffer changes.
        // Unwind even partially installed draws before releasing the context.
        struct DrawBindings {
            EglProgramRenderer& renderer;
            const Es3Functions& api;
            const GlesProgramDraw& draw;
            std::uint32_t divisors {};

            ~DrawBindings()
            {
                if (renderer.dedicated_thread_ && draw.uniform_buffers.empty() && !divisors)
                    return;
                if (!renderer.ensure_current())
                    return;
                if (!renderer.dedicated_thread_)
                    renderer.unbind_samplers();
                if (api.BindBufferBase)
                    for (const auto& block : draw.uniform_buffers)
                        if (block.binding < gles_abi::uniform_bindings)
                            api.BindBufferBase(GL_UNIFORM_BUFFER, block.binding, 0);
                for (; divisors; divisors &= divisors - 1)
                    api.VertexAttribDivisor(static_cast<GLuint>(std::countr_zero(divisors)), 0);
            }
        };
        // The cached primary image always occupies slot zero between draws.
        // Restore it even on a failed upload or draw.
        struct DrawBuffers {
            EglProgramRenderer& renderer;
            const Es3Functions& api;
            Target& target;
            std::array<GLuint, gles_abi::draw_buffer_count> textures { };
            std::uint32_t primary { };
            bool active { };

            ~DrawBuffers()
            {
                if (!active || !renderer.ensure_current())
                    return;
                target.invalidate_attachments();
                renderer.gl_error_clean_ = false;
                renderer.bind_framebuffer(target.framebuffer);
                for (auto i = 1U; i < textures.size(); ++i) {
                    if (textures[i] || i == primary)
                        glFramebufferTexture2D(GL_FRAMEBUFFER,
                            GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, 0, 0);
                    if (textures[i])
                        renderer.delete_texture(textures[i]);
                }
                if (primary)
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                        GL_TEXTURE_2D, target.color, 0);
                constexpr GLenum first = GL_COLOR_ATTACHMENT0;
                api.DrawBuffers(1, &first);
                api.ReadBuffer(first);
            }
        };
        struct Texture {
            std::optional<Parameters> parameters;
            GLuint object { };
            bool single_level0 {};
            std::uint64_t single_level0_rev {};
            std::unordered_map<std::uint32_t, std::uint64_t> revisions;
            std::unordered_map<std::uint32_t, std::size_t> sizes;
            std::unordered_map<std::uint32_t, GLenum> storage_formats;
            std::size_t bytes { };
            std::uint64_t last_used { };
        };
        struct RasterCache {
            std::optional<bool> dither;
            std::optional<std::array<float, 4>> clear_color;
            std::optional<float> clear_depth;
            std::optional<GLint> clear_stencil;
            std::optional<GLuint> program;
            std::optional<std::array<GLint, 4>> viewport;
            std::optional<bool> scissor_enabled;
            std::optional<std::array<GLint, 4>> scissor_box;
            std::optional<float> line_width;
            std::optional<std::array<float, 4>> blend_color;
            std::optional<bool> blend_enabled;
            std::optional<std::array<GLuint, 4>> blend_func;
            std::optional<bool> polygon_enabled;
            std::optional<std::array<float, 2>> polygon_offset;
            std::optional<bool> stencil_test;
            std::optional<std::tuple<GLuint, GLint, GLuint>> front_func;
            std::optional<std::tuple<GLuint, GLint, GLuint>> back_func;
            std::optional<std::array<GLuint, 3>> front_op;
            std::optional<std::array<GLuint, 3>> back_op;
            std::optional<GLuint> front_mask;
            std::optional<GLuint> back_mask;
            std::optional<std::array<GLuint, 2>> blend_equation;
            std::optional<bool> cull_enabled;
            std::optional<GLuint> cull_mode;
            std::optional<GLuint> front_face;
            std::optional<std::array<bool, 4>> color_mask;
            std::optional<std::array<float, 2>> depth_range;
            std::optional<bool> depth_mask;
            std::optional<GLuint> depth_func;
            std::optional<bool> depth_test;
        } raster_;

        template <class T>
        static bool update(
            std::optional<T>& cached, const std::type_identity_t<T>& value)
        {
            if (cached && *cached == value)
                return false;
            cached = value;
            return true;
        }

        struct StreamRing {
            std::size_t cursor { };
            bool allocated { };

            std::size_t upload(GLenum target, std::span<const std::byte> data,
                std::size_t capacity, const Es3Functions& es3)
            {
                if (data.empty())
                    return 0;
                const auto size = static_cast<GLsizeiptr>(data.size());
                const bool map_range =
                    es3.MapBufferRange && es3.UnmapBuffer;
                if (!map_range || data.size() > capacity) {
                    glBufferData(target, size, data.data(), GL_STREAM_DRAW);
                    if (!drain_gl_errors())
                        throw std::runtime_error { "allocate EGL stream buffer" };
                    *this = { };
                    return 0;
                }
                if (!allocated || data.size() > capacity - cursor) {
                    glBufferData(target, static_cast<GLsizeiptr>(capacity),
                        nullptr, GL_STREAM_DRAW);
                    if (!drain_gl_errors())
                        throw std::runtime_error { "allocate EGL stream ring" };
                    allocated = true;
                    cursor = 0;
                }
                const auto offset = cursor;
                if (void* mapped = es3.MapBufferRange(target,
                        static_cast<GLintptr>(offset), size,
                        GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT)) {
                    std::memcpy(mapped, data.data(), data.size());
                    if (es3.UnmapBuffer(target) == GL_TRUE) {
                        cursor = (offset + data.size() + 15U) & ~std::size_t { 15U };
                        return offset;
                    }
                }
                glBufferData(target, size, data.data(), GL_STREAM_DRAW);
                if (!drain_gl_errors())
                    throw std::runtime_error { "recover EGL stream buffer" };
                *this = { };
                return 0;
            }
        } attribute_ring_, index_ring_;

        struct PersistentRing {
            static constexpr std::size_t slice_size = 512U * 1024U;
            std::array<GLsync, 8> fences {};
            GLuint buffer {};
            std::byte* mapping {};
            std::size_t slice {}, cursor {};
            bool enabled {};
        } persistent_;

        // Fence a slice only after its final draw. No driver synchronization
        // is needed for subsequent disjoint writes until that slice is reused.
        std::optional<std::size_t> reserve_stream(std::size_t bytes)
        {
            auto& ring = persistent_;
            if (!ring.enabled || !bytes || bytes > ring.slice_size)
                return std::nullopt;
            if (!ring.mapping) {
                constexpr auto flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT |
                    GL_MAP_COHERENT_BIT_EXT;
                const auto capacity = static_cast<GLsizeiptr>(ring.slice_size * ring.fences.size());
                glGenBuffers(1, &ring.buffer);
                bind_buffer(GL_ARRAY_BUFFER, ring.buffer);
                es3_.BufferStorageEXT(GL_ARRAY_BUFFER, capacity, nullptr, flags);
                ring.mapping = static_cast<std::byte*>(
                    es3_.MapBufferRange(GL_ARRAY_BUFFER, 0, capacity, flags));
                if (!ring.mapping) {
                    ring.enabled = false;
                    return std::nullopt;
                }
            }
            if (bytes > ring.slice_size - ring.cursor) {
                auto& fence = ring.fences[ring.slice];
                if (!fence)
                    fence = es3_.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                if (!fence) {
                    ring.enabled = false;
                    return std::nullopt;
                }
                // Seal even the unused tail: after a timeout a smaller draw
                // must not append writes behind this slice's existing fence.
                ring.cursor = ring.slice_size;
                const auto acquire = [&](std::size_t slot, GLuint64 timeout) {
                    auto& previous = ring.fences[slot];
                    if (previous) {
                        const auto status = es3_.ClientWaitSync(previous,
                            timeout ? GL_SYNC_FLUSH_COMMANDS_BIT : 0, timeout);
                        if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
                            return false;
                        es3_.DeleteSync(previous);
                        previous = nullptr;
                    }
                    ring.slice = slot;
                    return true;
                };
                const auto next = (ring.slice + 1) % ring.fences.size();
                bool acquired = false;
                for (std::size_t i = 0; i < ring.fences.size() && !acquired; ++i)
                    acquired = acquire((next + i) % ring.fences.size(), 0);
                // Leave the full slice fenced on timeout. The ordinary stream
                // buffers handle this draw and a later reservation retries.
                if (!acquired && !acquire(next, 100'000))
                    return std::nullopt;
                ring.cursor = 0;
            }
            const auto offset = ring.slice * ring.slice_size + ring.cursor;
            ring.cursor = (ring.cursor + bytes + 15U) & ~std::size_t { 15U };
            return offset;
        }

        // A deferred texture may temporarily make its producer current.
        // Keep the executor's binding hint in sync even on restoration failure.
        bool ensure_current() noexcept
        {
            if (dedicated_thread_ && context_bound_ == context_)
                return true;
            if (eglGetCurrentContext() != context_ &&
                !eglMakeCurrent(display_, surface_, surface_, context_)) {
                context_bound_ = EGL_NO_CONTEXT;
                gl_error_clean_ = false;
                return false;
            }
            context_bound_ = context_;
            return true;
        }

        class Binding {
        public:
            explicit Binding(EglProgramRenderer& renderer, bool drawing = false)
                : renderer_ { renderer }
            {
                if (!drawing)
                    renderer_.gl_error_clean_ = false;
                valid_ = renderer_.dedicated_thread_ ? context_bound_ == renderer_.context_
                    : eglGetCurrentContext() == renderer_.context_;
                already_current = valid_;
                const bool reset = !valid_ || !renderer_.dedicated_thread_;
                if (!valid_)
                    valid_ =
                        eglMakeCurrent(renderer_.display_, renderer_.surface_,
                            renderer_.surface_, renderer_.context_) == EGL_TRUE;
                context_bound_ = valid_ ? renderer_.context_ : EGL_NO_CONTEXT;
                if (valid_ && reset)
                    renderer_.invalidate_state();
            }
            ~Binding()
            {
                if (valid_ && !renderer_.dedicated_thread_ &&
                    eglGetCurrentContext() == renderer_.context_) {
                    renderer_.bound_framebuffer_ = 0;
                    context_bound_ = EGL_NO_CONTEXT;
                    eglMakeCurrent(renderer_.display_, EGL_NO_SURFACE,
                        EGL_NO_SURFACE, EGL_NO_CONTEXT);
                }
            }
            bool already_current {};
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
                for (const EGLint version : { 3, 2 }) {
                    const EGLint attributes[] { EGL_SURFACE_TYPE,
                        EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                        version == 3 ? EGL_OPENGL_ES3_BIT_KHR
                                     : EGL_OPENGL_ES2_BIT,
                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                        EGL_ALPHA_SIZE, 8, EGL_NONE };
                    EGLConfig config { };
                    EGLint count { };
                    if (!eglChooseConfig(
                            display_, attributes, &config, 1, &count) ||
                        !count)
                        continue;
                    context_attributes[1] = version;
                    if (gles_on_program_executor()) {
                        static thread_local std::weak_ptr<ShareGroup> groups[2];
                        auto& current = groups[version - 2];
                        group_ = current.lock();
                        if (!group_) {
                            group_ = std::make_shared<ShareGroup>(display_owner_,
                                config, context_attributes.data());
                            current = group_;
                        }
                        if (group_->root != EGL_NO_CONTEXT)
                            context_ = eglCreateContext(display_, config,
                                group_->root, context_attributes.data());
                        if (context_ == EGL_NO_CONTEXT) {
                            group_.reset();
                            eglGetError();
                        }
                    }
                    if (context_ == EGL_NO_CONTEXT)
                        context_ = eglCreateContext(display_, config,
                            EGL_NO_CONTEXT, context_attributes.data());
                    if (context_ == EGL_NO_CONTEXT)
                        continue;
                    surface_ = eglCreatePbufferSurface(
                        display_, config, surface_attributes);
                    if (surface_ != EGL_NO_SURFACE &&
                        eglMakeCurrent(display_, surface_, surface_, context_))
                        break;
                    if (surface_ != EGL_NO_SURFACE)
                        eglDestroySurface(display_, surface_);
                    eglDestroyContext(display_, context_);
                    surface_ = EGL_NO_SURFACE;
                    context_ = EGL_NO_CONTEXT;
                    group_.reset();
                }
                if (context_ == EGL_NO_CONTEXT)
                    throw std::runtime_error {
                        "cannot create host GLES context"
                    };
                Binding binding { *this };
                if (!binding)
                    throw std::runtime_error {
                        "cannot bind host GLES context"
                    };
                const auto* version =
                    reinterpret_cast<const char*>(glGetString(GL_VERSION));
                if (version &&
                    std::string_view { version }.starts_with("OpenGL ES 3.")) {
                    host_es_major_version_ = 3;
                    // EGL proc addresses are context independent. Keep the
                    // version gate per context, including for sampler/sync APIs.
                    static const auto functions = [] {
                        Es3Functions api;
                        SamplingApi sampling;
                        api.load();
                        sampling.load();
                        return std::pair { api, sampling };
                    }();
                    es3_ = functions.first;
                    sampling_ = functions.second;
                }
                GLint attributes { };
                glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attributes);
                attribute_count_ = std::min(static_cast<GLuint>(attributes),
                    static_cast<GLuint>(gles_abi::maximum_vertex_attributes));
                const auto* renderer = glGetString(GL_RENDERER);
                name_ = renderer ? reinterpret_cast<const char*>(renderer)
                                 : "host GLES2";
                if (es3_.ProgramParameteri && es3_.GetProgramBinary && es3_.ProgramBinary) {
                    GLint formats {};
                    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
                    if (drain_gl_errors() && formats > 0 && version)
                        binary_driver_ = name_ + '\n' + version;
                }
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
                if (host_es_major_version_ >= 3 ||
                    extension_list.find(" GL_EXT_occlusion_query_boolean ") != std::string::npos)
                    es3_.load_queries(host_es_major_version_ < 3);
                persistent_.enabled = es3_.BufferStorageEXT && es3_.MapBufferRange &&
                    es3_.FenceSync && es3_.ClientWaitSync && es3_.DeleteSync &&
                    extension_list.find(" GL_EXT_buffer_storage ") != std::string::npos;
                anisotropy_ = extension_list.find(
                                  " GL_EXT_texture_filter_anisotropic ") !=
                              std::string::npos;
                native_framebuffer_fetch_ = extension_list.find(
                    " GL_EXT_shader_framebuffer_fetch ") != std::string::npos;
                uint_indices_ =
                    host_es_major_version_ >= 3 ||
                    extension_list.find(" GL_OES_element_index_uint ") !=
                        std::string::npos;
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
                    extension_list.find(" GL_EXT_texture_format_BGRA8888 ") !=
                        std::string::npos) {
                    texture_format_ = GL_BGRA_EXT;
                }
                // Guest row lengths, skips and PBO offsets are resolved in
                // the frontend. This private context only sees tight rows.
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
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
                delete_texture(feedback_color_);
                for (const auto view : isolated_views_)
                    delete_texture(view);
                for (const auto& [key, program] : programs_) {
                    static_cast<void>(key);
                    glDeleteProgram(program.object);
                }
                for (const auto& stages : stages_)
                    for (const auto& stage : stages)
                        if (stage.object)
                            glDeleteShader(stage.object);
                for (const auto& [key, texture] : textures_) {
                    static_cast<void>(key);
                    glDeleteTextures(1, &texture.object);
                }
                for (auto& [key, target] : targets_) {
                    static_cast<void>(key);
                    destroy(target);
                }
#if defined(__linux__) && !defined(__ANDROID__)
                spare_fd_.reset();
                retire_fd_imports(true);
#endif
                collect_exports();
                if (sampling_.samplers())
                    sampling_.destroy(static_cast<GLsizei>(deferred_samplers_.size()),
                        deferred_samplers_.data());
#if defined(__ANDROID__)
                if (!pending_samples_.empty())
                    glFinish();
                for (auto& entry : cpu_samples_)
                    delete_texture(entry.object);
                for (auto& entry : imports_) {
                    release_flip(entry.flipped);
                    delete_texture(entry.object);
                }
#endif
                if (es3_.DeleteSamplers)
                    es3_.DeleteSamplers(static_cast<GLsizei>(samplers_.size()),
                        samplers_.data());
                glDeleteBuffers(static_cast<GLsizei>(uniform_buffers_.size()),
                    uniform_buffers_.data());
                if (flip_read_framebuffer_)
                    delete_framebuffer(flip_read_framebuffer_);
                for (auto fence : persistent_.fences)
                    if (fence)
                        es3_.DeleteSync(fence);
                if (persistent_.buffer)
                    glDeleteBuffers(1, &persistent_.buffer);
                glDeleteBuffers(1, &attribute_buffer_);
                glDeleteBuffers(1, &index_buffer_);
                glDeleteBuffers(1, &fetch_buffer_);
                context_bound_ = EGL_NO_CONTEXT;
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
            std::lock_guard lock { mutex_ };
            if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) {
                gl_error_clean_ = false;
                return std::nullopt;
            }
            Binding binding { *this };
            if (!binding)
                return std::nullopt;
            drain_gl_errors();
            if (!compiler_available_) {
                GLboolean compiler { };
                glGetBooleanv(GL_SHADER_COMPILER, &compiler);
                if (!drain_gl_errors() || compiler != GL_TRUE)
                    return std::nullopt;
                compiler_available_ = true;
            }

            // The linker uses the same translation for framebuffer fetch.
            EglFramebufferFetchSource scratch;
            if (type == GL_FRAGMENT_SHADER) {
                const auto& fetch = prepare_fetch(source, scratch);
                if (!fetch.error.empty())
                    return CompileResult { false, fetch.error };
                if (!fetch.sampler.empty() && fetch_texture_unit_ < 0)
                    return CompileResult { false, "host has no spare framebuffer-fetch texture unit" };
                source = fetch.fragment;
            }
            std::string lowered;
            if (source.find("2DRect") != source.npos) {
                EglRectangleSource rectangle { source, {} };
                lowered = rectangle.lower(source);
                source = lowered;
            }
            ScopedShader shader;
            Stage* retained = nullptr;
            const auto compiled = compile_stage(type, source, shader, &retained);
            if (!drain_gl_errors() || (!compiled && !shader.name))
                return std::nullopt;
            if (retained && retained->empty_log)
                return CompileResult { true, {} };
            auto log = compile_log(compiled ? compiled : shader.name);
            if (retained && log.empty() && drain_gl_errors())
                retained->empty_log = true;
            return CompileResult { compiled != 0, std::move(log) };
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
            if (!drain_gl_errors()) {
                result.log = "host GLES error before link";
                return result;
            }
            EglFramebufferFetchSource scratch;
            const auto& fetch = prepare_fetch(fragment, scratch);
            if (!fetch.error.empty()) {
                result.log = fetch.error;
                return result;
            }
            if (!fetch.sampler.empty() && fetch_texture_unit_ < 0) {
                result.log = "host has no spare framebuffer-fetch texture unit";
                return result;
            }
            const RectangleLink* translated = nullptr;
            if (vertex.find("2DRect") != vertex.npos ||
                fetch.fragment.find("2DRect") != std::string::npos) {
                if (!rectangle_link_ || rectangle_link_->vertex != vertex ||
                    rectangle_link_->fragment != fetch.fragment)
                    rectangle_link_.emplace(vertex, fetch.fragment);
                translated = &*rectangle_link_;
            }
            const std::string_view vs_source =
                translated ? std::string_view { translated->lowered_vertex } : vertex;
            const std::string_view fs_source = translated ? translated->lowered_fragment : fetch.fragment;
            Program program;
            std::string binary_key;
            if (!binary_driver_.empty()) {
                binary_key = ProgramBinaryCache::key(binary_driver_, vs_source, fs_source, bindings);
                program.object = ProgramBinaryCache::instance().load(es3_, binary_key);
            }
            const bool from_binary = program.object != 0;
            const GlesWorkTrace trace { from_binary ? "EGL cached program reflection" : "EGL source link" };
            if (!from_binary) {
                ScopedShader vertex_shader, fragment_shader;
                const auto vs = compile_stage(GL_VERTEX_SHADER, vs_source, vertex_shader);
                const auto fs = compile_stage(GL_FRAGMENT_SHADER, fs_source, fragment_shader);
                if (!vs || !fs) {
                    if (!vs && vertex_shader.name)
                        result.log += compile_log(vertex_shader.name);
                    if (!fs && fragment_shader.name)
                        result.log += compile_log(fragment_shader.name);
                    return result;
                }
                program.object = glCreateProgram();
                if (!binary_key.empty())
                    es3_.ProgramParameteri(program.object, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
                glAttachShader(program.object, vs);
                glAttachShader(program.object, fs);
                for (const auto& [attribute, location] : bindings)
                    glBindAttribLocation(
                        program.object, location, attribute.c_str());
                glLinkProgram(program.object);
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
            if (active > 0)
                result.active_attributes.reserve(static_cast<std::size_t>(active));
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
            if (active > 0) {
                result.active_uniforms.reserve(static_cast<std::size_t>(active));
                program.uniforms.reserve(static_cast<std::size_t>(active));
            }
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
                const auto base = key.ends_with("[0]") ? key.substr(0, key.size() - 3) : key;
                if (key == fetch.sampler || key == fetch.inverse_size ||
                    (translated && translated->metadata.hidden.contains(base)))
                    continue;
                if (translated && translated->metadata.uniforms.contains(base)) {
                    type = 0x8b63; // GL_SAMPLER_2D_RECT
                    for (GLint element = 0; element < size; ++element) {
                        auto hidden = translated->metadata.uniforms.at(base);
                        if (key != base)
                            hidden += "[" + std::to_string(element) + "]";
                        const auto loc = glGetUniformLocation(program.object, hidden.c_str());
                        if (loc >= 0)
                            program.rectangles.push_back({ base, loc, static_cast<std::size_t>(element) });
                    }
                }
                result.active_uniforms.push_back(
                    { key, type, static_cast<std::uint32_t>(size) });
                if (key.ends_with("[0]"))
                    key.resize(key.size() - 3U);
                program.uniforms.emplace(
                    std::move(key), Uniform { location, type });
            }
            program.deferred_cpu_compatible = fetch.sampler.empty() && deferred_fragment_shader(fragment);
            result.deferred_cpu_compatible = program.deferred_cpu_compatible;
            if (host_es_major_version_ >= 3)
                reflect_es3(program.object, fragment, result);
            if (!drain_gl_errors()) {
                glDeleteProgram(program.object);
                result.log = "host GLES program reflection failed";
                return result;
            }
            if (!from_binary && !binary_key.empty()) {
                try {
                    const GlesWorkTrace binary_trace { "EGL program binary extraction" };
                    ProgramBinaryCache::instance().store(es3_, std::move(binary_key), program.object);
                } catch (const std::bad_alloc&) {
                    // Optional caching must not turn a successful link into a failure.
                }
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
            return drain_gl_errors();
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
            drain_gl_errors();
            glGetShaderPrecisionFormat(shader, type, range, &bits);
            if (!drain_gl_errors())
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
            drain_gl_errors();
            for (std::size_t index = 0; index < parameters.size(); ++index) {
                GLint value { };
                glGetIntegerv(parameters[index], &value);
                if (!drain_gl_errors() || value < 0)
                    return std::nullopt;
                values[index] = static_cast<std::uint32_t>(value);
            }
            GLboolean compiler { };
            glGetBooleanv(GL_SHADER_COMPILER, &compiler);
            if (!drain_gl_errors())
                return std::nullopt;
            GLfloat anisotropy = 1.0F;
            if (anisotropy_)
                glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &anisotropy);
            return Limits { values[0], values[1], values[2], values[3],
                values[4], values[5], values[6], compiler == GL_TRUE,
                native_framebuffer_fetch_ || fetch_texture_unit_ >= 0, es3_.queries(), anisotropy };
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
#if defined(__ANDROID__)
            if (input->api() == GlesProgramTarget::Api::None) {
                auto local = std::dynamic_pointer_cast<PrivateColor>(std::move(input));
                if (!local || local->surface()->key() != key || !state.render_target_inverted_vertical ||
                    !frame.pixels.empty() || local->surface()->descriptor().width != frame.width ||
                    local->surface()->descriptor().height != frame.height)
                    return false;
                return draw_impl(frame, key, draw, mode, state, std::move(local));
            }
#endif
            return input->identity() == program_target_identity() &&
                   draw_impl(frame, key, draw, mode, state, std::move(input));
        }
        // FD targets stay acquired in EGL. Android returns ownership to the
        // Vulkan pool at publication, so only that pool can grant a new write
        // lease. draw_impl reacquires its EGLImage after the lease is granted.
#if defined(__linux__) && !defined(__ANDROID__)
        std::shared_ptr<GlesProgramTarget> reusable_private_target(
            const GlesRenderer& renderer, const HostSurface& surface, std::optional<bool> inverted) override
        {
            const std::lock_guard lock { mutex_ };
            const auto found = targets_.find(surface.key());
            if (found == targets_.end() || (inverted && found->second.inverted_vertical != *inverted))
                return {};
            auto* fd = dynamic_cast<EglFdProgramTarget*>(found->second.shared_target.get());
            return fd ? fd->reusable_input(renderer, surface) : nullptr;
        }
        std::shared_ptr<GlesProgramTarget> recycle_private_target(const GlesRenderer& renderer,
            const std::shared_ptr<HostSurface>& surface, bool inverted, bool overwrite) override
        {
            const std::lock_guard lock { mutex_ };
            return spare_fd_ ? spare_fd_->recycle(renderer, surface, inverted, overwrite) : nullptr;
        }
#endif
#if defined(__ANDROID__)
        std::shared_ptr<GlesProgramTarget> reusable_private_target(
            const GlesRenderer&, const HostSurface&, std::optional<bool>) override { return {}; }
        std::shared_ptr<GlesProgramTarget> recycle_private_target(const GlesRenderer& renderer,
            const std::shared_ptr<HostSurface>& surface, bool inverted, bool overwrite) override
        {
            if (!dedicated_thread_ || host_es_major_version_ < 3 || !inverted || !surface->key().owner ||
                native_program_target_ != GlesProgramTarget::Api::AndroidHardwareBuffer ||
                renderer.program_target_identity() != program_target_identity())
                return {};
            std::lock_guard lock { mutex_ };
            if (targets_.contains(surface->key()))
                return {}; // Preserve any existing depth/stencil attachment.
            // The worker owns the mutable fixed renderer for this FIFO.
            auto owner = std::const_pointer_cast<GlesRenderer>(renderer.weak_from_this().lock());
            return owner ? std::make_shared<PrivateColor>(std::move(owner), surface, overwrite) : nullptr;
        }
        bool supports_resident_parameters() const noexcept override { return true; }
#if defined(ILEMU_HAS_VULKAN)
        GlesProgramImageState* image_state(GlesProgramTarget& target) const noexcept override
        {
            return vulkan_program_image_state(target);
        }
#endif
#endif
        bool supports_uniform_snapshots() const noexcept override { return true; }
        bool supports_feedback_samples(bool multiple) const noexcept override
        {
            return !multiple || sampling_.samplers();
        }

        bool flush_commands() override
        {
            Binding binding { *this, true };
            if (!binding)
                return false;
            glFlush();
            draws_since_flush_ = 0;
            return drain_gl_errors();
        }

        bool finish_commands() override
        {
            // lease_texture can run on the session thread. Do not hold the
            // metadata lock during a device wait on the dedicated FIFO.
            Binding binding { *this, true };
            if (!binding)
                return false;
            glFinish();
            draws_since_flush_ = 0;
            return drain_gl_errors();
        }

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
            if (!deferred_cpu_ ||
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
#if defined(__linux__) && !defined(__ANDROID__)
            struct RecycleGuard {
                std::unique_ptr<EglFdProgramTarget>& spare;
                bool active;
                ~RecycleGuard() { if (active && spare) spare->cancel_recycle(); }
            } recycle_guard { spare_fd_, input && spare_fd_ && spare_fd_->matches(*input) };
#endif
            // Independent private passes do not consume or replace the
            // pending CPU batch. Only its own key requires deferred ordering.
            const bool was_clean = std::exchange(gl_error_clean_, false);
            const bool dependent = deferred && previous_sequence && deferred_cpu_ &&
                deferred_cpu_->target == key;
            auto existing = targets_.find(key);
            const bool has_input = input != nullptr;
#if defined(__ANDROID__)
            std::shared_ptr<PrivateColor> local;
            if (input && input->api() == GlesProgramTarget::Api::None) {
                local = std::static_pointer_cast<PrivateColor>(std::move(input));
                if (existing != targets_.end())
                    return false;
                for (auto& hint : private_spares_) {
                    if (hint.width != frame.width || hint.height != frame.height)
                        continue;
                    const auto spare = targets_.find(hint.key);
                    hint = {};
                    if (spare == targets_.end() || !spare->second.private_spare ||
                        spare->second.width != frame.width || spare->second.height != frame.height)
                        continue;
                    auto node = targets_.extract(spare);
                    node.key() = key;
                    existing = targets_.insert(std::move(node)).position;
                    existing->second.published = false;
                    break;
                }
            }
            // Private texture identities change on every allocation. Reuse
            // the GL names of a discarded color-only pass, never its pixels.
            // The new acquisition still binds its EGLImage, consumes its
            // fence and validates the framebuffer below.
            if (existing == targets_.end() && input && key.owner && dedicated_thread_) {
                for (auto& hint : discarded_) {
                    if (hint.width != frame.width || hint.height != frame.height)
                        continue;
                    const auto spare = targets_.find(hint.key);
                    hint = {};
                    // A trim, resize or another acquisition can stale a hint.
                    if (spare == targets_.end() || !spare->second.discarded ||
                        spare->second.width != frame.width || spare->second.height != frame.height)
                        continue;
                    auto node = targets_.extract(spare);
                    node.key() = key;
                    existing = targets_.insert(std::move(node)).position;
                    break;
                }
            }
#endif
            if (existing != targets_.end() && existing->second.failed_sequence) {
                if (deferred) {
                    *deferred = GlesDeferredDrawStatus::Failed;
                    if (previous_sequence && sequence > existing->second.failed_sequence)
                        existing->second.failed_sequence = sequence;
                }
                return false;
            }
            if (deferred_cpu_ && !deferred && deferred_cpu_->target == key)
                return false;
            const auto fail_dependent = [&] {
                if (dependent) {
                    targets_.at(key).failed_sequence = sequence;
                    deferred_cpu_.reset();
                    *deferred = GlesDeferredDrawStatus::Failed;
                }
                return false;
            };
            Binding binding { *this, true };
            if (!binding)
                return fail_dependent();
            collect_exports();
            const bool is_clear = draw.clear_argb.has_value();
            // Cache stable host map nodes only. A hit never bypasses the
            // normal uniform, texture revision or attachment checks.
            auto& program = program_slots_[draw.program % program_slots_.size()];
            if (!is_clear && (!program || program->first != draw.program)) {
                const auto found = programs_.find(draw.program);
                program = found == programs_.end() ? nullptr : &*found;
            }
            // Match the worker's load decision for a covering scissor too.
            // Do not upload or clear a baseline the guest immediately replaces.
            const bool full_clear = is_clear && draw.overwrites_color(frame, mode, state);
            if ((!is_clear && (!program || !draw.state)) ||
                (!frame.pixels.empty() &&
                    frame.pixels.size() !=
                        static_cast<std::size_t>(frame.width) * frame.height))
                return false;
            for (const auto& sample : draw.feedback_samples) {
                if (sample.unit >= draw.samplers.size() || sample.width != frame.width ||
                    sample.height != frame.height || sample.inverted_vertical != state.render_target_inverted_vertical ||
                    !supports_feedback_samples(draw.feedback_samples.size() > 1) ||
                    (sample.sampler.min_filter != GL_NEAREST && sample.sampler.min_filter != GL_LINEAR) ||
                    sample.sampler.max_anisotropy != 1.0F)
                    return fail_dependent();
            }
            if (deferred) {
                if (!sequence || !frame.width || !frame.height ||
                    frame.width > std::uint32_t(std::numeric_limits<GLsizei>::max()) ||
                    frame.height > std::uint32_t(std::numeric_limits<GLsizei>::max()) ||
                    draw.depth_test || draw.stencil_attachment || draw.primary_slot ||
                    !draw.color_outputs.empty() || !draw.indices_u32.empty() ||
                    draw.instance_count != 1 || (!is_clear && !program->second.deferred_cpu_compatible) ||
                    (state.scissor_enabled && (state.scissor_box[2] < 0 || state.scissor_box[3] < 0)))
                    return false;
                if (frame.pixels.empty() && !full_clear) {
                    // A version-only hint cannot bootstrap an EGL attachment.
                    // Reject before allocating, trimming or mutating the target.
                    const auto target = targets_.find(key);
                    if (!previous_sequence || target == targets_.end() ||
                        !target->second.framebuffer || !target->second.color || target->second.shared_target ||
                        target->second.width != frame.width || target->second.height != frame.height ||
                        target->second.inverted_vertical != state.render_target_inverted_vertical ||
                        target->second.cpu_frame_sequence != previous_sequence ||
                        (!is_clear && target->second.depth_generation != draw.depth_generation &&
                            target->second.depth_generation != std::numeric_limits<std::uint64_t>::max()))
                        return false;
                }
                if (deferred_cpu_) {
                    const auto target = targets_.find(key);
                    if (deferred_cpu_->target != key ||
                        deferred_cpu_->sequence != previous_sequence || target == targets_.end() ||
                        target->second.cpu_frame_sequence != previous_sequence || target->second.shared_target ||
                        target->second.width != frame.width || target->second.height != frame.height ||
                        target->second.inverted_vertical != state.render_target_inverted_vertical ||
                        (!is_clear && target->second.depth_generation != draw.depth_generation &&
                            target->second.depth_generation != std::numeric_limits<std::uint64_t>::max()))
                        return false;
                }
                // From here onward the driver may have touched the target.
                *deferred = GlesDeferredDrawStatus::Failed;
            }
            if (!full_clear && frame.pixels.empty() && !has_input && existing == targets_.end())
                return false;
            auto& target = existing == targets_.end() ? targets_[key] : existing->second;
#if defined(__ANDROID__)
            target.discarded = false;
            target.private_spare = false;
#endif
            // Quarantine only this FBO. A failed pending attachment no longer
            // occupies the native slot, but only its exact discard can free it.
            struct Mutation {
                Target& target;
                std::optional<DeferredCpuBatch>& pending;
                GlesDeferredDrawStatus* status;
                std::uint64_t sequence;
                ~Mutation()
                {
                    if (status && *status == GlesDeferredDrawStatus::Failed) {
                        target.failed_sequence = sequence;
                        pending.reset();
                    }
                }
            } mutation { target, deferred_cpu_, deferred, sequence };
            if (!was_clean || !binding.already_current) {
                drain_gl_errors();
            }
            // Invalidate speculative GL state on every early exit, including
            // exceptions during image import.
            struct DrawGuard {
                EglProgramRenderer& renderer;
                Target& target;
                bool success { };
                ~DrawGuard()
                {
                    if (!success) {
                        target.invalidate_attachments();
                        // Even an enable/disable may have failed. Re-establish
                        // every supported VAO bit on the next real draw.
                        renderer.unknown_arrays_ = static_cast<std::uint32_t>(
                            (std::uint64_t { 1 } << renderer.attribute_count_) - 1U);
                        const bool current = renderer.ensure_current();
                        if (current)
                            renderer.invalidate_state();
                        for (auto& entry : renderer.programs_) {
                            entry.second.uploaded_uniforms_revision = 0;
                            entry.second.fetch_width = 0;
                            entry.second.locations.clear();
                            entry.second.sparse_locations.clear();
                            for (auto& rect : entry.second.rectangles)
                                rect.width = 0;
                        }
                        renderer.attribute_ring_ = { };
                        renderer.index_ring_ = { };
                        if (current) {
                            renderer.discard_failed_uploads();
                            drain_gl_errors();
                        }
                    }
                }
            } guard { *this, target };
            DrawBindings bindings { *this, es3_, draw };
#if defined(__linux__) && !defined(__ANDROID__)
            // Cached samples stay acquired. Sweep expired imports periodically
            // and before new acquisitions, not on every continuation draw.
            if (!fd_imports_.empty() && (input || !draw.resident_samples.empty() ||
                    use_sequence_ % 16 == 0 || std::ranges::any_of(draw.sampled_images,
                        [](const auto& image) { return image != nullptr; })))
                retire_fd_imports(false);
#endif
            if (target.exported && !prepare_write(target))
                return false;
            const bool size_changed = !target.color || target.width != frame.width ||
                                      target.height != frame.height;
            const bool stencil_changed = !size_changed && target.depth &&
                                         target.stencil != draw.stencil_attachment;
            bool reuse_input = false;
#if defined(__linux__) && !defined(__ANDROID__)
            auto* existing_fd = dynamic_cast<EglFdProgramTarget*>(target.shared_target.get());
            const bool recycled = input && spare_fd_ && spare_fd_->matches(*input);
            if (input && !recycled && input->api() == GlesProgramTarget::Api::ExternalMemoryFd &&
                static_cast<const FdProgramTarget&>(*input).imported()) {
                // The capture kept this exact attachment pinned. Never import
                // a second wait on its already consumed capture semaphore.
                reuse_input = !size_changed && existing_fd && existing_fd->matches(*input) &&
                    target.inverted_vertical == state.render_target_inverted_vertical;
                if (!reuse_input)
                    return false;
            }
            if (existing_fd)
                existing_fd->begin_draw();
#endif
            const bool captured = input && !reuse_input;
            const bool resident = !size_changed && !captured && !target.shared_target &&
                previous_sequence != 0 && target.cpu_frame_sequence == previous_sequence &&
                target.inverted_vertical == state.render_target_inverted_vertical;
            // Any command that could modify the attachment invalidates its
            // contents until the draw succeeds, including commands that fail.
            target.cpu_frame_sequence = 0;
            target.color_write_bounds.reset();
            if (target.inverted_vertical != state.render_target_inverted_vertical)
                target.sample_parameters.reset();
            target.inverted_vertical = state.render_target_inverted_vertical;
            target.last_used = ++use_sequence_;
#if defined(__ANDROID__)
            auto* android_input = static_cast<AndroidProgramTarget*>(input.get());
            const auto initial_color = local && !local->overwrite ? std::optional { 0U }
                : android_input ? android_input->initial_color() : std::nullopt;
#elif defined(__linux__)
            const auto initial_color = captured
                ? static_cast<FdProgramTarget&>(*input).initial_color() : std::nullopt;
#endif
            if (size_changed) {
                const GlesWorkTrace allocation_trace { "EGL color target setup" };
                destroy(target);
                target = { };
                target.last_used = use_sequence_;
                target.width = frame.width;
                target.height = frame.height;
                target.inverted_vertical =
                    state.render_target_inverted_vertical;
                glGenFramebuffers(1, &target.framebuffer);
                bind_framebuffer(target.framebuffer);
                if (!input || input->api() != GlesProgramTarget::Api::ExternalMemoryFd) {
                    glGenTextures(1, &target.color);
                    bind_texture(0, target.color);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
#if defined(__ANDROID__)
                    if (local)
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(frame.width),
                            static_cast<GLsizei>(frame.height), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                    else
#endif
                    if (!input)
                        glTexImage2D(GL_TEXTURE_2D, 0,
                            static_cast<GLint>(texture_format_),
                            static_cast<GLsizei>(frame.width),
                            static_cast<GLsizei>(frame.height), 0, texture_format_,
                            GL_UNSIGNED_BYTE, nullptr);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                        GL_TEXTURE_2D, target.color, 0);
                }
            }
            // Color-only intermediate passes never need a depth allocation
            // or a depth clear. Attach lazily if a later draw starts testing.
            if (stencil_changed || (!target.depth && (draw.stencil_attachment ||
                    draw.depth_test || state.depth.test || state.depth.attachment))) {
                bind_framebuffer(target.framebuffer);
                target.invalidate_attachments();
                if (stencil_changed) {
                    glDeleteRenderbuffers(1, &target.depth);
                    target.stencil_identity.reset();
                    target.depth_identity.reset();
                    target.stencil_generation = 0;
                    target.depth_generation = std::numeric_limits<std::uint64_t>::max();
                }
                glGenRenderbuffers(1, &target.depth);
                glBindRenderbuffer(GL_RENDERBUFFER, target.depth);
                target.stencil = draw.stencil_attachment;
                glRenderbufferStorage(GL_RENDERBUFFER,
                    target.stencil ? GL_DEPTH24_STENCIL8_OES
                                   : GL_DEPTH_COMPONENT16,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height));
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                    GL_RENDERBUFFER, target.depth);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                    GL_RENDERBUFFER, target.stencil ? target.depth : 0);
            }
            const auto replace_color = [&] {
                target.sample_parameters.reset();
                target.invalidate_attachments();
                delete_texture(target.color);
                glGenTextures(1, &target.color);
                bind_texture(0, target.color);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                bind_framebuffer(target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
            };
            if (target.published && !input && !full_clear && frame.pixels.empty())
                return false;
            const bool restore_storage = target.published && !input;
#if defined(__ANDROID__)
            const bool restore_import = target.published;
            if (has_input || restore_storage)
                target.private_color = std::move(local);
#endif
            target.published = false;
            if (captured) {
#if defined(__ANDROID__)
                target.native_input = std::static_pointer_cast<AndroidProgramTarget>(input);
                bind_texture(0, target.color);
                if (target.shared_target && restore_import) {
                    auto& native = static_cast<EglAndroidProgramTarget&>(*target.shared_target);
                    // Same-image reacquisition still consumes the producer
                    // fence. A changed image must have its own validation for
                    // this FBO, color name and depth/stencil storage.
                    if (native.reacquire(display_owner_, std::move(input))) {
                        const auto image = android_input->retained_import();
                        target.complete = image && std::ranges::any_of(target.validated_images,
                            [&](const auto& prior) { return prior.lock() == image; });
                    }
                } else {
                    target.invalidate_attachments();
                    target.shared_target = std::make_unique<EglAndroidProgramTarget>(
                        display_, display_owner_, std::move(input));
                }
#elif defined(__linux__)
                // Recycled storage never left this context. Its original
                // ready semaphore has already been consumed exactly once.
                auto imported = recycled ? std::move(spare_fd_) : import_fd(0, std::move(input));
                if (!target.shared_target)
                    delete_texture(target.color);
                target.shared_target = std::move(imported);
                target.color = target.shared_target->cached_texture();
                target.sample_parameters.reset();
                target.invalidate_attachments();
                bind_framebuffer(target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
#endif
            } else if (restore_storage || (target.shared_target &&
                           ((full_clear && deferred) || !frame.pixels.empty()))) {
                target.invalidate_attachments();
                const bool immutable =
                    target.shared_target && target.shared_target->immutable_storage();
                if (target.shared_target && target.shared_target->cached_texture())
                    target.color = 0;
                target.shared_target.reset();
                if (immutable)
                    replace_color();
                else
                    bind_texture(0, target.color);
                glTexImage2D(GL_TEXTURE_2D, 0,
                    static_cast<GLint>(texture_format_),
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), 0, texture_format_,
                    GL_UNSIGNED_BYTE, nullptr);
            }
            bind_framebuffer(target.framebuffer);
            if (!target.complete) {
                target.complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                                  GL_FRAMEBUFFER_COMPLETE && drain_gl_errors();
                if (!target.complete)
                    return false;
#if defined(__ANDROID__)
                if (android_input) {
                    auto& images = target.validated_images;
                    std::rotate(images.rbegin(), images.rbegin() + 1, images.rend());
                    images.front() = android_input->retained_import();
                }
#endif
            }
#if defined(__ANDROID__) || defined(__linux__)
            if (initial_color && !full_clear) {
                apply_color_region({ true, true, true, true }, false, {});
                clear_color(*initial_color);
            }
#endif
            if (!target.shared_target && (size_changed || captured || restore_storage)
#if defined(__ANDROID__)
                && !target.private_color
#endif
            ) {
                GLint read_format { }, read_type { };
                glGetIntegerv(
                    GL_IMPLEMENTATION_COLOR_READ_FORMAT, &read_format);
                glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &read_type);
                target.native_argb_readback =
                    std::endian::native == std::endian::little &&
                    read_format == GL_BGRA_EXT && read_type == GL_UNSIGNED_BYTE;
            }
            const auto complete = [&] {
                submit_if_due();
                target.write_generation = use_sequence_;
                target.dirty = !deferred;
                target.cpu_frame_sequence = sequence;
                // Dirty FBOs can outnumber the clean cache limit. Sweep on
                // allocation and periodically after publication, not on
                // every continuation draw to the same pinned working set.
                if (use_sequence_ % 64 == 0 || (size_changed && targets_.size() > maximum_targets) ||
                    texture_bytes_ > texture_budget)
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
                guard.success = true;
                gl_error_clean_ = true;
            };
            if (!full_clear && !resident && !frame.pixels.empty()) {
                const bool flip = !state.render_target_inverted_vertical;
                auto format = texture_format_;
                const void* pixels;
#if defined(__ANDROID__)
                if (android_input) {
                    // EGLImage storage is RGBA8 even on BGRA-capable drivers.
                    // SubImage preserves the AHB sibling and its ownership.
                    format = GL_RGBA;
                    rgba_.resize(frame.pixels.size() * 4);
                    convert(frame.pixels, rgba_, frame.width, frame.height, flip);
                    pixels = rgba_.data();
                } else
#endif
                    pixels = upload_pixels(frame.pixels, rgba_, frame.width, frame.height, flip);
                bind_texture(0, target.color);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), format,
                    GL_UNSIGNED_BYTE, pixels);
            }
            // The current FBO now contains the exact predecessor, including
            // imported targets and full CPU uploads. Copying ignores raster
            // scissor, viewport and color masks. All units share this snapshot.
            if (!draw.feedback_samples.empty()) {
                if (!feedback_color_)
                    glGenTextures(1, &feedback_color_);
                bind_texture(0, feedback_color_);
                const auto width = static_cast<GLsizei>(frame.width);
                const auto height = static_cast<GLsizei>(frame.height);
                if (feedback_width_ != width || feedback_height_ != height) {
                    feedback_width_ = 0;
                    feedback_height_ = 0;
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                        GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                    if (!drain_gl_errors()) {
                        bind_texture(0, 0);
                        return false;
                    }
                    feedback_width_ = width;
                    feedback_height_ = height;
                }
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height);
                bind_texture(0, 0);
                if (!drain_gl_errors())
                    return false;
            }
            if (is_clear) {
                apply_color_region(state.color_mask, state.scissor_enabled && !full_clear, state.scissor_box);
                clear_color(*draw.clear_argb);
                if (!drain_gl_errors())
                    return false;
                complete();
                return true;
            }
            DrawBuffers outputs { *this, es3_, target };
            if (draw.primary_slot || !draw.color_outputs.empty()) {
                if (!bind_draw_buffers(outputs, draw))
                    return false;
            }
            const auto clear_box = [&](const auto& box) {
                apply_scissor(box.has_value(), box.value_or(std::array<GLint, 4> {}));
            };
            const auto clear_stencil = [&](GLuint mask, GLint value) {
                apply_stencil_mask(mask, mask);
                if (update(raster_.clear_stencil, value))
                    glClearStencil(value);
                glClear(GL_STENCIL_BUFFER_BIT);
            };
            const auto clear_depth = [&](float value) {
                if (update(raster_.clear_depth, value))
                    glClearDepthf(value);
                glClear(GL_DEPTH_BUFFER_BIT);
            };
            if (target.stencil &&
                (target.stencil_identity.lock() != draw.stencil_identity ||
                    target.stencil_generation != draw.stencil_generation)) {
                const bool changed =
                    target.stencil_identity.lock() != draw.stencil_identity;
                target.stencil_identity = draw.stencil_identity;
                if (changed) {
                    apply_scissor(false, {});
                    clear_stencil(0xffU, 0);
                    target.stencil_generation = 0;
                }
                if (draw.stencil_clears) {
                    for (const auto& clear : *draw.stencil_clears) {
                        if (clear.generation <= target.stencil_generation)
                            continue;
                        clear_box(clear.scissor);
                        clear_stencil(clear.mask, static_cast<GLint>(clear.value));
                    }
                } else {
                    clear_box(draw.stencil_clear_scissor);
                    clear_stencil(draw.stencil_clear_mask, static_cast<GLint>(draw.stencil_clear));
                }
                target.stencil_generation = draw.stencil_generation;
            }
            const auto depth_generation =
                state.depth.attachment
                    ? (state.depth.clears && !state.depth.clears->empty()
                              ? state.depth.clears->back().generation
                              : 0U)
                    : draw.depth_generation;
            const bool changed =
                target.depth_identity.lock() != state.depth.attachment;
            if (target.depth && (changed || target.depth_generation != depth_generation)) {
                if (update(raster_.depth_mask, true))
                    glDepthMask(GL_TRUE);
                if (changed || !state.depth.attachment) {
                    apply_scissor(false, {});
                    clear_depth(state.depth.attachment ? 1.0F : draw.depth_clear);
                    target.depth_generation = 0;
                }
                if (state.depth.clears) {
                    for (const auto& clear : *state.depth.clears) {
                        if (clear.generation <= target.depth_generation)
                            continue;
                        clear_box(clear.scissor);
                        clear_depth(clear.value);
                    }
                }
                target.depth_identity = state.depth.attachment;
                target.depth_generation = depth_generation;
            }
            if (update(raster_.dither, draw.dither_enabled))
                set_enabled(GL_DITHER, draw.dither_enabled);
            const auto valid_draw_mode = [](std::uint32_t value) {
                return value <= GL_TRIANGLE_FAN;
            };
            const auto valid_compare = [](std::uint32_t value) {
                return value >= GL_NEVER && value <= GL_ALWAYS;
            };
            const auto valid_stencil_op = [](std::uint32_t value) {
                switch (value) {
                case GL_KEEP:
                case GL_ZERO:
                case GL_REPLACE:
                case GL_INCR:
                case GL_INCR_WRAP:
                case GL_DECR:
                case GL_DECR_WRAP:
                case GL_INVERT:
                    return true;
                default:
                    return false;
                }
            };
            const auto valid_blend_factor = [](std::uint32_t value) {
                switch (value) {
                case GL_ZERO:
                case GL_ONE:
                case GL_SRC_COLOR:
                case GL_ONE_MINUS_SRC_COLOR:
                case GL_DST_COLOR:
                case GL_ONE_MINUS_DST_COLOR:
                case GL_SRC_ALPHA:
                case GL_ONE_MINUS_SRC_ALPHA:
                case GL_DST_ALPHA:
                case GL_ONE_MINUS_DST_ALPHA:
                case GL_CONSTANT_COLOR:
                case GL_ONE_MINUS_CONSTANT_COLOR:
                case GL_CONSTANT_ALPHA:
                case GL_ONE_MINUS_CONSTANT_ALPHA:
                case GL_SRC_ALPHA_SATURATE:
                    return true;
                default:
                    return false;
                }
            };
            const auto valid_blend_equation = [this](std::uint32_t value) {
                switch (value) {
                case GL_FUNC_ADD:
                case GL_FUNC_SUBTRACT:
                case GL_FUNC_REVERSE_SUBTRACT:
                    return true;
                case 0x8007U: // GL_MIN
                case 0x8008U: // GL_MAX
                    return host_es_major_version_ >= 3;
                default:
                    return false;
                }
            };
            if (!valid_draw_mode(mode))
                return false;
            if (update(raster_.program, program->second.object))
                glUseProgram(program->second.object);
            if (update(raster_.viewport,
                    { state.viewport_x, state.viewport_y,
                        static_cast<GLsizei>(state.viewport_width),
                        static_cast<GLsizei>(state.viewport_height) }))
                glViewport(state.viewport_x, state.viewport_y,
                    static_cast<GLsizei>(state.viewport_width),
                    static_cast<GLsizei>(state.viewport_height));
            apply_color_region(state.color_mask, state.scissor_enabled, state.scissor_box);
            if (update(raster_.line_width, state.line_width)) {
                if (!(state.line_width > 0.0F))
                    return false;
                glLineWidth(state.line_width);
            }
            const auto& color = state.blend_color;
            if (state.blend_enabled && update(raster_.blend_color, color))
                glBlendColor(color[0], color[1], color[2], color[3]);
            if (update(raster_.blend_enabled, state.blend_enabled))
                set_enabled(GL_BLEND, state.blend_enabled);
            const auto alpha = state.blend_alpha.value_or(
                std::array { state.blend_source, state.blend_destination });
            if (update(raster_.blend_func,
                    { state.blend_source, state.blend_destination, alpha[0],
                        alpha[1] })) {
                if (!valid_blend_factor(state.blend_source) ||
                    !valid_blend_factor(state.blend_destination) ||
                    !valid_blend_factor(alpha[0]) ||
                    !valid_blend_factor(alpha[1]))
                    return false;
                glBlendFuncSeparate(state.blend_source, state.blend_destination,
                    alpha[0], alpha[1]);
            }
            if (update(raster_.polygon_enabled,
                    state.polygon_factor != 0 || state.polygon_units != 0))
                set_enabled(GL_POLYGON_OFFSET_FILL,
                    state.polygon_factor != 0 || state.polygon_units != 0);
            if (*raster_.polygon_enabled && update(raster_.polygon_offset,
                    { state.polygon_factor, state.polygon_units }))
                glPolygonOffset(state.polygon_factor, state.polygon_units);
            if (update(
                    raster_.stencil_test, state.stencil_test && target.stencil))
                set_enabled(
                    GL_STENCIL_TEST, state.stencil_test && target.stencil);
            if (update(raster_.front_func,
                    { state.stencil_func_front, state.stencil_ref_front,
                        state.stencil_value_mask_front })) {
                if (!valid_compare(state.stencil_func_front))
                    return false;
                glStencilFuncSeparate(GL_FRONT, state.stencil_func_front,
                    state.stencil_ref_front, state.stencil_value_mask_front);
            }
            if (update(raster_.back_func,
                    { state.stencil_func_back, state.stencil_ref_back,
                        state.stencil_value_mask_back })) {
                if (!valid_compare(state.stencil_func_back))
                    return false;
                glStencilFuncSeparate(GL_BACK, state.stencil_func_back,
                    state.stencil_ref_back, state.stencil_value_mask_back);
            }
            if (update(raster_.front_op,
                    { state.stencil_fail_front, state.stencil_zfail_front,
                        state.stencil_zpass_front })) {
                if (!valid_stencil_op(state.stencil_fail_front) ||
                    !valid_stencil_op(state.stencil_zfail_front) ||
                    !valid_stencil_op(state.stencil_zpass_front))
                    return false;
                glStencilOpSeparate(GL_FRONT, state.stencil_fail_front,
                    state.stencil_zfail_front, state.stencil_zpass_front);
            }
            if (update(raster_.back_op,
                    { state.stencil_fail_back, state.stencil_zfail_back,
                        state.stencil_zpass_back })) {
                if (!valid_stencil_op(state.stencil_fail_back) ||
                    !valid_stencil_op(state.stencil_zfail_back) ||
                    !valid_stencil_op(state.stencil_zpass_back))
                    return false;
                glStencilOpSeparate(GL_BACK, state.stencil_fail_back,
                    state.stencil_zfail_back, state.stencil_zpass_back);
            }
            if (*raster_.stencil_test)
                apply_stencil_mask(state.stencil_writemask_front, state.stencil_writemask_back);
            if (update(raster_.blend_equation,
                    { state.blend_equation_rgb, state.blend_equation_alpha })) {
                if (!valid_blend_equation(state.blend_equation_rgb) ||
                    !valid_blend_equation(state.blend_equation_alpha))
                    return false;
                glBlendEquationSeparate(
                    state.blend_equation_rgb, state.blend_equation_alpha);
            }
            if (update(raster_.cull_enabled, state.cull_enabled))
                set_enabled(GL_CULL_FACE, state.cull_enabled);
            if (update(raster_.cull_mode, state.cull_mode)) {
                if (state.cull_mode != GL_FRONT && state.cull_mode != GL_BACK &&
                    state.cull_mode != GL_FRONT_AND_BACK)
                    return false;
                glCullFace(state.cull_mode);
            }
            if (update(raster_.front_face, state.front_face)) {
                if (state.front_face != GL_CW && state.front_face != GL_CCW)
                    return false;
                glFrontFace(state.front_face);
            }
            if (update(raster_.depth_range,
                    { state.depth.range_near, state.depth.range_far }))
                glDepthRangef(state.depth.range_near, state.depth.range_far);
            if (draw.depth_test && update(raster_.depth_mask, draw.depth_write))
                glDepthMask(draw.depth_write);
            if (update(raster_.depth_func, draw.depth_function)) {
                if (!valid_compare(draw.depth_function))
                    return false;
                glDepthFunc(draw.depth_function);
            }
            if (update(raster_.depth_test, draw.depth_test))
                set_enabled(GL_DEPTH_TEST, draw.depth_test);
            const auto& uniforms = draw.uniform_snapshot ? *draw.uniform_snapshot : draw.state->uniforms;
            upload_uniforms(program->second, uniforms);
            if (!bind_uniform_buffers(program->second.object, draw) ||
                !bind_textures(draw, state, target))
                return false;
            std::span<const float> projection;
            if (sequence && program->second.clip_position &&
                program->second.clip_position->matrix_position) {
                const auto matrix = program->second.uniforms.find("vertex_matrix");
                if (matrix != program->second.uniforms.end() && matrix->second.type == GL_FLOAT_MAT4) {
                    for (const auto& [location, uniform] : uniforms) {
                        if (uniform.name == "vertex_matrix" && uniform.value_count == 16 && !uniform.integer)
                            projection = uniform.values;
                    }
                }
            }
#if defined(__linux__) && !defined(__ANDROID__)
            struct Snapshot {
                EglProgramRenderer* renderer {};
                GLuint color {};
                std::unique_ptr<EglFdProgramTarget> imported;
                ~Snapshot()
                {
                    if ((color || imported) && renderer->ensure_current()) {
                        imported.reset();
                        if (color)
                            renderer->delete_texture(color);
                    }
                }
            };
            // At most one resident source per texture unit. Keep the common
            // direct binding free of heap allocation and GL snapshot objects.
            std::optional<std::array<Snapshot, units>> snapshots;
            if (draw.resident_samples.size() > units)
                return false;
            for (std::size_t i = 0; i < draw.resident_samples.size(); ++i) {
                const auto& sample = draw.resident_samples[i];
                if (sample.unit >= draw.samplers.size() || !sample.renderer || !sample.surface ||
                    sample.surface->pixel_generation() != sample.generation ||
                    sample.renderer->program_target_identity() != program_target_identity() ||
                    native_program_target_ != GlesProgramTarget::Api::ExternalMemoryFd)
                    return false;
                const auto source = targets_.find(sample.surface->key());
                auto* fd = source != targets_.end() && source->first != key &&
                        source->second.inverted_vertical == sample.inverted_vertical
                    ? dynamic_cast<EglFdProgramTarget*>(source->second.shared_target.get()) : nullptr;
                // publish() already queued the reacquire wait. Both the FD
                // blit and the FBO store GL's bottom row at texture row zero.
                auto params = parameters_for(GlesResourceStore::Texture {});
                params.sampler.min_filter = sample.sampler.min_filter;
                params.sampler.mag_filter = sample.sampler.mag_filter;
                params.sampler.wrap_s = sample.sampler.wrap_s;
                params.sampler.wrap_t = sample.sampler.wrap_t;
                params.sampler.max_anisotropy = sample.sampler.max_anisotropy;
                // An IOSurface can be bound at several units with different
                // filters. Without samplers each binding needs its own view.
                if (es3_.BindSampler && fd && fd->current(*sample.renderer, *sample.surface)) {
                    source->second.last_used = use_sequence_;
                    performance_counters().record_gles_sync(PerfGlesSync::ResidentSample);
                    bind_texture(sample.unit, source->second.color);
                } else {
                    if (!snapshots)
                        snapshots.emplace();
                    auto& snapshot = (*snapshots)[i];
                    snapshot.renderer = this;
                    if (sample.surface->key() == key) {
                        // Feedback must see the pre-draw attachment, including
                        // a newly imported Vulkan clear or CPU baseline.
                        if (sample.inverted_vertical != target.inverted_vertical)
                            return false;
                        glGenTextures(1, &snapshot.color);
                        bind_texture(sample.unit, snapshot.color);
                        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0,
                            static_cast<GLsizei>(frame.width), static_cast<GLsizei>(frame.height), 0);
                    } else {
                        // Eviction or a newer Vulkan write. Import a distinct
                        // allocation with its own ready semaphore.
                        auto capture = sample.renderer->capture_program_target(
                            sample.surface, sample.inverted_vertical);
                        if (!capture || capture->identity() != program_target_identity())
                            return false;
                        snapshot.imported = import_fd(sample.unit, std::move(capture));
                        if (!snapshot.imported)
                            return false;
                    }
                }
                if (es3_.BindSampler) {
                    if (!configure_sampler(static_cast<GLuint>(sample.unit), params.sampler))
                        return false;
                } else {
                    std::optional<Parameters> uncached;
                    texture_parameters(sample.unit, params, uncached);
                }
            }
#else
            if (!draw.resident_samples.empty())
                return false;
#endif
            SampleBindings samples { *this, draw };
            if (!samples.bind())
                return false;
            for (auto& rect : program->second.rectangles) {
                const auto unit = rect.unit;
                if (unit >= units)
                    continue;
                auto [width, height] = draw.rectangle_sizes[unit];
                if (draw.resident_sample_targets[unit] != GlesRenderTargetKey {}) {
                    // Resident packets intentionally omit the guest levels.
                    // bind_textures validated the live EGL source above.
                    const auto& source = targets_.at(draw.resident_sample_targets[unit]);
                    width = source.width;
                    height = source.height;
                } else if (const auto* texture = state.resources ? state.resources->texture(draw.textures[unit]) : nullptr) {
                    if (const auto it = texture->levels.find(0); it != texture->levels.end()) {
                        width = it->second.width;
                        height = it->second.height;
                    }
                }
                if (width && height && (rect.width != width || rect.height != height)) {
                    rect.width = width;
                    rect.height = height;
                    glUniform2f(rect.location, 1.0F / static_cast<float>(rect.width),
                        1.0F / static_cast<float>(rect.height));
                }
            }
            const auto packed = draw.packed_attributes();
            const auto total_attr_bytes = packed.size();
            // This private context owns the default VAO. Keep its enable
            // bits across draws, including partial draws that return early.
            std::uint32_t arrays = 0;
            for (const auto& attribute : draw.attributes) {
                if (attribute.location >= attribute_count_)
                    return false;
                if (attribute.size && (!attribute.divisor || es3_.VertexAttribDivisor))
                    arrays |= 1U << attribute.location;
            }
            for (auto bits = (arrays ^ enabled_arrays_) | unknown_arrays_; bits; bits &= bits - 1) {
                const auto index = static_cast<GLuint>(std::countr_zero(bits));
                if (arrays & (1U << index)) {
                    // Drawing from an array can leave its current value
                    // unspecified. Never reuse a pre-array constant later.
                    constants_[index].reset();
                    glEnableVertexAttribArray(index);
                } else
                    glDisableVertexAttribArray(index);
            }
            enabled_arrays_ = arrays;
            unknown_arrays_ = 0;
            const bool wide = !draw.indices_u32.empty();
            if (wide && !uint_indices_)
                return false;
            const auto indices =
                wide ? std::as_bytes(std::span { draw.indices_u32 })
                     : std::as_bytes(std::span { draw.indices });
            const auto type =
                static_cast<GLenum>(wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT);
            const bool fetch = program->second.fetch_sampler >= 0;
            const bool instanced =
                draw.instance_count > 1 && !fetch && es3_.VertexAttribDivisor &&
                es3_.DrawArraysInstanced && es3_.DrawElementsInstanced;
            const bool client = !fetch && !instanced && total_attr_bytes <= 4096 &&
                indices.size() <= 1024;
            // FIFO packets move between allocations. A stable client base
            // lets repeated small layouts reuse their VAO pointer state. GL
            // consumes client memory before the draw call returns.
            const bool stage_client = client && !packed.empty() &&
                packed.size() <= client_attributes_.size();
            std::size_t attr_offset {}, index_offset {};
            if (client) {
                if (stage_client)
                    std::memcpy(client_attributes_.data(), packed.data(), packed.size());
                bind_buffer(GL_ARRAY_BUFFER, 0);
                bind_buffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            } else if (const auto offset = fetch ? std::nullopt :
                           reserve_stream(total_attr_bytes + indices.size())) {
                bind_buffer(GL_ARRAY_BUFFER, persistent_.buffer);
                attr_offset = *offset;
                if (!packed.empty())
                    std::memcpy(persistent_.mapping + attr_offset, packed.data(), packed.size());
                if (!indices.empty()) {
                    bind_buffer(GL_ELEMENT_ARRAY_BUFFER, persistent_.buffer);
                    index_offset = attr_offset + total_attr_bytes;
                    std::memcpy(persistent_.mapping + index_offset, indices.data(), indices.size());
                }
            } else {
                bind_buffer(GL_ARRAY_BUFFER, attribute_buffer_);
                attr_offset = attribute_ring_.upload(GL_ARRAY_BUFFER, packed,
                    1024U * 1024U, es3_);
                if (!fetch && !indices.empty()) {
                    bind_buffer(GL_ELEMENT_ARRAY_BUFFER, index_buffer_);
                    index_offset = index_ring_.upload(GL_ELEMENT_ARRAY_BUFFER, indices,
                        256U * 1024U, es3_);
                }
            }
            const void* index_pointer = client ? indices.data()
                : reinterpret_cast<const void*>(index_offset);
            const auto count = static_cast<GLsizei>(draw.vertex_count);
            const auto instances = static_cast<GLsizei>(draw.instance_count);
            for (auto instance = 0U;
                instance < (instanced ? 1U : draw.instance_count); ++instance) {
                for (const auto& attribute : draw.attributes) {
                    const auto location = attribute.location;
                    if (location >= attribute_count_)
                        return false;
                    if (!attribute.size) {
                        const ConstantAttribute constant {
                            !attribute.integer ? GL_FLOAT : attribute.unsigned_int ? GL_UNSIGNED_INT : GL_INT,
                            !attribute.integer ? std::bit_cast<AttributeWords>(attribute.value) :
                                attribute.unsigned_int ? attribute.uvalue : std::bit_cast<AttributeWords>(attribute.ivalue)
                        };
                        if (!update(constants_[location], constant))
                            continue;
                        if (!attribute.integer)
                            glVertexAttrib4fv(location, attribute.value.data());
                        else if (attribute.unsigned_int &&
                                 es3_.VertexAttribI4uiv)
                            es3_.VertexAttribI4uiv(
                                location, attribute.uvalue.data());
                        else if (!attribute.unsigned_int &&
                                 es3_.VertexAttribI4iv)
                            es3_.VertexAttribI4iv(
                                location, attribute.ivalue.data());
                        else
                            return false;
                        continue;
                    }
                    const auto bytes = draw.bytes_for(attribute);
                    if (bytes.empty())
                        return false;
                    if (attribute.divisor && !es3_.VertexAttribDivisor) {
                        const auto step =
                            attribute.stride ? attribute.stride
                                             : gles_vertex_width(attribute.type,
                                                   attribute.size);
                        const auto index = static_cast<std::size_t>(
                                               instance / attribute.divisor) *
                                           step;
                        std::array<float, 4> value { 0, 0, 0, 1 };
                        if (index >= bytes.size() ||
                            attribute.size > value.size() ||
                            !decode_gles_vertex(bytes.subspan(index),
                                std::span { value }.first(attribute.size),
                                attribute.type, attribute.normalized))
                            return false;
                        constants_[location].reset();
                        glVertexAttrib4fv(location, value.data());
                        continue;
                    }
                    auto start = client ? std::size_t {} : attribute.offset;
                    if (attribute.divisor) {
                        if (!instanced)
                            start += static_cast<std::size_t>(
                                         instance / attribute.divisor) *
                                     attribute.stride;
                        if (es3_.VertexAttribDivisor) {
                            es3_.VertexAttribDivisor(location, attribute.divisor);
                            bindings.divisors |= 1U << location;
                        }
                    }
                    const auto size = static_cast<GLint>(attribute.size);
                    const auto stride = static_cast<GLsizei>(attribute.stride);
                    const auto* base = stage_client && attribute.buffer.empty()
                        ? client_attributes_.data() + attribute.offset : bytes.data();
                    const void* pointer = client ? base + start
                        : reinterpret_cast<const void*>(attr_offset + start);
                    const AttributeBinding layout { bound_array_buffer_.value_or(0), size,
                        attribute.type, stride, reinterpret_cast<std::uintptr_t>(pointer),
                        attribute.integer, attribute.normalized };
                    if (attribute_bindings_[location] == layout)
                        continue;
                    attribute_bindings_[location] = layout;
                    if (attribute.integer) {
                        if (!es3_.VertexAttribIPointer)
                            return false;
                        es3_.VertexAttribIPointer(
                            location, size, attribute.type, stride, pointer);
                    } else {
                        glVertexAttribPointer(location, size, attribute.type,
                            attribute.normalized ? GL_TRUE : GL_FALSE, stride,
                            pointer);
                    }
                }
                // Queries are scoped to one packet. The FIFO completion at
                // glEndQueryEXT orders the aggregate across all its draws.
                GLuint query {};
                if (draw.samples_passed && !draw.samples_passed->load()) {
                    if (!es3_.queries())
                        return false;
                    es3_.GenQueries(1, &query);
                    if (!query)
                        return false;
                    es3_.BeginQuery(GL_ANY_SAMPLES_PASSED, query);
                }
                bool success = true;
                samples.issued = true;
                if (fetch) {
                    auto& shader = program->second;
                    if (!shader.fetch_width)
                        glUniform1i(shader.fetch_sampler, fetch_texture_unit_);
                    if (shader.fetch_width != frame.width || shader.fetch_height != frame.height) {
                        glUniform2f(shader.fetch_inverse_size,
                            1.0F / static_cast<float>(frame.width),
                            1.0F / static_cast<float>(frame.height));
                        shader.fetch_width = frame.width;
                        shader.fetch_height = frame.height;
                    }
                    if (!fetch_buffer_)
                        glGenBuffers(1, &fetch_buffer_);
                    bound_framebuffer_ = 0;
                    raster_.scissor_enabled.reset();
                    raster_.scissor_box.reset();
                    const auto& position = shader.clip_position;
                    success = draw_program_fetch(target.fetch, draw, mode, fetch_buffer_,
                        static_cast<GLuint>(fetch_texture_unit_), frame.width, frame.height, state,
                        uint_indices_, position && !position->matrix_position
                            ? std::optional { position->location } : std::nullopt,
                        position && position->xy_only);
                    attribute_bindings_.fill(std::nullopt);
                    constants_.fill(std::nullopt);
                    bound_array_buffer_.reset();
                    bound_element_buffer_.reset();
                    active_texture_unit_.reset();
                } else if (indices.empty()) {
                    if (instanced)
                        es3_.DrawArraysInstanced(mode, 0, count, instances);
                    else
                        glDrawArrays(mode, 0, count);
                } else if (instanced) {
                    es3_.DrawElementsInstanced(
                        mode, count, type, index_pointer, instances);
                } else {
                    glDrawElements(mode, count, type, index_pointer);
                }
                if (query) {
                    es3_.EndQuery(GL_ANY_SAMPLES_PASSED);
                    GLuint passed {};
                    es3_.GetQueryObjectuiv(query, GL_QUERY_RESULT, &passed);
                    es3_.DeleteQueries(1, &query);
                    if (success && passed)
                        draw.samples_passed->store(true);
                }
                if (!success)
                    return false;
            }
            if (!samples.finish() || !drain_gl_errors())
                return false;
            for (const auto& output : draw.color_outputs) {
                es3_.ReadBuffer(GL_COLOR_ATTACHMENT0 + output.slot);
                if (!read_pixels(
                        *output.frame, output.inverted_vertical, false))
                    return false;
            }
            if (sequence && !captured && !reuse_input && (!frame.pixels.empty() || deferred) &&
                program->second.clip_position && program->second.fetch_sampler < 0) {
                // color_bounds uses the logical extent, vertices and shader
                // projection. A preflighted resident-only draw has all three.
                target.color_write_bounds = color_bounds(draw, mode, state,
                    *program->second.clip_position, frame, viewport_limit_, projection);
            }
            complete();
            return true;
        }
        void submit_if_due()
        {
            // Drivers without release control previously submitted every
            // call. Keep their GPU fed without detaching the worker context.
            if (dedicated_thread_ && flush_on_release_ &&
                ++draws_since_flush_ == maximum_draws_per_submission) {
                glFlush();
                draws_since_flush_ = 0;
            }
        }
        void clear_color(const std::array<float, 4>& color)
        {
            if (update(raster_.dither, false))
                glDisable(GL_DITHER);
            if (update(raster_.clear_color, color))
                glClearColor(color[0], color[1], color[2], color[3]);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        void clear_color(std::uint32_t argb)
        {
            const auto channel = [argb](unsigned shift) {
                return static_cast<float>((argb >> shift) & 255U) / 255.0F;
            };
            clear_color({ channel(16), channel(8), channel(0), channel(24) });
        }
        void apply_stencil_mask(GLuint front, GLuint back)
        {
            if (front == back) {
                if (raster_.front_mask != front || raster_.back_mask != back) {
                    glStencilMask(front);
                    raster_.front_mask = raster_.back_mask = front;
                }
                return;
            }
            if (update(raster_.front_mask, front))
                glStencilMaskSeparate(GL_FRONT, front);
            if (update(raster_.back_mask, back))
                glStencilMaskSeparate(GL_BACK, back);
        }
        void apply_scissor(bool enabled, const std::array<GLint, 4>& box)
        {
            if (update(raster_.scissor_enabled, enabled))
                set_enabled(GL_SCISSOR_TEST, enabled);
            if (enabled && update(raster_.scissor_box, box))
                glScissor(box[0], box[1], box[2], box[3]);
        }
        void apply_color_region(const std::array<bool, 4>& mask,
            bool enabled, const std::array<std::int32_t, 4>& box)
        {
            apply_scissor(enabled, box);
            if (update(raster_.color_mask, mask))
                glColorMask(mask[0], mask[1], mask[2], mask[3]);
        }
        bool clear(GlesRenderTargetKey key, std::array<float, 4> color,
            std::array<bool, 4> mask, bool scissor_enabled,
            std::array<std::int32_t, 4> box) override
        {
            std::lock_guard lock { mutex_ };
            Binding binding { *this, true };
            if (!binding)
                return false;
            const auto it = targets_.find(key);
            if (it == targets_.end())
                return false;
            auto& target = it->second;
            if (target.failed_sequence || target.exported ||
                (deferred_cpu_ && deferred_cpu_->target == key) ||
                !target.dirty || target.published || !target.framebuffer || !target.complete)
                return false;
            if (!std::exchange(gl_error_clean_, false)) {
                drain_gl_errors();
            }
            bind_framebuffer(target.framebuffer);
            apply_color_region(mask, scissor_enabled, box);
            clear_color(color);
            submit_if_due();
            if (!drain_gl_errors()) {
                invalidate_state();
                drain_gl_errors();
                return false;
            }
            target.cpu_frame_sequence = 0;
            target.color_write_bounds.reset();
            target.write_generation = target.last_used = ++use_sequence_;
            gl_error_clean_ = true;
            return true;
        }
        bool readback_deferred_cpu(DisplayFrame& frame, GlesRenderTargetKey key,
            std::uint64_t sequence, HostRectangle& area) override
        {
            std::lock_guard lock { mutex_ };
            gl_error_clean_ = false;
            if (!deferred_cpu_ || deferred_cpu_->target != key ||
                deferred_cpu_->sequence != sequence)
                return false;
            Binding binding { *this };
            if (!binding)
                return false;
            const auto target = targets_.find(key);
            if (target == targets_.end() || target->second.shared_target ||
                target->second.cpu_frame_sequence != sequence)
                return false;
            const auto gl_area = deferred_cpu_->area;
            if (!read_pixels(frame, target->second, gl_area, /*deferred=*/true))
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
            gl_error_clean_ = false;
            // A failed first draw may already have installed or modified an
            // FBO. Match its quarantine or the live batch of an abandoned readback.
            const auto found = targets_.find(key);
            if (found != targets_.end() && found->second.failed_sequence) {
                if (found->second.failed_sequence != sequence)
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
            if (deferred_cpu_ && deferred_cpu_->target == key)
                deferred_cpu_.reset();
            return drain_gl_errors();
        }
        bool readback(DisplayFrame& frame, GlesRenderTargetKey key) override
        {
            return readback_target(frame, key, nullptr, nullptr);
        }
#if defined(__ANDROID__)
        bool readback_after_fence(DisplayFrame& frame, GlesRenderTargetKey key, int fence) override
        {
            return readback_target(frame, key, nullptr, nullptr, fence);
        }
#endif
        bool readback_scissored(DisplayFrame& frame, GlesRenderTargetKey key,
            const std::array<std::int32_t, 4>& scissor,
            std::optional<HostRectangle>& region) override
        {
            region.reset();
            return readback_target(frame, key, &scissor, &region);
        }
        bool readback_target(DisplayFrame& frame, GlesRenderTargetKey key,
            const std::array<std::int32_t, 4>* scissor,
            std::optional<HostRectangle>* region, [[maybe_unused]] int batch_fence = -1)
        {
            std::lock_guard lock { mutex_ };
            if (deferred_cpu_ && deferred_cpu_->target == key)
                return false;
            Binding binding { *this, true };
            if (!binding)
                return false;
            const auto found = targets_.find(key);
            if (found == targets_.end() || found->second.failed_sequence)
                return false;
            draws_since_flush_ = 0;
            auto& target = found->second;
            if (target.published)
                return false;
            target.dirty = false;
            frame.width = target.width;
            frame.height = target.height;
#if defined(__ANDROID__)
            if (auto local = std::move(target.private_color)) {
                // This copy follows any batch leader fence. Always export a
                // fresh fence after the copy, even for a covered sibling.
                auto output = local->acquire();
                if (!output || output->identity() != program_target_identity() ||
                    output->surface() != local->surface() || !target.complete)
                    return false;
                gl_error_clean_ = false;
                GLuint texture {};
                glGenTextures(1, &texture);
                if (!texture)
                    return false;
                struct Release {
                    EglProgramRenderer& renderer;
                    GLuint texture;
                    ~Release() { renderer.delete_texture(texture); }
                } release { *this, texture };
                bind_texture(0, texture);
                EglAndroidProgramTarget native { display_, display_owner_, std::move(output) };
                bind_framebuffer(target.framebuffer);
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                    static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height));
                if (!drain_gl_errors() || !native.publish(frame, pending_samples_))
                    return false;
                target.published = true;
                return true;
            }
#endif
            if (target.shared_target) {
#if defined(__ANDROID__)
                auto& native = static_cast<EglAndroidProgramTarget&>(*target.shared_target);
                // A final drain must precede the irreversible Vulkan import.
                if (!gl_error_clean_ && !drain_gl_errors()) {
                    target.invalidate_attachments();
                    invalidate_state();
                    return false;
                }
                // The first publication flushed this same context after
                // every draw in the batch and retired its pending samples.
                // The collecting Vulkan batch can use that single wait
                // for all covered images. Legacy images still need an fd.
                if (dedicated_thread_ && batch_fence >= 0 && pending_samples_.empty()) {
                    if (auto image = target.native_input.lock()) {
                        auto* acquisition = image_state(*image);
                        const int copy = acquisition ? -1 : dup(batch_fence);
                        if (acquisition || copy >= 0) {
                            if (!(acquisition ? acquisition->publish_covered(batch_fence) : image->publish(copy)))
                                return false;
                            frame.pixels.clear();
                            frame.host_surface = image->surface();
                            target.shared_target.reset();
                            target.published = true;
                            return true;
                        }
                    }
                }
                const auto success = native.publish(frame, pending_samples_);
                // Release our reference to the published AHB once published so
                // pool reuse and in-place re-acquisition depend only on live
                // consumers and the worker's bounded sample cache.
                if (success)
                    target.published = true;
                return success;
#else
                gl_error_clean_ = false;
                // FD publication checks both the signal and reacquire wait.
                gl_error_clean_ = target.shared_target->publish(frame);
                return gl_error_clean_;
#endif
            }
            gl_error_clean_ = false;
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

        bool read_pixels(DisplayFrame& frame, const Target& target, HostRectangle area,
            bool deferred = false)
        {
            draws_since_flush_ = 0;
            frame.width = area.width;
            frame.height = area.height;
            if (!area.width || !area.height) {
                bound_framebuffer_ = 0;
                frame.coverage.reset();
                // No CPU pixels depend on this submission.
                glFlush();
                return drain_gl_errors();
            }
            bind_framebuffer(target.framebuffer);
            const bool success = read_pixels(frame, target.inverted_vertical,
                target.native_argb_readback, area, deferred);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            bound_framebuffer_ = 0;
            return success;
        }

        void discard_target(GlesRenderTargetKey key) override
        {
            std::lock_guard lock { mutex_ };
            if (auto it = targets_.find(key); it != targets_.end()) {
                Binding current { *this };
                if (!current)
                    return;
                auto& target = it->second;
                bool release_color = target.shared_target && target.shared_target->immutable_storage();
#if defined(__linux__) && !defined(__ANDROID__)
                // FIFO discard follows every admitted sampler. Keep one
                // bounded, unaliased GL acquisition, with no guest lifetime,
                // for another private target of the same dimensions.
                if (dedicated_thread_ && key.owner && target.dirty && target.complete &&
                    !target.exported && std::uint64_t { target.width } * target.height <= 1024U * 1024U) {
                    auto* fd = dynamic_cast<EglFdProgramTarget*>(target.shared_target.get());
                    if (fd && fd->detach()) {
                        target.color = 0;
                        target.shared_target.release();
                        spare_fd_.reset(fd);
                        destroy(target);
                        targets_.erase(it);
                        return;
                    }
                }
#endif
#if defined(__ANDROID__)
                target.discarded = key.owner && target.dirty && target.complete && !target.failed_sequence &&
                    !target.exported && !target.depth && target.shared_target && !target.published;
                if (target.discarded)
                    discarded_[discard_cursor_++ % discarded_.size()] = { key, target.width, target.height };
                target.native_input.reset();
                if (target.private_color) {
                    target.private_color.reset();
                    // Blur chains alternate between full and reduced sizes.
                    // Keep the original large spare plus two small slots
                    // (at most 2 MiB extra RGBA8). No surface or fence lease
                    // survives. Reuse still clears or overwrites every pixel.
                    if (target.dirty && target.complete && !target.failed_sequence &&
                        !target.exported && !target.depth) {
                        const bool small = std::uint64_t { target.width } * target.height <= 256U * 1024U;
                        const auto slot = !small ? 0U : !private_spares_[1].width ? 1U :
                            !private_spares_[2].width ? 2U : 1U + private_cursor_++ % 2U;
                        auto& hint = private_spares_[slot];
                        if (const auto old = targets_.find(hint.key); hint.width && old != targets_.end() &&
                            old != it && old->second.private_spare && old->second.width == hint.width &&
                            old->second.height == hint.height) {
                            destroy(old->second);
                            targets_.erase(old);
                        }
                        target.private_spare = true;
                        hint = { key, target.width, target.height };
                    } else {
                        release_color = true;
                    }
                }
#endif
                target.flipped.generation = 0;
                target.dirty = false;
                target.published = true;
                // An imported FD texture has immutable storage. Retire the
                // attachment before dropping the information needed to replace it.
                if (release_color) {
                    destroy(target);
                    targets_.erase(it);
                } else {
                    target.shared_target.reset();
                }
#if defined(__ANDROID__)
                if (!pending_samples_.empty() && std::ranges::none_of(targets_,
                        [](const auto& entry) { return entry.second.dirty; })) {
                    EglAndroidProgramTarget::retire_samples(display_, pending_samples_);
                }
#endif
            }
        }
        std::string_view name() const override { return name_; }
        void use_dedicated_thread() override { dedicated_thread_ = true; }

    private:
        void reflect_es3(
            GLuint program, std::string_view fragment, LinkResult& result)
        {
            if (es3_.GetFragDataLocation) {
                for (const auto& output :
                    GlesProgramInterfaceProfile::fragment_outputs(fragment)) {
                    const auto location =
                        es3_.GetFragDataLocation(program, output.first.c_str());
                    if (location >= 0)
                        result.fragment_locations.emplace(
                            output.first, location);
                }
            }
            if (!es3_.GetActiveUniformBlockiv ||
                !es3_.GetActiveUniformBlockName || !es3_.GetUniformIndices ||
                !es3_.GetActiveUniformsiv)
                return;
            GLint blocks = 0, maximum = 0;
            glGetProgramiv(program, GL_ACTIVE_UNIFORM_BLOCKS, &blocks);
            if (!blocks)
                return;
            glGetProgramiv(
                program, GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH, &maximum);
            std::string name(
                static_cast<std::size_t>(std::max(1, maximum)), '\0');
            for (GLint i = 0; i < blocks; ++i) {
                const auto index = static_cast<GLuint>(i);
                const auto get = [&](GLenum parameter) {
                    GLint value = 0;
                    es3_.GetActiveUniformBlockiv(
                        program, index, parameter, &value);
                    return static_cast<GLuint>(value);
                };
                GLsizei length = 0;
                es3_.GetActiveUniformBlockName(
                    program, index, maximum, &length, name.data());
                result.uniform_blocks.push_back(
                    { name.substr(0, static_cast<std::size_t>(length)),
                        get(GL_UNIFORM_BLOCK_BINDING),
                        get(GL_UNIFORM_BLOCK_DATA_SIZE),
                        get(GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER) != 0,
                        get(GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER) !=
                            0,
                        { } });
            }
            // The guest list omits framebuffer-fetch helpers. Translate the
            // driver's indices into that filtered list before publishing it.
            std::map<GLuint, GLuint> guest_indices;
            for (std::size_t i = 0; i < result.active_uniforms.size(); ++i) {
                auto& variable = result.active_uniforms[i];
                const auto* key = variable.name.c_str();
                GLuint index = GL_INVALID_INDEX;
                es3_.GetUniformIndices(program, 1, &key, &index);
                if (index == GL_INVALID_INDEX)
                    continue;
                const auto get = [&](GLenum parameter) {
                    GLint value = 0;
                    es3_.GetActiveUniformsiv(
                        program, 1, &index, parameter, &value);
                    return static_cast<GLuint>(value);
                };
                variable.block_index = get(GL_UNIFORM_BLOCK_INDEX);
                if (variable.block_index >= result.uniform_blocks.size())
                    continue;
                variable.offset = get(GL_UNIFORM_OFFSET);
                variable.array_stride = get(GL_UNIFORM_ARRAY_STRIDE);
                variable.matrix_stride = get(GL_UNIFORM_MATRIX_STRIDE);
                variable.row_major = get(GL_UNIFORM_IS_ROW_MAJOR) != 0;
                guest_indices.emplace(index, static_cast<GLuint>(i));
            }
            // Block arrays share member indices. Ask for each block's list
            // instead of inferring it from UNIFORM_BLOCK_INDEX.
            for (GLuint i = 0; i < result.uniform_blocks.size(); ++i) {
                GLint count = 0;
                es3_.GetActiveUniformBlockiv(
                    program, i, GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS, &count);
                if (count <= 0)
                    continue;
                std::vector<GLint> indices(static_cast<std::size_t>(count));
                es3_.GetActiveUniformBlockiv(program, i,
                    GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES, indices.data());
                for (const auto index : indices) {
                    const auto guest =
                        guest_indices.find(static_cast<GLuint>(index));
                    if (guest != guest_indices.end())
                        result.uniform_blocks[i].indices.push_back(
                            guest->second);
                }
            }
        }

        bool bind_uniform_buffers(GLuint program, const GlesProgramDraw& draw)
        {
            if (draw.uniform_buffers.empty())
                return true;
            std::array<std::size_t, gles_abi::uniform_bindings> uploaded { };
            for (const auto& block : draw.uniform_buffers) {
                if (!es3_.GetUniformBlockIndex || !es3_.UniformBlockBinding ||
                    !es3_.BindBufferBase ||
                    block.binding >= uniform_buffers_.size())
                    return false;
                const auto index =
                    es3_.GetUniformBlockIndex(program, block.block.c_str());
                if (index == GL_INVALID_INDEX)
                    return false;
                es3_.UniformBlockBinding(program, index, block.binding);
                // Range offsets were applied while freezing the guest bytes.
                // Blocks sharing a binding read prefixes of the same buffer.
                if (uploaded[block.binding] >= block.data.size())
                    continue;
                uploaded[block.binding] = block.data.size();
                auto& buffer = uniform_buffers_[block.binding];
                if (!buffer)
                    glGenBuffers(1, &buffer);
                glBindBuffer(GL_UNIFORM_BUFFER, buffer);
                glBufferData(GL_UNIFORM_BUFFER,
                    static_cast<GLsizeiptr>(block.data.size()),
                    block.data.data(), GL_STREAM_DRAW);
                if (!drain_gl_errors())
                    return false;
                es3_.BindBufferBase(GL_UNIFORM_BUFFER, block.binding, buffer);
            }
            return true;
        }

        void sampling(GLenum target, GLuint sampler,
            const GlesResourceStore::Sampler& parameters,
            const GlesResourceStore::Sampler* previous)
        {
            const auto integer = [&](GLenum parameter, GLuint value) {
                if (sampler)
                    es3_.SamplerParameteri(
                        sampler, parameter, static_cast<GLint>(value));
                else
                    glTexParameteri(
                        target, parameter, static_cast<GLint>(value));
            };
            const auto real = [&](GLenum parameter, GLfloat value) {
                if (sampler)
                    es3_.SamplerParameterf(sampler, parameter, value);
                else
                    glTexParameterf(target, parameter, value);
            };
            if (anisotropy_ && (!previous || previous->max_anisotropy != parameters.max_anisotropy))
                real(GL_TEXTURE_MAX_ANISOTROPY_EXT, parameters.max_anisotropy);
            if (!previous || previous->min_filter != parameters.min_filter)
                integer(GL_TEXTURE_MIN_FILTER, parameters.min_filter);
            if (!previous || previous->mag_filter != parameters.mag_filter)
                integer(GL_TEXTURE_MAG_FILTER, parameters.mag_filter);
            if (!previous || previous->wrap_s != parameters.wrap_s)
                integer(GL_TEXTURE_WRAP_S, parameters.wrap_s);
            if (!previous || previous->wrap_t != parameters.wrap_t)
                integer(GL_TEXTURE_WRAP_T, parameters.wrap_t);
            if (host_es_major_version_ >= 3) {
                if (!previous || previous->wrap_r != parameters.wrap_r)
                    integer(GL_TEXTURE_WRAP_R, parameters.wrap_r);
                if (!previous || previous->compare_mode != parameters.compare_mode)
                    integer(GL_TEXTURE_COMPARE_MODE, parameters.compare_mode);
                if (!previous || previous->compare_func != parameters.compare_func)
                    integer(GL_TEXTURE_COMPARE_FUNC, parameters.compare_func);
                if (!previous || previous->min_lod != parameters.min_lod)
                    real(GL_TEXTURE_MIN_LOD, parameters.min_lod);
                if (!previous || previous->max_lod != parameters.max_lod)
                    real(GL_TEXTURE_MAX_LOD, parameters.max_lod);
            }
        }

        static constexpr auto units = gles_abi::programmable_texture_unit_count;
        static constexpr GLenum texture_targets[] { GL_TEXTURE_2D,
            GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY };
        static_assert(units * std::size(texture_targets) <= 64);
        std::uint64_t bound_texture_mask_ { }, known_texture_mask_ {};
        std::array<GLuint, 64> bound_textures_ { };
        std::optional<GLenum> active_texture_unit_;

        bool gl_error_clean_ { };
        // Several backends can take turns on the same render FIFO.
        inline static thread_local EGLContext context_bound_ { EGL_NO_CONTEXT };
        GLuint bound_framebuffer_ {};
        alignas(16) std::array<std::byte, 4096> client_attributes_ {};
        struct AttributeBinding {
            GLuint buffer;
            GLint size;
            GLenum type;
            GLsizei stride;
            std::uintptr_t pointer;
            bool integer, normalized;
            bool operator==(const AttributeBinding&) const = default;
        };
        std::array<std::optional<AttributeBinding>, gles_abi::maximum_vertex_attributes>
            attribute_bindings_ {};
        using AttributeWords = std::array<std::uint32_t, 4>;
        struct ConstantAttribute {
            GLint type;
            AttributeWords words;
            bool operator==(const ConstantAttribute&) const = default;
        };
        std::array<std::optional<ConstantAttribute>, gles_abi::maximum_vertex_attributes> constants_ {};
        std::optional<GLuint> bound_array_buffer_, bound_element_buffer_;
        std::array<std::optional<GlesResourceStore::Sampler>, units> sampler_params_ {};
        std::array<GLuint, units> bound_samplers_ {};
        std::uint32_t bound_sampler_mask_ {};

        void bind_framebuffer(GLuint framebuffer)
        {
            if (bound_framebuffer_ != framebuffer) {
                glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
                bound_framebuffer_ = framebuffer;
            }
        }
        void delete_framebuffer(GLuint framebuffer)
        {
            if (bound_framebuffer_ == framebuffer)
                bound_framebuffer_ = 0;
            glDeleteFramebuffers(1, &framebuffer);
        }
        void bind_buffer(GLenum target, GLuint object)
        {
            auto& cached = target == GL_ARRAY_BUFFER ? bound_array_buffer_ : bound_element_buffer_;
            if (update(cached, object))
                glBindBuffer(target, object);
        }
        void bind_sampler(GLuint unit, GLuint object)
        {
            if (bound_samplers_[unit] != object) {
                es3_.BindSampler(unit, object);
                bound_samplers_[unit] = object;
                if (object)
                    bound_sampler_mask_ |= 1U << unit;
                else
                    bound_sampler_mask_ &= ~(1U << unit);
            }
        }
        void unbind_samplers()
        {
            for (GLuint unit = 0; unit < units; ++unit)
                bind_sampler(unit, 0);
        }
        bool configure_sampler(GLuint unit, const GlesResourceStore::Sampler& wanted)
        {
            if (!es3_.GenSamplers || !es3_.BindSampler || !es3_.DeleteSamplers ||
                !es3_.SamplerParameteri || !es3_.SamplerParameterf)
                return false;
            auto& object = samplers_[unit];
            if (!object) {
                es3_.GenSamplers(1, &object);
                if (!object)
                    return false;
            }
            auto& previous = sampler_params_[unit];
            if (previous != wanted) {
                sampling(0, object, wanted, previous ? &*previous : nullptr);
                previous = wanted;
            }
            bind_sampler(unit, object);
            return true;
        }

        void invalidate_state()
        {
            unbind_samplers();
            sampler_params_.fill(std::nullopt);
            deferred_params_.fill(std::nullopt);
            attribute_bindings_.fill(std::nullopt);
            constants_.fill(std::nullopt);
            raster_ = { };
            gl_error_clean_ = false;
            active_texture_unit_.reset();
            bound_framebuffer_ = 0;
            bound_array_buffer_.reset();
            bound_element_buffer_.reset();
            // Keep the old nonzero mask for feedback cleanup, but require
            // a real bind before trusting any slot after a switch or error.
            known_texture_mask_ = 0;
        }

        void discard_failed_uploads()
        {
            for (auto& [key, target] : targets_)
                target.sample_parameters.reset();
            // A failed upload can leave partial mip storage behind. Rebuild
            // only objects touched by this submission on their next use.
            for (auto& [name, texture] : textures_) {
                if (texture.last_used == use_sequence_) {
                    delete_texture(texture.object);
                    texture_bytes_ -= texture.bytes;
                    texture = { };
                }
            }
#if defined(__ANDROID__)
            for (auto& entry : imports_) {
                entry.parameters.reset();
                entry.acquisition.reset();
                entry.acquisition_key = nullptr;
            }
            for (auto& entry : cpu_samples_)
                if (entry.last_used == use_sequence_)
                    release_cpu_sample(entry);
#elif defined(__linux__)
            for (auto& sample : fd_samples_)
                sample.parameters.reset();
#endif
        }

        void activate_texture(std::size_t slot)
        {
            const auto unit = GL_TEXTURE0 + static_cast<GLenum>(slot % units);
            if (update(active_texture_unit_, unit))
                glActiveTexture(unit);
        }

        void bind_texture(std::size_t slot, GLuint object, bool editing = true)
        {
            const auto bit = std::uint64_t { 1 } << slot;
            if ((known_texture_mask_ & bit) && bound_textures_[slot] == object) {
                if (editing)
                    activate_texture(slot);
                return;
            }
            activate_texture(slot);
            glBindTexture(texture_targets[slot / units], object);
            known_texture_mask_ |= bit;
            bound_textures_[slot] = object;
            if (object)
                bound_texture_mask_ |= bit;
            else
                bound_texture_mask_ &= ~bit;
        }

        void delete_texture(GLuint object)
        {
            if (!object)
                return;
            // Deletion unbinds all occurrences. Names may be reused
            // immediately.
            for (auto mask = bound_texture_mask_; mask; mask &= mask - 1) {
                const auto slot =
                    static_cast<std::size_t>(std::countr_zero(mask));
                if (bound_textures_[slot] == object) {
                    bound_textures_[slot] = 0;
                    known_texture_mask_ &= ~(std::uint64_t { 1 } << slot);
                    bound_texture_mask_ &= ~(std::uint64_t { 1 } << slot);
                }
            }
            glDeleteTextures(1, &object);
        }

        static Parameters parameters_for(
            const GlesResourceStore::Texture& texture)
        {
            const auto last = texture.immutable_format
                                  ? texture.immutable_levels - 1
                                  : UINT32_MAX;
            const auto base = std::min(last, texture.base_level);
            const auto maximum = texture.immutable_format
                                     ? std::clamp(texture.max_level, base, last)
                                     : texture.max_level;
            Parameters result { texture, base, maximum, texture.swizzle };
            if (texture.target == gles_abi::texture_rectangle_apple) {
                const auto rectangle = GlesSamplerState::from_parameters(texture, true);
                result.sampler.min_filter = rectangle.min_filter;
                result.sampler.wrap_s = rectangle.wrap_s;
                result.sampler.wrap_t = rectangle.wrap_t;
            }
            return result;
        }

        void texture_parameters(std::size_t slot, const Parameters& params,
            std::optional<Parameters>& cached)
        {
            if (cached == params)
                return;
            activate_texture(slot);
            const auto target = texture_targets[slot / units];
            if (!cached || cached->sampler != params.sampler)
                sampling(target, 0, params.sampler, cached ? &cached->sampler : nullptr);
            if (host_es_major_version_ >= 3) {
                if (!cached || cached->base != params.base)
                    glTexParameteri(target, GL_TEXTURE_BASE_LEVEL, static_cast<GLint>(params.base));
                if (!cached || cached->maximum != params.maximum)
                    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(params.maximum));
                for (GLenum i = 0; i < 4; ++i)
                    if (!cached || cached->swizzle[i] != params.swizzle[i])
                        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R + i,
                            static_cast<GLint>(params.swizzle[i]));
            }
            cached = params;
        }

        // On ES2 a texture name owns the filter/wrap state. Preserve an
        // earlier unit's view when a second alias needs different parameters.
        std::array<GLuint, units> isolated_views_ {};
        bool bind_view_parameters(std::size_t unit, const Parameters& params,
            std::optional<Parameters>& cached, std::uint32_t width, std::uint32_t height,
            GLuint destination)
        {
            const auto source = bound_textures_[unit];
            const auto earlier = std::span { bound_textures_ }.first(unit);
            if (es3_.BindSampler || cached == params || std::ranges::find(earlier, source) == earlier.end()) {
                texture_parameters(unit, params, cached);
                return true;
            }
            auto& view = isolated_views_[unit];
            if (!view)
                glGenTextures(1, &view);
            if (!flip_read_framebuffer_)
                glGenFramebuffers(1, &flip_read_framebuffer_);
            if (!view || !flip_read_framebuffer_)
                return false;
            bind_framebuffer(flip_read_framebuffer_);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, source, 0);
            bind_texture(unit, view);
            glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0,
                static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            bind_framebuffer(destination);
            sampling(GL_TEXTURE_2D, 0, params.sampler, nullptr);
            return glGetError() == GL_NO_ERROR;
        }

        void release_flip(FlippedRows& rows)
        {
            delete_texture(rows.texture);
            if (rows.framebuffer)
                delete_framebuffer(rows.framebuffer);
            rows = {};
        }

        // Match encode_program_transfer's reversed destination Y range.
        // Use a separate read FBO so the source's MRT/read-buffer selections
        // and the destination's draw buffers are never modified.
        bool bind_flipped(std::size_t slot, FlippedRows& rows, GLuint color,
            std::uint64_t generation, GLsizei width, GLsizei height, GLuint destination)
        {
            const bool blit = es3_.BlitFramebuffer && host_es_major_version_ >= 3;
            if (rows.texture && rows.generation == generation) {
                bind_texture(slot, rows.texture, false);
                return true;
            }
            const bool created = !rows.texture;
            bound_framebuffer_ = 0; // Separate read and draw bindings below.
            if (created) {
                glGenTextures(1, &rows.texture);
                bind_texture(slot, rows.texture);
                glTexImage2D(GL_TEXTURE_2D, 0, blit ? GL_RGBA8 : GL_RGBA, width, height, 0,
                    GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                if (blit) {
                    glGenFramebuffers(1, &rows.framebuffer);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rows.framebuffer);
                    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                        GL_TEXTURE_2D, rows.texture, 0);
                }
            } else {
                bind_texture(slot, rows.texture, !blit);
                if (blit)
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rows.framebuffer);
            }
            if (!flip_read_framebuffer_)
                glGenFramebuffers(1, &flip_read_framebuffer_);
            const GLenum source = blit ? GL_READ_FRAMEBUFFER : GL_FRAMEBUFFER;
            glBindFramebuffer(source, flip_read_framebuffer_);
            glFramebufferTexture2D(source, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
            if (blit) {
                const bool scissor = raster_.scissor_enabled.value_or(false);
                if (scissor)
                    glDisable(GL_SCISSOR_TEST);
                es3_.BlitFramebuffer(0, height, width, 0, 0, 0, width, height,
                    GL_COLOR_BUFFER_BIT, GL_NEAREST);
                if (scissor)
                    glEnable(GL_SCISSOR_TEST);
            } else {
                // ES2-only hosts lack separate read/draw framebuffer bindings.
                for (GLint y = 0; y < height; ++y)
                    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, y, 0, height - y - 1, width, 1);
            }
            glFramebufferTexture2D(source, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            bind_framebuffer(destination);
            if (created && !drain_gl_errors()) {
                release_flip(rows);
                return false;
            }
            rows.generation = generation;
            return true;
        }

#if defined(__linux__) && !defined(__ANDROID__)
        EglFdImportCache fd_imports_;
        std::unique_ptr<EglFdProgramTarget> spare_fd_;
        struct FdSample {
            std::unique_ptr<EglFdProgramTarget> target;
            std::optional<Parameters> parameters;
        };
        std::vector<FdSample> fd_samples_;

        void retire_fd_imports(bool all)
        {
            // A cached sample has consumed its ready wait. Retain that exact
            // acquisition until the worker cache and all queued draws drop it.
            bool flush = false;
            for (auto& sample : fd_samples_)
                if (all || sample.target->unused_sample())
                    flush |= sample.target->queue_release();
            if (flush)
                glFlush();
            // Keep every allocation pinned through submission of its release.
            std::erase_if(fd_samples_, [all](const auto& sample) {
                return all || sample.target->unused_sample();
            });
            std::erase_if(fd_imports_, [&](auto& item) {
                if (!all && !item.first.expired())
                    return false;
                delete_texture(item.second.texture);
                item.second.release();
                return true;
            });
        }

        std::unique_ptr<EglFdProgramTarget> import_fd(std::size_t unit,
            std::shared_ptr<GlesProgramTarget> image)
        {
            const auto& fd = static_cast<const FdProgramTarget&>(*image);
            if (fd.imported())
                throw std::runtime_error { "external program image already acquired" };
            auto [it, fresh] = fd_imports_.try_emplace(fd.allocation_key());
            auto& entry = it->second;
            try {
                if (fresh)
                    glGenTextures(1, &entry.texture);
                bind_texture(unit, entry.texture);
                return std::make_unique<EglFdProgramTarget>(entry, std::move(image));
            } catch (...) {
                delete_texture(entry.texture);
                entry.release();
                fd_imports_.erase(it);
                throw;
            }
        }

        bool bind_fd_sample(std::size_t unit, const std::shared_ptr<GlesProgramTarget>& image,
            const Parameters& params, GLuint destination)
        {
            for (auto& sample : fd_samples_) {
                if (sample.target->matches(*image)) {
                    bind_texture(unit, sample.target->cached_texture(), false);
                    const auto size = image->surface()->descriptor();
                    return bind_view_parameters(unit, params, sample.parameters,
                        size.width, size.height, destination);
                }
            }
            fd_samples_.push_back({ import_fd(unit, image), {} });
            texture_parameters(unit, params, fd_samples_.back().parameters);
            return true;
        }
#elif defined(__ANDROID__)
        struct ImportedTexture {
            FlippedRows flipped;
            std::weak_ptr<AndroidProgramTarget> acquisition;
            AndroidProgramTarget* acquisition_key {};
            bool matches(const std::shared_ptr<AndroidProgramTarget>& sample) const
            {
                // Both the subobject and its control block must match. The
                // caller already holds a strong reference to this sample.
                return acquisition_key == sample.get() && !acquisition.owner_before(sample) &&
                       !sample.owner_before(acquisition);
            }
            std::weak_ptr<AndroidProgramTarget> initialized_sample;
            bool flip {}, requested_flip {};
            EGLImageKHR image { EGL_NO_IMAGE_KHR };
            std::weak_ptr<void> owner;
            GLuint object { };
            std::optional<Parameters> parameters;
            std::uint64_t last_used { };
        };
        std::array<ImportedTexture, 64> imports_ { };
        std::array<ImportedTexture*, units> last_import_ {};
        // Non-owning hints valid only within one pending retirement list.
        std::array<const AndroidProgramTarget*, units> pending_units_ {};
        std::array<ImportedTexture*, 16> image_hints_ {};

        // A layer can be imported under a fresh guest texture name on every
        // pass. Match the immutable packet's pixels to the actual incarnation,
        // independent of its guest name. Never retain the transport lease.
        struct CpuSample {
            std::weak_ptr<HostSurface> surface;
            std::uint64_t generation {}, last_used {};
            std::optional<Parameters> parameters;
            GLuint object {};
            std::size_t bytes {};
        };
        std::array<CpuSample, 16> cpu_samples_ {};

        void release_cpu_sample(CpuSample& entry)
        {
            delete_texture(entry.object);
            texture_bytes_ -= entry.bytes;
            entry = {};
        }

        bool bind_cpu_sample(std::size_t slot, const GlesResourceStore::TextureLevel& image,
            const Parameters& params)
        {
            const auto& surface = image.host_surface;
            const auto size = surface->descriptor();
            if (!surface_is_32bit(size.pixel_format) || size.width != image.width ||
                size.height != image.height || !image.width || !image.height ||
                !image.argb_generation || image.argb_generation != image.host_generation ||
                image.texels || (image.internal_format != GL_RGBA && image.internal_format != GL_RGBA8 &&
                    image.internal_format != gles_abi::bgra_apple))
                return false;
            CpuSample* match = nullptr;
            CpuSample* victim = nullptr;
            for (auto& entry : cpu_samples_) {
                // Different sampler/swizzle aliases must not change a texture
                // that an earlier unit in this draw has already bound.
                if (entry.last_used != use_sequence_ &&
                    (!victim || entry.last_used < victim->last_used))
                    victim = &entry;
                if (!entry.object || entry.surface.lock() != surface)
                    continue;
                if (entry.generation == image.argb_generation &&
                    (entry.last_used != use_sequence_ || entry.parameters == params)) {
                    entry.last_used = use_sequence_;
                    bind_texture(slot, entry.object, false);
                    texture_parameters(slot, params, entry.parameters);
                    return true;
                }
                if (entry.last_used != use_sequence_)
                    match = &entry;
            }
            if (!match && !victim)
                return false;
            const GlesWorkTrace trace { match ? "EGL CPU texture refresh" : "EGL CPU texture upload" };
            auto& entry = match ? *match : *victim;
            const auto argb = image.pixels();
            const HostRectangle full { 0, 0, image.width, image.height };
            auto area = full;
            if (match && entry.generation < image.argb_generation) {
                // The history covers a possibly newer surface too. Extra
                // damage is harmless: the packet supplies every uploaded byte.
                const auto damage = surface->damage_since(entry.generation);
                if (!damage.empty()) {
                    auto bounds = damage.front();
                    for (std::size_t i = 1; i < damage.size(); ++i)
                        bounds = unite_read_areas(bounds, damage[i]);
                    if (bounds.x >= 0 && bounds.y >= 0 && bounds.width && bounds.height &&
                        bounds.width <= image.width && bounds.height <= image.height &&
                        static_cast<unsigned>(bounds.x) <= image.width - bounds.width &&
                        static_cast<unsigned>(bounds.y) <= image.height - bounds.height)
                        area = bounds;
                }
            }
            if (!match) {
                release_cpu_sample(entry);
                glGenTextures(1, &entry.object);
                if (!entry.object)
                    return false;
                entry.surface = surface;
                entry.bytes = argb.size_bytes();
                texture_bytes_ += entry.bytes;
            }
            entry.last_used = use_sequence_;
            entry.generation = image.argb_generation;
            bind_texture(slot, entry.object);
            const auto* first = argb.data() + static_cast<std::size_t>(area.y) * image.width + area.x;
            const bool strided = area.width != image.width && area.height > 1;
            const auto width = static_cast<GLsizei>(area.width);
            const auto height = static_cast<GLsizei>(area.height);
            const void* pixels = first;
            bool row_length = false;
            if (texture_format_ != GL_BGRA_EXT || (strided && host_es_major_version_ < 3)) {
                texture_rgba_.resize(std::size_t { area.width } * area.height * 4);
                for (std::size_t y = 0; y < area.height; ++y) {
                    const auto* row = first + y * image.width;
                    auto* out = texture_rgba_.data() + y * area.width * 4;
                    if (texture_format_ == GL_BGRA_EXT)
                        std::memcpy(out, row, area.width * 4);
                    else
                        convert_row(row, out, area.width);
                }
                pixels = texture_rgba_.data();
            } else if (strided) {
                glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(image.width));
                row_length = true;
            }
            if (match)
                glTexSubImage2D(GL_TEXTURE_2D, 0, area.x, area.y, width, height,
                    texture_format_, GL_UNSIGNED_BYTE, pixels);
            else
                glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(texture_format_),
                    width, height, 0, texture_format_, GL_UNSIGNED_BYTE, pixels);
            if (row_length)
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            texture_parameters(slot, params, entry.parameters);
            // The draw guard invalidates touched entries on any GL error.
            return true;
        }

        bool bind_import(std::size_t slot,
            const std::shared_ptr<AndroidProgramTarget>& sample,
            const Parameters& params, bool flip, GLuint destination)
        {
            const bool requested_flip = flip;
            auto* acquisition = image_state(*sample);
            if (acquisition && acquisition->import_failed)
                return false;
            const auto bind = [&](ImportedTexture& entry) {
                entry.last_used = use_sequence_;
                if (const auto color = sample->initial_color();
                    color && !(acquisition ? acquisition->sample_initialized :
                        entry.initialized_sample.lock() == sample)) {
                    // The captured revision is a uniform image. Preserve its
                    // real extent for texel offsets, LOD and rectangle math.
                    // Use a separate FBO so the draw's MRT state survives.
                    if (!raster_.color_mask || !raster_.scissor_enabled || !raster_.dither)
                        return false;
                    if (!flip_read_framebuffer_)
                        glGenFramebuffers(1, &flip_read_framebuffer_);
                    if (!flip_read_framebuffer_)
                        return false;
                    bind_texture(slot, entry.object);
                    if (host_es_major_version_ >= 3)
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
                    entry.parameters.reset();
                    bind_framebuffer(flip_read_framebuffer_);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, entry.object, 0);
                    const auto mask = *raster_.color_mask;
                    const bool scissor = *raster_.scissor_enabled;
                    const bool dither = *raster_.dither;
                    apply_color_region({ true, true, true, true }, false, {});
                    clear_color(*color);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                    bind_framebuffer(destination);
                    apply_color_region(mask, scissor, raster_.scissor_box.value_or(std::array<GLint, 4> {}));
                    if (update(raster_.dither, dither))
                        set_enabled(GL_DITHER, dither);
                    if (!drain_gl_errors())
                        return false;
                    // Different sampler states can alias the same AHB under
                    // multiple GL names. Initialize storage only once.
                    if (acquisition)
                        acquisition->sample_initialized = true;
                    else
                        entry.initialized_sample = sample;
                }
                const bool same = entry.matches(sample);
                if (entry.flip) {
                    const auto size = sample->surface()->descriptor();
                    if (!same)
                        entry.flipped.generation = 0;
                    if (!bind_flipped(slot, entry.flipped, entry.object, 1,
                            static_cast<GLsizei>(size.width), static_cast<GLsizei>(size.height), destination))
                        return false;
                } else
                    bind_texture(slot, entry.object, false);
                texture_parameters(slot, params, entry.parameters);
                if (!same) {
                    entry.acquisition = sample;
                    entry.acquisition_key = sample.get();
                }
                entry.requested_flip = requested_flip;
                last_import_[slot] = &entry;
                return true;
            };
            // Strong ownership prevents pool reuse even on an import error.
            // retire() clears the whole list at once. Until then it pins
            // every hinted address, including samples evicted from imports_.
            if (pending_samples_.empty())
                pending_units_.fill(nullptr);
            if (pending_units_[slot] != sample.get()) {
                pending_samples_.retain(sample);
                pending_units_[slot] = sample.get();
            }
            // An earlier fence cannot cover this bind. Fail closed even if
            // context recovery cannot make the context current at teardown.
            sample->sampled_until(nullptr);

            // The same immutable acquisition has already consumed its fd on
            // this context. A new acquisition of even the same EGLImage must
            // go through import_image() to enqueue its own producer wait.
            const auto acquired = [&](const ImportedTexture* entry) {
                return entry && entry->requested_flip == requested_flip && entry->matches(sample) &&
                    (entry->last_used != use_sequence_ || entry->parameters == params);
            };
            if (auto* last = last_import_[slot]; acquired(last))
                return bind(*last);
            // A blur chain can move the same acquisition to another unit.
            // Match the control block too. A new producer still owes a wait.
            for (auto* entry : last_import_)
                if (entry != last_import_[slot] && acquired(entry))
                    return bind(*entry);
            if (acquisition) {
                flip = flip != acquisition->flip_rows;
                // EGL consumes the fd even when the server wait fails.
                // A cached acquisition must never retry without that wait.
                acquisition->import_failed = true;
            }
            std::shared_ptr<void> owner;
            const auto image = EglAndroidProgramTarget::import_image(
                display_, display_owner_, *sample, owner);
            if (acquisition)
                acquisition->import_failed = false;
            // A rotating scanout often returns under a new acquisition.
            // Only probe the image hint after consuming its new producer wait.
            const auto key = reinterpret_cast<std::uintptr_t>(image);
            auto& hint = image_hints_[((key >> 4) ^ (key >> 12)) % image_hints_.size()];
            const auto compatible = [&](const ImportedTexture& entry) {
                return entry.flip == flip && entry.image == image && entry.owner.lock() == owner &&
                       (entry.last_used != use_sequence_ || entry.parameters == params);
            };
            if (hint && compatible(*hint))
                return bind(*hint);
            ImportedTexture* victim = nullptr;
            for (auto& entry : imports_) {
                // One image can require distinct texture parameters on two
                // units. Never evict or reconfigure a name used by this draw.
                if (compatible(entry)) {
                    hint = &entry;
                    return bind(entry);
                }
                if (entry.last_used != use_sequence_ &&
                    (!victim || entry.last_used < victim->last_used))
                    victim = &entry;
            }
            if (!victim)
                return false;
            release_flip(victim->flipped);
            delete_texture(victim->object);
            *victim = { };
            glGenTextures(1, &victim->object);
            bind_texture(slot, victim->object);
            if (!EglAndroidProgramTarget::bind_image(image)) {
                delete_texture(victim->object);
                *victim = { };
                return false;
            }
            victim->image = image;
            victim->owner = owner;
            victim->flip = flip;
            hint = victim;
            return bind(*victim);
        }
#endif

        bool bind_textures(const GlesProgramDraw& draw, const GlesRasterState& state,
            const Target& destination)
        {
            const auto mask = [](const auto& samples) {
                std::uint32_t result = 0;
                for (const auto& sample : samples)
                    if (sample.unit < units)
                        result |= 1U << sample.unit;
                return result;
            };
            const auto deferred = mask(draw.deferred_samples);
            const auto sampled = deferred | mask(draw.feedback_samples) | mask(draw.resident_samples);
            std::uint32_t using_sampler {};
            for (GLuint i = 0; i < draw.samplers.size(); ++i) {
                if (draw.samplers[i]) {
                    if ((deferred & (1U << i)) || !configure_sampler(i, *draw.samplers[i]))
                        return false;
                    using_sampler |= 1U << i;
                }
            }
            std::uint64_t new_mask { };
            const auto textures = draw.texture_bindings();
            for (std::size_t unit = 0; unit < textures.size(); ++unit) {
                if ((unit < units && (sampled & (1U << unit))) || !textures[unit])
                    continue;
                const auto target = texture_targets[unit / units];
                const bool layered = unit >= 2 * units;
                if (layered && !es3_.TexImage3D)
                    return false;
                const auto* texture = unit < draw.resident_parameters.size()
                    ? (draw.resident_parameters[unit].name ? &draw.resident_parameters[unit] : nullptr)
                    : state.resources ? state.resources->texture(textures[unit]) : nullptr;
                if (!texture)
                    continue;
                new_mask |= std::uint64_t { 1 } << unit;
                if (unit < units && draw.resident_sample_targets[unit] != GlesRenderTargetKey{}) {
                    const auto it = targets_.find(draw.resident_sample_targets[unit]);
                    if (it == targets_.end() || &it->second == &destination ||
                        !it->second.color || it->second.published)
                        return false;
                    auto& source = it->second;
#if defined(__linux__) && !defined(__ANDROID__)
                    if (const auto& borrowed = draw.sampled_images[unit]) {
                        const auto* fd = dynamic_cast<EglFdProgramTarget*>(source.shared_target.get());
                        if (!fd || !fd->matches(*borrowed))
                            return false;
                    } else
#endif
                    if (!source.dirty)
                        return false;
                    source.last_used = use_sequence_;
                    performance_counters().record_gles_sync(PerfGlesSync::ResidentSample);
                    if (source.inverted_vertical)
                        bind_texture(unit, source.color, false);
                    else if (!bind_flipped(unit, source.flipped, source.color,
                            source.write_generation, static_cast<GLsizei>(source.width),
                            static_cast<GLsizei>(source.height), destination.framebuffer))
                        return false;
                    const auto params = parameters_for(*texture);
                    if (!es3_.BindSampler) {
                        if (!bind_view_parameters(unit, params, source.sample_parameters,
                                source.width, source.height, destination.framebuffer))
                            return false;
                    } else {
                        // Samplers override filtering, wrap and LOD. Base/max
                        // and swizzle belong to the bound texture itself.
                        auto image = params;
                        image.sampler = {};
                        image.sampler.min_filter = GL_NEAREST;
                        image.base = image.maximum = 0;
                        texture_parameters(unit, image, source.sample_parameters);
                        if (!draw.samplers[unit]) {
                            if (!configure_sampler(static_cast<GLuint>(unit), params.sampler))
                                return false;
                            using_sampler |= 1U << unit;
                        }
                    }
                    continue;
                }
#if defined(__ANDROID__)
                if (unit < units && draw.sampled_images[unit]) {
                    const auto& image = draw.sampled_images[unit];
                    if (image->identity() != program_target_identity() ||
                        !bind_import(unit,
                            std::static_pointer_cast<AndroidProgramTarget>(
                                image),
                            parameters_for(*texture), draw.flip_sample_rows[unit], destination.framebuffer))
                        return false;
                    continue;
                }
#elif defined(__linux__)
                if (unit < units && draw.sampled_images[unit]) {
                    const auto& image = draw.sampled_images[unit];
                    // Only row-preserving captures enter the FD sample cache.
                    if (image->identity() != program_target_identity() ||
                        image->api() != GlesProgramTarget::Api::ExternalMemoryFd ||
                        draw.flip_sample_rows[unit])
                        return false;
                    const auto params = parameters_for(*texture);
                    if (es3_.BindSampler && !draw.samplers[unit]) {
                        if (!configure_sampler(static_cast<GLuint>(unit), params.sampler))
                            return false;
                        using_sampler |= 1U << unit;
                    }
                    if (!bind_fd_sample(unit, image, params, destination.framebuffer))
                        return false;
                    continue;
                }
#endif
                const bool single = target == GL_TEXTURE_2D && texture->levels.size() == 1 &&
                    texture->levels.begin()->first == 0;
                if (single) {
                    const auto& image = texture->levels.begin()->second;
                    if (image.pixel_count() != std::size_t { image.width } * image.height)
                        return false;
#if defined(__ANDROID__)
                    if ((draw.generation_cached_units & (1U << unit)) && image.host_surface &&
                        bind_cpu_sample(unit, image, parameters_for(*texture)))
                        continue;
#endif
                }
                auto& slot = texture_slots_[texture->name % texture_slots_.size()];
                if (!slot || slot->first != texture->name)
                    slot = &*textures_.try_emplace(texture->name).first;
                auto& host = slot->second;
                host.last_used = use_sequence_;
                if (single && host.single_level0 && host.single_level0_rev &&
                    host.single_level0_rev == texture->levels.begin()->second.revision) {
                    bind_texture(unit, host.object, false);
                    texture_parameters(unit, parameters_for(*texture), host.parameters);
                    continue;
                }
                host.single_level0 = false;
                if (std::ranges::any_of(host.revisions, [&](const auto& entry) {
                        return !texture->levels.contains(entry.first);
                    })) {
                    delete_texture(host.object);
                    host.parameters.reset();
                    texture_bytes_ -= host.bytes;
                    host.bytes = 0;
                    host.object = 0;
                    host.revisions.clear();
                    host.sizes.clear();
                    host.storage_formats.clear();
                }
                if (!host.object) {
                    glGenTextures(1, &host.object);
                }
                bind_texture(unit, host.object, false);
                for (const auto& [key, image] : texture->levels) {
                    if (layered && key >= gles_abi::cube_face_stride)
                        continue;
                    const auto depth = layered ? image.depth : 1U;
                    bool dirty = false;
                    bool typed_pixels = false, cpu_pixels = false;
                    for (auto z = 0U; z < depth; ++z) {
                        const auto slice = key + z * gles_abi::cube_face_stride;
                        const auto it = texture->levels.find(slice);
                        if (it == texture->levels.end() ||
                            it->second.pixel_count() != std::size_t { image.width } * image.height)
                            return false;
                        typed_pixels |= static_cast<bool>(it->second.texels);
                        cpu_pixels |=
                            !it->second.texels &&
                            (it->second.host_surface || it->second.pixel_type);
                        const auto previous = host.revisions.find(slice);
                        dirty |= !it->second.revision || previous == host.revisions.end() ||
                                 previous->second != it->second.revision;
                    }
                    if (!dirty)
                        continue;
                    activate_texture(unit);
                    const auto face = target == GL_TEXTURE_CUBE_MAP
                                          ? GL_TEXTURE_CUBE_MAP_POSITIVE_X +
                                                key / gles_abi::cube_face_stride
                                          : target;
                    const auto mip =
                        static_cast<GLint>(key % gles_abi::cube_face_stride);
                    const auto width = static_cast<GLsizei>(image.width),
                               height = static_cast<GLsizei>(image.height);
                    const auto* sized =
                        host_es_major_version_ >= 3
                            ? GlesTextureFormat::find(image.internal_format)
                            : nullptr;
                    const bool typed =
                        sized && ((typed_pixels && !cpu_pixels) ||
                                     sized->external == GL_RED_INTEGER ||
                                     sized->external == GL_RG_INTEGER ||
                                     sized->external == GL_RGB_INTEGER ||
                                     sized->external == GL_RGBA_INTEGER ||
                                     sized->external == GL_DEPTH_COMPONENT ||
                                     sized->external == GL_DEPTH_STENCIL);
                    const bool srgb =
                        image.internal_format == GL_SRGB8_ALPHA8 ||
                        image.internal_format == GL_SRGB8 ||
                        image.internal_format == 0x9275 ||
                        image.internal_format == 0x9277 ||
                        image.internal_format == 0x9279;
                    const bool bgra = !typed && !layered && !srgb &&
                                      texture_format_ == GL_BGRA_EXT;
                    const auto internal = typed ? sized->internal
                                          : srgb && host_es_major_version_ >= 3
                                              ? GL_SRGB8_ALPHA8
                                          : bgra ? GL_BGRA_EXT
                                                 : GL_RGBA;
                    const auto format = typed  ? sized->external
                                        : bgra ? GL_BGRA_EXT
                                               : GL_RGBA;
                    const auto type = typed ? sized->type : GL_UNSIGNED_BYTE;
                    if (layered) {
                        if (!es3_.TexSubImage3D)
                            return false;
                        es3_.TexImage3D(target, mip,
                            static_cast<GLint>(internal), width, height,
                            static_cast<GLsizei>(depth), 0, format, type,
                            nullptr);
                    }
                    for (auto z = 0U; z < depth; ++z) {
                        const auto slice = key + z * gles_abi::cube_face_stride;
                        const auto& part = texture->levels.at(slice);
                        std::vector<std::uint32_t> scratch;
                        const auto argb = part.upload_pixels(scratch);
                        if (argb.size() != static_cast<std::size_t>(image.width) * image.height)
                            return false;
                        const auto full = HostRectangle { 0, 0, part.width, part.height };
                        const auto area = !layered && host.storage_formats[slice] == internal &&
                                (!typed || part.texels)
                            ? texture_updates.region(state.resource_owner, host.revisions[slice], part)
                            : full;
                        const auto pitch = std::size_t { part.width };
                        const auto first = static_cast<std::size_t>(area.y) * pitch +
                                           static_cast<std::size_t>(area.x);
                        std::vector<std::uint32_t> packed;
                        const void* pixels = nullptr;
                        auto input_type = type;
                        if (typed && part.texels) {
                            input_type = part.pixel_type;
                            pixels = part.texels->data();
                            if (area != full) {
                                const auto bpp = part.texels->size() / argb.size();
                                const auto row_bytes = area.width * bpp;
                                texture_rgba_.resize(area.height * row_bytes);
                                for (std::size_t row = 0; row < area.height; ++row)
                                    std::memcpy(texture_rgba_.data() + row * row_bytes,
                                        part.texels->data() + (first + row * pitch) * bpp, row_bytes);
                                pixels = texture_rgba_.data();
                            }
                        } else if (!typed) {
                            auto region = argb.subspan(first);
                            if (area.width != pitch) {
                                packed.resize(std::size_t { area.width } * area.height);
                                for (std::size_t row = 0; row < area.height; ++row)
                                    std::copy_n(region.data() + row * pitch, area.width,
                                        packed.data() + row * area.width);
                                region = packed;
                            }
                            if (bgra) {
                                pixels = region.data();
                            } else {
                                texture_rgba_.resize(std::size_t { area.width } * area.height * 4);
                                convert(region, texture_rgba_, area.width, area.height, false);
                                pixels = texture_rgba_.data();
                            }
                        }
                        if (area != full)
                            glTexSubImage2D(face, mip, area.x, area.y,
                                static_cast<GLsizei>(area.width), static_cast<GLsizei>(area.height),
                                format, input_type, pixels);
                        else if (!layered)
                            glTexImage2D(face, mip,
                                static_cast<GLint>(internal), width, height, 0,
                                format, input_type, pixels);
                        else if (pixels)
                            es3_.TexSubImage3D(target, mip, 0, 0,
                                static_cast<GLint>(z), width, height, 1, format,
                                input_type, pixels);
                        if (!drain_gl_errors())
                            return false;
                        host.storage_formats[slice] = internal;
                        host.revisions[slice] = part.revision;
                        auto& size = host.sizes[slice];
                        const auto next = part.texels
                                              ? part.texels->size()
                                              : argb.size_bytes();
                        texture_bytes_ = texture_bytes_ - size + next;
                        host.bytes = host.bytes - size + next;
                        size = next;
                    }
                }
                host.single_level0 = single;
                if (single)
                    host.single_level0_rev = texture->levels.begin()->second.revision;
                texture_parameters(unit, parameters_for(*texture), host.parameters);
            }
            for (auto stale = bound_sampler_mask_ & ~using_sampler; stale; stale &= stale - 1)
                bind_sampler(static_cast<GLuint>(std::countr_zero(stale)), 0);
            for (auto stale = bound_texture_mask_ & ~new_mask; stale; stale &= stale - 1) {
                const auto slot = static_cast<std::size_t>(std::countr_zero(stale));
                bind_texture(slot, 0);
            }
            return true;
        }

        bool bind_draw_buffers(
            DrawBuffers& outputs, const GlesProgramDraw& draw)
        {
            std::array<GLenum, gles_abi::draw_buffer_count> buffers { };
            const auto primary = draw.primary_slot;
            if (!es3_.DrawBuffers || !es3_.ReadBuffer ||
                primary >= buffers.size())
                return false;
            outputs.active = true;
            outputs.primary = primary;
            buffers[primary] = GL_COLOR_ATTACHMENT0 + primary;
            if (primary) {
                glFramebufferTexture2D(
                    GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                glFramebufferTexture2D(GL_FRAMEBUFFER, buffers[primary],
                    GL_TEXTURE_2D, outputs.target.color, 0);
                es3_.ReadBuffer(buffers[primary]);
            }
            auto count = primary + 1U;
            for (const auto& output : draw.color_outputs) {
                const auto slot = output.slot;
                if (slot <= primary || slot >= buffers.size() ||
                    buffers[slot] || !output.frame)
                    return false;
                const auto& frame = *output.frame;
                if (frame.width != outputs.target.width ||
                    frame.height != outputs.target.height ||
                    frame.pixels.size() !=
                        static_cast<std::size_t>(frame.width) * frame.height)
                    return false;
                buffers[slot] = GL_COLOR_ATTACHMENT0 + slot;
                count = std::max(count, slot + 1U);
                const auto* pixels = upload_pixels(frame.pixels, rgba_,
                    frame.width, frame.height, !output.inverted_vertical);
                auto& texture = outputs.textures[slot];
                glGenTextures(1, &texture);
                bind_texture(0, texture);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexImage2D(GL_TEXTURE_2D, 0,
                    static_cast<GLint>(texture_format_),
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), 0, texture_format_,
                    GL_UNSIGNED_BYTE, pixels);
                glFramebufferTexture2D(
                    GL_FRAMEBUFFER, buffers[slot], GL_TEXTURE_2D, texture, 0);
            }
            es3_.DrawBuffers(static_cast<GLsizei>(count), buffers.data());
            return glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                       GL_FRAMEBUFFER_COMPLETE &&
                   drain_gl_errors();
        }

        bool read_pixels(
            DisplayFrame& frame, bool inverted_vertical, bool native_argb,
            HostRectangle area = { }, bool deferred = false)
        {
            bound_framebuffer_ = 0;
            const DisplayGeometry size { frame.width, frame.height };
            frame.coverage.reset();
            const auto count = static_cast<std::size_t>(frame.width) * frame.height;
            if (frame.pixels.capacity() < count)
                frame.pixels = acquire_pixel_buffer(count);
            else
                frame.pixels.resize(count);
            if (native_argb) {
                glReadPixels(area.x, area.y, static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), GL_BGRA_EXT,
                    GL_UNSIGNED_BYTE, frame.pixels.data());
                if (!drain_gl_errors())
                    return false;
                if (deferred)
                    frame.coverage = readback::native<true>(frame.pixels, size, inverted_vertical);
                else
                    readback::native<false>(frame.pixels, size, inverted_vertical);
                return true;
            }
            rgba_.resize(frame.pixels.size() * 4U);
            glReadPixels(area.x, area.y, static_cast<GLsizei>(frame.width),
                static_cast<GLsizei>(frame.height), GL_RGBA, GL_UNSIGNED_BYTE,
                rgba_.data());
            if (!drain_gl_errors())
                return false;
            if (deferred)
                frame.coverage = readback::rgba<true>(frame.pixels, rgba_, size, inverted_vertical);
            else
                readback::rgba<false>(frame.pixels, rgba_, size, inverted_vertical);
            return true;
        }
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
                delete_texture(image->color);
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
            bind_framebuffer(target.framebuffer);
            glGenTextures(1, &fresh);
            bind_texture(0, fresh);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(texture_format_),
                static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height), 0,
                texture_format_, GL_UNSIGNED_BYTE, nullptr);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height));
            if (!drain_gl_errors()) {
                delete_texture(fresh);
                return false;
            }
            retired_.push_back(std::move(target.exported));
            target.invalidate_attachments();
            target.sample_parameters.reset();
            target.color = fresh;
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                GL_TEXTURE_2D, fresh, 0);
            return drain_gl_errors();
        }

        struct SampleBindings {
            EglProgramRenderer& renderer;
            const GlesProgramDraw& draw;
            std::size_t bound {};
            std::size_t feedback_bound {};
            bool issued {};

            void bind_texture(std::size_t index, GLuint color, const GlesSamplerState& sampler)
            {
                auto& api = renderer.sampling_;
                const auto unit = static_cast<GLuint>(index);
                renderer.bind_texture(unit, color);
                auto& object = renderer.deferred_samplers_[unit];
                if (api.samplers()) {
                    if (!object)
                        api.generate(1, &object);
                    renderer.bind_sampler(unit, object);
                    auto& previous = renderer.deferred_params_[unit];
                    if (object && previous == sampler)
                        return;
                    if (object)
                        previous = sampler;
                }
                const auto set = [&](GLenum name, GLenum value) {
                    if (api.samplers())
                        api.parameter(object, name, static_cast<GLint>(value));
                    else
                        glTexParameteri(GL_TEXTURE_2D, name, static_cast<GLint>(value));
                };
                set(GL_TEXTURE_MIN_FILTER, sampler.min_filter);
                set(GL_TEXTURE_MAG_FILTER, sampler.mag_filter);
                set(GL_TEXTURE_WRAP_S, sampler.wrap_s);
                set(GL_TEXTURE_WRAP_T, sampler.wrap_t);
            }

            bool bind()
            {
                auto& api = renderer.sampling_;
                for (const auto& sample : draw.feedback_samples) {
                    bind_texture(sample.unit, renderer.feedback_color_, sample.sampler);
                    ++feedback_bound;
                }
                for (const auto& sample : draw.deferred_samples) {
                    auto* image = dynamic_cast<Export*>(sample.texture.get());
                    if (!image || sample.unit >= draw.samplers.size())
                        return false;
                    auto& source = *image->owner;
                    if (&source != &renderer) {
                        // Fence only on actual cross-context use. Release-none
                        // contexts require an explicit flush AFTER the fence.
                        if (!renderer.group_ || renderer.group_ != source.group_ ||
                            !api.cross_context() || !source.ensure_current())
                            return false;
                        auto ready = api.fence(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                        glFlush();
                        if (!renderer.ensure_current()) {
                            // The producer created this fence and may still own the context.
                            if (ready && eglGetCurrentContext() == source.context_)
                                api.release(ready);
                            return false;
                        }
                        if (!ready)
                            return false;
                        api.wait(ready, 0, GL_TIMEOUT_IGNORED);
                        api.release(ready);
                    }
                    bind_texture(sample.unit, image->color, sample.sampler);
                    ++bound;
                }
                return true;
            }

            bool finish()
            {
                if (!bound && !feedback_bound)
                    return true;
                if (!renderer.ensure_current())
                    return false;
                auto& api = renderer.sampling_;
                bool ok = true;
                bool flush = false;
                while (feedback_bound) {
                    const auto unit = static_cast<GLuint>(draw.feedback_samples[--feedback_bound].unit);
                    if (api.samplers())
                        renderer.bind_sampler(unit, 0);
                    renderer.bind_texture(unit, 0);
                }
                while (bound) {
                    const auto& sample = draw.deferred_samples[--bound];
                    auto& image = static_cast<Export&>(*sample.texture);
                    const auto unit = static_cast<GLuint>(sample.unit);
                    if (api.samplers()) {
                        renderer.bind_sampler(unit, 0);
                    } else {
                        renderer.activate_texture(unit);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                    }
                    renderer.bind_texture(unit, 0);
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

        static constexpr std::size_t maximum_targets = 24U;
#if defined(__ANDROID__)
        static constexpr std::size_t texture_budget = 32U * 1024U * 1024U;
#else
        static constexpr std::size_t texture_budget = 64U * 1024U * 1024U;
#endif
        std::size_t texture_bytes_ { };
        void trim_caches(GlesRenderTargetKey drawing)
        {
            while (targets_.size() > maximum_targets) {
                auto oldest = targets_.end();
                for (auto entry = targets_.begin(); entry != targets_.end(); ++entry) {
                    // A private pass can run between two draws to the pending
                    // IOSurface. Neither attachment is evictable during that pass.
                    if (entry->second.dirty || entry->second.failed_sequence || entry->first == drawing ||
                        (deferred_cpu_ && deferred_cpu_->target == entry->first))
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
            while (texture_bytes_ > texture_budget) {
                const auto oldest = std::min_element(textures_.begin(),
                    textures_.end(), [](const auto& a, const auto& b) {
                        return a.second.last_used == b.second.last_used ? a.first < b.first
                            : a.second.last_used < b.second.last_used;
                    });
#if defined(__ANDROID__)
                CpuSample* sample = nullptr;
                for (auto& item : cpu_samples_)
                    if (item.object && (!sample || item.last_used < sample->last_used))
                        sample = &item;
                if (sample && (oldest == textures_.end() || sample->last_used < oldest->second.last_used)) {
                    if (sample->bytes == texture_bytes_)
                        break;
                    release_cpu_sample(*sample);
                    continue;
                }
#endif
                if (oldest == textures_.end() || oldest->second.bytes == texture_bytes_)
                    break;
                texture_bytes_ -= oldest->second.bytes;
                delete_texture(oldest->second.object);
                auto& slot = texture_slots_[oldest->first % texture_slots_.size()];
                if (slot == &*oldest)
                    slot = nullptr;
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
            target.invalidate_attachments();
            target.sample_parameters.reset();
            release_flip(target.flipped);
            gl_error_clean_ = false;
            if (target.exported) {
                wait_reader(*target.exported);
                if (target.exported.use_count() > 1) {
                    retired_.push_back(std::move(target.exported));
                    target.color = 0;
                }
                target.exported.reset();
            }
            if (target.fetch[0])
                glDeleteTextures(1, target.fetch.data());
            target.fetch = {};
            if (target.framebuffer)
                delete_framebuffer(target.framebuffer);
            if (target.shared_target && target.shared_target->cached_texture())
                target.color = 0;
            target.shared_target.reset();
            if (target.color)
                delete_texture(target.color);
            if (target.depth)
                glDeleteRenderbuffers(1, &target.depth);
        }
        void erase_bound(std::uint32_t name)
        {
            const auto found = programs_.find(name);
            if (found != programs_.end()) {
                if (raster_.program == found->second.object)
                    raster_.program.reset();
                glDeleteProgram(found->second.object);
                auto& slot = program_slots_[name % program_slots_.size()];
                if (slot == &*found)
                    slot = nullptr;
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
        static void convert_row(const std::uint32_t* row, std::uint8_t* output, std::uint32_t width)
        {
            std::size_t x = 0;
#if defined(__ANDROID__) && defined(__aarch64__)
            // Little-endian ARGB words are BGRA bytes. Swap red and blue
            // in registers, including on vertically reversed AHB uploads.
            static constexpr std::uint8_t order[] { 2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15 };
            const auto shuffle = vld1q_u8(order);
            for (; x + 4 <= width; x += 4)
                vst1q_u8(output + 4 * x, vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(row + x)), shuffle));
#endif
            for (; x < width; ++x) {
                const auto pixel = row[x];
                output[4 * x] = static_cast<std::uint8_t>(pixel >> 16U);
                output[4 * x + 1U] = static_cast<std::uint8_t>(pixel >> 8U);
                output[4 * x + 2U] = static_cast<std::uint8_t>(pixel);
                output[4 * x + 3U] = static_cast<std::uint8_t>(pixel >> 24U);
            }
        }
        static void convert(std::span<const std::uint32_t> pixels,
            std::vector<std::uint8_t>& output, std::uint32_t width,
            std::uint32_t height, bool flip)
        {
            for (std::uint32_t y = 0; y < height; ++y) {
                const auto row = flip ? height - 1U - y : y;
                convert_row(pixels.data() + std::size_t { row } * width,
                    output.data() + std::size_t { y } * width * 4, width);
            }
        }
        void upload_uniforms(Program& program, const GlesProgramState::Uniforms& uniforms)
        {
            if (program.uploaded_uniforms_revision &&
                program.uploaded_uniforms_revision == uniforms.revision())
                return;
            if (program.locations.empty())
                program.locations.reserve(std::min<std::size_t>(uniforms.size(), 256));
            bool rectangle_changed = !program.uploaded_uniforms_revision;
            for (const auto& [location, uniform] : uniforms) {
                CachedUniform* cached = nullptr;
                if (location >= 0 && location < 256) {
                    const auto slot = static_cast<std::size_t>(location);
                    if (program.locations.size() <= slot)
                        program.locations.resize(slot + 1);
                    cached = &program.locations[slot];
                } else {
                    cached = &program.sparse_locations[location];
                }
                if (cached->valid && cached->name == uniform.name) {
                    if (cached->uploaded_revision != uniform.revision) {
                        if (cached->changed(uniform)) {
                            upload_uniform(cached->host, uniform);
                            rectangle_changed |= cached->host.type == 0x8b63U;
                        }
                        cached->uploaded_revision = uniform.revision;
                    }
                    continue;
                }
                const auto active = program.uniforms.find(uniform.name);
                if (active == program.uniforms.end())
                    continue;
                upload_uniform(active->second, uniform);
                *cached = { uniform.name, active->second, true, uniform.revision };
                static_cast<void>(cached->changed(uniform));
                rectangle_changed = true;
            }
            program.uploaded_uniforms_revision = uniforms.revision();
            if (!rectangle_changed)
                return;
            for (auto& rect : program.rectangles) {
                rect.unit = 0;
                for (const auto& [location, uniform] : uniforms) {
                    if (uniform.name == rect.name && rect.index < uniform.integers.size()) {
                        rect.unit = static_cast<std::size_t>(uniform.integers[rect.index]);
                        break;
                    }
                }
            }
        }

        static void upload_legacy_uniform(
            const Uniform& active, const GlesProgramState::UniformValue& value)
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
        void upload_uniform(
            const Uniform& active, const GlesProgramState::UniformValue& value)
        {
            if (!value.type)
                return upload_legacy_uniform(active, value);
            const auto count = static_cast<GLsizei>(value.count);
            const auto location = active.location;
            const auto* data = value.values.data();
            const auto* integers = value.integers.data();
            if (value.sampler) {
                glUniform1iv(location, count, integers);
                return;
            }
            const auto* words = value.unsigned_values.data();
            switch (active.type) {
            case GL_UNSIGNED_INT:
                if (es3_.Uniform1uiv)
                    es3_.Uniform1uiv(location, count, words);
                break;
            case GL_UNSIGNED_INT_VEC2:
                if (es3_.Uniform2uiv)
                    es3_.Uniform2uiv(location, count, words);
                break;
            case GL_UNSIGNED_INT_VEC3:
                if (es3_.Uniform3uiv)
                    es3_.Uniform3uiv(location, count, words);
                break;
            case GL_UNSIGNED_INT_VEC4:
                if (es3_.Uniform4uiv)
                    es3_.Uniform4uiv(location, count, words);
                break;
            case GL_FLOAT_MAT2x3:
                if (es3_.UniformMatrix2x3fv)
                    es3_.UniformMatrix2x3fv(location, count, GL_FALSE, data);
                break;
            case GL_FLOAT_MAT3x2:
                if (es3_.UniformMatrix3x2fv)
                    es3_.UniformMatrix3x2fv(location, count, GL_FALSE, data);
                break;
            case GL_FLOAT_MAT2x4:
                if (es3_.UniformMatrix2x4fv)
                    es3_.UniformMatrix2x4fv(location, count, GL_FALSE, data);
                break;
            case GL_FLOAT_MAT4x2:
                if (es3_.UniformMatrix4x2fv)
                    es3_.UniformMatrix4x2fv(location, count, GL_FALSE, data);
                break;
            case GL_FLOAT_MAT3x4:
                if (es3_.UniformMatrix3x4fv)
                    es3_.UniformMatrix3x4fv(location, count, GL_FALSE, data);
                break;
            case GL_FLOAT_MAT4x3:
                if (es3_.UniformMatrix4x3fv)
                    es3_.UniformMatrix4x3fv(location, count, GL_FALSE, data);
                break;

            case GL_INT:
            case GL_BOOL:
                glUniform1iv(location, count, integers);
                break;
            case GL_INT_VEC2:
            case GL_BOOL_VEC2:
                glUniform2iv(location, count, integers);
                break;
            case GL_INT_VEC3:
            case GL_BOOL_VEC3:
                glUniform3iv(location, count, integers);
                break;
            case GL_INT_VEC4:
            case GL_BOOL_VEC4:
                glUniform4iv(location, count, integers);
                break;
            case GL_FLOAT:
                glUniform1fv(location, count, data);
                break;
            case GL_FLOAT_VEC2:
                glUniform2fv(location, count, data);
                break;
            case GL_FLOAT_VEC3:
                glUniform3fv(location, count, data);
                break;
            case GL_FLOAT_VEC4:
                glUniform4fv(location, count, data);
                break;
            case GL_FLOAT_MAT2:
                glUniformMatrix2fv(location, count, GL_FALSE, data);
                break;
            case GL_FLOAT_MAT3:
                glUniformMatrix3fv(location, count, GL_FALSE, data);
                break;
            case GL_FLOAT_MAT4:
                glUniformMatrix4fv(location, count, GL_FALSE, data);
                break;
            default:
                break;
            }
        }
#if defined(__ANDROID__)
        struct DiscardHint {
            GlesRenderTargetKey key;
            std::uint32_t width {}, height {};
        };
        std::array<DiscardHint, 3> private_spares_ {};
        std::size_t private_cursor_ {};
        std::array<DiscardHint, 8> discarded_ {};
        std::size_t discard_cursor_ {};
        EglAndroidProgramTarget::Samples pending_samples_;
#endif
        std::shared_ptr<ShareGroup> group_;
        SamplingApi sampling_;
        GLuint feedback_color_ {};
        GLsizei feedback_width_ {}, feedback_height_ {};
        // Deferred leases set only ES2 filter/wrap fields. Keep ES3 compare,
        // LOD and anisotropy state on separate guest sampler objects.
        std::array<GLuint, gles_abi::programmable_texture_unit_count> deferred_samplers_ {};
        std::array<std::optional<GlesSamplerState>, gles_abi::programmable_texture_unit_count>
            deferred_params_ {};
        std::vector<std::shared_ptr<Export>> retired_;
        std::shared_ptr<EglDisplayOwner> display_owner_;
        EGLDisplay display_ { EGL_NO_DISPLAY };
        EGLContext context_ { EGL_NO_CONTEXT };
        EGLSurface surface_ { EGL_NO_SURFACE };
        GLuint attribute_buffer_ { };
        GLuint index_buffer_ {}, fetch_buffer_ {};
        GLuint flip_read_framebuffer_ { };
        std::array<GLuint, gles_abi::programmable_texture_unit_count> samplers_ { };
        std::array<GLuint, gles_abi::uniform_bindings> uniform_buffers_ { };
        GLenum texture_format_ { GL_RGBA };
        Es3Functions es3_;
        static_assert(gles_abi::maximum_vertex_attributes <= 32);
        std::uint32_t enabled_arrays_ {}, unknown_arrays_ {};
        GLuint attribute_count_ { };
        int host_es_major_version_ { 2 };
        bool anisotropy_ { };
        bool native_framebuffer_fetch_ {}, uint_indices_ {};
        GLint fetch_texture_unit_ { -1 };
        std::string name_, binary_driver_;
        bool compiler_available_ {};
        mutable std::mutex mutex_;
        std::unordered_map<std::uint32_t, Program> programs_;
        // unordered_map rehash preserves node addresses. Invalidate the
        // matching slot before erase_bound (including relink) or eviction.
        std::array<decltype(programs_)::value_type*, 16> program_slots_ {};
        std::optional<DeferredCpuBatch> deferred_cpu_;
        std::array<GLint, 2> viewport_limit_ { };
        std::unordered_map<std::uint32_t, Texture> textures_;
        std::array<decltype(textures_)::value_type*, 32> texture_slots_ {};
        struct TargetHash {
            std::size_t operator()(const GlesRenderTargetKey& key) const noexcept
            {
                return std::hash<std::uint64_t> {}(key.surface ^ std::rotl(key.owner, 23));
            }
        };
        std::unordered_map<GlesRenderTargetKey, Target, TargetHash> targets_;
        GlesProgramTarget::Api native_program_target_ {
            GlesProgramTarget::Api::None
        };
        GlesProgramTarget::DeviceIdentity program_device_ { };
        bool dedicated_thread_ { };
        bool flush_on_release_ { true };
        std::uint32_t draws_since_flush_ { };
        std::vector<std::uint8_t> rgba_, texture_rgba_;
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
