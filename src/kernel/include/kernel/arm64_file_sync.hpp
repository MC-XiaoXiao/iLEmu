// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "kernel/file_io.hpp"

namespace ilemu {

// The ARM64 session owns this queue. Only the serialized guest dispatcher
// mutates it and retains the original open descriptions. The worker uses the
// pinned host descriptor and publishes a result.
class Arm64FileSync {
public:
    struct Completion {
        std::uint32_t pid;
        std::uint32_t slot;
        std::uint32_t error;
    };

    using Synchronize = std::uint32_t (*)(int);
    ~Arm64FileSync();
    [[nodiscard]] bool submit(std::uint32_t pid, std::uint32_t slot,
        std::shared_ptr<bsd::RegularFileOpenDescription> description,
        Synchronize synchronize);
    [[nodiscard]] std::optional<Completion> take_completion();
    void abandon(std::uint32_t pid);
    void abandon_thread(std::uint32_t pid, std::uint32_t slot);
    [[nodiscard]] bool pending() const { return !queue_.empty(); }

    void set_wake(std::function<void()> wake);
    [[nodiscard]] std::uint64_t generation() const;
    void wait(std::uint64_t generation, std::chrono::nanoseconds duration);
    void notify_host_activity();

private:
    struct Publication;
    struct Operation;
    void start_front();
    std::shared_ptr<Publication> publication_;
    std::recursive_mutex queue_mutex_;
    FileIoQueue queue_ { queue_mutex_ };
};

} // namespace ilemu
