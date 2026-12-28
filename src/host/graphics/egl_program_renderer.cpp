// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "egl_program_renderer.hpp"
#include "readback_pixels.hpp"
#include "egl_framebuffer_fetch.hpp"
#include "egl_program_target.hpp"
#if defined(__linux__) && !defined(__ANDROID__)
#include "egl_fd_program_target.hpp"
#endif
#include "graphics/display.hpp"
#include "graphics/gles_clip_position.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/gles_texture_formats.hpp"
#if defined(__ANDROID__)
#include "egl_android_program_target.hpp"
#endif

#include "graphics/gles_vertex_format.hpp"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <bit>
#include <bitset>
#include <tuple>
#include <unordered_map>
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
        PFNGLGENSAMPLERSPROC GenSamplers { };
        PFNGLDELETESAMPLERSPROC DeleteSamplers { };
        PFNGLBINDSAMPLERPROC BindSampler { };
        PFNGLSAMPLERPARAMETERIPROC SamplerParameteri { };
        PFNGLSAMPLERPARAMETERFPROC SamplerParameterf { };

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
#if defined(__linux__) && !defined(__ANDROID__)
        , public GlesPrivateTargetReuse
#endif
    {
        static constexpr auto units = gles_abi::programmable_texture_unit_count;
        GLenum active_texture_unit_ { GL_TEXTURE0 };
        std::array<GLuint, 4 * units> bound_textures_ {};
        std::bitset<4 * units> known_bindings_ {};
        std::array<std::uint32_t, 4> bound_texture_mask_ {}, known_texture_mask_ {};
        GLuint current_program_ {};
        GLuint bound_framebuffer_ {}, bound_array_buffer_ {}, bound_element_buffer_ {};
        bool error_clean_ {}, raster_state_valid_ {};

        struct Stream {
            std::size_t cursor {}, capacity {};
        } vertices_, elements_;

        std::size_t stream(GLenum target, GLuint buffer, Stream& ring,
            std::size_t capacity, std::span<const std::byte> bytes)
        {
            auto& bound = target == GL_ARRAY_BUFFER ? bound_array_buffer_ : bound_element_buffer_;
            if (bound != buffer) {
                glBindBuffer(target, buffer);
                bound = buffer;
            }
            if (bytes.size() > capacity) {
                ring = {};
                glBufferData(target, static_cast<GLsizeiptr>(bytes.size()), bytes.data(), GL_STREAM_DRAW);
                return 0;
            }
            if (ring.cursor + bytes.size() > ring.capacity || !ring.capacity) {
                glBufferData(target, static_cast<GLsizeiptr>(capacity), nullptr, GL_STREAM_DRAW);
                ring = { 0, capacity };
            }
            const auto start = ring.cursor;
            if (!bytes.empty())
                glBufferSubData(target, static_cast<GLintptr>(start),
                    static_cast<GLsizeiptr>(bytes.size()), bytes.data());
            ring.cursor += (bytes.size() + 15U) & ~std::size_t { 15 };
            return start;
        }

        void bind_framebuffer(GLuint framebuffer)
        {
            if (!framebuffer || bound_framebuffer_ != framebuffer) {
                glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
                bound_framebuffer_ = framebuffer;
            }
        }

        void invalidate_draw_state()
        {
            error_clean_ = raster_state_valid_ = false;
            bound_framebuffer_ = bound_array_buffer_ = bound_element_buffer_ = 0;
        }

        void invalidate_texture_bindings()
        {
            active_texture_unit_ = 0;
            known_bindings_.reset();
            bound_textures_.fill(0);
            bound_texture_mask_.fill(0);
            known_texture_mask_.fill(0);
        }
        // Cross-context sampling can leave the producer current on failure.
        // Only the outer Binding owns release, including after a cleanup retry.
        [[nodiscard]] bool ensure_current() noexcept
        {
            if (eglGetCurrentContext() == context_)
                return true;
            invalidate_draw_state();
            invalidate_texture_bindings();
            current_program_ = 0;
            if (eglMakeCurrent(display_, surface_, surface_, context_) == EGL_TRUE &&
                eglGetCurrentContext() == context_)
                return true;
            vertices_ = elements_ = {};
            for (auto& [key, target] : targets_)
                target.fbo_complete = false;
            return false;
        }
        void set_active_texture(GLenum unit)
        {
            if (unit != active_texture_unit_) {
                glActiveTexture(unit);
                active_texture_unit_ = unit;
            }
        }
        void bind_texture(GLenum target, GLuint object)
        {
            if (!active_texture_unit_)
                set_active_texture(GL_TEXTURE0);
            const auto bank = target == GL_TEXTURE_2D ? 0U : target == GL_TEXTURE_CUBE_MAP ? 1U
                : target == GL_TEXTURE_3D ? 2U : 3U;
            const auto slot = bank * units + (active_texture_unit_ - GL_TEXTURE0);
            if (!known_bindings_[slot] || bound_textures_[slot] != object) {
                glBindTexture(target, object);
                bound_textures_[slot] = object;
                known_bindings_.set(slot);
                const auto bit = 1U << (slot % units);
                known_texture_mask_[bank] |= bit;
                if (object)
                    bound_texture_mask_[bank] |= bit;
                else
                    bound_texture_mask_[bank] &= ~bit;
            }
        }
        void forget_texture(GLuint object)
        {
            for (std::size_t slot = 0; slot < bound_textures_.size(); ++slot) {
                if (bound_textures_[slot] == object) {
                    bound_textures_[slot] = 0;
                    bound_texture_mask_[slot / units] &= ~(1U << (slot % units));
                }
            }
        }
        void delete_texture(GLuint object)
        {
            if (object) {
                glDeleteTextures(1, &object);
                forget_texture(object);
            }
        }
        void use_program(GLuint program)
        {
            if (current_program_ != program) {
                glUseProgram(program);
                current_program_ = program;
            }
        }
        void delete_program(GLuint program)
        {
            if (current_program_ == program)
                current_program_ = 0; // Deleted active programs live until the next use.
            glDeleteProgram(program);
        }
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
        struct Program {
            GLuint object { };
            std::unordered_map<std::string, Uniform, UniformHash, std::equal_to<>> uniforms;
            // Reflection is immutable until relink replaces the whole Program.
            using Entry = decltype(uniforms)::value_type;
            std::vector<const Entry*> locations;
            const Uniform* resolve(std::int32_t location, std::string_view name)
            {
                const auto index = static_cast<std::size_t>(location);
                if (index < locations.size()) {
                    const auto* hit = locations[index];
                    if (hit && hit->first == name)
                        return &hit->second;
                }
                const auto it = uniforms.find(name);
                if (it == uniforms.end())
                    return nullptr;
                if (index < 256) {
                    if (index >= locations.size())
                        locations.resize(index + 1);
                    locations[index] = &*it;
                }
                return &it->second;
            }
            GLint fetch_sampler { -1 }, fetch_inverse_size { -1 };
            std::optional<ClipPosition> clip_position;
            bool deferred_cpu_compatible { };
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
        struct Target {
            std::uint64_t failed_sequence {};
            std::shared_ptr<Export> exported;
            GLuint framebuffer { }, color { }, depth { };
            std::uint32_t width { }, height { };
            bool fbo_complete {}, stencil {};
            std::weak_ptr<const void> stencil_identity, depth_identity;
            std::uint64_t stencil_generation { };
            std::uint64_t depth_generation {
                std::numeric_limits<std::uint64_t>::max()
            };
            std::uint64_t last_used { };
            std::uint64_t cpu_frame_sequence { };
            std::optional<std::array<std::int32_t, 4>> color_write_bounds;
            bool inverted_vertical { };
            bool native_argb_readback { };
            bool published { };
            EglFramebufferFetch fetch;
            std::unique_ptr<EglProgramTarget> shared_target;
        };
        // Indexed bindings survive both glUseProgram and framebuffer changes.
        // Unwind even partially installed draws before releasing the context.
        struct DrawBindings {
            EglProgramRenderer& renderer;
            const Es3Functions& api;
            const GlesProgramDraw& draw;
            GLuint attribute_count;
            Target& target;
            bool complete {}, has_samplers {};
#if defined(__ANDROID__)
            std::array<GLuint, gles_abi::programmable_texture_unit_count> imports { };
#endif

            ~DrawBindings()
            {
                const bool current = renderer.ensure_current();
                if (!complete || !current) {
                    target.fbo_complete = false;
                    renderer.invalidate_draw_state();
                    renderer.vertices_ = renderer.elements_ = {};
                    renderer.invalidate_texture_bindings();
                    renderer.current_program_ = 0;
                    // A failed upload or parameter change may have left the
                    // previous storage in place. Retry all touched levels.
                    for (auto& [name, texture] : renderer.textures_) {
                        if (texture.last_used != renderer.use_sequence_)
                            continue;
                        texture.parameters.reset();
                        texture.level0_revision.reset();
                        for (auto& [key, level] : texture.levels)
                            level.revision.reset();
                    }
                }
                if (!current)
                    return;
#if defined(__ANDROID__)
                for (const auto texture : imports)
                    if (texture)
                        renderer.delete_texture(texture);
#endif
                if (has_samplers && api.BindSampler)
                    for (GLuint i = 0; i < draw.samplers.size(); ++i)
                        if (draw.samplers[i])
                            api.BindSampler(i, 0);
                if (api.BindBufferBase)
                    for (const auto& block : draw.uniform_buffers)
                        if (block.binding < gles_abi::uniform_bindings)
                            api.BindBufferBase(GL_UNIFORM_BUFFER, block.binding, 0);
                if (api.VertexAttribDivisor)
                    for (const auto& attribute : draw.attributes)
                        if (attribute.divisor && attribute.location < attribute_count) {
                            api.VertexAttribDivisor(attribute.location, 0);
                            renderer.error_clean_ = false;
                        }
                if (has_samplers || !draw.uniform_buffers.empty())
                    renderer.error_clean_ = false;
                renderer.set_active_texture(GL_TEXTURE0);
                if (!complete)
                    glBindFramebuffer(GL_FRAMEBUFFER, 0);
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
                renderer.bind_framebuffer(target.framebuffer);
                renderer.bound_framebuffer_ = 0;
                renderer.error_clean_ = renderer.raster_state_valid_ = target.fbo_complete = false;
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
            struct Level {
                std::optional<std::uint64_t> revision;
                std::size_t bytes { };
            };
            GLuint object { };
            std::map<std::uint32_t, Level> levels;
            std::optional<std::uint64_t> level0_revision;
            std::optional<GlesResourceStore::TextureParameters> parameters;
            std::size_t bytes { };
            std::uint64_t last_used { };
        };
        class Binding {
        public:
            explicit Binding(EglProgramRenderer& renderer)
                : renderer_ { renderer }
            {
                already_current = eglGetCurrentContext() == renderer_.context_;
                renderer_.error_clean_ = false;
                valid_ = already_current || renderer_.ensure_current();
            }
            ~Binding()
            {
                if (valid_ && !renderer_.dedicated_thread_ && eglGetCurrentContext() == renderer_.context_)
                    eglMakeCurrent(renderer_.display_, EGL_NO_SURFACE,
                        EGL_NO_SURFACE, EGL_NO_CONTEXT);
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
                for (const auto& [key, program] : programs_) {
                    static_cast<void>(key);
                    delete_program(program.object);
                }
                for (const auto& [key, texture] : textures_) {
                    static_cast<void>(key);
                    delete_texture(texture.object);
                }
                for (auto& [key, target] : targets_) {
                    static_cast<void>(key);
                    destroy(target);
                }
                collect_exports();
                if (sampling_.samplers())
                    sampling_.destroy(static_cast<GLsizei>(deferred_samplers_.size()),
                        deferred_samplers_.data());
                if (es3_.DeleteSamplers)
                    es3_.DeleteSamplers(static_cast<GLsizei>(samplers_.size()),
                        samplers_.data());
                glDeleteBuffers(static_cast<GLsizei>(uniform_buffers_.size()),
                    uniform_buffers_.data());
                glDeleteBuffers(1, &attribute_buffer_);
                glDeleteBuffers(1, &index_buffer_);
                glDeleteBuffers(1, &fetch_buffer_);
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
                error_clean_ = false;
                return std::nullopt;
            }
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
                delete_program(program.object);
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
            result.deferred_cpu_compatible = program.deferred_cpu_compatible;
            if (host_es_major_version_ >= 3)
                reflect_es3(program.object, fragment, result);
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
        bool supports_feedback_samples(bool multiple) const noexcept override
        {
            return !multiple || sampling_.samplers();
        }

        bool flush_commands() override
        {
            Binding binding { *this };
            if (!binding)
                return false;
            // glFlush() has no defined GLES error conditions; avoid a per-flush
            // glGetError() driver sync on the dedicated render thread.
            glFlush();
            draws_since_flush_ = 0;
            return true;
        }

        bool finish_commands() override
        {
            // lease_texture can run on the session thread. Do not hold the
            // metadata lock during a device wait on the dedicated FIFO.
            Binding binding { *this };
            if (!binding)
                return false;
            glFinish();
            draws_since_flush_ = 0;
            return glGetError() == GL_NO_ERROR;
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
            // Independent private passes do not consume or replace the
            // pending CPU batch. Only its own key requires deferred ordering.
            // Preflight can fail before DrawBindings owns the GL unwind.
            struct Preflight {
                EglProgramRenderer& renderer;
                bool pending { true };
                ~Preflight()
                {
                    if (pending)
                        renderer.invalidate_draw_state();
                }
            } preflight { *this };
            const bool was_clean = std::exchange(error_clean_, false);
            const bool dependent = deferred && previous_sequence && deferred_cpu_ &&
                deferred_cpu_->target == key;
            const auto existing = targets_.find(key);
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
            Binding binding { *this };
            if (!binding)
                return fail_dependent();
            collect_exports();
            const auto program = programs_.find(draw.program);
            const bool is_clear = deferred && draw.clear_argb.has_value();
            const bool full_clear = is_clear && !state.scissor_enabled &&
                std::ranges::all_of(state.color_mask, [](bool bit) { return bit; });
            if ((!is_clear && (program == programs_.end() || !draw.state)) ||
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
            if (!full_clear && frame.pixels.empty() && !input && !targets_.contains(key))
                return false;
            auto& target = existing == targets_.end() ? targets_[key] : existing->second;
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
                while (glGetError() != GL_NO_ERROR) { }
            }
            DrawBindings bindings { *this, es3_, draw, attribute_count_, target };
            preflight.pending = false;
            if (target.exported && !prepare_write(target))
                return false;
            const bool replaced =
                target.width != frame.width || target.height != frame.height ||
                target.stencil != draw.stencil_attachment;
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
#if defined(__ANDROID__)
            const auto initial_color = input
                ? static_cast<AndroidProgramTarget&>(*input).initial_color() : std::nullopt;
#endif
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
                bind_texture(GL_TEXTURE_2D, target.color);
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
                target.stencil = draw.stencil_attachment;
                glRenderbufferStorage(GL_RENDERBUFFER,
                    target.stencil ? GL_DEPTH24_STENCIL8_OES
                                   : GL_DEPTH_COMPONENT16,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height));
                bind_framebuffer(target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                    GL_RENDERBUFFER, target.depth);
                if (target.stencil)
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER,
                        GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, target.depth);
            }
            const auto replace_color = [&] {
                delete_texture(target.color);
                glGenTextures(1, &target.color);
                set_active_texture(GL_TEXTURE0);
                bind_texture(GL_TEXTURE_2D, target.color);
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
            target.published = false;
            // Both FD and Android imports install storage on the currently
            // bound 2D name. Neither changes the active unit or the binding.
            if (captured) {
                target.fbo_complete = false;
                set_active_texture(GL_TEXTURE0);
                bind_texture(GL_TEXTURE_2D, target.color);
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
            } else if ((full_clear || !frame.pixels.empty()) &&
                       (target.shared_target || restore_storage)) {
                target.fbo_complete = false;
                const bool immutable =
                    target.shared_target && target.shared_target->immutable_storage();
                target.shared_target.reset();
                set_active_texture(GL_TEXTURE0);
                bind_texture(GL_TEXTURE_2D, target.color);
                if (immutable)
                    replace_color();
                glTexImage2D(GL_TEXTURE_2D, 0,
                    static_cast<GLint>(texture_format_),
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), 0, texture_format_,
                    GL_UNSIGNED_BYTE, nullptr);
            }
            bind_framebuffer(target.framebuffer);
            if (!target.fbo_complete) {
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    return false;
                target.fbo_complete = true;
            }
#if defined(__ANDROID__)
            if (initial_color) {
                const auto component = [&](unsigned shift) {
                    return static_cast<float>((*initial_color >> shift) & 255U) / 255.0F;
                };
                raster_state_valid_ = false;
                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glClearColor(component(16), component(8), component(0), component(24));
                glClear(GL_COLOR_BUFFER_BIT);
            }
#endif
            if (!target.shared_target && (replaced || captured || restore_storage)) {
                GLint read_format { }, read_type { };
                glGetIntegerv(
                    GL_IMPLEMENTATION_COLOR_READ_FORMAT, &read_format);
                glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &read_type);
                target.native_argb_readback =
                    std::endian::native == std::endian::little &&
                    read_format == GL_BGRA_EXT && read_type == GL_UNSIGNED_BYTE;
            }
            const auto complete = [&] {
                error_clean_ = true;
                // Drivers without release control previously submitted every
                // call. Keep their GPU fed without detaching the worker context.
                if (dedicated_thread_ && flush_on_release_ &&
                    ++draws_since_flush_ == maximum_draws_per_submission) {
                    glFlush();
                    error_clean_ = false;
                    draws_since_flush_ = 0;
                }
                target.cpu_frame_sequence = sequence;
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
                bindings.complete = true;
            };
            if (!full_clear && !resident && !frame.pixels.empty()) {
                const auto* pixels =
                    upload_pixels(frame.pixels, rgba_, frame.width,
                        frame.height, !state.render_target_inverted_vertical);
                set_active_texture(GL_TEXTURE0);
                bind_texture(GL_TEXTURE_2D, target.color);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), texture_format_,
                    GL_UNSIGNED_BYTE, pixels);
            }
            // The current FBO now contains the exact predecessor, including
            // imported targets and full CPU uploads. Copying ignores raster
            // scissor, viewport and color masks. All units share this snapshot.
            if (!draw.feedback_samples.empty()) {
                set_active_texture(GL_TEXTURE0);
                if (!feedback_color_)
                    glGenTextures(1, &feedback_color_);
                bind_texture(GL_TEXTURE_2D, feedback_color_);
                const auto width = static_cast<GLsizei>(frame.width);
                const auto height = static_cast<GLsizei>(frame.height);
                if (feedback_width_ != width || feedback_height_ != height) {
                    feedback_width_ = 0;
                    feedback_height_ = 0;
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                        GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                    if (glGetError() != GL_NO_ERROR) {
                        bind_texture(GL_TEXTURE_2D, 0);
                        return false;
                    }
                    feedback_width_ = width;
                    feedback_height_ = height;
                }
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height);
                bind_texture(GL_TEXTURE_2D, 0);
                if (glGetError() != GL_NO_ERROR)
                    return false;
            }
            if (is_clear) {
                raster_state_valid_ = false;
                const auto argb = *draw.clear_argb;
                const auto channel = [argb](unsigned shift) {
                    return static_cast<float>((argb >> shift) & 255U) / 255.0F;
                };
                glDisable(GL_DITHER);
                set_enabled(GL_SCISSOR_TEST, state.scissor_enabled);
                if (state.scissor_enabled) {
                    const auto& box = state.scissor_box;
                    glScissor(box[0], box[1], box[2], box[3]);
                }
                const auto& mask = state.color_mask;
                glColorMask(mask[0], mask[1], mask[2], mask[3]);
                glClearColor(channel(16), channel(8), channel(0), channel(24));
                glClear(GL_COLOR_BUFFER_BIT);
                if (glGetError() != GL_NO_ERROR)
                    return false;
                complete();
                return true;
            }
            DrawBuffers outputs { *this, es3_, target };
            if (draw.primary_slot || !draw.color_outputs.empty()) {
                if (!bind_draw_buffers(outputs, draw))
                    return false;
            }
            use_program(program->second.object);
            auto& r = raster_;
            capability(GL_DITHER, r.dither, draw.dither_enabled);
            if (changed_state(r.viewport, { state.viewport_x, state.viewport_y,
                    static_cast<GLsizei>(state.viewport_width), static_cast<GLsizei>(state.viewport_height) }))
                glViewport(r.viewport[0], r.viewport[1], r.viewport[2], r.viewport[3]);
            capability(GL_SCISSOR_TEST, r.scissor_test, state.scissor_enabled);
            if (changed_state(r.scissor, state.scissor_box))
                glScissor(r.scissor[0], r.scissor[1], r.scissor[2], r.scissor[3]);
            if (changed_state(r.line_width, state.line_width))
                glLineWidth(state.line_width);
            const auto& color = state.blend_color;
            if (changed_state(r.blend_color, color))
                glBlendColor(color[0], color[1], color[2], color[3]);
            capability(GL_BLEND, r.blend, state.blend_enabled);
            const auto alpha = state.blend_alpha.value_or(
                std::array { state.blend_source, state.blend_destination });
            if (changed_state(r.blend_func, { state.blend_source, state.blend_destination,
                    alpha[0], alpha[1] }))
                glBlendFuncSeparate(state.blend_source, state.blend_destination, alpha[0], alpha[1]);
            capability(GL_POLYGON_OFFSET_FILL, r.offset_fill,
                state.polygon_factor != 0 || state.polygon_units != 0);
            if (changed_state(r.polygon_offset, { state.polygon_factor, state.polygon_units }))
                glPolygonOffset(state.polygon_factor, state.polygon_units);
            const auto clear_box = [&](const auto& box) {
                set_enabled(GL_SCISSOR_TEST, box.has_value());
                if (box)
                    glScissor((*box)[0], (*box)[1], (*box)[2], (*box)[3]);
            };
            const auto restore_scissor = [&] {
                set_enabled(GL_SCISSOR_TEST, state.scissor_enabled);
                glScissor(state.scissor_box[0], state.scissor_box[1],
                    state.scissor_box[2], state.scissor_box[3]);
            };
            if (target.stencil &&
                (target.stencil_identity.lock() != draw.stencil_identity ||
                    target.stencil_generation != draw.stencil_generation)) {
                const bool changed =
                    target.stencil_identity.lock() != draw.stencil_identity;
                target.stencil_identity = draw.stencil_identity;
                if (changed) {
                    glDisable(GL_SCISSOR_TEST);
                    glStencilMask(0xffU);
                    glClearStencil(0);
                    glClear(GL_STENCIL_BUFFER_BIT);
                    target.stencil_generation = 0;
                }
                if (draw.stencil_clears) {
                    for (const auto& clear : *draw.stencil_clears) {
                        if (clear.generation <= target.stencil_generation)
                            continue;
                        clear_box(clear.scissor);
                        glStencilMask(clear.mask);
                        glClearStencil(static_cast<GLint>(clear.value));
                        glClear(GL_STENCIL_BUFFER_BIT);
                    }
                } else {
                    clear_box(draw.stencil_clear_scissor);
                    glStencilMask(draw.stencil_clear_mask);
                    glClearStencil(static_cast<GLint>(draw.stencil_clear));
                    glClear(GL_STENCIL_BUFFER_BIT);
                }
                // glStencilMask changed both faces. Force their restoration.
                raster_state_valid_ = false;
                target.stencil_generation = draw.stencil_generation;
                restore_scissor();
            }
            capability(GL_STENCIL_TEST, r.stencil_test, state.stencil_test && target.stencil);
            const auto stencil = [&](GLenum face, auto& cached, GLenum func, GLint ref, GLuint mask,
                                     GLenum fail, GLenum zfail, GLenum zpass, GLuint write_mask) {
                if (changed_state(cached.func, { func, ref, mask }))
                    glStencilFuncSeparate(face, func, ref, mask);
                if (changed_state(cached.op, { fail, zfail, zpass }))
                    glStencilOpSeparate(face, fail, zfail, zpass);
                if (changed_state(cached.mask, write_mask))
                    glStencilMaskSeparate(face, write_mask);
            };
            stencil(GL_FRONT, r.front, state.stencil_func_front, state.stencil_ref_front,
                state.stencil_value_mask_front, state.stencil_fail_front, state.stencil_zfail_front,
                state.stencil_zpass_front, state.stencil_writemask_front);
            stencil(GL_BACK, r.back, state.stencil_func_back, state.stencil_ref_back,
                state.stencil_value_mask_back, state.stencil_fail_back, state.stencil_zfail_back,
                state.stencil_zpass_back, state.stencil_writemask_back);
            if (changed_state(r.blend_equation, { state.blend_equation_rgb, state.blend_equation_alpha }))
                glBlendEquationSeparate(state.blend_equation_rgb, state.blend_equation_alpha);
            capability(GL_CULL_FACE, r.cull, state.cull_enabled);
            if (changed_state(r.cull_mode, state.cull_mode))
                glCullFace(state.cull_mode);
            if (changed_state(r.front_face, state.front_face))
                glFrontFace(state.front_face);
            if (changed_state(r.color_mask, state.color_mask))
                glColorMask(r.color_mask[0], r.color_mask[1], r.color_mask[2], r.color_mask[3]);
            if (changed_state(r.depth_range, { state.depth.range_near, state.depth.range_far }))
                glDepthRangef(state.depth.range_near, state.depth.range_far);
            if (changed_state(r.depth_mask, draw.depth_write))
                glDepthMask(draw.depth_write);
            if (changed_state(r.depth_func, draw.depth_function))
                glDepthFunc(draw.depth_function);
            capability(GL_DEPTH_TEST, r.depth_test, draw.depth_test);
            raster_state_valid_ = true;
            const auto depth_generation =
                state.depth.attachment
                    ? (state.depth.clears && !state.depth.clears->empty()
                              ? state.depth.clears->back().generation
                              : 0U)
                    : draw.depth_generation;
            const bool changed =
                target.depth_identity.lock() != state.depth.attachment;
            if (changed || target.depth_generation != depth_generation) {
                glDepthMask(GL_TRUE);
                if (changed || !state.depth.attachment) {
                    glDisable(GL_SCISSOR_TEST);
                    glClearDepthf(
                        state.depth.attachment ? 1.0F : draw.depth_clear);
                    glClear(GL_DEPTH_BUFFER_BIT);
                    target.depth_generation = 0;
                }
                if (state.depth.clears) {
                    for (const auto& clear : *state.depth.clears) {
                        if (clear.generation <= target.depth_generation)
                            continue;
                        clear_box(clear.scissor);
                        glClearDepthf(clear.value);
                        glClear(GL_DEPTH_BUFFER_BIT);
                    }
                }
                restore_scissor();
                glDepthMask(draw.depth_write);
                target.depth_identity = state.depth.attachment;
                target.depth_generation = depth_generation;
            }
            std::span<const float> projection;
            const bool use_projection = program->second.clip_position &&
                program->second.clip_position->matrix_position;
            for (const auto& [location, uniform] : draw.state->uniforms) {
                const auto* active = program->second.resolve(location, uniform.name);
                if (!active)
                    continue;
                upload_uniform(*active, uniform);
                if (use_projection && uniform.name == "vertex_matrix") {
                    // Certify only the matrix actually uploaded for this draw.
                    projection = active->type == GL_FLOAT_MAT4 &&
                            uniform.value_count == 16 && !uniform.integer
                        ? std::span<const float> { uniform.values } : std::span<const float> {};
                }
            }
