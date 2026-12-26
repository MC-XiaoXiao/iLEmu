/* SPDX-License-Identifier: MPL-2.0 */
#include "egl_fd_program_target.hpp"
#include "graphics/display.hpp"
#include "graphics/host_graphics.hpp"
#include <EGL/egl.h>
#include <GLES2/gl2ext.h>
#include <stdexcept>
#include <string>
#include <unistd.h>
namespace ilemu {
namespace {
    struct ExtProcs {
        PFNGLGENSEMAPHORESEXTPROC GenSemaphoresEXT { };
        PFNGLIMPORTSEMAPHOREFDEXTPROC ImportSemaphoreFdEXT { };
        PFNGLDELETESEMAPHORESEXTPROC DeleteSemaphoresEXT { };
        PFNGLWAITSEMAPHOREEXTPROC WaitSemaphoreEXT { };
        PFNGLSIGNALSEMAPHOREEXTPROC SignalSemaphoreEXT { };
        PFNGLGETUNSIGNEDBYTEI_VEXTPROC GetUnsignedBytei_vEXT { };
        PFNGLGETUNSIGNEDBYTEVEXTPROC GetUnsignedBytevEXT { };
        PFNGLCREATEMEMORYOBJECTSEXTPROC CreateMemoryObjectsEXT { };
        PFNGLDELETEMEMORYOBJECTSEXTPROC DeleteMemoryObjectsEXT { };
        PFNGLMEMORYOBJECTPARAMETERIVEXTPROC MemoryObjectParameterivEXT { };
        PFNGLIMPORTMEMORYFDEXTPROC ImportMemoryFdEXT { };
        PFNGLTEXSTORAGEMEM2DEXTPROC TexStorageMem2DEXT { };

