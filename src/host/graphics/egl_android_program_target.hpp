// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "android_program_target.hpp"
#include "egl_program_target.hpp"
#include <EGL/egl.h>
#include "egl_pending_samples.hpp"
#include <EGL/eglext.h>

namespace ilemu {
struct DisplayFrame;
// Owned by the EGL target. GL owns the texture; this retains its imported
// storage and the Vulkan device until the target is replaced or retired.
class EglAndroidProgramTarget final : public EglProgramTarget {
public:
    [[nodiscard]] static bool supported(EGLDisplay display);
    EglAndroidProgramTarget(EGLDisplay display,
        std::shared_ptr<void> display_owner,
        std::shared_ptr<GlesProgramTarget> input);
    ~EglAndroidProgramTarget() override;
    // A published wrapper only remembers the texture's import identity.
    // Reacquisition still consumes the new producer fence.
    bool reacquire(std::shared_ptr<void> display_owner, std::shared_ptr<GlesProgramTarget> input);
    // Always consume the producer fence, including on GL texture cache hits.
    [[nodiscard]] static EGLImageKHR import_image(EGLDisplay display,
        std::shared_ptr<void> display_owner, AndroidProgramTarget& native,
        std::shared_ptr<void>& owner);
    static bool bind_image(EGLImageKHR image);
    EglAndroidProgramTarget(const EglAndroidProgramTarget&) = delete;
    EglAndroidProgramTarget& operator=(const EglAndroidProgramTarget&) = delete;
    using Samples = EglPendingSamples<AndroidProgramTarget>;
    [[nodiscard]] bool publish(DisplayFrame& frame) override
    {
        Samples samples;
        return publish(frame, samples);
    }
    [[nodiscard]] bool publish(DisplayFrame& frame, Samples& samples);
    static void retire_samples(EGLDisplay display, Samples& samples);

private:
    EGLDisplay display_;
    class Image;
    std::weak_ptr<void> image_;
    std::shared_ptr<GlesProgramTarget> input_;
};
}
