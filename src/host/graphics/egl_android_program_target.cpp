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
#include <unistd.h>

namespace ilemu {
namespace {
    template <typename Function> Function proc(const char* name)
    {
        return reinterpret_cast<Function>(eglGetProcAddress(name));
    }

    struct EglAndroidProcs {
        PFNEGLCREATESYNCKHRPROC create_sync { proc<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR") };
        PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence { proc<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>("eglDupNativeFenceFDANDROID") };
        PFNEGLDESTROYSYNCKHRPROC destroy_sync { proc<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR") };
        PFNEGLWAITSYNCKHRPROC wait_sync { proc<PFNEGLWAITSYNCKHRPROC>("eglWaitSyncKHR") };
        PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_client_buffer { proc<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>("eglGetNativeClientBufferANDROID") };
        PFNEGLCREATEIMAGEKHRPROC create_image { proc<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR") };
        PFNEGLDESTROYIMAGEKHRPROC destroy_image { proc<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR") };
        PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_2d { proc<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>("glEGLImageTargetTexture2DOES") };
    };

    const EglAndroidProcs& procs()
    {
        static const EglAndroidProcs table;
        return table;
    }

    int export_fence(EGLDisplay display)
    {
        const auto& fn = procs();
        if (!fn.create_sync || !fn.dup_fence || !fn.destroy_sync)
            return -1;
        const auto sync = fn.create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        if (sync == EGL_NO_SYNC_KHR)
            return -1;
        glFlush();
        const int fd = fn.dup_fence(display, sync);
        fn.destroy_sync(display, sync);
        return fd;
    }

    bool queue_wait(EGLDisplay display, ProgramTargetFence& fence)
    {
        const auto& fn = procs();
        if (!fn.create_sync || !fn.wait_sync || !fn.destroy_sync)
            return false;
        // EGL consumes the fd at invocation, including a failed import.
        const EGLint attributes[] { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence.take(), EGL_NONE };
        const auto sync = fn.create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
        if (sync == EGL_NO_SYNC_KHR)
            return false;
        const auto waited = fn.wait_sync(display, sync, 0);
        fn.destroy_sync(display, sync);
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
        AHardwareBuffer* buffer)
        : display_ { display }
        , display_owner_ { std::move(display_owner) }
    {
        const auto& fn = procs();
        const EGLint attributes[] { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
        image_ = fn.create_image(display_, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
            fn.get_client_buffer(buffer), attributes);
        if (image_ == EGL_NO_IMAGE_KHR)
            throw std::runtime_error { "import shader input into EGL" };
    }
    ~Image()
    {
        procs().destroy_image(display_, image_);
    }
    bool matches(EGLDisplay display, const std::shared_ptr<void>& owner) const
    {
        return display_ == display && display_owner_ == owner;
    }
    [[nodiscard]] EGLImageKHR get() const { return image_; }

private:
    EGLDisplay display_;
    std::shared_ptr<void> display_owner_;
    EGLImageKHR image_;
};

EglAndroidProgramTarget::EglAndroidProgramTarget(EGLDisplay display,
    std::shared_ptr<void> display_owner,
    std::shared_ptr<GlesProgramTarget> input)
    : display_ { display }
{
    reacquire(std::move(display_owner), std::move(input));
}

bool EglAndroidProgramTarget::reacquire(std::shared_ptr<void> display_owner,
    std::shared_ptr<GlesProgramTarget> input)
{
    std::shared_ptr<void> owner;
    const auto image = import_image(display_, std::move(display_owner),
        static_cast<AndroidProgramTarget&>(*input), owner);
    const bool changed = image_.lock() != owner;
    if (changed) {
        image_.reset();
        if (!bind_image(image))
            throw std::runtime_error { "bind shader input image" };
        image_ = owner;
    }
    input_ = std::move(input);
    return changed;
}

EGLImageKHR EglAndroidProgramTarget::import_image(EGLDisplay display,
    std::shared_ptr<void> display_owner, AndroidProgramTarget& native,
    std::shared_ptr<void>& owner)
{
    auto image = std::static_pointer_cast<Image>(native.retained_import());
    if (!image || !image->matches(display, display_owner)) {
        image = std::make_shared<Image>(display, std::move(display_owner), native.buffer());
        native.retain_import(image);
    }
    ProgramTargetFence fence { native.take_ready_fd() };
    if (fence.get() >= 0 && !queue_wait(display, fence))
        throw std::runtime_error { "queue shader input GPU wait" };
    owner = image;
    return image->get();
}

bool EglAndroidProgramTarget::bind_image(EGLImageKHR image)
{
    procs().image_target_2d(GL_TEXTURE_2D, image);
    return glGetError() == GL_NO_ERROR;
}

EglAndroidProgramTarget::~EglAndroidProgramTarget() = default;

void EglAndroidProgramTarget::retire_samples(EGLDisplay display, Samples& samples)
{
    if (samples.empty())
        return;
    ProgramTargetFence fence { export_fence(display) };
    if (fence.get() >= 0) {
        auto completion = std::make_shared<ProgramTargetFence>(fence.get());
        static_cast<void>(fence.take());
        samples.retire(completion);
    } else {
        // Only a broken fence export needs a blocking retirement.
        glFinish();
        samples = {};
    }
}

bool EglAndroidProgramTarget::publish(DisplayFrame& frame, Samples& samples)
{
    ProgramTargetFence fence { export_fence(display_) };
    if (fence.get() < 0)
        return false;
    // This fence follows every earlier sample in the same EGL context.
    // Retain all strong references for the next fence if duplication fails.
    if (!samples.empty()) {
        ProgramTargetFence copy { dup(fence.get()) };
        if (copy.get() >= 0) {
            auto completion = std::make_shared<ProgramTargetFence>(copy.get());
            static_cast<void>(copy.take());
            samples.retire(completion);
        }
    }
    auto& target = static_cast<AndroidProgramTarget&>(*input_);
    if (!target.publish(fence.take()))
        return false;
    frame.pixels.clear();
    frame.host_surface = target.surface();
    input_.reset();
    return true;
}
}
