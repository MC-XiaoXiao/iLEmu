// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "support.hpp"
#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <limits>
#include <mutex>
#include <string>

namespace ilemu {
namespace {
    constexpr std::uint32_t kevent_flag_workqueue = 0x20U;
}

bool CompatibilityKernel::try_lane_kevent(Cpu& cpu, std::uint32_t number)
{
    using namespace darwin::kqueue;
    const auto& r = cpu.registers();
    const auto queue = kqueues_.find(r[0]);
    if (r[2] > 64 || r[4] > 4096 ||
        r[0] == workqueue_descriptor || queue == kqueues_.end())
        return false;
    std::optional<std::uint32_t> flags;
    if (number == 374U) {
        // The QoS data size is input-only here. Changelists that use it
        // stay on the serial path so we never re-read guest memory there.
        if ((r[6] && (r[2] || !memory_.read_resident_u32(r[6]))) || r[13] > UINT32_MAX - 31U ||
            !memory_.private_anonymous_range(r[13] + 28U, 4))
            return false;
        flags = memory_.read_resident_u32(r[13] + 28U);
        if (!flags || (*flags & (kevent_flag_workqueue | 0x0cU)))
            return false;
    } else {
        flags = number == 369U ? r[5] : 0U;
        if (number == 369U && (*flags & ~3U))
            return false;
    }
    const auto timeout = number == 374U ? 0U : r[number == 369U ? 6U : 5U];
    bool zero_timeout = false;
    if (timeout && !(*flags & 3U)) {
        if (!memory_.private_anonymous_range(timeout, 8) ||
            !memory_.accessible(timeout, 8, MemoryPermission::Read))
            return false;
        const auto seconds = memory_.read_resident_u32(timeout);
        const auto nanoseconds = memory_.read_resident_u32(timeout + 4U);
        if (!seconds || !nanoseconds ||
            static_cast<std::int32_t>(*seconds) < 0 ||
            *nanoseconds >= nanoseconds_per_second)
            return false;
        zero_timeout = !*seconds && !*nanoseconds;
    }
    if (r[4] && !(*flags & 3U) && !zero_timeout)
        return false;
    const auto format = number == 374U ? WireFormat::QualityOfService
        : number == 369U ? WireFormat::Extended64 : WireFormat::Legacy32;
    const KeventWireFormat wire { format };
    // Serial receipt copyout may overwrite a later change before it is read.
    if (r[2] && r[4] && r[1] < std::uint64_t { r[3] } + r[4] * wire.size() &&
        r[3] < std::uint64_t { r[1] } + r[2] * wire.size())
        return false;
    const auto valid = [&](auto address, auto count, MemoryPermission permission) {
        const auto bytes = count * wire.size();
        return !bytes || (address && memory_.private_anonymous_range(address, bytes) &&
            memory_.accessible(address, bytes, permission) &&
            (permission != MemoryPermission::Write || !memory_.has_executable_pages(address, bytes)));
    };
    if (!valid(r[1], r[2], MemoryPermission::Read) || !valid(r[3], r[4], MemoryPermission::Write))
        return false;
    // Readiness can recursively poll a nested queue, call a device provider,
    // or perform a full Mach receive into a separate, unvalidated buffer.
    const bool collecting = r[4] && !(*flags & 2U);
    const auto safe = [&](const auto& event) {
        switch (event.filter) {
        case filter_mach_port:
            // Legacy32 reports the ready name and never receives a message.
            return !collecting || number == 363U ||
                !(event.filter_flags & darwin::mach_message::option_receive);
        case filter_read: case filter_write: {
            const auto fd = static_cast<std::uint32_t>(event.ident);
            return !collecting || (event.ident <= UINT32_MAX && !kqueues_.contains(fd) &&
                !host_sockets_.contains(fd) && (!virtual_descriptors_.contains(fd) ||
                    socket_pair_endpoints_.contains(fd) || virtual_udp_sockets_.contains(fd)));
        }
        case filter_timer: case filter_user: case filter_process: case filter_vnode: case filter_signal:
            return true;
        default:
            return false;
        }
    };
    if (collecting && !std::ranges::all_of(queue->second, safe)) {
        // A zero-capacity probe cannot receive into a Mach knote's secondary
        // buffer. Only commit a miss. On fallback leave every EV_CLEAR edge
        // intact, and let the serial handler re-evaluate any ready sources.
        if (r[2] || !std::ranges::all_of(queue->second, [&](const auto& event) {
                return !event.clear_delivered && (event.filter == filter_mach_port || safe(event));
            }))
            return false;
        const auto ready = collect_ready_kevents(cpu.processor_id(), queue, 0, 0, format);
        if (!ready || *ready)
            return false;
        bsd_success(cpu, 0);
        return true;
    }
    if (!r[2]) {
        // No changes, receipts, workqueue redrive or blocking timeout.
        const auto ready = collecting
            ? collect_ready_kevents(cpu.processor_id(), queue, r[3], r[4], format)
            : std::optional<std::uint32_t> { 0 };
        if (ready)
            bsd_success(cpu, *ready);
        else
            bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    // Validate the entire disjoint changelist before committing any changes.
    boost::container::small_vector<KeventValue, 4> changes;
    changes.reserve(r[2]);
    for (std::uint32_t i = 0; i < r[2]; ++i) {
        const auto change = wire.read(memory_, r[1] + i * wire.size());
        if (!change || !safe(*change))
            return false;
        changes.push_back(*change);
    }
    dispatch_bsd_kqueue(cpu, number, *flags, { changes.data(), changes.size() });
    return true;
}

void CompatibilityKernel::dispatch_bsd_kqueue(Cpu& cpu, std::uint32_t number,
    std::optional<std::uint32_t> lane_flags, std::span<const KeventValue> changes)
{
    auto& registers = cpu.registers();
    switch (number) {
    case 362: { // kqueue
        const auto fd = allocate_file_descriptor();
        if (!fd) {
            bsd_error(cpu, 24); // EMFILE
            return;
        }
        virtual_descriptors_.emplace(*fd, "kqueue");
        kqueues_.emplace(*fd, std::vector<KeventRegistration> { });
        bsd_success(cpu, *fd);
        return;
    }
    case 363: // kevent
    case 369: // kevent64
    case 374: { // kevent_qos
        const bool qos = number == 374U;
        const auto format = qos ? darwin::kqueue::WireFormat::QualityOfService
                            : number == 369U
                                ? darwin::kqueue::WireFormat::Extended64
                                : darwin::kqueue::WireFormat::Legacy32;
        const KeventWireFormat wire { format };
        const auto timeout_address =
            qos ? 0U : registers[number == 369U ? 6U : 5U];
        std::uint32_t call_flags = number == 369U ? registers[5] : 0U;
        if (qos) {
            // ARM32 syscall wrappers marshal seven words into r0-r6.
            // XNU reads argument eight at saved SP + seven natural words.
            const auto flags = lane_flags ? lane_flags : registers[13] <= UINT32_MAX - 28U
                                   ? memory_.read32(registers[13] + 28U)
                                   : std::nullopt;
            if (!flags ||
                (registers[6] != 0U && !memory_.read32(registers[6]))) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            call_flags = *flags & 0x2fU;
            // Stack-oriented copyout has a different user-buffer contract.
            if ((call_flags & 0x0cU) != 0U) {
                bsd_error(cpu, 45); // ENOTSUP
                return;
            }
        }
        const auto workqueue_queue =
            qos && (call_flags & kevent_flag_workqueue) != 0U;
        const auto fd = workqueue_queue
                            ? darwin::kqueue::workqueue_descriptor
                            : registers[0];
        if (workqueue_queue)
            ensure_workqueue_entry();
        const auto queue = workqueue_queue ? workqueue_entry_locked() : kqueues_.find(fd);
        if (queue == kqueues_.end() || registers[2] > 4096 ||
            registers[4] > 4096) {
            bsd_error(cpu, queue == kqueues_.end()
                               ? bsd_support::bad_file_descriptor
                               : bsd_support::invalid_argument);
            return;
        }
        if (workqueue_queue && registers[4] != 0U &&
            (call_flags & 0x02U) == 0U) {
            // Only the kernel's worker upcall can drain this queue. User
            // kevent_qos calls may request change-error receipts.
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto valid_range = [&](std::uint32_t address, std::uint32_t count,
                                     MemoryPermission permission) {
            const auto bytes = static_cast<std::uint64_t>(count) * wire.size();
            return count == 0U ||
                   (address != 0U &&
                       static_cast<std::uint64_t>(address) + bytes <=
                           (1ULL << 32U) &&
                       memory_.accessible(address,
                           static_cast<std::uint32_t>(bytes), permission));
        };
        if (!valid_range(registers[1], registers[2], MemoryPermission::Read) ||
            !valid_range(registers[3], registers[4], MemoryPermission::Write)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (registers[2] != 0U)
            note_local_io_event_transition_locked(true);
        std::uint32_t receipts_written = 0;
        const auto write_receipt = [&](KeventValue value,
                                       std::uint32_t error) {
            if (receipts_written >= registers[4] || registers[3] == 0)
                return false;
            value.flags |= darwin::kqueue::event_error;
            value.data = error;
            if (!wire.write(memory_,
                    registers[3] + receipts_written * wire.size(), value))
                return false;
            ++receipts_written;
            return true;
        };
        for (std::uint32_t index = 0; index < registers[2]; ++index) {
            const auto value = lane_flags ? std::optional { changes[index] } :
                wire.read(memory_, registers[1] + index * wire.size());
            if (!value) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto change_error = apply_kevent_change(fd, *value);
            if (change_error != 0U) {
                if ((call_flags & 2U) != 0U &&
                    write_receipt(*value, change_error))
                    continue;
                bsd_error(cpu, change_error);
                return;
            }
            if ((value->flags & darwin::kqueue::event_receipt) != 0U &&
                !write_receipt(*value, 0U)) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
        }
        if (workqueue_queue &&
            !request_workqueue_kevents(&cpu)) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
        if (receipts_written != 0 || (call_flags & 2U) != 0U) {
            bsd_success(cpu, receipts_written);
            return;
        }
        std::optional<std::uint64_t> timeout_deadline;
        // The lane validated the timeout before committing its changelist.
        // A second guest read here could turn a poll into a blocking wait.
        bool poll_only = lane_flags.has_value() || (call_flags & 1U) != 0U;
        if (timeout_address != 0 && !poll_only) {
            const auto seconds_word =
                memory_.read32(timeout_address +
                               darwin::kqueue::arm32_timespec::seconds_offset);
            const auto nanoseconds_word = memory_.read32(
                timeout_address +
                darwin::kqueue::arm32_timespec::nanoseconds_offset);
            if (!seconds_word || !nanoseconds_word) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto seconds = static_cast<std::int32_t>(*seconds_word);
            const auto nanoseconds =
                static_cast<std::int32_t>(*nanoseconds_word);
            if (seconds < 0 || nanoseconds < 0 ||
                static_cast<std::uint64_t>(nanoseconds) >=
                    darwin::kqueue::nanoseconds_per_second) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto duration = static_cast<std::uint64_t>(seconds) *
                                      darwin::kqueue::nanoseconds_per_second +
                                  static_cast<std::uint64_t>(nanoseconds);
            poll_only = duration == 0;
            if (!poll_only && registers[4]) {
                const auto now = shared_state_->clock.now();
                timeout_deadline =
                    duration > std::numeric_limits<std::uint64_t>::max() - now
                        ? std::numeric_limits<std::uint64_t>::max()
                        : now + duration;
            }
        }
        if (registers[4] != 0) {
            const auto ready = collect_ready_kevents(
                cpu.processor_id(), queue, registers[3], registers[4], format);
            if (!ready) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            if (*ready != 0) {
                bsd_success(cpu, *ready);
                return;
            }
        }
        if (registers[4] == 0) {
            bsd_success(cpu, 0);
            return;
        }
        if (poll_only) {
            bsd_success(cpu, 0);
            return;
        }
        process_.waiting_for_events = true;
        pending_kevents_[cpu.processor_id()] = PendingKevent { fd, registers[3],
            registers[4], cpu.processor_id(), timeout_deadline, format };
        if (output_.enabled("[network]")) {
            output_.write(
                "[network] kevent wait pid=" + std::to_string(process_.pid) +
                " fd=" + std::to_string(fd) +
                " registrations=" + std::to_string(queue->second.size()) + "\n");
        }
        bsd_success(cpu, 0);
        cpu.halt(Dynarmic::HaltReason::UserDefined5);
        return;
    }
    }
}
} // namespace ilemu
