/* SPDX-License-Identifier: GPL-3.0-or-later */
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
    template <class Function> Function proc(const char* name)
    {
        return reinterpret_cast<Function>(eglGetProcAddress(name));
    }
    struct Functions {
        PFNGLGENSEMAPHORESEXTPROC glGenSemaphoresEXT = proc<PFNGLGENSEMAPHORESEXTPROC>("glGenSemaphoresEXT");
        PFNGLIMPORTSEMAPHOREFDEXTPROC glImportSemaphoreFdEXT = proc<PFNGLIMPORTSEMAPHOREFDEXTPROC>("glImportSemaphoreFdEXT");
        PFNGLDELETESEMAPHORESEXTPROC glDeleteSemaphoresEXT = proc<PFNGLDELETESEMAPHORESEXTPROC>("glDeleteSemaphoresEXT");
        PFNGLWAITSEMAPHOREEXTPROC glWaitSemaphoreEXT = proc<PFNGLWAITSEMAPHOREEXTPROC>("glWaitSemaphoreEXT");
        PFNGLGETUNSIGNEDBYTEI_VEXTPROC glGetUnsignedBytei_vEXT = proc<PFNGLGETUNSIGNEDBYTEI_VEXTPROC>("glGetUnsignedBytei_vEXT");
        PFNGLGETUNSIGNEDBYTEVEXTPROC glGetUnsignedBytevEXT = proc<PFNGLGETUNSIGNEDBYTEVEXTPROC>("glGetUnsignedBytevEXT");
        PFNGLCREATEMEMORYOBJECTSEXTPROC glCreateMemoryObjectsEXT = proc<PFNGLCREATEMEMORYOBJECTSEXTPROC>("glCreateMemoryObjectsEXT");
        PFNGLMEMORYOBJECTPARAMETERIVEXTPROC glMemoryObjectParameterivEXT = proc<PFNGLMEMORYOBJECTPARAMETERIVEXTPROC>("glMemoryObjectParameterivEXT");
        PFNGLIMPORTMEMORYFDEXTPROC glImportMemoryFdEXT = proc<PFNGLIMPORTMEMORYFDEXTPROC>("glImportMemoryFdEXT");
        PFNGLTEXSTORAGEMEM2DEXTPROC glTexStorageMem2DEXT = proc<PFNGLTEXSTORAGEMEM2DEXTPROC>("glTexStorageMem2DEXT");
        PFNGLDELETEMEMORYOBJECTSEXTPROC glDeleteMemoryObjectsEXT = proc<PFNGLDELETEMEMORYOBJECTSEXTPROC>("glDeleteMemoryObjectsEXT");
        PFNGLSIGNALSEMAPHOREEXTPROC glSignalSemaphoreEXT = proc<PFNGLSIGNALSEMAPHOREEXTPROC>("glSignalSemaphoreEXT");
        bool complete() const
        {
            return glGenSemaphoresEXT &&
                glImportSemaphoreFdEXT &&
                glDeleteSemaphoresEXT &&
                glWaitSemaphoreEXT &&
                glGetUnsignedBytei_vEXT &&
                glGetUnsignedBytevEXT &&
                glCreateMemoryObjectsEXT &&
                glMemoryObjectParameterivEXT &&
                glImportMemoryFdEXT &&
                glTexStorageMem2DEXT &&
                glDeleteMemoryObjectsEXT &&
                glSignalSemaphoreEXT;
        }
    };

    const Functions& functions()
    {
        static const Functions table;
        return table;
    }

    void check(const char* operation)
    {
        if (glGetError() != GL_NO_ERROR)
            throw std::runtime_error { operation };
    }
    GLuint import_semaphore(int fd)
    {
        GLuint semaphore = 0;
        functions().glGenSemaphoresEXT(1, &semaphore);
        if (glGetError() != GL_NO_ERROR || !semaphore) {
            close(fd);
            if (semaphore)
                functions().glDeleteSemaphoresEXT(1, &semaphore);
            throw std::runtime_error { "create program semaphore in GL" };
        }
        functions().glImportSemaphoreFdEXT(
            semaphore, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
        if (glGetError() != GL_NO_ERROR) {
            close(fd);
            functions().glDeleteSemaphoresEXT(
                1, &semaphore);
            throw std::runtime_error { "import program semaphore into GL" };
        }
        return semaphore;
    }
    void wait_for_image(GLuint texture, GLuint semaphore)
    {
        const GLenum layout = GL_LAYOUT_GENERAL_EXT;
        functions().glWaitSemaphoreEXT(
            semaphore, 0, nullptr, 1, &texture, &layout);
        check("queue external program image wait");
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
    if (!functions().complete())
        return std::nullopt;
    // GLES2 does not expose internal-format queries. EXT_memory_object
    // texture storage uses optimal tiling, matching the Vulkan allocation.
    GLint count = 0;
    glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &count);
    // This renderer owns one Vulkan physical device, not a device group.
    if (glGetError() != GL_NO_ERROR || count != 1)
        return std::nullopt;
    GlesProgramTarget::DeviceIdentity device;
    functions().glGetUnsignedBytei_vEXT(
        GL_DEVICE_UUID_EXT, 0, device.uuid.data());
    functions().glGetUnsignedBytevEXT(
        GL_DRIVER_UUID_EXT, device.driver.data());
    // Some ES2 drivers advertise FD import but reject the UUID queries.
    // Without a verified device match only ordinary EGL draws are safe.
    if (glGetError() != GL_NO_ERROR)
        return std::nullopt;
    return device;
}
void EglFdImport::release()
{
    for (const auto& [key, semaphore] : signals)
        functions().glDeleteSemaphoresEXT(1, &semaphore);
    if (ready)
        functions().glDeleteSemaphoresEXT(1, &ready);
    if (memory)
        functions().glDeleteMemoryObjectsEXT(1, &memory);
}

