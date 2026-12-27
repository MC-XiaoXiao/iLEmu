// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "egl_program_renderer.hpp"
#include "egl_rectangle.hpp"
#include "egl_framebuffer_fetch.hpp"
#include "egl_program_target.hpp"
#if defined(__linux__) && !defined(__ANDROID__)
#include "egl_fd_program_target.hpp"
#endif
#include "graphics/display.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/gles_resources.hpp"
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
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

namespace ilemu {
namespace {
    constexpr std::uint32_t maximum_draws_per_submission = 16;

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
        PFNGLBUFFERSTORAGEEXTPROC BufferStorageEXT {};
        PFNGLFENCESYNCPROC FenceSync {};
        PFNGLCLIENTWAITSYNCPROC ClientWaitSync {};
        PFNGLDELETESYNCPROC DeleteSync {};
        PFNGLMAPBUFFERRANGEPROC MapBufferRange { };
        PFNGLUNMAPBUFFERPROC UnmapBuffer { };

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
        }
    };

    class EglProgramRenderer final : public GlesProgramRenderer {
        struct Uniform {
            GLint location;
            GLenum type;
        };
        struct CachedUniform {
            std::string name;
            Uniform host { };
            bool valid { };
            std::uint64_t uploaded_revision {};
        };
        // A repeated link still creates a fresh GL program and resets uniforms.
        // Cache only the pure translation, keyed by both post-fetch stages.
        struct RectangleLink {
            std::string vertex, fragment;
            EglRectangleSource metadata;
            std::string lowered_vertex, lowered_fragment;

            RectangleLink(std::string_view vs, std::string_view fs)
                : vertex(vs), fragment(fs), metadata(vs, fs),
                  lowered_vertex(metadata.lower(vs)), lowered_fragment(metadata.lower(fs)) {}
        };
        std::optional<RectangleLink> rectangle_link_;
        struct Rectangle {
            std::string name;
            GLint location;
            std::size_t index;
            std::uint32_t width {}, height {};
        };
        struct Program {
            std::vector<Rectangle> rectangles;
            std::vector<CachedUniform> locations;
            std::unordered_map<std::int32_t, CachedUniform> sparse_locations;
            std::uint64_t uploaded_uniforms_revision {};
            GLuint object { };
            std::map<std::string, Uniform, std::less<>> uniforms;
            GLint fetch_sampler { -1 }, fetch_inverse_size { -1 };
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
        struct Target {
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

            ~DrawBindings()
            {
                if (!renderer.dedicated_thread_)
                    renderer.unbind_samplers();
                if (api.BindBufferBase)
                    for (const auto& block : draw.uniform_buffers)
                        if (block.binding < gles_abi::uniform_bindings)
                            api.BindBufferBase(GL_UNIFORM_BUFFER, block.binding, 0);
                if (api.VertexAttribDivisor)
                    for (const auto& attribute : draw.attributes)
                        if (attribute.divisor && attribute.location < attribute_count)
                            api.VertexAttribDivisor(attribute.location, 0);
            }
        };
        // The cached primary image always occupies slot zero between draws.
        // Restore it even on a failed upload or draw.
        struct DrawBuffers {
            EglProgramRenderer& renderer;
            const Es3Functions& api;
            const Target& target;
            std::array<GLuint, gles_abi::draw_buffer_count> textures { };
            std::uint32_t primary { };
            bool active { };

            ~DrawBuffers()
            {
                if (!active)
                    return;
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
            std::size_t bytes { };
            std::uint64_t last_used { };
        };
        struct RasterCache {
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
                    if (glGetError() != GL_NO_ERROR)
                        throw std::runtime_error { "allocate EGL stream buffer" };
                    *this = { };
                    return 0;
                }
                if (!allocated || data.size() > capacity - cursor) {
                    glBufferData(target, static_cast<GLsizeiptr>(capacity),
                        nullptr, GL_STREAM_DRAW);
                    if (glGetError() != GL_NO_ERROR)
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
                if (glGetError() != GL_NO_ERROR)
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

        class Binding {
        public:
            explicit Binding(EglProgramRenderer& renderer, bool drawing = false)
                : renderer_ { renderer }
            {
                if (!drawing)
                    renderer_.gl_error_clean_ = false;
                valid_ = renderer_.dedicated_thread_ ? context_bound_ == renderer_.context_
                    : eglGetCurrentContext() == renderer_.context_;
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
                if (valid_ && !renderer_.dedicated_thread_) {
                    renderer_.bound_framebuffer_ = 0;
                    context_bound_ = EGL_NO_CONTEXT;
                    eglMakeCurrent(renderer_.display_, EGL_NO_SURFACE,
                        EGL_NO_SURFACE, EGL_NO_CONTEXT);
                }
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
                }
                if (context_ == EGL_NO_CONTEXT)
                    throw std::runtime_error {
                        "cannot create host GLES context"
                    };
                Binding binding { *this };
                const auto* version =
                    reinterpret_cast<const char*>(glGetString(GL_VERSION));
                if (version &&
                    std::string_view { version }.starts_with("OpenGL ES 3.")) {
                    host_es_major_version_ = 3;
                    es3_.load();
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
#if defined(__ANDROID__)
                if (!pending_samples_.empty())
                    glFinish();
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
                context_bound_ = EGL_NO_CONTEXT;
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
            if (glGetError() != GL_NO_ERROR) {
                result.log = "host GLES error before link";
                return result;
            }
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
            const RectangleLink* translated = nullptr;
            if (vertex.find("2DRect") != vertex.npos ||
                fetch.fragment.find("2DRect") != std::string::npos) {
                if (!rectangle_link_ || rectangle_link_->vertex != vertex ||
                    rectangle_link_->fragment != fetch.fragment)
                    rectangle_link_.emplace(vertex, fetch.fragment);
                translated = &*rectangle_link_;
            }
            const auto vs = compile(GL_VERTEX_SHADER,
                translated ? std::string_view { translated->lowered_vertex } : vertex);
            const auto fs = compile(GL_FRAGMENT_SHADER,
                translated ? translated->lowered_fragment : fetch.fragment);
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
            if (host_es_major_version_ >= 3)
                reflect_es3(program.object, fragment, result);
            if (glGetError() != GL_NO_ERROR) {
                glDeleteProgram(program.object);
                result.log = "host GLES program reflection failed";
                return result;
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
            std::lock_guard lock { mutex_ };
            Binding binding { *this, true };
            if (!binding)
                return false;
            const bool clean = std::exchange(gl_error_clean_, false);
            const auto program = programs_.find(draw.program);
            if (program == programs_.end() || !draw.state ||
                (!frame.pixels.empty() &&
                    frame.pixels.size() !=
                        static_cast<std::size_t>(frame.width) * frame.height))
                return false;
            if (!clean) {
                while (glGetError() != GL_NO_ERROR) { }
            }
            if (frame.pixels.empty() && !input && !targets_.contains(key))
                return false;
            auto& target = targets_[key];
            // Invalidate speculative GL state on every early exit, including
            // exceptions during image import.
            struct DrawGuard {
                EglProgramRenderer& renderer;
                Target& target;
                bool success { };
                ~DrawGuard()
                {
                    if (!success) {
                        target.complete = false;
                        renderer.invalidate_state();
                        for (auto& entry : renderer.programs_) {
                            entry.second.uploaded_uniforms_revision = 0;
                            entry.second.locations.clear();
                            entry.second.sparse_locations.clear();
                            for (auto& rect : entry.second.rectangles)
                                rect.width = 0;
                        }
                        renderer.attribute_ring_ = { };
                        renderer.index_ring_ = { };
                        renderer.discard_failed_uploads();
                    }
                }
            } guard { *this, target };
            if (!submit_draw(frame, target, program->second, draw, mode, state,
                    std::move(input)))
                return false;
            target.write_generation = use_sequence_;
            target.dirty = true;
            const bool trim = use_sequence_ % 64 == 0 || targets_.size() > maximum_targets ||
                texture_bytes_ > texture_budget;
            if (trim)
                trim_caches();
            guard.success = true;
            gl_error_clean_ = true;
            return true;
        }
        bool submit_draw(const DisplayFrame& frame, Target& target,
            Program& program, const GlesProgramDraw& draw, std::uint32_t mode,
            const GlesRasterState& state,
            std::shared_ptr<GlesProgramTarget> input)
        {
            DrawBindings bindings { *this, es3_, draw, attribute_count_ };
            target.inverted_vertical = state.render_target_inverted_vertical;
            target.last_used = ++use_sequence_;
            const bool size_changed = target.width != frame.width ||
                                      target.height != frame.height;
            const bool stencil_changed = !size_changed &&
                                         target.stencil != draw.stencil_attachment;
            const bool captured = static_cast<bool>(input);
#if defined(__ANDROID__)
            const auto initial_color = input
                ? static_cast<AndroidProgramTarget&>(*input).initial_color() : std::nullopt;
#elif defined(__linux__)
            const auto initial_color = input
                ? static_cast<FdProgramTarget&>(*input).initial_color() : std::nullopt;
#endif
            if (size_changed) {
                destroy(target);
                target = { };
                target.last_used = use_sequence_;
                target.width = frame.width;
                target.height = frame.height;
                target.inverted_vertical =
                    state.render_target_inverted_vertical;
                glGenFramebuffers(1, &target.framebuffer);
                glGenTextures(1, &target.color);
                bind_texture(0, target.color);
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
                bind_framebuffer(target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
            }
            if (size_changed || stencil_changed) {
                if (stencil_changed) {
                    bind_framebuffer(target.framebuffer);
                    glDeleteRenderbuffers(1, &target.depth);
                    target.stencil_identity.reset();
                    target.depth_identity.reset();
                    target.stencil_generation = 0;
                    target.depth_generation = std::numeric_limits<std::uint64_t>::max();
                    target.complete = false;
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
                target.complete = false;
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
            if (target.published && !input && frame.pixels.empty())
                return false;
            const bool restore_storage = target.published && !input;
#if defined(__ANDROID__)
            const bool restore_import = target.published;
#endif
            target.published = false;
            if (input) {
                bind_texture(0, target.color);
#if defined(__ANDROID__)
                if (target.shared_target && restore_import) {
                    auto& native = static_cast<EglAndroidProgramTarget&>(*target.shared_target);
                    if (native.reacquire(display_owner_, std::move(input)))
                        target.complete = false;
                } else {
                    target.complete = false;
                    target.shared_target = std::make_unique<EglAndroidProgramTarget>(
                        display_, display_owner_, std::move(input));
                }
#elif defined(__linux__)
                // EXT_memory_object textures have immutable storage. A new
                // owned allocation requires a new texture, even at equal size.
                target.shared_target.reset();
                replace_color();
                target.shared_target = std::make_unique<EglFdProgramTarget>(
                    target.color, std::move(input));
#endif
            } else if (!frame.pixels.empty() && (target.shared_target || restore_storage)) {
                target.complete = false;
                const bool immutable =
                    target.shared_target && target.shared_target->immutable_storage();
                target.shared_target.reset();
                bind_texture(0, target.color);
                if (immutable)
                    replace_color();
                glTexImage2D(GL_TEXTURE_2D, 0,
                    static_cast<GLint>(texture_format_),
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), 0, texture_format_,
                    GL_UNSIGNED_BYTE, nullptr);
            }
            bind_framebuffer(target.framebuffer);
            if (!target.complete) {
                target.complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                                  GL_FRAMEBUFFER_COMPLETE && glGetError() == GL_NO_ERROR;
                if (!target.complete)
                    return false;
            }
#if defined(__ANDROID__) || defined(__linux__)
            if (initial_color) {
                const auto component = [&](unsigned shift) {
                    return static_cast<float>((*initial_color >> shift) & 255U) / 255.0F;
                };
                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glClearColor(component(16), component(8), component(0), component(24));
                glClear(GL_COLOR_BUFFER_BIT);
                raster_.scissor_enabled = false;
                raster_.color_mask = std::array { true, true, true, true };
            }
#endif
            if (!target.shared_target && (size_changed || captured || restore_storage)) {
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
                bind_texture(0, target.color);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), texture_format_,
                    GL_UNSIGNED_BYTE, pixels);
            }
            DrawBuffers outputs { *this, es3_, target };
            if (draw.primary_slot || !draw.color_outputs.empty()) {
                if (!bind_draw_buffers(outputs, draw))
                    return false;
            }
            const auto clear_box = [&](const auto& box) {
                set_enabled(GL_SCISSOR_TEST, box.has_value());
                if (box)
                    glScissor((*box)[0], (*box)[1], (*box)[2], (*box)[3]);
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
                target.stencil_generation = draw.stencil_generation;
                raster_.scissor_enabled.reset();
                raster_.scissor_box.reset();
                raster_.front_mask.reset();
                raster_.back_mask.reset();
            }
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
                raster_.scissor_enabled.reset();
                raster_.scissor_box.reset();
                raster_.depth_mask.reset();
                target.depth_identity = state.depth.attachment;
                target.depth_generation = depth_generation;
            }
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
            if (update(raster_.program, program.object))
                glUseProgram(program.object);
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
            if (update(raster_.blend_color, color))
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
            if (update(raster_.polygon_offset,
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
            if (update(raster_.front_mask, state.stencil_writemask_front))
                glStencilMaskSeparate(GL_FRONT, state.stencil_writemask_front);
            if (update(raster_.back_mask, state.stencil_writemask_back))
                glStencilMaskSeparate(GL_BACK, state.stencil_writemask_back);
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
            if (update(raster_.depth_mask, draw.depth_write))
                glDepthMask(draw.depth_write);
            if (update(raster_.depth_func, draw.depth_function)) {
                if (!valid_compare(draw.depth_function))
                    return false;
                glDepthFunc(draw.depth_function);
            }
            if (update(raster_.depth_test, draw.depth_test))
                set_enabled(GL_DEPTH_TEST, draw.depth_test);
            upload_uniforms(program, draw.state->uniforms);
            if (!bind_uniform_buffers(program.object, draw) ||
                !bind_textures(draw, state, target))
                return false;
            for (auto& rect : program.rectangles) {
                std::size_t unit = 0;
                for (const auto& [location, uniform] : draw.state->uniforms) {
                    if (uniform.name == rect.name && rect.index < uniform.integers.size()) {
                        unit = static_cast<std::size_t>(uniform.integers[rect.index]);
                        break;
                    }
                }
                if (!state.resources || unit >= units)
                    continue;
                std::uint32_t width {}, height {};
                if (draw.resident_sample_targets[unit] != GlesRenderTargetKey {}) {
                    // Resident packets intentionally omit the guest levels.
                    // bind_textures validated the live EGL source above.
                    const auto& source = targets_.at(draw.resident_sample_targets[unit]);
                    width = source.width;
                    height = source.height;
                } else if (const auto* texture = state.resources->texture(draw.textures[unit])) {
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
            for (auto bits = arrays ^ enabled_arrays_; bits; bits &= bits - 1) {
                const auto index = static_cast<GLuint>(std::countr_zero(bits));
                if (arrays & (1U << index))
                    glEnableVertexAttribArray(index);
                else
                    glDisableVertexAttribArray(index);
            }
            enabled_arrays_ = arrays;
            const bool wide = !draw.indices_u32.empty();
            if (wide && !uint_indices_)
                return false;
            const auto indices =
                wide ? std::as_bytes(std::span { draw.indices_u32 })
                     : std::as_bytes(std::span { draw.indices });
            const auto type =
                static_cast<GLenum>(wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT);
            const bool fetch = program.fetch_sampler >= 0;
            const bool instanced =
                draw.instance_count > 1 && !fetch && es3_.VertexAttribDivisor &&
                es3_.DrawArraysInstanced && es3_.DrawElementsInstanced;
            const bool client = !fetch && !instanced && total_attr_bytes <= 4096 &&
                indices.size() <= 1024;
            // FIFO packets move between allocations. A stable client base
            // lets repeated small layouts reuse their VAO pointer state. GL
            // consumes client memory before the draw call returns.
            const bool stage_client = client && !indices.empty() && !packed.empty() &&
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
                if (fetch) {
                    // Fetch generates its own index data for each primitive.
                    index_ring_ = {};
                } else if (!indices.empty()) {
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
                        glVertexAttrib4fv(location, value.data());
                        continue;
                    }
                    auto start = client ? std::size_t {} : attribute.offset;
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
                    const auto* base = stage_client && attribute.buffer.empty()
                        ? client_attributes_.data() + attribute.offset : bytes.data();
                    const void* pointer = client ? base + start
                        : reinterpret_cast<const void*>(attr_offset + start);
                    const AttributeBinding binding { bound_array_buffer_.value_or(0), size,
                        attribute.type, stride, reinterpret_cast<std::uintptr_t>(pointer),
                        attribute.integer, attribute.normalized };
                    if (attribute_bindings_[location] == binding)
                        continue;
                    attribute_bindings_[location] = binding;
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
                if (fetch) {
                    glUniform1i(program.fetch_sampler, fetch_texture_unit_);
                    glUniform2f(program.fetch_inverse_size,
                        1.0F / static_cast<float>(frame.width),
                        1.0F / static_cast<float>(frame.height));
                    const bool success = target.fetch.draw(mode, draw.vertex_count,
                            draw.indices, draw.indices_u32, index_buffer_,
                            static_cast<GLuint>(fetch_texture_unit_),
                            frame.width, frame.height, state.scissor_enabled,
                            state.scissor_box, uint_indices_);
                    attribute_bindings_.fill(std::nullopt);
                    bound_array_buffer_.reset();
                    bound_element_buffer_.reset();
                    active_texture_unit_.reset();
                    if (!success)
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
            for (const auto& output : draw.color_outputs) {
                es3_.ReadBuffer(GL_COLOR_ATTACHMENT0 + output.slot);
                if (!read_pixels(
                        *output.frame, output.inverted_vertical, false))
                    return false;
            }
            submit_if_due();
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
        void apply_color_region(const std::array<bool, 4>& mask,
            bool enabled, const std::array<std::int32_t, 4>& box)
        {
            if (update(raster_.scissor_enabled, enabled))
                set_enabled(GL_SCISSOR_TEST, enabled);
            if (update(raster_.scissor_box, box))
                glScissor(box[0], box[1], box[2], box[3]);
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
            if (!target.dirty || target.published || !target.framebuffer || !target.complete)
                return false;
            if (!std::exchange(gl_error_clean_, false)) {
                while (glGetError() != GL_NO_ERROR) { }
            }
            bind_framebuffer(target.framebuffer);
            apply_color_region(mask, scissor_enabled, box);
            glClearColor(color[0], color[1], color[2], color[3]);
            glClear(GL_COLOR_BUFFER_BIT);
            submit_if_due();
            if (glGetError() != GL_NO_ERROR) {
                invalidate_state();
                return false;
            }
            target.write_generation = target.last_used = ++use_sequence_;
            gl_error_clean_ = true;
            return true;
        }
        bool readback(DisplayFrame& frame, GlesRenderTargetKey key) override
        {
            std::lock_guard lock { mutex_ };
            Binding binding { *this, true };
            if (!binding)
                return false;
            const auto found = targets_.find(key);
            if (found == targets_.end())
                return false;
            draws_since_flush_ = 0;
            auto& target = found->second;
            if (target.published)
                return false;
            target.dirty = false;
            frame.width = target.width;
            frame.height = target.height;
            if (target.shared_target) {
#if defined(__ANDROID__)
                auto& native = static_cast<EglAndroidProgramTarget&>(*target.shared_target);
                const auto success = native.publish(frame, pending_samples_);
                // Release our reference to the published AHB once published so
                // pool reuse and in-place re-acquisition depend only on live
                // consumers and the worker's bounded sample cache.
                if (success)
                    target.published = true;
                // Native publication only exports an EGL fence and glFlush()
                // has no GL error conditions. Context changes invalidate clean.
                return (gl_error_clean_ || glGetError() == GL_NO_ERROR) && success;
#else
                gl_error_clean_ = false;
                const bool success = target.shared_target->publish(frame);
                return glGetError() == GL_NO_ERROR && success;
#endif
            }
            gl_error_clean_ = false;
            bind_framebuffer(target.framebuffer);
            return read_pixels(frame, target.inverted_vertical, target.native_argb_readback);
        }
        void discard_target(GlesRenderTargetKey key) override
        {
            std::lock_guard lock { mutex_ };
            if (auto it = targets_.find(key); it != targets_.end()) {
                auto& target = it->second;
                target.flipped.generation = 0;
                target.dirty = false;
                target.published = true;
                target.shared_target.reset();
#if defined(__ANDROID__)
                if (!pending_samples_.empty() && std::ranges::none_of(targets_,
                        [](const auto& entry) { return entry.second.dirty; })) {
                    Binding binding { *this };
                    if (binding)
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
                if (glGetError() != GL_NO_ERROR)
                    return false;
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

        static constexpr auto units = gles_abi::programmable_texture_unit_count;
        static constexpr GLenum texture_targets[] { GL_TEXTURE_2D,
            GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY };
        static_assert(units * std::size(texture_targets) <= 64);
        std::uint64_t bound_texture_mask_ { };
        std::array<GLuint, 64> bound_textures_ { };
        std::optional<GLenum> active_texture_unit_;
        bool gl_error_clean_ { };
        // Several backends can take turns on the same render FIFO.
        inline static thread_local EGLContext context_bound_ { EGL_NO_CONTEXT };
        GLuint bound_framebuffer_ {};
        alignas(16) std::array<std::byte, 512> client_attributes_ {};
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
        std::optional<GLuint> bound_array_buffer_, bound_element_buffer_;
        std::array<std::optional<GlesResourceStore::Sampler>, units> sampler_params_ {};
        std::array<GLuint, units> bound_samplers_ {};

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
            if (update(sampler_params_[unit], wanted))
                sampling(0, object, wanted);
            bind_sampler(unit, object);
            return true;
        }

        void invalidate_state()
        {
            unbind_samplers();
            sampler_params_.fill(std::nullopt);
            attribute_bindings_.fill(std::nullopt);
            raster_ = { };
            gl_error_clean_ = false;
            active_texture_unit_.reset();
            bound_framebuffer_ = 0;
            bound_array_buffer_.reset();
            bound_element_buffer_.reset();
            // The private context retains its texture bindings across release.
            // Their names are still needed to detect framebuffer feedback.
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
            for (auto& entry : imports_)
                entry.parameters.reset();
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
            if (object && bound_textures_[slot] == object) {
                if (editing)
                    activate_texture(slot);
                return;
            }
            activate_texture(slot);
            const auto bit = std::uint64_t { 1 } << slot;
            glBindTexture(texture_targets[slot / units], object);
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
            return { texture, base, maximum, texture.swizzle };
        }

        void texture_parameters(std::size_t slot, const Parameters& params,
            std::optional<Parameters>& cached)
        {
            if (!update(cached, params))
                return;
            activate_texture(slot);
            const auto target = texture_targets[slot / units];
            sampling(target, 0, params.sampler);
            if (host_es_major_version_ >= 3) {
                glTexParameteri(target, GL_TEXTURE_BASE_LEVEL,
                    static_cast<GLint>(params.base));
                glTexParameteri(target, GL_TEXTURE_MAX_LEVEL,
                    static_cast<GLint>(params.maximum));
                for (GLenum i = 0; i < 4; ++i)
                    glTexParameteri(target, GL_TEXTURE_SWIZZLE_R + i,
                        static_cast<GLint>(params.swizzle[i]));
            }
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
            if (created && glGetError() != GL_NO_ERROR) {
                release_flip(rows);
                return false;
            }
            rows.generation = generation;
            return true;
        }

#if defined(__ANDROID__)
        struct ImportedTexture {
            FlippedRows flipped;
            std::weak_ptr<AndroidProgramTarget> flipped_sample;
            bool flip {};
            EGLImageKHR image { EGL_NO_IMAGE_KHR };
            std::weak_ptr<void> owner;
            GLuint object { };
            std::optional<Parameters> parameters;
            std::uint64_t last_used { };
        };
        std::array<ImportedTexture, 64> imports_ { };

        bool bind_import(std::size_t slot,
            const std::shared_ptr<AndroidProgramTarget>& sample,
            const Parameters& params, bool flip, GLuint destination)
        {
            const auto bind = [&](ImportedTexture& entry) {
                if (flip) {
                    const auto size = sample->surface()->descriptor();
                    if (entry.flipped_sample.lock() != sample)
                        entry.flipped.generation = 0;
                    if (!bind_flipped(slot, entry.flipped, entry.object, 1,
                            static_cast<GLsizei>(size.width), static_cast<GLsizei>(size.height), destination))
                        return false;
                    entry.flipped_sample = sample;
                } else
                    bind_texture(slot, entry.object, false);
                texture_parameters(slot, params, entry.parameters);
                return true;
            };
            // Strong ownership prevents pool reuse even on an import error.
            pending_samples_.retain(sample);
            // An earlier fence cannot cover this bind. Fail closed even if
            // context recovery cannot make the context current at teardown.
            sample->sampled_until(nullptr);

            std::shared_ptr<void> owner;
            const auto image = EglAndroidProgramTarget::import_image(
                display_, display_owner_, *sample, owner);
            ImportedTexture* victim = nullptr;
            for (auto& entry : imports_) {
                // One image can require distinct texture parameters on two
                // units. Never evict or reconfigure a name used by this draw.
                if (entry.flip == flip && entry.image == image && entry.owner.lock() == owner &&
                    (entry.last_used != use_sequence_ ||
                        entry.parameters == params)) {
                    entry.last_used = use_sequence_;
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
            victim->last_used = use_sequence_;
            victim->flip = flip;
            return bind(*victim);
        }
#endif

        bool bind_textures(const GlesProgramDraw& draw, const GlesRasterState& state,
            const Target& destination)
        {
            std::array<bool, units> using_sampler {};
            for (GLuint i = 0; i < draw.samplers.size(); ++i) {
                if (draw.samplers[i]) {
                    if (!configure_sampler(i, *draw.samplers[i]))
                        return false;
                    using_sampler[i] = true;
                }
            }
            std::uint64_t new_mask { };
            for (std::size_t unit = 0; unit < draw.textures.size(); ++unit) {
                if (!draw.textures[unit])
                    continue;
                const auto target = texture_targets[unit / units];
                const bool layered = unit >= 2 * units;
                if (layered && !es3_.TexImage3D)
                    return false;
                const auto* texture =
                    state.resources
                        ? state.resources->texture(draw.textures[unit])
                        : nullptr;
                if (!texture)
                    continue;
                new_mask |= std::uint64_t { 1 } << unit;
                if (unit < units && draw.resident_sample_targets[unit] != GlesRenderTargetKey{}) {
                    const auto it = targets_.find(draw.resident_sample_targets[unit]);
                    if (it == targets_.end() || &it->second == &destination ||
                        !it->second.color || it->second.published || !it->second.dirty)
                        return false;
                    auto& source = it->second;
                    if (source.inverted_vertical)
                        bind_texture(unit, source.color, false);
                    else if (!bind_flipped(unit, source.flipped, source.color,
                            source.write_generation, static_cast<GLsizei>(source.width),
                            static_cast<GLsizei>(source.height), destination.framebuffer))
                        return false;
                    const auto params = parameters_for(*texture);
                    if (!es3_.BindSampler) {
                        texture_parameters(unit, params, source.sample_parameters);
                    } else if (!draw.samplers[unit]) {
                        if (!configure_sampler(static_cast<GLuint>(unit), params.sampler))
                            return false;
                        using_sampler[unit] = true;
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
#endif
                auto& host = textures_[texture->name];
                host.last_used = use_sequence_;
                const bool single = target == GL_TEXTURE_2D && texture->levels.size() == 1 &&
                    texture->levels.begin()->first == 0;
                if (single && host.single_level0 &&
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
                        if (it == texture->levels.end())
                            return false;
                        typed_pixels |= static_cast<bool>(it->second.texels);
                        cpu_pixels |=
                            !it->second.texels &&
                            (it->second.host_surface || it->second.pixel_type);
                        const auto previous = host.revisions.find(slice);
                        dirty |= previous == host.revisions.end() ||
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
                        const void* pixels = nullptr;
                        auto input_type = type;
                        if (typed) {
                            if (part.texels) {
                                pixels = part.texels->data();
                                input_type = part.pixel_type;
                            }
                        } else if (bgra) {
                            pixels = argb.data();
                        } else {
                            texture_rgba_.resize(argb.size_bytes());
                            convert(argb, texture_rgba_, part.width,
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
                        if (glGetError() != GL_NO_ERROR)
                            return false;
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
            for (GLuint i = 0; i < units; ++i)
                if (!using_sampler[i])
                    bind_sampler(i, 0);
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
                   glGetError() == GL_NO_ERROR;
        }

        bool read_pixels(
            DisplayFrame& frame, bool inverted_vertical, bool native_argb)
        {
            frame.pixels.resize(
                static_cast<std::size_t>(frame.width) * frame.height);
            if (native_argb) {
                glReadPixels(0, 0, static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), GL_BGRA_EXT,
                    GL_UNSIGNED_BYTE, frame.pixels.data());
                if (glGetError() != GL_NO_ERROR)
                    return false;
                if (!inverted_vertical) {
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
                    inverted_vertical ? y : frame.height - 1U - y;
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
        static constexpr std::size_t maximum_targets = 24U;
        static constexpr std::size_t texture_budget = 64U * 1024U * 1024U;
        std::size_t texture_bytes_ { };
        void trim_caches()
        {
            while (targets_.size() > maximum_targets) {
                const auto oldest = std::min_element(targets_.begin(),
                    targets_.end(), [](const auto& a, const auto& b) {
                        if (a.second.dirty != b.second.dirty)
                            return !a.second.dirty;
                        return a.second.last_used < b.second.last_used;
                    });
                if (oldest->second.dirty)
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
            target.complete = false;
            target.sample_parameters.reset();
            release_flip(target.flipped);
            target.fetch.release();
            if (target.framebuffer)
                delete_framebuffer(target.framebuffer);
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
        void upload_uniforms(Program& program, const GlesProgramState::Uniforms& uniforms)
        {
            if (program.uploaded_uniforms_revision &&
                program.uploaded_uniforms_revision == uniforms.revision())
                return;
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
                        upload_uniform(cached->host, uniform);
                        cached->uploaded_revision = uniform.revision;
                    }
                    continue;
                }
                const auto active = program.uniforms.find(uniform.name);
                if (active == program.uniforms.end())
                    continue;
                upload_uniform(active->second, uniform);
                *cached = { uniform.name, active->second, true, uniform.revision };
            }
            program.uploaded_uniforms_revision = uniforms.revision();
        }

        void upload_uniform(
            const Uniform& active, const GlesProgramState::UniformValue& value)
        {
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
        EglAndroidProgramTarget::Samples pending_samples_;
#endif
        std::shared_ptr<EglDisplayOwner> display_owner_;
        EGLDisplay display_ { EGL_NO_DISPLAY };
        EGLContext context_ { EGL_NO_CONTEXT };
        EGLSurface surface_ { EGL_NO_SURFACE };
        GLuint attribute_buffer_ { };
        GLuint index_buffer_ { };
        GLuint flip_read_framebuffer_ { };
        std::array<GLuint, gles_abi::programmable_texture_unit_count> samplers_ { };
        std::array<GLuint, gles_abi::uniform_bindings> uniform_buffers_ { };
        GLenum texture_format_ { GL_RGBA };
        Es3Functions es3_;
        static_assert(gles_abi::maximum_vertex_attributes <= 32);
        std::uint32_t enabled_arrays_ {};
        GLuint attribute_count_ { };
        int host_es_major_version_ { 2 };
        bool anisotropy_ { };
        bool native_framebuffer_fetch_ {}, uint_indices_ {};
        GLint fetch_texture_unit_ { -1 };
        std::string name_;
        mutable std::mutex mutex_;
        std::map<std::uint32_t, Program> programs_;
        std::unordered_map<std::uint32_t, Texture> textures_;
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
