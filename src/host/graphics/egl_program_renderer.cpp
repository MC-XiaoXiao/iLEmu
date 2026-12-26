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
#include <stdexcept>
#include <unordered_map>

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
        PFNGLPROGRAMPARAMETERIPROC ProgramParameteri { };
        PFNGLGETPROGRAMBINARYPROC GetProgramBinary { };
        PFNGLPROGRAMBINARYPROC ProgramBinary { };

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
            resolve(ProgramParameteri, "glProgramParameteri");
            resolve(GetProgramBinary, "glGetProgramBinary");
            resolve(ProgramBinary, "glProgramBinary");
        }
    };

    struct SharedProgramBinary {
        GLenum format { };
        std::vector<std::byte> bytes;
        std::uint64_t last_used { };
    };

    class ProgramBinaryCache {
    public:
        static ProgramBinaryCache& instance()
        {
            static ProgramBinaryCache cache;
            return cache;
        }

        bool lookup(const std::string& key, GLenum& format,
            std::vector<std::byte>& bytes)
        {
            std::lock_guard lock { mutex_ };
            const auto found = entries_.find(key);
            if (found == entries_.end())
                return false;
            found->second.last_used = ++use_sequence_;
            format = found->second.format;
            bytes = found->second.bytes;
            return true;
        }

        void store(std::string key, GLenum format, std::vector<std::byte> bytes)
        {
            constexpr std::size_t maximum_entries = 256U;
            constexpr std::size_t maximum_binary_bytes = 4U * 1024U * 1024U;
            if (bytes.empty() || bytes.size() > maximum_binary_bytes)
                return;
            std::lock_guard lock { mutex_ };
            if (entries_.size() >= maximum_entries && !entries_.contains(key)) {
                auto oldest = entries_.begin();
                for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                    if (it->second.last_used < oldest->second.last_used)
                        oldest = it;
                }
                entries_.erase(oldest);
            }
            entries_.insert_or_assign(std::move(key),
                SharedProgramBinary { format, std::move(bytes), ++use_sequence_ });
        }

    private:
        std::mutex mutex_;
        std::unordered_map<std::string, SharedProgramBinary> entries_;
        std::uint64_t use_sequence_ { };
    };

    std::string make_program_binary_key(std::string_view renderer,
        int es_major, std::string_view vertex, std::string_view fragment,
        const std::map<std::string, std::uint32_t, std::less<>>& bindings)
    {
        std::string key;
        key.reserve(renderer.size() + vertex.size() + fragment.size() + 64U);
        key.append(renderer);
        key.push_back('\0');
        key.append(std::to_string(es_major));
        key.push_back('\0');
        key.append(std::to_string(vertex.size()));
        key.push_back(':');
        key.append(vertex);
        key.push_back('\0');
        key.append(std::to_string(fragment.size()));
        key.push_back(':');
        key.append(fragment);
        key.push_back('\0');
        for (const auto& [attr, loc] : bindings) {
            key.append(attr);
            key.push_back('=');
            key.append(std::to_string(loc));
            key.push_back(';');
        }
        return key;
    }

    struct TransparentStringHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view value) const noexcept
        {
            return std::hash<std::string_view> { }(value);
        }
    };

    class EglProgramRenderer final : public GlesProgramRenderer {
        struct Uniform {
            GLint location;
            GLenum type;
        };
        struct UniformEntry {
            std::string name;
            Uniform uniform;
        };
        struct Program {
            GLuint object { };
            std::vector<UniformEntry> uniform_entries;
            std::unordered_map<std::string, std::size_t, TransparentStringHash,
                std::equal_to<>>
                uniforms;
            // Fast guest location -> uniform_entries index cache (-2 unknown,
            // -1 inactive, >= 0 index).
            std::vector<std::int32_t> location_cache;
            std::uint64_t last_uploaded_generation { };
            bool verified_once { };
            GLint fetch_sampler { -1 }, fetch_inverse_size { -1 };
        };
        struct GlStateCache {
            bool valid { };
            GLuint program { };
            GLuint framebuffer { };
            bool viewport_valid { };
            std::array<GLint, 4> viewport { };
            bool scissor_enabled { };
            bool scissor_valid { };
            std::array<GLint, 4> scissor_box { };
            GLfloat line_width { 1.0F };
            bool blend_enabled { };
            std::array<GLfloat, 4> blend_color { 0.0F, 0.0F, 0.0F, 0.0F };
            GLenum blend_src_rgb { GL_ONE }, blend_dst_rgb { GL_ZERO };
            GLenum blend_src_alpha { GL_ONE }, blend_dst_alpha { GL_ZERO };
            GLenum blend_eq_rgb { GL_FUNC_ADD }, blend_eq_alpha { GL_FUNC_ADD };
            bool poly_offset_enabled { };
            GLfloat poly_factor { 0.0F }, poly_units { 0.0F };
            bool stencil_enabled { };
            GLenum stencil_func_front { GL_ALWAYS }, stencil_func_back { GL_ALWAYS };
            GLint stencil_ref_front { 0 }, stencil_ref_back { 0 };
            GLuint stencil_mask_front { ~0U }, stencil_mask_back { ~0U };
            GLenum stencil_fail_front { GL_KEEP }, stencil_zfail_front { GL_KEEP },
                stencil_zpass_front { GL_KEEP };
            GLenum stencil_fail_back { GL_KEEP }, stencil_zfail_back { GL_KEEP },
                stencil_zpass_back { GL_KEEP };
            GLuint stencil_writemask_front { ~0U }, stencil_writemask_back { ~0U };
            bool cull_enabled { };
            GLenum cull_mode { GL_BACK }, front_face { GL_CCW };
            std::array<bool, 4> color_mask { true, true, true, true };
            GLfloat depth_near { 0.0F }, depth_far { 1.0F };
            bool depth_write { true };
            GLenum depth_func { GL_LESS };
            bool depth_enabled { };
            std::uint32_t enabled_attrib_mask { };
            GLuint array_buffer { };
            GLuint element_array_buffer { };
            GLuint active_texture { 0U };
            std::array<GLuint, 4U * gles_abi::programmable_texture_unit_count>
                bound_textures { };
            bool textures_known { true };

            void clear_deleted_texture(GLuint id) noexcept
            {
                if (!id)
                    return;
                for (auto& bound : bound_textures) {
                    if (bound == id)
                        bound = 0;
                }
            }
        };
        struct Target {
            GLuint framebuffer { }, color { }, depth { };
            GLuint attached_color { };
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
            EglFramebufferFetch fetch;
            std::unique_ptr<EglProgramTarget> shared_target;
        };
        // Indexed bindings survive both glUseProgram and framebuffer changes.
        // Unwind even partially installed draws before releasing the context.
        struct DrawBindings {
            const Es3Functions& api;
            const GlesProgramDraw& draw;
            GLuint attribute_count;
            GlStateCache& state_cache;
            bool dedicated_thread;
#if defined(__ANDROID__) || defined(__linux__)
            std::array<std::unique_ptr<EglProgramTarget>,
                gles_abi::programmable_texture_unit_count>
                import_targets { };
            std::array<GLuint, gles_abi::programmable_texture_unit_count> imports { };
#endif

            ~DrawBindings()
            {
#if defined(__ANDROID__) || defined(__linux__)
                bool flushed = false;
                for (auto& target : import_targets)
                    if (target && target->queue_release())
                        flushed = true;
                if (flushed)
                    glFlush();
                for (auto& target : import_targets)
                    target.reset();
                for (const auto texture : imports) {
                    if (texture) {
                        state_cache.clear_deleted_texture(texture);
                        glDeleteTextures(1, &texture);
                    }
                }
#endif
                if (api.BindSampler)
                    for (GLuint i = 0; i < draw.samplers.size(); ++i)
                        if (draw.samplers[i])
                            api.BindSampler(i, 0);
                if (api.BindBufferBase)
                    for (const auto& block : draw.uniform_buffers)
                        if (block.binding < gles_abi::uniform_bindings)
                            api.BindBufferBase(GL_UNIFORM_BUFFER, block.binding, 0);
                if (api.VertexAttribDivisor)
                    for (const auto& attribute : draw.attributes)
                        if (attribute.divisor && attribute.location < attribute_count)
                            api.VertexAttribDivisor(attribute.location, 0);
                if (state_cache.active_texture != 0U) {
                    glActiveTexture(GL_TEXTURE0);
                    state_cache.active_texture = 0U;
                }
                if (!dedicated_thread) {
                    if (!state_cache.valid || state_cache.framebuffer != 0U) {
                        glBindFramebuffer(GL_FRAMEBUFFER, 0);
                        state_cache.framebuffer = 0U;
                    }
                }
            }
        };
        // The cached primary image always occupies slot zero between draws.
        // Restore it even on a failed upload or draw.
        struct DrawBuffers {
            const Es3Functions& api;
            Target& target;
            GlStateCache& state_cache;
            std::array<GLuint, gles_abi::draw_buffer_count> textures { };
            std::uint32_t primary { };
            bool active { };

            ~DrawBuffers()
            {
                if (!active)
                    return;
                glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
                state_cache.framebuffer = target.framebuffer;
                for (auto i = 1U; i < textures.size(); ++i) {
                    if (textures[i] || i == primary)
                        glFramebufferTexture2D(GL_FRAMEBUFFER,
                            GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, 0, 0);
                    if (textures[i]) {
                        state_cache.clear_deleted_texture(textures[i]);
                        glDeleteTextures(1, &textures[i]);
                    }
                }
                if (primary) {
                    const GLuint primary_color =
                        target.shared_target && target.shared_target->cached_texture()
                            ? target.shared_target->cached_texture()
                            : target.color;
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                        GL_TEXTURE_2D, primary_color, 0);
                    target.attached_color = primary_color;
                }
                constexpr GLenum first = GL_COLOR_ATTACHMENT0;
                api.DrawBuffers(1, &first);
                api.ReadBuffer(first);
            }
        };
        struct CachedTextureParams {
            bool valid { };
            GLuint min_filter { }, mag_filter { };
            GLuint wrap_s { }, wrap_t { }, wrap_r { };
            GLuint compare_mode { }, compare_func { };
            GLfloat min_lod { }, max_lod { }, max_anisotropy { };
            GLuint base_level { }, max_level { };
            std::array<GLuint, 4> swizzle { };
            bool operator==(const CachedTextureParams&) const = default;
        };
        struct Texture {
            GLuint object { };
            std::map<std::uint32_t, std::uint64_t> revisions;
            std::map<std::uint32_t, std::size_t> sizes;
            std::size_t total_bytes { };
            CachedTextureParams params;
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
                    if (es3_.ProgramParameteri && es3_.GetProgramBinary &&
                        es3_.ProgramBinary) {
                        GLint binary_formats { };
                        glGetIntegerv(
                            GL_NUM_PROGRAM_BINARY_FORMATS, &binary_formats);
                        program_binary_supported_ = binary_formats > 0;
                    }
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
#if defined(__linux__) && !defined(__ANDROID__)
                fd_import_cache_.clear();
#endif
                if (es3_.DeleteSamplers)
                    es3_.DeleteSamplers(static_cast<GLsizei>(samplers_.size()),
                        samplers_.data());
                glDeleteBuffers(static_cast<GLsizei>(uniform_buffers_.size()),
                    uniform_buffers_.data());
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
            Program program;
            bool loaded_from_binary = false;
            std::string binary_key;
            if (program_binary_supported_) {
                binary_key = make_program_binary_key(
                    name_, host_es_major_version_, vertex, fetch.fragment, bindings);
                GLenum binary_format { };
                std::vector<std::byte> binary_bytes;
                if (ProgramBinaryCache::instance().lookup(
                        binary_key, binary_format, binary_bytes)) {
                    program.object = glCreateProgram();
                    es3_.ProgramBinary(program.object, binary_format,
                        binary_bytes.data(),
                        static_cast<GLsizei>(binary_bytes.size()));
                    GLint linked { };
                    glGetProgramiv(program.object, GL_LINK_STATUS, &linked);
                    if (linked) {
                        loaded_from_binary = true;
                    } else {
                        glDeleteProgram(program.object);
                        program.object = 0;
                        while (glGetError() != GL_NO_ERROR) { }
                    }
                }
            }
            if (!loaded_from_binary) {
                const auto vs = compile(GL_VERTEX_SHADER, vertex);
                const auto fs = compile(GL_FRAGMENT_SHADER, fetch.fragment);
                if (!vs || !fs) {
                    if (vs)
                        glDeleteShader(vs);
                    if (fs)
                        glDeleteShader(fs);
                    return result;
                }
                program.object = glCreateProgram();
                if (program_binary_supported_) {
                    es3_.ProgramParameteri(program.object,
                        GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
                }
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
                if (program_binary_supported_ && !binary_key.empty()) {
                    GLint binary_length { };
                    glGetProgramiv(
                        program.object, GL_PROGRAM_BINARY_LENGTH, &binary_length);
                    if (binary_length > 0 &&
                        binary_length <= 4 * 1024 * 1024) {
                        std::vector<std::byte> binary_bytes(
                            static_cast<std::size_t>(binary_length));
                        GLsizei written { };
                        GLenum format { };
                        es3_.GetProgramBinary(program.object, binary_length,
                            &written, &format, binary_bytes.data());
                        if (written > 0 && written <= binary_length) {
                            binary_bytes.resize(static_cast<std::size_t>(written));
                            ProgramBinaryCache::instance().store(
                                std::move(binary_key), format,
                                std::move(binary_bytes));
                        }
                    }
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
                const auto entry_index = program.uniform_entries.size();
                if (program.uniforms.try_emplace(key, entry_index).second) {
                    program.uniform_entries.push_back(
                        UniformEntry { std::move(key), Uniform { location, type } });
                }
            }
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
            Binding binding { *this };
            if (!binding)
                return false;
            const auto program = programs_.find(draw.program);
            if (program == programs_.end() || !draw.state ||
                (!frame.pixels.empty() &&
                    frame.pixels.size() !=
                        static_cast<std::size_t>(frame.width) * frame.height))
                return false;
            if (frame.pixels.empty() && !input && !targets_.contains(key))
                return false;
            DrawBindings bindings {
                es3_, draw, attribute_count_, gl_state_, dedicated_thread_
            };
            auto& target = targets_[key];
            target.inverted_vertical = state.render_target_inverted_vertical;
            target.last_used = ++use_sequence_;
            const bool replaced = target.width != frame.width ||
                                  target.height != frame.height ||
                                  target.stencil != draw.stencil_attachment;
            const bool captured = static_cast<bool>(input);
            bool fbo_dirty = replaced;
            const bool fetch = program->second.fetch_sampler >= 0;
            const bool check_gl_error = replaced || captured || fetch ||
                !draw.color_outputs.empty() || !program->second.verified_once;
            if (check_gl_error)
                while (glGetError() != GL_NO_ERROR) { }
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
                bind_texture_slot(0U, GL_TEXTURE_2D, target.color);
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
                target.attached_color = target.color;
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                    GL_RENDERBUFFER, target.depth);
                if (target.stencil)
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER,
                        GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, target.depth);
            }
            const auto replace_color = [&] {
                gl_state_.clear_deleted_texture(target.color);
                glDeleteTextures(1, &target.color);
                glGenTextures(1, &target.color);
                bind_texture_slot(0U, GL_TEXTURE_2D, target.color);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(
                    GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                bind_framebuffer(target.framebuffer);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                    GL_TEXTURE_2D, target.color, 0);
                target.attached_color = target.color;
                fbo_dirty = true;
            };
            if (input) {
                set_active_texture(0U);
#if defined(__ANDROID__)
                bind_texture_slot(0U, GL_TEXTURE_2D, target.color);
                target.shared_target =
                    std::make_unique<EglAndroidProgramTarget>(
                        display_, display_owner_, std::move(input));
                fbo_dirty = true;
#elif defined(__linux__)
                // Reuse the cached GL texture/memory/semaphores imported from
                // the pooled Vulkan allocation instead of re-importing per draw.
                if (target.shared_target &&
                    gl_state_.framebuffer == target.framebuffer)
                    bind_framebuffer(0U);
                target.shared_target.reset();
                gl_state_.bound_textures[0U] = 0U;
                target.shared_target = std::make_unique<EglFdProgramTarget>(
                    fd_import_cache_, std::move(input));
                sync_fd_import_deletions();
                const GLuint attached = target.shared_target->cached_texture();
                gl_state_.bound_textures[0U] = attached;
                bind_framebuffer(target.framebuffer);
                if (target.attached_color != attached) {
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                        GL_TEXTURE_2D, attached, 0);
                    target.attached_color = attached;
                    fbo_dirty = true;
                }