#if defined(__linux__) && !defined(__ANDROID__)
            struct Snapshot {
                EglProgramRenderer* renderer {};
                GLuint color {};
                std::unique_ptr<EglFdProgramTarget> imported;
                ~Snapshot()
                {
                    if (color && renderer->ensure_current())
                        renderer->delete_texture(color);
                }
            };
            std::vector<Snapshot> snapshots(draw.resident_samples.size());
            for (std::size_t i = 0; i < draw.resident_samples.size(); ++i) {
                const auto& sample = draw.resident_samples[i];
                if (sample.unit >= draw.samplers.size() || !sample.renderer || !sample.surface ||
                    sample.surface->pixel_generation() != sample.generation ||
                    sample.renderer->program_target_identity() != program_target_identity() ||
                    native_program_target_ != GlesProgramTarget::Api::ExternalMemoryFd)
                    return false;
                set_active_texture(GL_TEXTURE0 + static_cast<GLenum>(sample.unit));
                auto& snapshot = snapshots[i];
                snapshot.renderer = this;
                const auto source = targets_.find(sample.surface->key());
                auto* fd = source != targets_.end() && source->first != key &&
                        source->second.inverted_vertical == sample.inverted_vertical
                    ? dynamic_cast<EglFdProgramTarget*>(source->second.shared_target.get()) : nullptr;
                // publish() already queued the reacquire wait. Both the FD
                // blit and the FBO store GL's bottom row at texture row zero.
                if (fd && fd->current(*sample.renderer, *sample.surface)) {
                    source->second.last_used = use_sequence_;
                    bind_texture(GL_TEXTURE_2D, source->second.color);
                } else {
                    glGenTextures(1, &snapshot.color);
                    bind_texture(GL_TEXTURE_2D, snapshot.color);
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
            SampleBindings samples { *this, draw };
            if (!samples.bind())
                return false;
            if (!bind_uniform_buffers(program->second.object, draw) ||
                !bind_textures(draw, state, bindings))
                return false;
            attributes_.clear();
            std::uint32_t enabled_arrays { };
            for (const auto& attribute : draw.attributes) {
                if (attribute.location >= gles_abi::maximum_vertex_attributes)
                    return false;
                if (attribute.size && (!attribute.divisor || es3_.VertexAttribDivisor))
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
            const auto vertex_offset = stream(GL_ARRAY_BUFFER, attribute_buffer_, vertices_,
                4U << 20, attributes_);
            // Array enables belong to this EGL context. Readback and target
            // changes leave them intact.
            auto arrays_to_disable = enabled_vertex_arrays_ & ~enabled_arrays;
            while (arrays_to_disable) {
                const auto index =
                    static_cast<GLuint>(std::countr_zero(arrays_to_disable));
                glDisableVertexAttribArray(index);
                arrays_to_disable &= ~(std::uint32_t { 1 } << index);
            }
            enabled_vertex_arrays_ &= enabled_arrays;
            const bool wide = !draw.indices_u32.empty();
            if (wide && !uint_indices_)
                return false;
            const auto indices =
                wide ? std::as_bytes(std::span { draw.indices_u32 })
                     : std::as_bytes(std::span { draw.indices });
            const auto type =
                static_cast<GLenum>(wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT);
            const bool fetch = program->second.fetch_sampler >= 0;
            const auto index_offset = fetch || indices.empty() ? 0 :
                stream(GL_ELEMENT_ARRAY_BUFFER, index_buffer_, elements_, 1U << 20, indices);
            const auto* index_pointer = reinterpret_cast<const void*>(index_offset);
            const bool instanced =
                draw.instance_count > 1 && !fetch && es3_.VertexAttribDivisor &&
                es3_.DrawArraysInstanced && es3_.DrawElementsInstanced;
            const auto count = static_cast<GLsizei>(draw.vertex_count);
            const auto instances = static_cast<GLsizei>(draw.instance_count);
            for (auto instance = 0U;
                instance < (instanced ? 1U : draw.instance_count); ++instance) {
                std::size_t offset { };
                for (const auto& attribute : draw.attributes) {
                    const auto location = attribute.location;
                    if (location >= attribute_count_)
                        return false;
                    if (!attribute.size) {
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
                    const auto bytes =
                        attribute.buffer.empty()
                            ? std::span<const std::byte> { attribute.client }
                            : attribute.buffer;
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
                        glVertexAttrib4fv(location, value.data());
                        offset =
                            (offset + bytes.size() + 3U) & ~std::size_t { 3U };
                        continue;
                    }
                    if (!(enabled_vertex_arrays_ & (std::uint32_t { 1 } << location))) {
                        glEnableVertexAttribArray(location);
                        enabled_vertex_arrays_ |= std::uint32_t { 1 } << location;
                    }
                    auto start = offset;
                    if (attribute.divisor) {
                        if (!instanced)
                            start += static_cast<std::size_t>(
                                         instance / attribute.divisor) *
                                     attribute.stride;
                        if (es3_.VertexAttribDivisor)
                            es3_.VertexAttribDivisor(
                                location, attribute.divisor);
                    }
                    const auto size = static_cast<GLint>(attribute.size);
                    const auto stride = static_cast<GLsizei>(attribute.stride);
                    const auto* pointer = reinterpret_cast<const void*>(vertex_offset + start);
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
                    offset = (offset + bytes.size() + 3U) & ~std::size_t { 3U };
                }
                samples.issued = true;
                if (fetch) {
                    glUniform1i(
                        program->second.fetch_sampler, fetch_texture_unit_);
                    glUniform2f(program->second.fetch_inverse_size,
                        1.0F / static_cast<float>(frame.width),
                        1.0F / static_cast<float>(frame.height));
                    // Fetch rewrites a scratch EBO at offset zero and binds its
                    // reserved texture unit. It leaves the vertex array intact.
                    bound_element_buffer_ = bound_framebuffer_ = 0;
                    raster_state_valid_ = false;
                    if (!fetch_buffer_)
                        glGenBuffers(1, &fetch_buffer_);
                    active_texture_unit_ = 0;
                    if (!target.fetch.draw(mode, draw.vertex_count,
                            draw.indices, draw.indices_u32, fetch_buffer_,
                            static_cast<GLuint>(fetch_texture_unit_),
                            frame.width, frame.height, state.scissor_enabled,
                            state.scissor_box, uint_indices_))
                        return false;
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
            }
            if (!samples.finish() || glGetError() != GL_NO_ERROR)
                return false;
            for (const auto& output : draw.color_outputs) {
                es3_.ReadBuffer(GL_COLOR_ATTACHMENT0 + output.slot);
                if (!read_pixels(
                        *output.frame, output.inverted_vertical, false))
                    return false;
            }
            if (sequence && !input && (!frame.pixels.empty() || deferred) &&
                program->second.clip_position && program->second.fetch_sampler < 0) {
                // color_bounds uses the logical extent, vertices and shader
                // projection. A preflighted resident-only draw has all three.
                target.color_write_bounds = color_bounds(draw, mode, state,
                    *program->second.clip_position, frame, viewport_limit_, projection);
            }
            complete();
            return true;
        }
        bool readback_deferred_cpu(DisplayFrame& frame, GlesRenderTargetKey key,
            std::uint64_t sequence, HostRectangle& area) override
        {
            std::lock_guard lock { mutex_ };
            error_clean_ = false;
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
            error_clean_ = false;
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
            error_clean_ = false;
            if (deferred_cpu_ && deferred_cpu_->target == key)
                return false;
            Binding binding { *this };
            if (!binding)
                return false;
            const auto found = targets_.find(key);
            if (found == targets_.end() || found->second.failed_sequence)
                return false;
            draws_since_flush_ = 0;
            auto& target = found->second;
            if (target.published)
                return false;
            frame.width = target.width;
            frame.height = target.height;
            if (target.shared_target) {
#if defined(__ANDROID__)
                auto& native = static_cast<EglAndroidProgramTarget&>(*target.shared_target);
                const auto success = native.publish(frame, pending_samples_);
                pending_samples_.clear();
                // Release our reference to the published AHB once published so
                // pool reuse and in-place re-acquisition depend only on live
                // consumers and the worker's bounded sample cache.
                if (success) {
                    target.published = true;
                    target.shared_target.reset();
                }
                return success;
#else
                return target.shared_target->publish(frame);
#endif
            }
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
                return glGetError() == GL_NO_ERROR;
            }
            bind_framebuffer(target.framebuffer);
            const bool success = read_pixels(frame, target.inverted_vertical,
                target.native_argb_readback, area, deferred);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            bound_framebuffer_ = 0;
            return success;
        }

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
                es3_.BindBufferBase(GL_UNIFORM_BUFFER, block.binding, buffer);
            }
            return true;
        }

        void sampling(GLenum target, GLuint sampler,
            const GlesResourceStore::Sampler& parameters)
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
            if (anisotropy_)
                real(GL_TEXTURE_MAX_ANISOTROPY_EXT, parameters.max_anisotropy);
            integer(GL_TEXTURE_MIN_FILTER, parameters.min_filter);
            integer(GL_TEXTURE_MAG_FILTER, parameters.mag_filter);
            integer(GL_TEXTURE_WRAP_S, parameters.wrap_s);
            integer(GL_TEXTURE_WRAP_T, parameters.wrap_t);
            if (host_es_major_version_ >= 3) {
                integer(GL_TEXTURE_WRAP_R, parameters.wrap_r);
                integer(GL_TEXTURE_COMPARE_MODE, parameters.compare_mode);
                integer(GL_TEXTURE_COMPARE_FUNC, parameters.compare_func);
                real(GL_TEXTURE_MIN_LOD, parameters.min_lod);
                real(GL_TEXTURE_MAX_LOD, parameters.max_lod);
            }
        }

        void texture_parameters(GLenum target, const GlesResourceStore::Texture& texture)
        {
            sampling(target, 0, texture);
            if (host_es_major_version_ >= 3) {
                const auto last = texture.immutable_format
                                      ? texture.immutable_levels - 1
                                      : UINT32_MAX;
                const auto base = std::min(last, texture.base_level);
                const auto maximum =
                    texture.immutable_format
                        ? std::clamp(texture.max_level, base, last)
                        : texture.max_level;
                glTexParameteri(target, GL_TEXTURE_BASE_LEVEL,
                    static_cast<GLint>(base));
                glTexParameteri(target, GL_TEXTURE_MAX_LEVEL,
                    static_cast<GLint>(maximum));
                for (GLenum i = 0; i < 4; ++i)
                    glTexParameteri(target, GL_TEXTURE_SWIZZLE_R + i,
                        static_cast<GLint>(texture.swizzle[i]));
            }
        }

        bool bind_textures(const GlesProgramDraw& draw, const GlesRasterState& state,
            [[maybe_unused]] DrawBindings& bindings)
        {
            constexpr GLenum targets[] { GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP,
                GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY };
            static_assert(units <= 32);
            const auto mask = [](const auto& samples) {
                std::uint32_t result = 0;
                for (const auto& sample : samples)
                    if (sample.unit < units)
                        result |= 1U << sample.unit;
                return result;
            };
            const auto deferred = mask(draw.deferred_samples);
            const auto sampled = deferred | mask(draw.feedback_samples) | mask(draw.resident_samples);
            bindings.has_samplers = std::ranges::any_of(draw.samplers,
                [](const auto& sampler) { return sampler.has_value(); });
            if (bindings.has_samplers) {
                for (GLuint i = 0; i < draw.samplers.size(); ++i) {
                    if (!draw.samplers[i])
                        continue;
                    if (deferred & (1U << i))
                        return false;
                    if (!es3_.GenSamplers || !es3_.BindSampler ||
                        !es3_.DeleteSamplers || !es3_.SamplerParameteri ||
                        !es3_.SamplerParameterf)
                        return false;
                    if (!samplers_[i])
                        es3_.GenSamplers(1, &samplers_[i]);
                    sampling(0, samplers_[i], *draw.samplers[i]);
                    es3_.BindSampler(i, samplers_[i]);
                }
            }
            constexpr auto all_units = UINT32_MAX >> (32 - units);
            for (std::size_t bank = 0; bank < 4; ++bank) {
                std::uint32_t active_mask = 0;
                for (std::size_t i = 0; i < units; ++i)
                    active_mask |= static_cast<std::uint32_t>(draw.textures[bank * units + i] != 0) << i;
                const auto skip = bank == 0 ? sampled : 0U;
                auto pending = (active_mask | bound_texture_mask_[bank] |
                    ~known_texture_mask_[bank]) & all_units & ~skip;
                const auto target = targets[bank];
                for (; pending; pending &= pending - 1U) {
                    const auto unit = bank * units + static_cast<std::size_t>(std::countr_zero(pending));
                    const bool layered = unit >= 2 * units;
                    if (layered && !es3_.TexImage3D) {
                        if (draw.textures[unit])
                            return false;
                        continue;
                    }
                    const auto active = GL_TEXTURE0 + static_cast<GLenum>(unit % units);
                    const auto* texture =
                        draw.textures[unit] && state.resources
                            ? state.resources->texture(draw.textures[unit])
                            : nullptr;
                    if (!texture) {
                        if (known_bindings_[unit] && !bound_textures_[unit])
                            continue;
                        set_active_texture(active);
                        bind_texture(target, 0);
                        continue;
                    }
#if defined(__ANDROID__)
                    if (unit < units && draw.sampled_images[unit]) {
                        set_active_texture(active);
                        // Use draw-local names, independent of the revision cache.
                        // The imported image owns its fence until the first bind.
                        const auto& image = draw.sampled_images[unit];
                        if (image->identity() != program_target_identity())
                            return false;
                        std::size_t first = 0;
                        while (first < unit && draw.sampled_images[first] != image)
                            ++first;
                        auto& object = bindings.imports[first];
                        if (object) {
                            bind_texture(GL_TEXTURE_2D, object);
                        } else {
                            glGenTextures(1, &object);
                            bind_texture(GL_TEXTURE_2D, object);
                            auto sample = std::static_pointer_cast<AndroidProgramTarget>(image);
                            sample->sampled_until({});
                            // A missing publication fence only forfeits recycling.
                            if (pending_samples_.size() < 8 &&
                                std::ranges::find(pending_samples_, sample) == pending_samples_.end())
                                pending_samples_.push_back(sample);
                            EglAndroidProgramTarget imported {
                                display_, display_owner_, image };
                            texture_parameters(target, *texture);
                        }
                        continue;
                    }
#endif
                    auto& host = textures_[texture->name];
                    host.last_used = use_sequence_;
                    const auto& parameters = static_cast<const GlesResourceStore::TextureParameters&>(*texture);
                    const bool single = target == GL_TEXTURE_2D && texture->levels.size() == 1 &&
                        texture->levels.begin()->first == 0;
                    const auto* level0 = single ? &texture->levels.begin()->second : nullptr;
                    if (level0 && level0->pixels().size() != std::size_t { level0->width } * level0->height)
                        return false;
                    const bool unchanged = level0 && host.level0_revision == level0->revision;
                    if (unchanged && host.parameters == parameters && known_bindings_[unit] &&
                        bound_textures_[unit] == host.object)
                        continue;
                    set_active_texture(active);
                    if (unchanged) {
                        bind_texture(target, host.object);
                        if (host.parameters != parameters) {
                            texture_parameters(target, *texture);
                            host.parameters = parameters;
                        }
                        continue;
                    }
                    host.level0_revision.reset();
                    if (std::ranges::any_of(host.levels, [&](const auto& entry) {
                            return !texture->levels.contains(entry.first);
                        })) {
                        delete_texture(host.object);
                        host.object = 0;
                        host.levels.clear();
                        host.parameters.reset();
                        texture_bytes_ -= host.bytes;
                        host.bytes = 0;
                    }
                    if (!host.object)
                        glGenTextures(1, &host.object);
                    bind_texture(target, host.object);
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
                                it->second.pixels().size() !=
                                    static_cast<std::size_t>(image.width) *
                                        image.height)
                                return false;
                            typed_pixels |= static_cast<bool>(it->second.texels);
                            cpu_pixels |=
                                !it->second.texels &&
                                (it->second.host_surface || it->second.pixel_type);
                            const auto previous = host.levels.find(slice);
                            dirty |= previous == host.levels.end() ||
                                     previous->second.revision != it->second.revision;
                        }
                        if (!dirty)
                            continue;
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
                            const void* pixels = nullptr;
                            auto input_type = type;
                            if (typed) {
                                if (part.texels) {
                                    pixels = part.texels->data();
                                    input_type = part.pixel_type;
                                }
                            } else if (bgra) {
                                pixels = part.pixels().data();
                            } else {
                                texture_rgba_.resize(part.pixels().size_bytes());
                                convert(part.pixels(), texture_rgba_, part.width,
                                    part.height, false);
                                pixels = texture_rgba_.data();
                            }
                            if (!layered)
                                glTexImage2D(face, mip,
                                    static_cast<GLint>(internal), width, height, 0,
                                    format, input_type, pixels);
                            else if (pixels)
                                es3_.TexSubImage3D(target, mip, 0, 0,
                                    static_cast<GLint>(z), width, height, 1, format,
                                    input_type, pixels);
                            auto& cached = host.levels[slice];
                            const auto bytes = part.texels ? part.texels->size()
                                                           : part.pixels().size_bytes();
                            texture_bytes_ = texture_bytes_ - cached.bytes + bytes;
                            host.bytes = host.bytes - cached.bytes + bytes;
                            cached = { part.revision, bytes };
                        }
                    }
                    if (level0)
                        host.level0_revision = level0->revision;
                    if (host.parameters != parameters) {
                        texture_parameters(target, *texture);
                        host.parameters = parameters;
                    }
                }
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
            outputs.target.fbo_complete = false;
            bound_framebuffer_ = 0;
            raster_state_valid_ = false;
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
                set_active_texture(GL_TEXTURE0);
                bind_texture(GL_TEXTURE_2D, texture);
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
                   glGetError() == GL_NO_ERROR;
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
                if (glGetError() != GL_NO_ERROR)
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
            if (glGetError() != GL_NO_ERROR)
                return false;
            if (deferred)
                frame.coverage = readback::rgba<true>(frame.pixels, rgba_, size, inverted_vertical);
            else
                readback::rgba<false>(frame.pixels, rgba_, size, inverted_vertical);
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
            bind_texture(GL_TEXTURE_2D, fresh);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(texture_format_),
                static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height), 0,
                texture_format_, GL_UNSIGNED_BYTE, nullptr);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height));
            if (glGetError() != GL_NO_ERROR) {
                delete_texture(fresh);
                return false;
            }
            retired_.push_back(std::move(target.exported));
            target.fbo_complete = false;
            target.color = fresh;
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                GL_TEXTURE_2D, fresh, 0);
            return glGetError() == GL_NO_ERROR;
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
                renderer.set_active_texture(GL_TEXTURE0 + unit);
                renderer.bind_texture(GL_TEXTURE_2D, color);
                auto& object = renderer.deferred_samplers_[unit];
                if (api.samplers()) {
                    if (!object)
                        api.generate(1, &object);
                    api.bind(unit, object);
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
                    renderer.set_active_texture(GL_TEXTURE0 + unit);
                    if (api.samplers())
                        api.bind(unit, 0);
                    renderer.bind_texture(GL_TEXTURE_2D, 0);
                }
                while (bound) {
                    const auto& sample = draw.deferred_samples[--bound];
                    auto& image = static_cast<Export&>(*sample.texture);
                    const auto unit = static_cast<GLuint>(sample.unit);
                    renderer.set_active_texture(GL_TEXTURE0 + unit);
                    if (api.samplers()) {
                        api.bind(unit, 0);
                    } else {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                    }
                    renderer.bind_texture(GL_TEXTURE_2D, 0);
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
                    if (entry->second.failed_sequence || entry->first == drawing ||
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
            while (texture_bytes_ > texture_budget && textures_.size() > 1U) {
                const auto oldest = std::min_element(textures_.begin(),
                    textures_.end(), [](const auto& a, const auto& b) {
                        return a.second.last_used == b.second.last_used ? a.first < b.first
                            : a.second.last_used < b.second.last_used;
                    });
                texture_bytes_ -= oldest->second.bytes;
                delete_texture(oldest->second.object);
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
            target.fbo_complete = false;
            bound_framebuffer_ = 0;
            error_clean_ = false;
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
                delete_texture(target.color);
            if (target.depth)
                glDeleteRenderbuffers(1, &target.depth);
            target.shared_target.reset();
        }
        void erase_bound(std::uint32_t name)
        {
            const auto found = programs_.find(name);
            if (found != programs_.end()) {
                delete_program(found->second.object);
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
        std::vector<std::shared_ptr<AndroidProgramTarget>> pending_samples_;
#endif
        std::shared_ptr<ShareGroup> group_;
        SamplingApi sampling_;
        GLuint feedback_color_ {};
        GLsizei feedback_width_ {}, feedback_height_ {};
        // Deferred leases set only ES2 filter/wrap fields. Keep ES3 compare,
        // LOD and anisotropy state on separate guest sampler objects.
        std::array<GLuint, gles_abi::programmable_texture_unit_count> deferred_samplers_ {};
        std::array<GLuint, gles_abi::programmable_texture_unit_count> samplers_ {};
        std::vector<std::shared_ptr<Export>> retired_;
        std::shared_ptr<EglDisplayOwner> display_owner_;
        EGLDisplay display_ { EGL_NO_DISPLAY };
        EGLContext context_ { EGL_NO_CONTEXT };
        EGLSurface surface_ { EGL_NO_SURFACE };
        GLuint attribute_buffer_ { };
        GLuint index_buffer_ {}, fetch_buffer_ {};
        static_assert(gles_abi::maximum_vertex_attributes <=
            std::numeric_limits<std::uint32_t>::digits);
        std::uint32_t enabled_vertex_arrays_ { };
        std::array<GLuint, gles_abi::uniform_bindings> uniform_buffers_ { };
        GLenum texture_format_ { GL_RGBA };
        Es3Functions es3_;
        GLuint attribute_count_ { };
        int host_es_major_version_ { 2 };
        bool anisotropy_ { };
        bool native_framebuffer_fetch_ {}, uint_indices_ {};
        GLint fetch_texture_unit_ { -1 };
        std::string name_;
        mutable std::mutex mutex_;
        std::unordered_map<std::uint32_t, Program> programs_;
        std::unordered_map<std::uint32_t, Texture> textures_;
        std::size_t texture_bytes_ { };
        std::map<GlesRenderTargetKey, Target> targets_;
        std::optional<DeferredCpuBatch> deferred_cpu_;
        std::array<GLint, 2> viewport_limit_ { };
        GlesProgramTarget::Api native_program_target_ {
            GlesProgramTarget::Api::None
        };
        GlesProgramTarget::DeviceIdentity program_device_ { };
        bool dedicated_thread_ { };
        struct TrackedRasterState {
            bool dither, scissor_test, blend, offset_fill, stencil_test, cull, depth_test, depth_mask;
            std::array<GLint, 4> viewport, scissor;
            float line_width;
            std::array<float, 4> blend_color;
            std::array<GLenum, 4> blend_func;
            std::array<GLenum, 2> blend_equation;
            std::array<float, 2> polygon_offset, depth_range;
            struct Stencil {
                std::tuple<GLenum, GLint, GLuint> func;
                std::array<GLenum, 3> op;
                GLuint mask;
            } front, back;
            GLenum cull_mode, front_face, depth_func;
            std::array<bool, 4> color_mask;
        } raster_ {};

        template<class T>
        bool changed_state(T& cached, const T& value)
        {
            if (raster_state_valid_ && cached == value)
                return false;
            cached = value;
            return true;
        }

        void capability(GLenum name, bool& cached, bool enabled)
        {
            if (changed_state(cached, enabled))
                set_enabled(name, enabled);
        }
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
