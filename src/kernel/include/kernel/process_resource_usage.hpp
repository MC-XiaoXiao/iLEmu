// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <foundation/task_vm_events.hpp>

#include "kernel/darwin_proc_info_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "mach/xnu_task_statistics.hpp"

namespace ilemu {
class AddressSpace;
class AddressSpace64;

// ARM32 rusage: two timeval pairs, peak resident bytes, thirteen counters.
// Preserve native wire widths during collection and ruadd aggregation.
class ProcessResourceUsage {
public:
    static ProcessResourceUsage from_task(const XnuTaskStatistics& statistics,
        std::uint32_t maximum_resident_bytes);
    void set_context_switches(std::uint32_t voluntary,
        std::optional<std::uint32_t> task_total);
    void set_vm_events(TaskVmEvents::Snapshot events);
    void add(const ProcessResourceUsage& other);
    [[nodiscard]] bool copyout(AddressSpace& memory, std::uint32_t address) const;
    [[nodiscard]] bool copyout(AddressSpace64& memory, std::uint64_t address) const;

private:
    std::array<std::uint32_t, darwin::resource::rusage_arm32_word_count> words_ { };
};

// proc_pid_rusage retains a task's own counters on exit and accumulates
// its children's counters independently as wait4 reaps them.
struct Arm64PidRusage {
    struct Task {
        std::uint64_t user_ticks { };
        std::uint64_t pageins { };
        std::uint64_t resident_bytes { };
        std::uint64_t footprint_bytes { };
    };
    [[nodiscard]] static Task collect(const AddressSpace64& memory,
        const XnuTaskStatistics& statistics);
    void reap(const Arm64PidRusage& child);
    [[nodiscard]] std::array<std::byte, darwin::proc_info::rusage_info_v1_size>
    encode(const std::array<std::byte, 16>& uuid, const Task& task,
        std::uint32_t counter_frequency, std::uint32_t execution_frequency) const;

    std::uint64_t start_nanoseconds { };
    std::uint64_t exit_nanoseconds { };
    Task exit_task;
    std::uint64_t child_user_ticks { };
    std::uint64_t child_pageins { };
    std::uint64_t child_elapsed_nanoseconds { };
};
} // namespace ilemu
