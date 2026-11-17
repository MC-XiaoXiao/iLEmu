// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include "kernel/wait_queue.hpp"

namespace ilemu {

// The wait primitive is independent of its lifetime owner: Mach receive
// rights own port semaphores; POSIX names, file references and in-flight
// waits jointly own named semaphores. Access is serialized by mach_mutex.
struct SemaphoreState {
    std::int64_t count { };
    std::uint32_t owner_pid { };
    [[nodiscard]] WaitEvent event() const
    {
        return { WaitKind::Semaphore, reinterpret_cast<std::uintptr_t>(this) };
    }
};

} // namespace ilemu
