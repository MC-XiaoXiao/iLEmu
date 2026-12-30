// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Handle guest purgeable-memory state queries and transitions.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/vm_map.defs
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/osfmk/mach/mach_vm.defs

#include "kernel/kernel.hpp"

#include "foundation/vm_purgable.hpp"
#include "foundation/host_memory.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/vm_map_mig_ids.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <string>

#include "../support.hpp"
#include "wire_format.hpp"
#include "wire_reply.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t mach_vm_purgable_control_identifier = 4818U;
    constexpr std::uint32_t reply_size = 40U;
    constexpr std::uint32_t kern_invalid_argument = 4U;

    bool pressure_sweep_due()
    {
#if defined(__ANDROID__)
        // Bound both procfs reads and sweeps. Continuously purging on every
        // unlock during sustained pressure would defeat cache regeneration.
        using Clock = std::chrono::steady_clock;
        thread_local Clock::time_point next_sample;
        const auto now = Clock::now();
        if (now < next_sample)
            return false;
        next_sample = now + std::chrono::seconds { 1 };
        std::ifstream input { "/proc/meminfo" };
        HostMemoryBudgetSnapshot sample;
        std::string key, unit;
        std::uint64_t kib {};
        while (input >> key >> kib >> unit) {
            if (key == "MemTotal:") {
                sample.physical_known = true;
                sample.physical_bytes = kib * 1024U;
            } else if (key == "MemAvailable:") {
                sample.available_known = true;
                sample.available_bytes = kib * 1024U;
                break;
            }
        }
        return host_memory_is_pressured(sample);
#else
        return false;
#endif
    }

} // namespace

bool CompatibilityKernel::dispatch_mach_vm_purgable_message(
    Cpu& cpu, const MachMessageRequest& request)
{
    using namespace mach_support;
    using namespace mach_vm_support;

    const auto is_mach_vm =
        request.identifier == mach_vm_purgable_control_identifier;
    if (request.identifier !=
            mig_message_id(xnu::mig::vm_map::Routine::vm_purgable_control) &&
        !is_mach_vm) {
        return false;
    }

    auto& registers = cpu.registers();
    const auto fail_transport = [&] {
        registers[0] = mach_receive_invalid_data;
        return true;
    };
    const auto wire = MachVmWireFormat::for_interface(is_mach_vm, shared_state_->darwin_version);
    const auto control_offset = 32U + wire.address_size();
    if (registers[2] < control_offset + 8U || registers[3] < reply_size ||
        !message_range_fits(request.address, control_offset + 8U))
        return fail_transport();

    const auto address = wire.read_address(memory_, request.address + 32U);
    const auto control = memory_.read32(request.address + control_offset);
    const auto input_state = memory_.read32(request.address + control_offset + 4U);
    if (!address || !control || !input_state)
        return fail_transport();

    std::uint32_t result = kern_success;
    std::uint32_t output_state = *input_state;
    bool targets_current_task = false;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        targets_current_task =
            target_task_for_port(*shared_state_, process_.pid,
                request.remote_port) == process_.pid;
    }

    if (!targets_current_task || *control > vm_purgable::purge_all ||
        (*control == vm_purgable::set_state && (*input_state & ~vm_purgable::argument_mask))) {
        result = kern_invalid_argument;
    } else if (*control != vm_purgable::purge_all && *address > UINT32_MAX) {
        result = kern_invalid_address;
    } else {
        const bool pressure = *control != vm_purgable::purge_all && pressure_sweep_due();
        const bool unlocking = *control == vm_purgable::set_state &&
            (*input_state & vm_purgable::state_mask) == vm_purgable::volatile_memory;
        if (pressure && !unlocking)
            memory_.purge_volatile_objects();
        using Result = AddressSpace::PurgableResult;
        switch (memory_.purgable_control(static_cast<std::uint32_t>(*address),
                    *control, output_state)) {
        case Result::Success:
            if (pressure && unlocking)
                memory_.purge_volatile_objects();
            if (*control == vm_purgable::purge_all) {
                // A named object may outlive its last mapping.
                std::lock_guard lock { shared_state_->mach_mutex };
                for (const auto& [name, entry] : shared_state_->mach_memory_entries)
                    if (entry.object && entry.object->purgable)
                        entry.object->purgable->purge_if_volatile();
            }
            break;
        case Result::InvalidAddress:
            result = kern_invalid_address;
            break;
        case Result::ProtectionFailure:
            result = 2U;
            break;
        case Result::InvalidArgument:
            result = kern_invalid_argument;
            break;
        }
    }

    if (result != kern_success) {
        if (!write_simple_reply(memory_, request.address, request.local_port, request.identifier, result))
            return fail_transport();
        registers[0] = kern_success;
        return true;
    }
    const std::array<std::uint32_t, reply_size / sizeof(std::uint32_t)> reply {
        darwin::mig_wire::message_bits(
            darwin::mig_wire::disposition_move_send_once),
        reply_size,
        request.local_port,
        0U,
        0U,
        request.identifier + 100U,
        0U,
        1U,
        result,
        output_state,
    };
    if (!write_words(memory_, request.address, reply))
        return fail_transport();

    output_.write(
        "[vm] purgable pid=" + std::to_string(process_.pid) + " interface=" +
        (is_mach_vm ? std::string { "mach_vm" } : std::string { "vm_map" }) +
        " address=" + std::to_string(*address) +
        " control=" + std::to_string(*control) +
        " input-state=" + std::to_string(*input_state) +
        " output-state=" + std::to_string(output_state) +
        " result=" + std::to_string(result) + "\n");
    registers[0] = kern_success;
    return true;
}

} // namespace ilemu
