// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "resource_monitor.hpp"
#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_shared_state.hpp"
#include <array>
#include <bit>
#include <limits>
#include <mutex>
#include <span>

namespace ilemu::kernel_bsd::resource_monitor {

namespace {
    constexpr std::uint32_t info = 0;
    constexpr std::uint32_t entry_info = 1;
    constexpr std::uint32_t template_info = 2;
} // namespace

std::uint32_t query_ledger(AddressSpace& memory, KernelSharedState& state,
    std::uint32_t command, std::uint32_t argument1,
    std::uint32_t argument2, std::uint32_t argument3)
{
    // XNU bsd/kern/sys_generic.c copies the signed entry count before
    // looking up the target. Template queries use the caller's template.
    if (command == entry_info || command == template_info) {
        const auto count_address =
            command == entry_info ? argument3 : argument2;
        if (count_address == 0U ||
            !memory.accessible(count_address, 4U, MemoryPermission::Read))
            return darwin::error::bad_address;
        const auto count = memory.read32(count_address);
        if (!count)
            return darwin::error::bad_address;
        if ((*count & 0x8000'0000U) != 0U)
            return darwin::error::invalid_argument;
    }
    if (command != template_info) {
        std::lock_guard lock { state.mach_mutex };
        const auto target = state.processes.find(argument1);
        if (target == state.processes.end() || target->second.exited)
            return darwin::error::no_such_process;
    }
    // No task ledger is instantiated here. Match osfmk/kern/ledger.c's
    // NULL-ledger errors without fabricating balances or touching output.
    // Unknown commands and development-only LEDGER_LIMIT return EINVAL.
    return command == info ? darwin::error::no_entry
                           : darwin::error::invalid_argument;
}

namespace {
    struct LedgerInfo64 {
        std::array<char, 32> name;
        std::int64_t id;
        std::int64_t entries;
    };
    struct LedgerTemplateEntry {
        std::array<char, 32> name, group, units;
    };
    struct LedgerEntryInfo64 {
        std::int64_t balance, credit, debit, limit;
        std::uint64_t refill_period, since_last_refill;
    };
    static_assert(std::endian::native == std::endian::little);
    static_assert(sizeof(LedgerInfo64) == 48);
    static_assert(sizeof(LedgerTemplateEntry) == 96);
    static_assert(sizeof(LedgerEntryInfo64) == 48);

    constexpr LedgerTemplateEntry footprint_template {
        { "phys_footprint" }, { "physmem" }, { "bytes" }
    };
    constexpr std::int32_t ledger_entry_count = 1;

    template <typename AddressSpaceType, typename Address>
    std::uint32_t control_impl(AddressSpaceType& memory,
        KernelSharedState& state, const ProcessContext& caller,
        std::uint32_t pid, std::uint32_t flavor, Address argument)
    {
        // XNU proc_rlimit_control uses an explicit PID, including for self.
        {
            std::lock_guard lock { state.mach_mutex };
            const auto target = state.processes.find(pid);
            if (target == state.processes.end() || target->second.exited)
                return darwin::error::no_such_process;
            if (pid != caller.pid && caller.effective_uid != 0U &&
                caller.uid != 0U &&
                caller.effective_uid != target->second.effective_uid &&
                caller.uid != target->second.effective_uid)
                return darwin::error::permission_denied;
        }
        constexpr std::uint32_t wakeups_monitor = 1;
        constexpr std::uint32_t cpu_monitor = 2;
        constexpr std::uint32_t enable = 1;
        constexpr std::uint32_t disable = 2;
        constexpr std::uint32_t get_parameters = 4;
        constexpr std::uint32_t set_defaults = 8;
        constexpr std::uint32_t cpu_make_fatal = 0x1000;
        if (flavor == cpu_monitor)
            return (argument & cpu_make_fatal) != 0U
                       ? darwin::error::not_supported
                       : darwin::error::invalid_argument;
        if (flavor != wakeups_monitor)
            return darwin::error::invalid_argument;
        if (argument == 0U ||
            !memory.accessible(argument, 8U, MemoryPermission::Read))
            return darwin::error::bad_address;
        const auto input_flags = memory.read32(argument);
        const auto input_rate = memory.read32(argument + 4U);
        if (!input_flags || !input_rate)
            return darwin::error::bad_address;
        auto flags = *input_flags;
        auto rate = *input_rate;
        if ((flags & get_parameters) != 0U) {
            // No interrupt-wakeup ledger is active. GET takes precedence over
            // the other flags and reports the native disabled representation.
            flags = disable;
            rate = 0xffff'ffffU;
        } else if ((flags & enable) != 0U) {
            if ((flags & set_defaults) == 0U &&
                static_cast<std::int32_t>(rate) < 0)
                return darwin::error::invalid_argument;
            // Do not claim enforcement when there is no guest accounting
            // source.
            return darwin::error::not_supported;
        }
        if (!memory.accessible(argument, 8U, MemoryPermission::Write) ||
            !memory.write32(argument, flags) ||
            !memory.write32(argument + 4U, rate))
            return darwin::error::bad_address;
        return 0;
    }
} // namespace

std::uint32_t query_ledger(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t caller, std::uint32_t command, std::uint64_t argument1,
    std::uint64_t argument2, std::uint64_t argument3)
{
    namespace error = darwin::error;
    // The iOS 7 kernel copies in the signed entry count before looking up
    // the target. Template queries use the calling task's ledger.
    const auto count_address = command == template_info ? argument2 : argument3;
    std::int32_t count = 0;
    if (command == entry_info || command == template_info) {
        const auto requested = memory.read32(count_address);
        if (count_address == 0 || !requested)
            return error::bad_address;
        if (std::bit_cast<std::int32_t>(*requested) < 0)
            return error::invalid_argument;
        count = *requested == 0 ? 0 : ledger_entry_count;
    }

    std::int64_t id = 0;
    std::int64_t footprint = 0;
    {
        const std::lock_guard lock { state.mach_mutex };
        const auto pid = command == template_info ? caller
            : static_cast<std::uint32_t>(argument1);
        const auto process = state.processes.find(pid);
        if (process == state.processes.end() || process->second.exited)
            return error::no_such_process;
        // The 11A470a kernel has no UID check here. Its optional MAC
        // ledger hook is absent from both shipped MAC policy registrations.
        if (command != info && command != entry_info && command != template_info)
            return error::invalid_argument;
        const auto task = state.arm64_task_address_spaces.find(pid);
        if (task == state.arm64_task_address_spaces.end())
            return command == info ? error::no_entry : error::invalid_argument;
        id = static_cast<std::int64_t>(process->second.incarnation);
        if (command == entry_info && count != 0)
            footprint = static_cast<std::int64_t>(
                task->second->task_memory_usage().footprint_bytes);
    }

    if (command == info) {
        const LedgerInfo64 result { { "Per-task ledger" }, id, ledger_entry_count };
        return memory.copy_to_user(argument2, std::as_bytes(std::span { &result, 1 }))
            ? 0U : error::bad_address;
    }
    if (count != 0) {
        // Charge the instantaneous footprint. The modeled gauge has
        // no outstanding debit, limit or periodic refill.
        const LedgerEntryInfo64 entry { footprint, footprint, 0,
            std::numeric_limits<std::int64_t>::max(), 0, state.clock.now() };
        const auto bytes = command == template_info
            ? std::as_bytes(std::span { &footprint_template, 1 })
            : std::as_bytes(std::span { &entry, 1 });
        const auto output_address = command == template_info ? argument1 : argument2;
        if (!memory.copy_to_user(output_address, bytes))
            return error::bad_address;
    }
    return memory.copy_to_user(count_address, std::as_bytes(std::span { &count, 1 }))
        ? 0U : error::bad_address;
}

std::uint32_t control(AddressSpace& memory, KernelSharedState& state,
    const ProcessContext& caller, std::uint32_t pid, std::uint32_t flavor,
    std::uint32_t argument)
{
    return control_impl(memory, state, caller, pid, flavor, argument);
}

std::uint32_t control(AddressSpace64& memory, KernelSharedState& state,
    const ProcessContext& caller, std::uint32_t pid, std::uint32_t flavor,
    std::uint64_t argument)
{
    return control_impl(memory, state, caller, pid, flavor, argument);
}

} // namespace ilemu::kernel_bsd::resource_monitor
