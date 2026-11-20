// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/kernel.hpp"
#include "kernel/process_resource_usage.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/virtual_clock.hpp"
#include "../../mach/task/cpu_time.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <mutex>

namespace ilemu {
ProcessResourceUsage ProcessResourceUsage::from_task(
    const XnuTaskStatistics& statistics, std::uint32_t maximum_resident_bytes)
{
    ProcessResourceUsage result;
    if (statistics.ticks_per_second != 0) {
        // calcru adds TASK_BASIC_INFO terminated time to TASK_THREAD_TIMES_INFO.
        // Reuse their conversion, including truncation of individual threads.
        std::array<std::uint32_t, 8> terminated { };
        task_mig::CpuTime::write(darwin::mach::task_info::basic_32_flavor,
            statistics, terminated);
        result.words_[0] = terminated[3];
        result.words_[1] = terminated[4];
        ProcessResourceUsage live;
        task_mig::CpuTime::write(darwin::mach::task_info::thread_times_flavor,
            statistics, live.words_);
        result.add(live);
    }
    result.words_[4] = maximum_resident_bytes;
    // HLE host duration is not guest kernel CPU time. Other event counters remain
    // zero until the corresponding native task accounting source exists.
    return result;
}

void ProcessResourceUsage::set_context_switches(std::uint32_t voluntary,
    std::optional<std::uint32_t> task_total)
{
    words_[16] = voluntary;
    // calcru stores the native long subtraction, then clamps negative results.
    words_[17] = task_total ? static_cast<std::uint32_t>(std::max(0,
        std::bit_cast<std::int32_t>(*task_total - voluntary))) : 0U;
}

void ProcessResourceUsage::set_vm_events(TaskVmEvents::Snapshot events)
{
    // calcru uses natural_t subtraction, including native wraparound.
    words_[8] = events.faults - events.pageins;
    words_[9] = events.pageins;
}

void ProcessResourceUsage::add(const ProcessResourceUsage& other)
{
    for (const auto offset : { 0U, 2U }) {
        const auto microseconds = words_[offset + 1] + other.words_[offset + 1];
        words_[offset] += other.words_[offset] + microseconds / 1000000U;
        words_[offset + 1] = microseconds % 1000000U;
    }
    words_[4] = std::bit_cast<std::uint32_t>(std::max(
        std::bit_cast<std::int32_t>(words_[4]),
        std::bit_cast<std::int32_t>(other.words_[4])));
    for (std::size_t index = 5; index < words_.size(); ++index)
        words_[index] += other.words_[index];
}

bool ProcessResourceUsage::copyout(AddressSpace& memory, std::uint32_t address) const
{
    if (address > std::numeric_limits<std::uint32_t>::max() -
            darwin::resource::rusage_arm32_size + 1U)
        return false;
    for (std::size_t index = 0; index < words_.size(); ++index) {
        if (!memory.write32(address + static_cast<std::uint32_t>(index * 4U), words_[index]))
            return false;
    }
    return true;
}

bool ProcessResourceUsage::copyout(AddressSpace64& memory, std::uint64_t address) const
{
    // Darwin user64_timeval has 64-bit seconds and padded 32-bit microseconds.
    // The remaining rusage fields are 64-bit longs.
    std::array<std::byte, darwin::resource::rusage_arm32_word_count * 8U> bytes {};
    for (std::size_t index = 0; index < words_.size(); ++index) {
        const auto value = (index == 1 || index == 3)
            ? static_cast<std::uint64_t>(words_[index])
            : static_cast<std::uint64_t>(std::bit_cast<std::int32_t>(words_[index]));
        for (std::size_t byte = 0; byte < 8U; ++byte)
            bytes[index * 8U + byte] = static_cast<std::byte>(value >> (byte * 8U));
    }
    return memory.copy_to_user(address, bytes);
}

Arm64PidRusage::Task Arm64PidRusage::collect(const AddressSpace64& memory,
    const XnuTaskStatistics& statistics)
{
    const auto usage = memory.task_memory_usage();
    return { statistics.terminated_user_ticks + statistics.live_user_ticks,
        memory.task_vm_events().snapshot().pageins, usage.resident_bytes,
        usage.footprint_bytes };
}

void Arm64PidRusage::reap(const Arm64PidRusage& child)
{
    child_user_ticks += child.exit_task.user_ticks + child.child_user_ticks;
    child_pageins += child.exit_task.pageins + child.child_pageins;
    child_elapsed_nanoseconds += child.exit_nanoseconds - child.start_nanoseconds +
        child.child_elapsed_nanoseconds;
}

std::array<std::byte, darwin::proc_info::rusage_info_v1_size> Arm64PidRusage::encode(
    const std::array<std::byte, 16>& uuid, const Task& task,
    std::uint32_t counter_frequency, std::uint32_t execution_frequency) const
{
    constexpr auto second = VirtualClock::nanoseconds_per_second;
    const auto ticks = [counter_frequency](std::uint64_t ns) {
        return VirtualClock::scale_ticks(ns, second, counter_frequency, true);
    };
    const auto cpu_ticks = [execution_frequency, counter_frequency](std::uint64_t raw) {
        return VirtualClock::scale_ticks(raw, execution_frequency, counter_frequency);
    };
    // Export accumulated execution work in Mach absolute ticks. Convert only
    // after aggregating so short slices and reaped children retain their time.
    const std::array<std::uint64_t, 16> fields {
        cpu_ticks(task.user_ticks), 0, 0, 0, task.pageins, 0, task.resident_bytes,
        task.footprint_bytes, ticks(start_nanoseconds), ticks(exit_nanoseconds),
        cpu_ticks(child_user_ticks), 0, 0, 0, child_pageins,
        ticks(child_elapsed_nanoseconds),
    };
    std::array<std::byte, darwin::proc_info::rusage_info_v1_size> bytes;
    std::ranges::copy(uuid, bytes.begin());
    for (std::size_t word = 0; word < fields.size(); ++word)
        for (std::size_t byte = 0; byte < sizeof(std::uint64_t); ++byte)
            bytes[uuid.size() + word * sizeof(std::uint64_t) + byte] =
                static_cast<std::byte>(fields[word] >> (byte * 8U));
    return bytes;
}

void CompatibilityKernel::record_bsd_sleep()
{
    // XNU _sleep charges entry, even if a signal or wake races the block.
    // Host polling and Mach thread_block paths must not call this hook.
    std::lock_guard lock { shared_state_->mach_mutex };
    ++shared_state_->processes.at(process_.pid).voluntary_context_switches;
}

ProcessResourceUsage CompatibilityKernel::collect_resource_usage() const
{
    const auto statistics = task_statistics_query_
        ? task_statistics_query_(process_.pid, true) : std::nullopt;
    const auto peak =
        (shared_state_->darwin_version >= DarwinGeneration::IphoneOs3)
            ? static_cast<std::uint32_t>(
                  memory_.resident_page_statistics().maximum *
                  AddressSpace::page_size)
            : 0U;
    auto usage = ProcessResourceUsage::from_task(
        statistics.value_or(XnuTaskStatistics { }), peak);
    std::lock_guard lock { shared_state_->mach_mutex };
    usage.set_context_switches(
        shared_state_->processes.at(process_.pid).voluntary_context_switches,
        statistics &&
                (shared_state_->darwin_version >= DarwinGeneration::IphoneOs3)
            ? std::optional { statistics->context_switches }
            : std::nullopt);
    if (shared_state_->darwin_version >= DarwinGeneration::IphoneOs3)
        usage.set_vm_events(task_vm_events_->snapshot());
    return usage;
}
} // namespace ilemu
