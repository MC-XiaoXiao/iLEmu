// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <unistd.h>
#include <utility>

namespace ilemu {
// Own the descriptor until an EGL import or a Vulkan publication takes it.
class ProgramTargetFence final {
public:
    explicit ProgramTargetFence(int fd) : fd_ { fd } { }
    ProgramTargetFence(const ProgramTargetFence&) = delete;
    ProgramTargetFence& operator=(const ProgramTargetFence&) = delete;
    ~ProgramTargetFence()
    {
        if (fd_ >= 0)
            close(fd_);
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] int take() noexcept { return std::exchange(fd_, -1); }

private:
    int fd_;
};
}