#endif
            } else if (!frame.pixels.empty() && target.shared_target) {
                const bool immutable =
                    target.shared_target->immutable_storage();
                const bool used_cached =
                    target.shared_target->cached_texture() != 0U;
                if (gl_state_.framebuffer == target.framebuffer)
                    bind_framebuffer(0U);
                target.shared_target.reset();
                bind_texture_slot(0U, GL_TEXTURE_2D, target.color);
                if (used_cached) {
                    bind_framebuffer(target.framebuffer);
                    if (target.attached_color != target.color) {
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, target.color, 0);
                        target.attached_color = target.color;
                        fbo_dirty = true;
                    }
                } else if (immutable) {
                    replace_color();
                }
                glTexImage2D(GL_TEXTURE_2D, 0,
                    static_cast<GLint>(texture_format_),
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), 0, texture_format_,
                    GL_UNSIGNED_BYTE, nullptr);
            }
            bind_framebuffer(target.framebuffer);
            if (fbo_dirty && glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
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
            if (!frame.pixels.empty()) {
                const auto* pixels =
                    upload_pixels(frame.pixels, rgba_, frame.width,
                        frame.height, !state.render_target_inverted_vertical);
                bind_texture_slot(0U, GL_TEXTURE_2D, target.color);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                    static_cast<GLsizei>(frame.width),
                    static_cast<GLsizei>(frame.height), texture_format_,
                    GL_UNSIGNED_BYTE, pixels);
            }
            DrawBuffers outputs { es3_, target, gl_state_ };
            if (draw.primary_slot || !draw.color_outputs.empty()) {
                if (!bind_draw_buffers(outputs, draw))
                    return false;
            }
            use_program(program->second.object);
            set_viewport(state.viewport_x, state.viewport_y,
                static_cast<GLsizei>(state.viewport_width),
                static_cast<GLsizei>(state.viewport_height));
            set_scissor_enabled(state.scissor_enabled);
            if (state.scissor_enabled) {
                set_scissor_box(state.scissor_box[0], state.scissor_box[1],
                    state.scissor_box[2], state.scissor_box[3]);
            }
            set_line_width(state.line_width);
            const auto& color = state.blend_color;
            set_blend_enabled(state.blend_enabled);
            if (state.blend_enabled) {
                set_blend_color(color[0], color[1], color[2], color[3]);
                const auto alpha = state.blend_alpha.value_or(
                    std::array { state.blend_source, state.blend_destination });
                set_blend_func_separate(state.blend_source,
                    state.blend_destination, alpha[0], alpha[1]);
                set_blend_equation_separate(
                    state.blend_equation_rgb, state.blend_equation_alpha);
            }
            const bool poly_offset_enabled =
                state.polygon_factor != 0 || state.polygon_units != 0;
            set_poly_offset_enabled(poly_offset_enabled);
            if (poly_offset_enabled)
                set_poly_offset(state.polygon_factor, state.polygon_units);
            const auto clear_box = [&](const auto& box) {
                set_scissor_enabled(box.has_value());
                if (box)
                    set_scissor_box((*box)[0], (*box)[1], (*box)[2], (*box)[3]);
            };
            const auto restore_scissor = [&] {
                set_scissor_enabled(state.scissor_enabled);
                if (state.scissor_enabled) {
                    set_scissor_box(state.scissor_box[0], state.scissor_box[1],
                        state.scissor_box[2], state.scissor_box[3]);
                }
            };
            if (target.stencil &&
                (target.stencil_identity.lock() != draw.stencil_identity ||
                    target.stencil_generation != draw.stencil_generation)) {
                const bool changed =
                    target.stencil_identity.lock() != draw.stencil_identity;
                target.stencil_identity = draw.stencil_identity;
                if (changed) {
                    set_scissor_enabled(false);
                    set_stencil_mask_both(0xffU);
                    glClearStencil(0);
                    glClear(GL_STENCIL_BUFFER_BIT);
                    target.stencil_generation = 0;
                }
                if (draw.stencil_clears) {
                    for (const auto& clear : *draw.stencil_clears) {
                        if (clear.generation <= target.stencil_generation)
                            continue;
                        clear_box(clear.scissor);
                        set_stencil_mask_both(clear.mask);
                        glClearStencil(static_cast<GLint>(clear.value));
                        glClear(GL_STENCIL_BUFFER_BIT);
                    }
                } else {
                    clear_box(draw.stencil_clear_scissor);
                    set_stencil_mask_both(draw.stencil_clear_mask);
                    glClearStencil(static_cast<GLint>(draw.stencil_clear));
                    glClear(GL_STENCIL_BUFFER_BIT);
                }
                target.stencil_generation = draw.stencil_generation;
                restore_scissor();
            }
            const bool stencil_enabled = state.stencil_test && target.stencil;
            set_stencil_enabled(stencil_enabled);
            if (stencil_enabled) {
                set_stencil_func(state.stencil_func_front,
                    state.stencil_ref_front, state.stencil_value_mask_front,
                    state.stencil_func_back, state.stencil_ref_back,
                    state.stencil_value_mask_back);
                set_stencil_op(state.stencil_fail_front,
                    state.stencil_zfail_front, state.stencil_zpass_front,
                    state.stencil_fail_back, state.stencil_zfail_back,
                    state.stencil_zpass_back);
                set_stencil_mask_separate(state.stencil_writemask_front,
                    state.stencil_writemask_back);
            }
            set_cull_enabled(state.cull_enabled);
            if (state.cull_enabled) {
                set_cull_mode(state.cull_mode);
                set_front_face(state.front_face);
            }
            set_color_mask(state.color_mask[0], state.color_mask[1],
                state.color_mask[2], state.color_mask[3]);
            set_depth_range(state.depth.range_near, state.depth.range_far);
            set_depth_mask(draw.depth_write);
            set_depth_enabled(draw.depth_test);
            if (draw.depth_test)
                set_depth_func(draw.depth_function);
            const auto depth_generation =
                state.depth.attachment
                    ? (state.depth.clears && !state.depth.clears->empty()
                              ? state.depth.clears->back().generation
                              : 0U)
                    : draw.depth_generation;
            const bool changed =
                target.depth_identity.lock() != state.depth.attachment;
            if (changed || target.depth_generation != depth_generation) {
                set_depth_mask(true);
                if (changed || !state.depth.attachment) {
                    set_scissor_enabled(false);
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
                set_depth_mask(draw.depth_write);
                target.depth_identity = state.depth.attachment;
                target.depth_generation = depth_generation;
            }
            auto& host_program = program->second;
            const auto uniform_gen = draw.state->uniform_generation;
            if (uniform_gen == 0U ||
                host_program.last_uploaded_generation != uniform_gen) {
                for (const auto& [location, uniform] : draw.state->uniforms) {
                    const Uniform* active = nullptr;
                    if (location >= 0 && location < 256) {
                        const auto loc_idx = static_cast<std::size_t>(location);
                        if (loc_idx < host_program.location_cache.size()) {
                            const auto cached_idx =
                                host_program.location_cache[loc_idx];
                            if (cached_idx >= 0) {
                                const auto& entry =
                                    host_program.uniform_entries[static_cast<
                                        std::size_t>(cached_idx)];
                                if (entry.name == uniform.name)
                                    active = &entry.uniform;
                            } else if (cached_idx == -1) {
                                continue;
                            }
                        }
                    }
                    if (!active) {
                        const auto found =
                            host_program.uniforms.find(uniform.name);
                        const std::int32_t entry_idx =
                            found == host_program.uniforms.end()
                                ? -1
                                : static_cast<std::int32_t>(found->second);
                        if (location >= 0 && location < 256) {
                            const auto loc_idx =
                                static_cast<std::size_t>(location);
                            if (loc_idx >= host_program.location_cache.size())
                                host_program.location_cache.resize(
                                    loc_idx + 1U, -2);
                            host_program.location_cache[loc_idx] = entry_idx;
                        }
                        if (entry_idx < 0)
                            continue;
                        active = &host_program
                                      .uniform_entries[static_cast<std::size_t>(
                                          entry_idx)]
                                      .uniform;
                    }
                    upload_uniform(*active, uniform);
                }
                host_program.last_uploaded_generation = uniform_gen;
            }
            if (!bind_uniform_buffers(host_program.object, draw) ||
                !bind_textures(draw, state, bindings))
                return false;
            attributes_.clear();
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
            if (!gl_state_.valid || gl_state_.array_buffer != attribute_buffer_) {
                glBindBuffer(GL_ARRAY_BUFFER, attribute_buffer_);
                gl_state_.array_buffer = attribute_buffer_;
            }
            glBufferData(GL_ARRAY_BUFFER,
                static_cast<GLsizeiptr>(attributes_.size()), attributes_.data(),
                GL_STREAM_DRAW);
            const bool wide = !draw.indices_u32.empty();
            if (wide && !uint_indices_)
                return false;
            const auto indices =
                wide ? std::as_bytes(std::span { draw.indices_u32 })
                     : std::as_bytes(std::span { draw.indices });
            const auto type =
                static_cast<GLenum>(wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT);
            if (!indices.empty()) {
                if (!gl_state_.valid ||
                    gl_state_.element_array_buffer != index_buffer_) {
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, index_buffer_);
                    gl_state_.element_array_buffer = index_buffer_;
                }
                glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                    static_cast<GLsizeiptr>(indices.size()), indices.data(),
                    GL_STREAM_DRAW);
            }
            const bool instanced =
                draw.instance_count > 1 && !fetch && es3_.VertexAttribDivisor &&
                es3_.DrawArraysInstanced && es3_.DrawElementsInstanced;
            const auto count = static_cast<GLsizei>(draw.vertex_count);
            const auto instances = static_cast<GLsizei>(draw.instance_count);
            for (auto instance = 0U;
                instance < (instanced ? 1U : draw.instance_count); ++instance) {
                std::uint32_t wanted_attribs = 0U;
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
                    wanted_attribs |= std::uint32_t { 1 } << location;
                    if (!(gl_state_.enabled_attrib_mask &
                            (std::uint32_t { 1 } << location))) {
                        glEnableVertexAttribArray(location);
                        gl_state_.enabled_attrib_mask |=
                            std::uint32_t { 1 } << location;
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
                    const auto* pointer = reinterpret_cast<const void*>(start);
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
                auto to_disable =
                    gl_state_.enabled_attrib_mask & ~wanted_attribs;
                while (to_disable) {
                    const auto bit =
                        static_cast<GLuint>(std::countr_zero(to_disable));
                    glDisableVertexAttribArray(bit);
                    to_disable &= to_disable - 1U;
                }
                gl_state_.enabled_attrib_mask = wanted_attribs;
                if (fetch) {
                    glUniform1i(
                        host_program.fetch_sampler, fetch_texture_unit_);
                    glUniform2f(host_program.fetch_inverse_size,
                        1.0F / static_cast<float>(frame.width),
                        1.0F / static_cast<float>(frame.height));
                    const bool ok = target.fetch.draw(mode, draw.vertex_count,
                        draw.indices, draw.indices_u32, index_buffer_,
                        static_cast<GLuint>(fetch_texture_unit_),
                        frame.width, frame.height, state.scissor_enabled,
                        state.scissor_box, uint_indices_);
                    gl_state_.active_texture = ~0U;
                    gl_state_.element_array_buffer = index_buffer_;
                    if (!ok)
                        return false;
                } else if (indices.empty()) {
                    if (instanced)
                        es3_.DrawArraysInstanced(mode, 0, count, instances);
                    else
                        glDrawArrays(mode, 0, count);
                } else if (instanced) {
                    es3_.DrawElementsInstanced(
                        mode, count, type, nullptr, instances);
                } else {
                    glDrawElements(mode, count, type, nullptr);
                }
            }
            if (check_gl_error) {
                if (glGetError() != GL_NO_ERROR)
                    return false;
                host_program.verified_once = true;
            }
            for (const auto& output : draw.color_outputs) {
                es3_.ReadBuffer(GL_COLOR_ATTACHMENT0 + output.slot);
                if (!read_pixels(
                        *output.frame, output.inverted_vertical, false))
                    return false;
            }
            gl_state_.valid = true;
            // Drivers without release control previously submitted every
            // call. Keep their GPU fed without detaching the worker context.
            if (dedicated_thread_ && flush_on_release_ &&
                ++draws_since_flush_ == maximum_draws_per_submission) {
                glFlush();
                draws_since_flush_ = 0;
            }
            if (targets_.size() > maximum_targets_ ||
                total_texture_bytes_ > texture_budget_)
                trim_caches();
            return true;
        }
        bool readback(DisplayFrame& frame, GlesRenderTargetKey key) override
        {
            std::lock_guard lock { mutex_ };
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
            if (target.shared_target) {
                if (gl_state_.framebuffer != 0U)
                    bind_framebuffer(0U);
                return target.shared_target->publish(frame);
            }
            bind_framebuffer(target.framebuffer);
            const bool success = read_pixels(
                frame, target.inverted_vertical, target.native_argb_readback);
            bind_framebuffer(0U);
            return success;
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

        void texture_parameters(GLenum target,
            const GlesResourceStore::Texture& texture,
            CachedTextureParams* cached = nullptr)
        {
            CachedTextureParams next;
            next.valid = true;
            next.min_filter = texture.min_filter;
            next.mag_filter = texture.mag_filter;
            next.wrap_s = texture.wrap_s;
            next.wrap_t = texture.wrap_t;
            next.wrap_r = texture.wrap_r;
            next.compare_mode = texture.compare_mode;
            next.compare_func = texture.compare_func;
            next.min_lod = texture.min_lod;
            next.max_lod = texture.max_lod;
            next.max_anisotropy = texture.max_anisotropy;
            if (host_es_major_version_ >= 3) {
                const auto last = texture.immutable_format
                                      ? texture.immutable_levels - 1
                                      : UINT32_MAX;
                next.base_level = std::min(last, texture.base_level);
                next.max_level =
                    texture.immutable_format
                        ? std::clamp(texture.max_level, next.base_level, last)
                        : texture.max_level;
                next.swizzle = texture.swizzle;
            }
            if (cached && *cached == next)
                return;
            sampling(target, 0, texture);
            if (host_es_major_version_ >= 3) {
                glTexParameteri(target, GL_TEXTURE_BASE_LEVEL,
                    static_cast<GLint>(next.base_level));
                glTexParameteri(target, GL_TEXTURE_MAX_LEVEL,
                    static_cast<GLint>(next.max_level));
                for (GLenum i = 0; i < 4; ++i)
                    glTexParameteri(target, GL_TEXTURE_SWIZZLE_R + i,
                        static_cast<GLint>(next.swizzle[i]));
            }
            if (cached)
                *cached = next;
        }

        bool bind_textures(const GlesProgramDraw& draw, const GlesRasterState& state,
            [[maybe_unused]] DrawBindings& bindings)
        {
            constexpr GLenum targets[] { GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP,
                GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY };
            constexpr auto units = gles_abi::programmable_texture_unit_count;
            for (GLuint i = 0; i < draw.samplers.size(); ++i) {
                if (!draw.samplers[i])
                    continue;
                if (!es3_.GenSamplers || !es3_.BindSampler ||
                    !es3_.DeleteSamplers || !es3_.SamplerParameteri ||
                    !es3_.SamplerParameterf)
                    return false;
                if (!samplers_[i])
                    es3_.GenSamplers(1, &samplers_[i]);
                sampling(0, samplers_[i], *draw.samplers[i]);
                es3_.BindSampler(i, samplers_[i]);
            }
            for (std::size_t unit = 0; unit < draw.textures.size(); ++unit) {
                const auto target = targets[unit / units];
                const bool layered = unit >= 2 * units;
                if (layered && !es3_.TexImage3D) {
                    if (draw.textures[unit])
                        return false;
                    continue;
                }
                const auto* texture =
                    state.resources && draw.textures[unit]
                        ? state.resources->texture(draw.textures[unit])
                        : nullptr;
                if (!texture) {
                    if (!gl_state_.textures_known ||
                        gl_state_.bound_textures[unit] != 0U) {
                        bind_texture_slot(unit, target, 0U);
                    }
                    continue;
                }
#if defined(__ANDROID__) || defined(__linux__)
                if (unit < units && draw.sampled_images[unit]) {
                    // Use draw-local names, independent of the revision cache.
                    // The imported image owns its fence until the first bind.
                    const auto& image = draw.sampled_images[unit];
                    if (image->identity() != program_target_identity())
                        return false;
                    std::size_t first = 0;
                    while (first < unit && draw.sampled_images[first] != image)
                        ++first;
#if defined(__ANDROID__)
                    auto& object = bindings.imports[first];
                    if (object) {
                        bind_texture_slot(unit, GL_TEXTURE_2D, object);
                    } else {
                        glGenTextures(1, &object);
                        bind_texture_slot(unit, GL_TEXTURE_2D, object);
                        bindings.import_targets[first] =
                            std::make_unique<EglAndroidProgramTarget>(
                                display_, display_owner_, image);
                        texture_parameters(target, *texture);
                    }
#else
                    if (bindings.import_targets[first]) {
                        bind_texture_slot(unit, GL_TEXTURE_2D,
                            bindings.import_targets[first]->cached_texture());
                    } else {
                        set_active_texture(static_cast<GLuint>(unit % units));
                        gl_state_.bound_textures[unit] = 0U;
                        bindings.import_targets[first] =
                            std::make_unique<EglFdProgramTarget>(
                                fd_import_cache_, image);
                        sync_fd_import_deletions();
                        const GLuint tex =
                            bindings.import_targets[first]->cached_texture();
                        gl_state_.bound_textures[unit] = tex;
                        texture_parameters(target, *texture);
                    }
#endif
                    continue;
                }
#endif
                auto& host = textures_[texture->name];
                host.last_used = use_sequence_;
                if (std::ranges::any_of(host.revisions, [&](const auto& entry) {
                        return !texture->levels.contains(entry.first);
                    })) {
                    gl_state_.clear_deleted_texture(host.object);
                    glDeleteTextures(1, &host.object);
                    host.object = 0;
                    host.revisions.clear();
                    host.sizes.clear();
                    total_texture_bytes_ -= host.total_bytes;
                    host.total_bytes = 0;
                    host.params = { };
                }
                if (!host.object)
                    glGenTextures(1, &host.object);
                bind_texture_slot(unit, target, host.object);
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
                        const auto previous = host.revisions.find(slice);
                        dirty |= previous == host.revisions.end() ||
                                 previous->second != it->second.revision;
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
                        host.revisions[slice] = part.revision;
                        const auto new_size = part.texels
                                                  ? part.texels->size()
                                                  : part.pixels().size_bytes();
                        auto& prev_size = host.sizes[slice];
                        total_texture_bytes_ += new_size - prev_size;
                        host.total_bytes += new_size - prev_size;
                        prev_size = new_size;
                    }
                }
                texture_parameters(target, *texture, &host.params);
            }
            gl_state_.textures_known = true;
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
                bind_texture_slot(0U, GL_TEXTURE_2D, texture);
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
        void trim_caches()
        {
            while (targets_.size() > maximum_targets_) {
                const auto oldest = std::min_element(targets_.begin(),
                    targets_.end(), [](const auto& a, const auto& b) {
                        return a.second.last_used < b.second.last_used;
                    });
                destroy(oldest->second);
                targets_.erase(oldest);
            }
            while (total_texture_bytes_ > texture_budget_ &&
                   textures_.size() > 1U) {
                const auto oldest = std::min_element(textures_.begin(),
                    textures_.end(), [](const auto& a, const auto& b) {
                        return a.second.last_used < b.second.last_used;
                    });
                total_texture_bytes_ -= oldest->second.total_bytes;
                gl_state_.clear_deleted_texture(oldest->second.object);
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
        void use_program(GLuint object)
        {
            if (!gl_state_.valid || gl_state_.program != object) {
                glUseProgram(object);
                gl_state_.program = object;
            }
        }
        void bind_framebuffer(GLuint fbo)
        {
            if (!gl_state_.valid || gl_state_.framebuffer != fbo) {
                glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                gl_state_.framebuffer = fbo;
            }
        }
        void set_active_texture(GLuint unit)
        {
            if (gl_state_.active_texture != unit) {
                glActiveTexture(GL_TEXTURE0 + unit);
                gl_state_.active_texture = unit;
            }
        }
        void bind_texture_slot(std::size_t slot, GLenum target, GLuint object)
        {
            constexpr auto units = gles_abi::programmable_texture_unit_count;
            set_active_texture(static_cast<GLuint>(slot % units));
            if (!gl_state_.textures_known ||
                gl_state_.bound_textures[slot] != object) {
                glBindTexture(target, object);
                gl_state_.bound_textures[slot] = object;
            }
        }
#if defined(__linux__) && !defined(__ANDROID__)
        void sync_fd_import_deletions() noexcept
        {
            const auto gen = fd_import_cache_.texture_delete_generation();
            if (gen != fd_delete_generation_) {
                fd_delete_generation_ = gen;
                gl_state_.textures_known = false;
                gl_state_.bound_textures.fill(0U);
            }
        }
#endif
        void set_viewport(GLint x, GLint y, GLsizei w, GLsizei h)
        {
            const std::array<GLint, 4> next { x, y, w, h };
            if (!gl_state_.viewport_valid || gl_state_.viewport != next) {
                glViewport(x, y, w, h);
                gl_state_.viewport = next;
                gl_state_.viewport_valid = true;
            }
        }
        void set_scissor_enabled(bool enabled)
        {
            if (!gl_state_.valid || gl_state_.scissor_enabled != enabled) {
                set_enabled(GL_SCISSOR_TEST, enabled);
                gl_state_.scissor_enabled = enabled;
            }
        }
        void set_scissor_box(GLint x, GLint y, GLint w, GLint h)
        {
            const std::array<GLint, 4> next { x, y, w, h };
            if (!gl_state_.scissor_valid || gl_state_.scissor_box != next) {
                glScissor(x, y, w, h);
                gl_state_.scissor_box = next;
                gl_state_.scissor_valid = true;
            }
        }
        void set_line_width(GLfloat width)
        {
            if (!gl_state_.valid || gl_state_.line_width != width) {
                glLineWidth(width);
                gl_state_.line_width = width;
            }
        }
        void set_blend_enabled(bool enabled)
        {
            if (!gl_state_.valid || gl_state_.blend_enabled != enabled) {
                set_enabled(GL_BLEND, enabled);
                gl_state_.blend_enabled = enabled;
            }
        }
        void set_blend_color(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
        {
            const std::array<GLfloat, 4> next { r, g, b, a };
            if (!gl_state_.valid || gl_state_.blend_color != next) {
                glBlendColor(r, g, b, a);
                gl_state_.blend_color = next;
            }
        }
        void set_blend_func_separate(
            GLenum sr, GLenum dr, GLenum sa, GLenum da)
        {
            if (!gl_state_.valid || gl_state_.blend_src_rgb != sr ||
                gl_state_.blend_dst_rgb != dr ||
                gl_state_.blend_src_alpha != sa ||
                gl_state_.blend_dst_alpha != da) {
                glBlendFuncSeparate(sr, dr, sa, da);
                gl_state_.blend_src_rgb = sr;
                gl_state_.blend_dst_rgb = dr;
                gl_state_.blend_src_alpha = sa;
                gl_state_.blend_dst_alpha = da;
            }
        }
        void set_blend_equation_separate(GLenum rgb, GLenum alpha)
        {
            if (!gl_state_.valid || gl_state_.blend_eq_rgb != rgb ||
                gl_state_.blend_eq_alpha != alpha) {
                glBlendEquationSeparate(rgb, alpha);
                gl_state_.blend_eq_rgb = rgb;
                gl_state_.blend_eq_alpha = alpha;
            }
        }
        void set_poly_offset_enabled(bool enabled)
        {
            if (!gl_state_.valid || gl_state_.poly_offset_enabled != enabled) {
                set_enabled(GL_POLYGON_OFFSET_FILL, enabled);
                gl_state_.poly_offset_enabled = enabled;
            }
        }
        void set_poly_offset(GLfloat factor, GLfloat units)
        {
            if (!gl_state_.valid || gl_state_.poly_factor != factor ||
                gl_state_.poly_units != units) {
                glPolygonOffset(factor, units);
                gl_state_.poly_factor = factor;
                gl_state_.poly_units = units;
            }
        }
        void set_stencil_enabled(bool enabled)
        {
            if (!gl_state_.valid || gl_state_.stencil_enabled != enabled) {
                set_enabled(GL_STENCIL_TEST, enabled);
                gl_state_.stencil_enabled = enabled;
            }
        }
        void set_stencil_func(GLenum ff, GLint fr, GLuint fm, GLenum bf,
            GLint br, GLuint bm)
        {
            if (!gl_state_.valid || gl_state_.stencil_func_front != ff ||
                gl_state_.stencil_ref_front != fr ||
                gl_state_.stencil_mask_front != fm) {
                glStencilFuncSeparate(GL_FRONT, ff, fr, fm);
                gl_state_.stencil_func_front = ff;
                gl_state_.stencil_ref_front = fr;
                gl_state_.stencil_mask_front = fm;
            }
            if (!gl_state_.valid || gl_state_.stencil_func_back != bf ||
                gl_state_.stencil_ref_back != br ||
                gl_state_.stencil_mask_back != bm) {
                glStencilFuncSeparate(GL_BACK, bf, br, bm);
                gl_state_.stencil_func_back = bf;
                gl_state_.stencil_ref_back = br;
                gl_state_.stencil_mask_back = bm;
            }
        }
        void set_stencil_op(GLenum ff, GLenum fz, GLenum fp, GLenum bf,
            GLenum bz, GLenum bp)
        {
            if (!gl_state_.valid || gl_state_.stencil_fail_front != ff ||
                gl_state_.stencil_zfail_front != fz ||
                gl_state_.stencil_zpass_front != fp) {
                glStencilOpSeparate(GL_FRONT, ff, fz, fp);
                gl_state_.stencil_fail_front = ff;
                gl_state_.stencil_zfail_front = fz;
                gl_state_.stencil_zpass_front = fp;
            }
            if (!gl_state_.valid || gl_state_.stencil_fail_back != bf ||
                gl_state_.stencil_zfail_back != bz ||
                gl_state_.stencil_zpass_back != bp) {
                glStencilOpSeparate(GL_BACK, bf, bz, bp);
                gl_state_.stencil_fail_back = bf;
                gl_state_.stencil_zfail_back = bz;
                gl_state_.stencil_zpass_back = bp;
            }
        }
        void set_stencil_mask_both(GLuint mask)
        {
            if (!gl_state_.valid || gl_state_.stencil_writemask_front != mask ||
                gl_state_.stencil_writemask_back != mask) {
                glStencilMask(mask);
                gl_state_.stencil_writemask_front = mask;
                gl_state_.stencil_writemask_back = mask;
            }
        }
        void set_stencil_mask_separate(GLuint front, GLuint back)
        {
            if (!gl_state_.valid || gl_state_.stencil_writemask_front != front) {
                glStencilMaskSeparate(GL_FRONT, front);
                gl_state_.stencil_writemask_front = front;
            }
            if (!gl_state_.valid || gl_state_.stencil_writemask_back != back) {
                glStencilMaskSeparate(GL_BACK, back);
                gl_state_.stencil_writemask_back = back;
            }
        }
        void set_cull_enabled(bool enabled)
        {
            if (!gl_state_.valid || gl_state_.cull_enabled != enabled) {
                set_enabled(GL_CULL_FACE, enabled);
                gl_state_.cull_enabled = enabled;
            }
        }
        void set_cull_mode(GLenum mode)
        {
            if (!gl_state_.valid || gl_state_.cull_mode != mode) {
                glCullFace(mode);
                gl_state_.cull_mode = mode;
            }
        }
        void set_front_face(GLenum face)
        {
            if (!gl_state_.valid || gl_state_.front_face != face) {
                glFrontFace(face);
                gl_state_.front_face = face;
            }
        }
        void set_color_mask(bool r, bool g, bool b, bool a)
        {
            const std::array<bool, 4> next { r, g, b, a };
            if (!gl_state_.valid || gl_state_.color_mask != next) {
                glColorMask(r, g, b, a);
                gl_state_.color_mask = next;
            }
        }
        void set_depth_range(GLfloat near_val, GLfloat far_val)
        {
            if (!gl_state_.valid || gl_state_.depth_near != near_val ||
                gl_state_.depth_far != far_val) {
                glDepthRangef(near_val, far_val);
                gl_state_.depth_near = near_val;
                gl_state_.depth_far = far_val;
            }
        }
        void set_depth_mask(bool write)
        {
            if (!gl_state_.valid || gl_state_.depth_write != write) {
                glDepthMask(write ? GL_TRUE : GL_FALSE);
                gl_state_.depth_write = write;
            }
        }
        void set_depth_func(GLenum func)
        {
            if (!gl_state_.valid || gl_state_.depth_func != func) {
                glDepthFunc(func);
                gl_state_.depth_func = func;
            }
        }
        void set_depth_enabled(bool enabled)
        {
            if (!gl_state_.valid || gl_state_.depth_enabled != enabled) {
                set_enabled(GL_DEPTH_TEST, enabled);
                gl_state_.depth_enabled = enabled;
            }
        }
        void destroy(Target& target)
        {
            target.fetch.release();
            if (target.shared_target && target.framebuffer &&
                gl_state_.framebuffer == target.framebuffer)
                bind_framebuffer(0U);
            target.shared_target.reset();
            if (target.framebuffer) {
                if (gl_state_.framebuffer == target.framebuffer)
                    gl_state_.framebuffer = 0;
                glDeleteFramebuffers(1, &target.framebuffer);
            }
            if (target.color) {
                gl_state_.clear_deleted_texture(target.color);
                glDeleteTextures(1, &target.color);
            }
            if (target.depth)
                glDeleteRenderbuffers(1, &target.depth);
        }
        void erase_bound(std::uint32_t name)
        {
            const auto found = programs_.find(name);
            if (found != programs_.end()) {
                if (gl_state_.program == found->second.object)
                    gl_state_.program = 0;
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
        std::shared_ptr<EglDisplayOwner> display_owner_;
        EGLDisplay display_ { EGL_NO_DISPLAY };
        EGLContext context_ { EGL_NO_CONTEXT };
        EGLSurface surface_ { EGL_NO_SURFACE };
        GLuint attribute_buffer_ { };
        GLuint index_buffer_ { };
        std::array<GLuint, gles_abi::programmable_texture_unit_count> samplers_ { };
        std::array<GLuint, gles_abi::uniform_bindings> uniform_buffers_ { };
        GLenum texture_format_ { GL_RGBA };
        Es3Functions es3_;
        GLuint attribute_count_ { };
        int host_es_major_version_ { 2 };
        bool program_binary_supported_ { };
        bool anisotropy_ { };
        bool native_framebuffer_fetch_ {}, uint_indices_ {};
        GLint fetch_texture_unit_ { -1 };
        std::string name_;
        mutable std::mutex mutex_;
        GlStateCache gl_state_;
        static constexpr std::size_t maximum_targets_ = 32U;
        static constexpr std::size_t texture_budget_ = 64U * 1024U * 1024U;
        std::size_t total_texture_bytes_ { };
        std::map<std::uint32_t, Program> programs_;
        std::map<std::uint32_t, Texture> textures_;
        std::map<GlesRenderTargetKey, Target> targets_;
#if defined(__linux__) && !defined(__ANDROID__)
        EglFdImportCache fd_import_cache_;
        std::uint64_t fd_delete_generation_ { };
#endif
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
