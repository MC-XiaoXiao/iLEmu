// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "execution/kernel_entry.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "support.hpp"
#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>

namespace ilemu {
namespace {
    constexpr std::uint32_t kevent_flag_workqueue = 0x20U;

    // Decode a single bounded snapshot with the same wire adapter as the
    // owner. Avoid acquiring the address-space lock for each scalar field.
    struct LaneKeventInput {
        std::array<std::byte, KeventWireFormat { darwin::kqueue::WireFormat::QualityOfService }.size()> bytes;
        bool accessible(std::uint32_t offset, std::uint32_t size, MemoryPermission) const
        {
            return offset <= bytes.size() && size <= bytes.size() - offset;
        }
        template<class T>
        std::optional<T> load(std::uint32_t offset) const
        {
            if (!accessible(offset, sizeof(T), MemoryPermission::Read))
                return std::nullopt;
            T value;
            std::memcpy(&value, bytes.data() + offset, sizeof(T));
            return value;
        }
        auto read16(std::uint32_t offset) const { return load<std::uint16_t>(offset); }
        auto read32(std::uint32_t offset) const { return load<std::uint32_t>(offset); }
        auto read64(std::uint32_t offset) const { return load<std::uint64_t>(offset); }
    };

    std::optional<KeventValue> read_lane_change(const AddressSpace& memory,
        KeventWireFormat wire, std::uint32_t address, bool anonymous)
    {
        if constexpr (std::endian::native != std::endian::little)
            return anonymous ? wire.read(memory, address) : std::nullopt;
        // ARM32 consumes ext[0..1]. The full range was preflighted above,
        // but the two reserved QoS words must not cause an extra page-in.
        LaneKeventInput input {};
        const auto used = wire.size() == input.bytes.size() ? 56U : wire.size();
        if (anonymous) {
            if (!memory.copy_out(address, std::span { input.bytes }.first(used)))
                return std::nullopt;
        } else if (!memory.try_read_resident(address, std::span { input.bytes }.first(used)))
            return std::nullopt;
        return wire.read(input, 0U);
    }
}

void CompatibilityKernel::note_kevent_changes_locked() noexcept
{
    // apply_kevent_change advances the descriptor and deadline generations.
    // Only a workqueue watching descriptors can depend on another kqueue.
    note_local_io_event_transition_locked();
    if (!workqueue_mach_poll_cache_ || !workqueue_mach_poll_cache_->mach_only)
        ++workqueue_observation_generation_;
}

bool CompatibilityKernel::workqueue_worker_transition_quiet_locked() const
{
    // With no excluded bucket, a worker ceasing to run cannot expose a
    // suppressed level. This also runs on a returning lane, where we cannot
    // ask the scheduler about other workers or publish new subscriptions.
    const auto& cache = workqueue_mach_poll_cache_;
    if (!poll_gate_.attached() || !cache || workqueue_kevent_queued_ ||
        workqueue_kevent_redrive_ || workqueue_kevent_deferred_redrive_ ||
        cache->has_deadlines || !workqueue_redrive_reusable_locked(*cache) ||
        workqueue_socket_watch_stamp_ != std::pair { socket_watch_generation(), host_sockets_generation_ })
        return false;
    const auto queue = workqueue_entry_locked();
    if (queue == kqueues_.end() || !cache->matches(queue->second, workqueue_observation_generation_) ||
        workqueue_mach_dirty_locked(*cache))
        return false;
    return (cache->host_probe == std::chrono::steady_clock::time_point::max() ||
        std::chrono::steady_clock::now() < cache->host_probe) && workqueue_sources_current_locked(*cache);
}

// A cold or invalidated poll cache is not proof that a worker is needed.
// Check levels without consuming edges or installing subscriptions. A queued
// upcall already collects live levels, but a Mach priority boost cannot wait.
bool CompatibilityKernel::lane_workqueue_quiet_locked(std::span<const KeventValue> changes) const
{
    using namespace darwin::kqueue;
    const auto queue = workqueue_entry_locked();
    const auto notes = queue == kqueues_.end() ? std::span<const KeventRegistration> {} :
        std::span<const KeventRegistration> { queue->second };
    std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
    MachKeventSnapshot snapshot {};
    const auto empty_port = [&](const KeventRegistration& note) {
        if (mach_lock.owns_lock() ? mach_kevent_observation_current_with_topology(note, snapshot.topology)
                                 : mach_kevent_observation_current(note))
            return true;
        if (!mach_lock.owns_lock()) {
            mach_lock.lock();
            snapshot = mach_kevent_snapshot_locked();
        }
        return !probe_mach_kevent_locked(note, nullptr, snapshot);
    };
    const auto quiet = [&](const KeventRegistration& note) {
        if (workqueue_kevent_queued_ && !needs_boost_probe(note))
            return true;
        if (note.deferred_delete || note.clear_delivered)
            return false;
        switch (note.filter) {
        case filter_user: return !note.user_triggered;
        case filter_signal: return note.data <= 0;
        case filter_mach_port: return empty_port(note);
        case filter_timer: case filter_process: case filter_vnode: case filter_read: {
            // Process and descriptor sources have their own lock order.
            if (mach_lock.owns_lock())
                mach_lock.unlock();
            const auto source = kevent_source_state(note, std::nullopt);
            return source && !source->ready;
        }
        default: return false;
        }
    };
    for (const auto& note : notes) {
        if (changes.size() == 1U && !note.workqueue_servicer) {
            // A single matching removal cannot expose another knote. Match
            // EV_UDATA_SPECIFIC exactly as apply_kevent_change does.
            const auto& change = changes.front();
            if ((change.flags & (event_delete | event_disable)) && !(change.flags & event_enable) &&
                note.filter == change.filter && note.ident == change.ident &&
                !((change.flags ^ note.flags) & event_udata_specific) &&
                (!(change.flags & event_udata_specific) || change.user_data == note.user_data))
                continue;
        }
        // A disabled Mach servicer can still receive an override until
        // deferred deletion. EV_ENABLE is checked separately below.
        if ((note.enabled || (note.workqueue_servicer && !note.deferred_delete)) && !quiet(note))
            return false;
    }
    for (const auto& change : changes) {
        if (change.flags & event_delete)
            continue;
        if ((change.flags & event_disable) && !(change.flags & event_enable) &&
            !(change.filter == filter_mach_port && (change.flags & event_add) && needs_boost_probe(change)))
            continue;
        // Enabling a disabled note can expose a pending trigger or a
        // deferred EV_DELETE. Do not speculate across earlier batch edits.
        if (change.flags & event_enable) {
            if (changes.size() != 1U)
                return false;
            for (const auto& note : notes)
                if (!note.enabled && note.filter == change.filter && note.ident == change.ident && !quiet(note))
                    return false;
        }
        if (workqueue_kevent_queued_ && !needs_boost_probe(change))
            continue;
        if (change.filter == filter_user) {
            if ((change.flags & event_trigger) || (change.filter_flags & user_note_trigger))
                return false;
        } else if (change.flags & event_add) {
            if (change.filter == filter_mach_port) {
                KeventRegistration note {};
                note.ident = change.ident;
                if (!empty_port(note))
                    return false;
            } else if (change.filter == filter_read) {
                KeventRegistration note {};
                note.filter = filter_read;
                note.ident = change.ident;
                if (!quiet(note))
                    return false;
            } else if (change.filter == filter_timer) {
                // Zero and absolute deadlines can expire at registration.
                if (change.data <= 0 || (change.filter_flags & timer_note_absolute))
                    return false;
            } else if (change.filter != filter_signal) {
                return false;
            }
        }
    }
    return true;
}

bool CompatibilityKernel::try_lane_kevent(Cpu& cpu, std::uint32_t number)
{
    using namespace darwin::kqueue;
    const auto& r = cpu.registers();
    std::optional<std::uint32_t> flags;
    if (number == 374U) {
        // Validate both inputs before returning even an immediate error.
        // The ordinary adapter checks the data-size pointer before flags.
        if (r[13] > UINT32_MAX - 31U)
            return false;
        flags = memory_.read_resident_u32(r[13] + 28U);
        if (!flags || (r[6] && !memory_.read_resident_u32(r[6])))
            return false;
        *flags &= 0x2fU;
        if (*flags & 0x0cU) {
            bsd_error(cpu, darwin::error::not_supported);
            return true;
        }
    } else {
        flags = number == 369U ? r[5] & 3U : 0U;
    }
    const bool indexed_native = number == 374U && native_thread_execution_ && poll_gate_.attached();
    const bool workqueue = (*flags & kevent_flag_workqueue) != 0;
    const auto* entry = execution::KernelEntryScope::current();
    const bool concurrent_io = entry && entry->file_service_only;
    // A queued item can require synchronous admission or a donation to an
    // assigned worker. Leave it entirely to the owner, including receipts.
    if ((workqueue && (!indexed_native || workqueue_kevent_queued_)) ||
        (!workqueue && r[0] == workqueue_descriptor))
        return false;
    const auto queue = workqueue ? workqueue_entry_locked() : kqueues_.find(r[0]);
    if (number == 374U && ((!workqueue && queue == kqueues_.end()) ||
            r[2] > 4096U || r[4] > 4096U || (workqueue && r[4] && !(*flags & 2U)) ||
            (r[2] && !r[1]) || (r[4] && !r[3]))) {
        // Preserve error precedence and creation of the private queue.
        // These branches all finish before the first changelist read.
        dispatch_bsd_kqueue(cpu, number, *flags, {});
        return true;
    }
    if (r[2] > 4096U || r[4] > 4096U || (!workqueue && queue == kqueues_.end()))
        return false;
    const auto timeout = number == 374U ? 0U : r[number == 369U ? 6U : 5U];
    bool zero_timeout = false;
    if (timeout && !(*flags & 3U)) {
        if (timeout > UINT32_MAX - 7U)
            return false;
        const auto seconds = memory_.read_resident_u32(timeout);
        const auto nanoseconds = memory_.read_resident_u32(timeout + 4U);
        if (!seconds || !nanoseconds ||
            static_cast<std::int32_t>(*seconds) < 0 ||
            *nanoseconds >= nanoseconds_per_second)
            return false;
        zero_timeout = !*seconds && !*nanoseconds;
    }
    const bool may_wait = r[4] && !(*flags & 3U) && !zero_timeout;
    if (concurrent_io && may_wait)
        return false;
    const auto format = number == 374U ? WireFormat::QualityOfService
        : number == 369U ? WireFormat::Extended64 : WireFormat::Legacy32;
    const KeventWireFormat wire { format };
    const auto input_size = r[2] * wire.size();
    // Error-only calls can write at most one receipt per change. The
    // adapter still validates the full advertised range before any edit.
    const auto outputs = (*flags & 2U) ? std::min(r[2], r[4]) : r[4];
    const bool anonymous = !r[2] || memory_.private_anonymous_range(r[1], input_size);
    if ((r[2] && (!r[1] || (!anonymous && (!indexed_native || r[2] > 16U)) ||
            std::uint64_t { r[1] } + input_size > (1ULL << 32U) ||
            !memory_.accessible(r[1], input_size, MemoryPermission::Read))) ||
        (r[4] && (!r[3] || (outputs < r[4] && !memory_.accessible(r[3], r[4] * wire.size(), MemoryPermission::Write)))) ||
        (outputs && !memory_.writable_private_data_range(r[3], outputs * wire.size())))
        return false;
    boost::container::small_vector<KeventValue, 8> changes;
    changes.reserve(r[2]);
    bool receipt = false;
    for (std::uint32_t i = 0; i < r[2]; ++i) {
        const auto change = read_lane_change(memory_, wire, r[1] + i * wire.size(), anonymous);
        if (!change || (number == 374U && !indexed_kevent_change_safe(*change)))
            return false;
        receipt |= (change->flags & event_receipt) != 0;
        changes.push_back(*change);
    }
    // Receipts end the call before collection. In-place or earlier copyout
    // cannot overwrite a change the serial loop has yet to read.
    if (!r[4] || (*flags & 2U) || receipt) {
        if (r[4] && r[3] > r[1] && r[3] < std::uint64_t { r[1] } + input_size)
            return false;
        dispatch_bsd_kqueue(cpu, number, *flags, { changes.data(), changes.size() });
        return true;
    }
    // Readiness can recursively poll a nested queue, call a device provider,
    // or perform a full Mach receive into a separate, unvalidated buffer.
    const auto safe = [&](const auto& event) {
        switch (event.filter) {
        case filter_mach_port:
            // Legacy32 reports the ready name and never receives a message.
            return number == 363U ||
                !(event.filter_flags & darwin::mach_message::option_receive);
        case filter_read: case filter_write: {
            if (concurrent_io)
                return false;
            const auto fd = static_cast<std::uint32_t>(event.ident);
            return event.ident <= UINT32_MAX && !duplicated_descriptors_.contains(fd) &&
                !kqueues_.contains(fd) && !host_sockets_.contains(fd) &&
                (!virtual_descriptors_.contains(fd) || socket_pair_endpoints_.contains(fd) ||
                    virtual_udp_sockets_.contains(fd) || (event.filter == filter_read &&
                        (fsevent_descriptors_.contains(fd) || network_policy_descriptors_.contains(fd))));
        }
        case filter_vnode:
            return !concurrent_io;
        case filter_timer: case filter_user: case filter_process: case filter_signal:
        case filter_filesystem: case filter_vm:
            return true;
        default:
            return false;
        }
    };
    if (!std::ranges::all_of(queue->second, [&](const auto& event) {
            return (!r[2] && (!event.enabled || event.deferred_delete)) || safe(event);
        })) {
        // A zero-capacity probe cannot receive into a Mach knote's secondary
        // buffer. Only commit a miss. On fallback leave every EV_CLEAR edge
        // intact, and let the serial handler re-evaluate any ready sources.
        if (may_wait || r[2] || !std::ranges::all_of(queue->second, [&](const auto& event) {
                return !event.clear_delivered && (event.filter == filter_mach_port || safe(event));
            }))
            return false;
        const auto ready = collect_ready_kevents(cpu.processor_id(), queue, 0, 0, format);
        if (!ready || *ready)
            return false;
        bsd_success(cpu, 0);
        return true;
    }
    if (!std::ranges::all_of(changes, safe))
        return false;
    if (!changes.empty() && !may_wait) {
        dispatch_bsd_kqueue(cpu, number, *flags, { changes.data(), changes.size() });
        return true;
    }

    // A wait-capable changelist may rearm timers or publish watch changes.
    // Never speculate and try to undo those changes on a blocking miss.
    if (!changes.empty())
        return false;
    // A negative scan can reset EV_CLEAR. Leave those edges to the owner
    // if a miss could block. Other negative scans only cache readiness.
    if (may_wait && std::ranges::any_of(queue->second,
            [](const auto& note) { return note.clear_delivered; }))
        return false;
    const auto ready = collect_ready_kevents(cpu.processor_id(), queue, r[3], r[4], format);
    if (may_wait && ready && !*ready)
        return false;
    if (ready)
        bsd_success(cpu, *ready);
    else
        bsd_error(cpu, bsd_support::bad_address);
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
                (!lane_flags && registers[6] != 0U && !memory_.read32(registers[6]))) {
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
        // Keep the eager invalidation for legacy polling, nested queues
        // and streams whose pending count can precede their wake epoch.
        bool notified = registers[2] && (!poll_gate_.attached() || !fsevent_descriptors_.empty() ||
            (workqueue_mach_poll_cache_ && workqueue_mach_poll_cache_->indirect_descriptors));
        if (notified)
            note_kevent_changes_locked();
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
        std::uint32_t batch_error = 0;
        for (std::uint32_t index = 0; index < registers[2]; ++index) {
            const auto value = lane_flags ? std::optional { changes[index] } :
                wire.read(memory_, registers[1] + index * wire.size());
            if (!value) {
                batch_error = bsd_support::bad_address;
                break;
            }
            // Only effective edits advance this generation, including a
            // deferred deletion that returns EINPROGRESS.
            const auto generation = queue_deadline_generation_;
            const auto change_error = apply_kevent_change(fd, *value);
            if (!notified && generation != queue_deadline_generation_) {
                note_kevent_changes_locked();
                notified = true;
            }
            if (change_error != 0U) {
                if ((call_flags & 2U) != 0U &&
                    write_receipt(*value, change_error))
                    continue;
                batch_error = change_error;
                break;
            }
            if ((value->flags & darwin::kqueue::event_receipt) != 0U &&
                !write_receipt(*value, 0U)) {
                batch_error = bsd_support::bad_address;
                break;
            }
        }
        // Publish the committed prefix even when a later receipt fails.
        bool serviced = true;
        if (workqueue_queue && lane_flags) {
            // apply_kevent_change retires the index on every effective
            // edit. An unchanged batch with no worker, excluded bucket,
            // deadline, drain or donation can keep its existing publication.
            // A racing producer still owns its reverse link or scoped epoch.
            if (notified || !workqueue_kevent_processors_.empty() ||
                !workqueue_worker_transition_quiet_locked()) {
                if (workqueue_mach_poll_cache_ &&
                    !workqueue_redrive_reusable_locked(*workqueue_mach_poll_cache_, true))
                    workqueue_mach_poll_cache_->request_checked = false;
                note_workqueue_kevent_transition();
            }
            cpu.request_host_checkpoint();
        } else if (workqueue_queue) {
            // An existing upcall with no servicer skips the donation scan.
            // Retry its admission here without enqueuing a second request.
            const bool unassigned = workqueue_kevent_queued_ && workqueue_kevent_processors_.empty();
            serviced = request_workqueue_kevents(&cpu);
            if (serviced && unassigned && workqueue_kevent_queued_)
                serviced = service_bsd_workqueue(&cpu);
            if (!serviced && !workqueue_kevent_queued_)
                note_workqueue_kevent_transition();
        }
        if (batch_error) {
            bsd_error(cpu, batch_error);
            return;
        }
        if (!serviced) {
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
        if (registers[4] == 0) {
            bsd_success(cpu, 0);
            return;
        }
        const auto before = poll_only ? std::nullopt : sample_blocking_poll_locked();
        const auto ready = collect_ready_kevents(
            cpu.processor_id(), queue, registers[3], registers[4], format);
        if (!ready) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (*ready || poll_only) {
            bsd_success(cpu, *ready);
            return;
        }
        process_.waiting_for_events = true;
        pending_kevents_[cpu.processor_id()] = PendingKevent { fd, registers[3],
            registers[4], cpu.processor_id(), timeout_deadline, format };
        if (before)
            remember_blocking_poll_locked(cpu.processor_id(), *before);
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
