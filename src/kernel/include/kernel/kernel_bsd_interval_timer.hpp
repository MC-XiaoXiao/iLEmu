// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Schedule process interval timers and their signal delivery.

#pragma once

#include <cstdint>
#include <optional>

namespace ilemu {

class AddressSpace;
class Cpu;
class Output;
struct KernelSharedState;
struct ProcessContext;

namespace kernel_bsd::interval_timer {

    struct Timer {
        std::optional<std::uint64_t> deadline;
        std::uint64_t interval { };
        std::uint64_t generation { };

        void set_deadline(std::optional<std::uint64_t> next)
        {
            if (deadline != next) {
                deadline = next;
                ++generation;
            }
        }
    };

    inline constexpr std::uint32_t set_syscall = 83;
    inline constexpr std::uint32_t get_syscall = 86;
    inline constexpr std::uint32_t expiration_signal = 14; // SIGALRM

    [[nodiscard]] bool dispatch(Cpu& cpu, AddressSpace& memory, Output& output,
        KernelSharedState& state, const ProcessContext& process, Timer& timer,
        std::uint32_t syscall_number);

    // Advances one process's ITIMER_REAL state and reports whether SIGALRM
    // should be delivered. Repeating expirations coalesce like ordinary process
    // signals.
    [[nodiscard]] bool service_due(Timer& timer,
        std::uint64_t serviced_deadline);

} // namespace kernel_bsd::interval_timer
} // namespace ilemu
