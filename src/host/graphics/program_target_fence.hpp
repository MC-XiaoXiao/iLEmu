// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <memory>
#include <vector>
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

    // Vulkan owns a sync fd only on successful import. Preallocate the
    // slot pin first so a throwing import leaves no retained allocation.
    template <typename Pin, typename Allocation, typename Import>
    void import_and_pin(std::vector<std::shared_ptr<Pin>>& pins,
        const std::shared_ptr<Allocation>& allocation, Import&& import_fd)
    {
        pins.reserve(pins.size() + 1);
        import_fd(get());
        static_cast<void>(take());
        pins.push_back(allocation);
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