EglFdProgramTarget::EglFdProgramTarget(
    EglFdImport& entry, std::shared_ptr<GlesProgramTarget> input)
    : entry_ { entry }
    , input_ { std::static_pointer_cast<FdProgramTarget>(std::move(input)) }
{
    if (!entry_.memory) {
        functions().glCreateMemoryObjectsEXT(1, &entry_.memory);
        const GLint dedicated = GL_TRUE;
        functions().glMemoryObjectParameterivEXT(
            entry_.memory, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
        check("create external program memory");
        const auto fd = input_->export_memory_fd();
        functions().glImportMemoryFdEXT(entry_.memory,
            input_->allocation_size(), GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
        if (glGetError() != GL_NO_ERROR) {
            close(fd);
            throw std::runtime_error { "import program allocation into GL" };
        }
        const auto descriptor = input_->surface()->descriptor();
        glTexParameteri(
            GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        functions().glTexStorageMem2DEXT(GL_TEXTURE_2D,
            1, GL_RGBA8_OES, static_cast<GLsizei>(descriptor.width),
            static_cast<GLsizei>(descriptor.height), entry_.memory, 0);
        check("bind external program image");
        entry_.ready = import_semaphore(input_->export_ready_fd());
    }
    wait_for_image(entry_.texture, entry_.ready);
    input_->mark_imported();
}

void EglFdProgramTarget::signal()
{
    const auto key = input_->begin_publication();
    auto& semaphore = entry_.signals[key];
    if (!semaphore)
        semaphore = import_semaphore(input_->export_publication_fd());
    const GLenum layout = GL_LAYOUT_GENERAL_EXT;
    functions().glSignalSemaphoreEXT(semaphore, 0, nullptr, 1, &entry_.texture, &layout);
    check("signal external program image");
}

bool EglFdProgramTarget::queue_release()
{
    // Snapshot teardown may follow a failed consumer context restore.
    if (failed_ || release_queued_ || eglGetCurrentContext() != context_)
        return false;
    release_queued_ = true;
    try {
        signal();
        input_->released();
        return true;
    } catch (...) {
        // A failed release must never return this allocation to the pool.
        return false;
    }
}

EglFdProgramTarget::~EglFdProgramTarget()
{
    if (queue_release())
        glFlush();
}
std::shared_ptr<GlesProgramTarget> EglFdProgramTarget::reusable_input(
    const GlesRenderer& renderer, const HostSurface& surface)
{
    if (!current(renderer, surface))
        return {};
    pin_selected_ = true;
    return input_;
}
bool EglFdProgramTarget::publish(DisplayFrame& frame)
{
    if (failed_ || release_queued_ || eglGetCurrentContext() != context_)
        return false;
    reusable_ = false;
    // Failure after signalling leaves ownership uncertain. Do not issue a
    // second signal or allow Vulkan to recycle the image on that path.
    failed_ = true;
    signal();
    glFlush();
    input_->publish();
    // The reacquire is a server-side wait. The next use follows it in
    // this context, and the next handoff flushes its signal after the wait.
    wait_for_image(entry_.texture, entry_.ready);
    failed_ = false;
    reusable_ = true;
    frame.pixels.clear();
    frame.host_surface = input_->surface();
    return true;
}
}
