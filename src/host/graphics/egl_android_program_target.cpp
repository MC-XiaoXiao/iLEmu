// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "egl_android_program_target.hpp"
#include "graphics/display.hpp"
#include "program_target_fence.hpp"
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdexcept>
#include <string>

namespace ilemu {
namespace {
    template <typename Function> Function proc(const char* name)
    {
        return reinterpret_cast<Function>(eglGetProcAddress(name));
    }

    int export_fence(EGLDisplay display)
    {
        const auto create_sync = proc<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR");
        const auto duplicate = proc<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
            "eglDupNativeFenceFDANDROID");
        const auto destroy_sync = proc<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR");
        if (!create_sync || !duplicate || !destroy_sync)
            return -1;
        const auto sync = create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        if (sync == EGL_NO_SYNC_KHR)
            return -1;
        glFlush();
        const int fd = duplicate(display, sync);
        destroy_sync(display, sync);
        return fd;
    }

    bool queue_wait(EGLDisplay display, ProgramTargetFence& fence)
    {
        const auto create_sync = proc<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR");
        const auto wait_sync = proc<PFNEGLWAITSYNCKHRPROC>("eglWaitSyncKHR");
        const auto destroy_sync = proc<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR");
        if (!create_sync || !wait_sync || !destroy_sync)
            return false;
        // EGL consumes the fd at invocation, including a failed import.
        const EGLint attributes[] { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence.take(), EGL_NONE };
        const auto sync = create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
        if (sync == EGL_NO_SYNC_KHR)
            return false;
        const auto waited = wait_sync(display, sync, 0);
        destroy_sync(display, sync);
        return waited == EGL_TRUE;
    }
}

bool EglAndroidProgramTarget::supported(EGLDisplay display)
{
    const auto* egl = eglQueryString(display, EGL_EXTENSIONS);
    const auto* gl = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const auto egl_extensions = std::string { " " } + (egl ? egl : "") + " ";
    const auto gl_extensions = std::string { " " } + (gl ? gl : "") + " ";
    for (const auto* extension : { " EGL_ANDROID_image_native_buffer ",
             " EGL_ANDROID_get_native_client_buffer ",
             " EGL_KHR_image_base ", " EGL_KHR_wait_sync " })
        if (egl_extensions.find(extension) == std::string::npos)
            return false;
    for (const auto* name : { "eglGetNativeClientBufferANDROID", "eglCreateImageKHR",
             "eglDestroyImageKHR", "glEGLImageTargetTexture2DOES", "eglCreateSyncKHR",
             "eglDestroySyncKHR", "eglWaitSyncKHR", "eglDupNativeFenceFDANDROID" })
        if (!eglGetProcAddress(name))
            return false;
    if (gl_extensions.find(" GL_OES_EGL_image ") == std::string::npos)
        return false;
    if (egl_extensions.find(" EGL_ANDROID_native_fence_sync ") != std::string::npos)
        return true;

    // Some Android EGL implementations omit the token even though the
    // platform supplies native fences. A proc address alone can be a stub.
    // Verify both directions once on the new worker context before sharing.
    ProgramTargetFence fence { export_fence(display) };
    const bool supported = fence.get() >= 0 && queue_wait(display, fence);
    if (!supported)
        static_cast<void>(eglGetError());
    return supported;
}

class EglAndroidProgramTarget::Image final {
public:
    Image(EGLDisplay display, std::shared_ptr<void> display_owner,
        AHardwareBuffer* buffer, AttachmentInitMode init)
        : display_ { display }
        , display_owner_ { std::move(display_owner) }
    {
        const auto client_buffer = proc<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
            "eglGetNativeClientBufferANDROID");
        const auto create_image =
            proc<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR");
        // Clear initializes every color channel on a fresh AHB. Only Load
        // needs the contents produced by a preceding Vulkan transfer.
        const EGLint attributes[] { EGL_IMAGE_PRESERVED_KHR,
            init == AttachmentInitMode::Clear ? EGL_FALSE : EGL_TRUE, EGL_NONE };
        image_ = create_image(display_, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
            client_buffer(buffer), attributes);
        if (image_ == EGL_NO_IMAGE_KHR)
            throw std::runtime_error { "import shader input into EGL" };
    }
    ~Image()
    {
        proc<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR")(display_, image_);
    }
    [[nodiscard]] EGLImageKHR get() const { return image_; }

private:
    EGLDisplay display_;
    std::shared_ptr<void> display_owner_;
    EGLImageKHR image_;
};

EglAndroidProgramTarget::EglAndroidProgramTarget(EGLDisplay display,
    std::shared_ptr<void> display_owner,
    std::shared_ptr<GlesProgramTarget> input, AttachmentInitMode init)
    : display_ { display }
    , input_ { std::move(input) }
{
    auto& native = static_cast<AndroidProgramTarget&>(*input_);
    image_ = std::make_shared<Image>(
        display_, std::move(display_owner), native.buffer(), init);
    acquire();
    proc<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        "glEGLImageTargetTexture2DOES")(GL_TEXTURE_2D, image_->get());
    if (glGetError() != GL_NO_ERROR)
        throw std::runtime_error { "bind shader input image" };
    native.retain_import(image_);
}

void EglAndroidProgramTarget::acquire()
{
    // A consumed fd cannot be retried. Keep a failed import unusable until
    // the next full capture replaces this attachment.
    if (acquire_failed_)
        throw std::runtime_error { "shader input fence unavailable" };
    ProgramTargetFence fence { static_cast<AndroidProgramTarget&>(*input_).take_ready_fd() };
    // EGL writes fresh Clear allocations first. A reused one can still
    // have a Vulkan return fence, even if its contents will be discarded.
    if (fence.get() < 0)
        return;
    acquire_failed_ = true;
    if (!queue_wait(display_, fence))
        throw std::runtime_error { "queue shader input GPU wait" };
    acquire_failed_ = false;
}

EglAndroidProgramTarget::~EglAndroidProgramTarget() = default;

bool EglAndroidProgramTarget::publish(DisplayFrame& frame)
{
    acquire();
    ProgramTargetFence fence { export_fence(display_) };
    if (fence.get() < 0)
        return false;
    auto& target = static_cast<AndroidProgramTarget&>(*input_);
    if (!target.publish(fence.take()))
        return false;
    frame.pixels.clear();
    frame.host_surface = target.surface();
    return true;
}
}
