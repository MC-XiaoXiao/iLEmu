/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "egl_program_target.hpp"
#include "fd_program_target.hpp"
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <map>
#include <optional>
namespace ilemu {
// One entry per allocation and EGL context. The renderer binds and deletes
// texture names through its normal binding cache, including on import failure.
struct EglFdImport {
    GLuint texture {}, memory {}, ready {};
    std::map<FdProgramTarget::ImportKey, GLuint, std::owner_less<>> signals;
    void release();
};
using EglFdImportCache = std::map<FdProgramTarget::ImportKey, EglFdImport, std::owner_less<>>;

class EglFdProgramTarget final : public EglProgramTarget {
public:
    [[nodiscard]] static std::optional<GlesProgramTarget::DeviceIdentity>
    supported();
    EglFdProgramTarget(
        EglFdImport& entry, std::shared_ptr<GlesProgramTarget> input);
    ~EglFdProgramTarget() override;
    bool publish(DisplayFrame& frame) override;
    bool immutable_storage() const override { return true; }
    std::uint32_t cached_texture() const override { return entry_.texture; }
    bool queue_release() override;
    [[nodiscard]] bool unused_sample() const { return input_.use_count() == 1; }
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
    bool detach()
    {
        if (failed_ || release_queued_ || !unused_sample() || eglGetCurrentContext() != context_)
            return false;
        begin_draw();
        input_->detach();
        return true;
    }
    std::shared_ptr<GlesProgramTarget> recycle(const GlesRenderer& renderer,
        const std::shared_ptr<HostSurface>& surface, bool inverted, bool overwrite)
    {
        if (!unused_sample() || !input_->recycle(renderer, surface, inverted, overwrite))
            return {};
        return input_;
    }
    void cancel_recycle()
    {
        begin_draw();
        input_->detach();
    }
    void begin_draw()
    {
        reusable_ = false;
        pin_selected_ = false;
    }

private:
    EGLContext context_ { eglGetCurrentContext() };
    void signal();
    EglFdImport& entry_;
    std::shared_ptr<FdProgramTarget> input_;
    bool reusable_ {}, pin_selected_ {}, failed_ {}, release_queued_ {};
};
}