        ExtProcs()
        {
            const auto load = [](const char* name) {
                return eglGetProcAddress(name);
            };
            GenSemaphoresEXT = reinterpret_cast<PFNGLGENSEMAPHORESEXTPROC>(load("glGenSemaphoresEXT"));
            ImportSemaphoreFdEXT = reinterpret_cast<PFNGLIMPORTSEMAPHOREFDEXTPROC>(load("glImportSemaphoreFdEXT"));
            DeleteSemaphoresEXT = reinterpret_cast<PFNGLDELETESEMAPHORESEXTPROC>(load("glDeleteSemaphoresEXT"));
            WaitSemaphoreEXT = reinterpret_cast<PFNGLWAITSEMAPHOREEXTPROC>(load("glWaitSemaphoreEXT"));
            SignalSemaphoreEXT = reinterpret_cast<PFNGLSIGNALSEMAPHOREEXTPROC>(load("glSignalSemaphoreEXT"));
            GetUnsignedBytei_vEXT = reinterpret_cast<PFNGLGETUNSIGNEDBYTEI_VEXTPROC>(load("glGetUnsignedBytei_vEXT"));
            GetUnsignedBytevEXT = reinterpret_cast<PFNGLGETUNSIGNEDBYTEVEXTPROC>(load("glGetUnsignedBytevEXT"));
            CreateMemoryObjectsEXT = reinterpret_cast<PFNGLCREATEMEMORYOBJECTSEXTPROC>(load("glCreateMemoryObjectsEXT"));
            DeleteMemoryObjectsEXT = reinterpret_cast<PFNGLDELETEMEMORYOBJECTSEXTPROC>(load("glDeleteMemoryObjectsEXT"));
            MemoryObjectParameterivEXT = reinterpret_cast<PFNGLMEMORYOBJECTPARAMETERIVEXTPROC>(load("glMemoryObjectParameterivEXT"));
            ImportMemoryFdEXT = reinterpret_cast<PFNGLIMPORTMEMORYFDEXTPROC>(load("glImportMemoryFdEXT"));
            TexStorageMem2DEXT = reinterpret_cast<PFNGLTEXSTORAGEMEM2DEXTPROC>(load("glTexStorageMem2DEXT"));
        }
    };
    const ExtProcs& ext()
    {
        static const ExtProcs procs;
        return procs;
    }
    void check(const char* operation)
    {
        if (glGetError() != GL_NO_ERROR)
            throw std::runtime_error { operation };
    }
    GLuint import_semaphore(int fd)
    {
        const auto& gl = ext();
        GLuint semaphore;
        gl.GenSemaphoresEXT(1, &semaphore);
        gl.ImportSemaphoreFdEXT(semaphore, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
        if (glGetError() != GL_NO_ERROR) {
            close(fd);
            gl.DeleteSemaphoresEXT(1, &semaphore);
            throw std::runtime_error { "import program semaphore into GL" };
        }
        return semaphore;
    }
    void wait_for_image(GLuint texture, GLuint semaphore)
    {
        const auto& gl = ext();
        const GLenum layout = GL_LAYOUT_GENERAL_EXT;
        gl.WaitSemaphoreEXT(semaphore, 0, nullptr, 1, &texture, &layout);
        check("queue external program image wait");
    }
}
void EglFdImportCache::destroy_entry(const Entry& entry)
{
    const auto& gl = ext();
    if (entry.texture) {
        glDeleteTextures(1, &entry.texture);
        ++texture_delete_generation_;
    }
    if (entry.memory)
        gl.DeleteMemoryObjectsEXT(1, &entry.memory);
    if (entry.vk_to_gl_sem)
        gl.DeleteSemaphoresEXT(1, &entry.vk_to_gl_sem);
    if (entry.gl_to_vk_sem)
        gl.DeleteSemaphoresEXT(1, &entry.gl_to_vk_sem);
}
void EglFdImportCache::prune_dead()
{
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (!it->second.alive || !it->second.alive->load(std::memory_order_relaxed)) {
            destroy_entry(it->second);
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}
void EglFdImportCache::clear()
{
    for (const auto& [id, entry] : entries_) {
        static_cast<void>(id);
        destroy_entry(entry);
    }
    entries_.clear();
}
const EglFdImportCache::Entry& EglFdImportCache::acquire(
    const FdProgramTarget& input)
{
    const auto id = input.allocation_id();
    if (const auto found = entries_.find(id); found != entries_.end())
        return found->second;
    if (entries_.size() >= 32U)
        prune_dead();
    const auto& gl = ext();
    Entry entry;
    entry.alive = input.allocation_alive();
    try {
        glGenTextures(1, &entry.texture);
        glBindTexture(GL_TEXTURE_2D, entry.texture);
        gl.CreateMemoryObjectsEXT(1, &entry.memory);
        const GLint dedicated = GL_TRUE;
        gl.MemoryObjectParameterivEXT(
            entry.memory, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
        const auto fd = input.export_memory_fd();
        gl.ImportMemoryFdEXT(entry.memory, input.allocation_size(),
            GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
        if (glGetError() != GL_NO_ERROR) {
            close(fd);
            throw std::runtime_error { "import program allocation into GL" };
        }
        const auto descriptor = input.surface()->descriptor();
        glTexParameteri(
            GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.TexStorageMem2DEXT(GL_TEXTURE_2D, 1, GL_RGBA8_OES,
            static_cast<GLsizei>(descriptor.width),
            static_cast<GLsizei>(descriptor.height), entry.memory, 0);
        check("bind external program image");
        entry.vk_to_gl_sem = import_semaphore(input.export_vk_to_gl_semaphore_fd());
        entry.gl_to_vk_sem = import_semaphore(input.export_gl_to_vk_semaphore_fd());
        return entries_.emplace(id, std::move(entry)).first->second;
    } catch (...) {
        destroy_entry(entry);
        throw;
    }
}
std::optional<GlesProgramTarget::DeviceIdentity> EglFdProgramTarget::supported()
{
    const auto* gl = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const auto extensions = std::string { " " } + (gl ? gl : "") + " ";
    for (const auto* name :
        { " GL_EXT_memory_object_fd ", " GL_EXT_semaphore_fd " })
        if (extensions.find(name) == std::string::npos)
            return std::nullopt;
    // GLES2 does not expose internal-format queries. EXT_memory_object
    // texture storage uses optimal tiling, matching the Vulkan allocation.
    GLint count;
    glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &count);
    // This renderer owns one Vulkan physical device, not a device group.
    if (count != 1)
        return std::nullopt;
    GlesProgramTarget::DeviceIdentity device;
    const auto& procs = ext();
    procs.GetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, device.uuid.data());
    procs.GetUnsignedBytevEXT(GL_DRIVER_UUID_EXT, device.driver.data());
    check("query program device UUID");
    return device;
}
EglFdProgramTarget::EglFdProgramTarget(
    EglFdImportCache& cache, std::shared_ptr<GlesProgramTarget> input)
    : input_ { std::static_pointer_cast<FdProgramTarget>(std::move(input)) }
{
    const auto& entry = cache.acquire(*input_);
    texture_ = entry.texture;
    vk_to_gl_sem_ = entry.vk_to_gl_sem;
    gl_to_vk_sem_ = entry.gl_to_vk_sem;
    glBindTexture(GL_TEXTURE_2D, texture_);
    wait_for_image(texture_, vk_to_gl_sem_);
}
bool EglFdProgramTarget::queue_release()
{
    if (release_queued_ || failed_ || !input_ || !texture_ || !gl_to_vk_sem_ ||
        eglGetCurrentContext() == EGL_NO_CONTEXT)
        return false;
    release_queued_ = true;
    const auto& gl = ext();
    const GLenum layout = GL_LAYOUT_GENERAL_EXT;
    gl.SignalSemaphoreEXT(gl_to_vk_sem_, 0, nullptr, 1, &texture_, &layout);
    if (glGetError() == GL_NO_ERROR) {
        input_->complete_release();
        return true;
    }
    return false;
}
EglFdProgramTarget::~EglFdProgramTarget()
{
    if (queue_release())
        glFlush();
}
bool EglFdProgramTarget::publish(DisplayFrame& frame)
{
    const auto& gl = ext();
    const GLenum layout = GL_LAYOUT_GENERAL_EXT;
    try {
        gl.SignalSemaphoreEXT(gl_to_vk_sem_, 0, nullptr, 1, &texture_, &layout);
        glFlush();
        check("publish external program image");
        input_->publish_ready();
        // Acquire the shared allocation again after Vulkan has consumed it.
        // This also orders subsequent GL writes without a CPU/GPU wait; the
        // following draw or release flushes the queued wait.
        wait_for_image(texture_, vk_to_gl_sem_);
    } catch (...) {
        failed_ = true;
        throw;
    }
    frame.pixels.clear();
    frame.host_surface = input_->surface();
    return true;
}
}
