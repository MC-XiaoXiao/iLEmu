/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "egl_program_target.hpp"
#include "fd_program_target.hpp"
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include <optional>
namespace ilemu {
class EglFdProgramTarget final : public EglProgramTarget {
public:
    [[nodiscard]] static std::optional<GlesProgramTarget::DeviceIdentity>
    supported();
    EglFdProgramTarget(
        GLuint texture, std::shared_ptr<GlesProgramTarget> input);
    ~EglFdProgramTarget() override;
    bool publish(DisplayFrame& frame) override;
    bool immutable_storage() const override { return true; }
    [[nodiscard]] std::shared_ptr<GlesProgramTarget> reusable_input(
        const GlesRenderer&, const HostSurface&);
    [[nodiscard]] bool current(const GlesRenderer& renderer, const HostSurface& surface) const
    {
        return reusable_ && input_->publication_current(renderer, surface);
    }
    [[nodiscard]] bool matches(const GlesProgramTarget& input) const
    {
        return input_.get() == &input;
    }
    [[nodiscard]] bool pinned() const { return pin_selected_ && input_.use_count() != 1; }
    void begin_draw()
    {
        reusable_ = false;
        pin_selected_ = false;
    }

private:
    EGLContext context_ { eglGetCurrentContext() };
    GLuint texture_, memory_ { };
    std::shared_ptr<FdProgramTarget> input_;
    bool reusable_ {}, pin_selected_ {};
};
}
