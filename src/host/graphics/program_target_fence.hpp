// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <optional>
#include <stdexcept>
#include <unistd.h>

namespace ilemu {
// A valid -1 means Vulkan has already finished. A missing return fence
// after a failed publication must never be interpreted as completion.
class ProgramTargetFence final {
public:
    explicit ProgramTargetFence(int fd) : fd_ { fd } { }
    ProgramTargetFence(const ProgramTargetFence&) = delete;
    ProgramTargetFence& operator=(const ProgramTargetFence&) = delete;
    ~ProgramTargetFence()
    {
        if (fd_ && *fd_ >= 0)
            close(*fd_);
    }

    [[nodiscard]] int get() const
    {
        if (!fd_)
            throw std::runtime_error { "shader target publication failed" };
        return *fd_;
    }

    [[nodiscard]] int take()
    {
        const auto fd = get();
        fd_ = -1;
        return fd;
    }

    template <typename Publish> void publish(int fd, Publish&& transfer)
    {
        ProgramTargetFence incoming { fd };
        if (get() >= 0)
            throw std::runtime_error { "shader target fence still pending" };
        fd_.reset();
        // The callback consumes the input even on failure. Leave this
        // attachment unusable if no return dependency can be established.
        fd_ = transfer(incoming.take());
    }

private:
    std::optional<int> fd_;
};
}
