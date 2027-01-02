// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <deque>
#include <utility>

namespace ilemu {

// The wait primitive is independent of its lifetime owner: Mach receive
// rights own port semaphores; POSIX names, file references and in-flight
// waits jointly own named semaphores. Access is serialized by mach_mutex.
struct SemaphoreState {
    std::int64_t count { };
    std::uint32_t owner_pid { };
    std::deque<std::pair<std::uint32_t, std::uint32_t>> waiters;
    std::uint32_t io_object_id { };
};

} // namespace ilemu
