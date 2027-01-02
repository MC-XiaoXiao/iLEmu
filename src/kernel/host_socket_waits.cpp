// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/kevent_wire.hpp"
#include <algorithm>
#include <bit>

namespace ilemu {
namespace {
    std::uint8_t socket_interest(std::int16_t filter)
    {
        switch (filter) {
        case darwin::kqueue::filter_read: return SocketReadable;
        case darwin::kqueue::filter_write: return SocketWritable;
        case darwin::kqueue::filter_socket: return SocketWritable | SocketReadClosed;
        default: return 0;
        }
    }

    template<typename Add>
    void add_select_word(std::uint32_t base, std::uint32_t count,
        std::uint32_t reads, std::uint32_t writes, const Add& add)
    {
        for (auto bits = reads | writes; bits; bits &= bits - 1U) {
            const auto bit = static_cast<std::uint32_t>(std::countr_zero(bits));
            if (base + bit >= count)
                break;
            std::uint8_t events = 0;
            if (reads & (1U << bit)) events |= SocketReadable;
            if (writes & (1U << bit)) events |= SocketWritable;
            add(base + bit, events);
        }
    }
}

void CompatibilityKernel::collect_host_socket_requests(std::uint32_t fd,
    std::uint8_t events, HostSocketRequests& requests,
    VisitedDescriptors& visited) const
{
    if (const auto socket = host_sockets_.find(fd); socket != host_sockets_.end()) {
        auto& request = requests[fd];
        request.first = socket->second;
        request.second |= events;
        return;
    }
    if (!visited.insert(fd).second)
        return;
    if (const auto duplicate = duplicated_descriptors_.find(fd);
        duplicate != duplicated_descriptors_.end())
        collect_host_socket_requests(duplicate->second, events, requests, visited);
    if (const auto queue = kqueues_.find(fd); queue != kqueues_.end()) {
        for (const auto& registration : queue->second) {
            if (!registration.enabled)
                continue;
            if (const auto interest = socket_interest(registration.filter))
                collect_host_socket_requests(static_cast<std::uint32_t>(registration.ident),
                    interest, requests, visited);
        }
    }
}

CompatibilityKernel::HostSocketRequests CompatibilityKernel::host_readiness_requests(
    const std::array<std::uint32_t, 16>& registers, std::uint32_t number) const
{
    HostSocketRequests requests;
    VisitedDescriptors visited;
    const auto add = [&](std::uint32_t fd, std::uint8_t events) {
        collect_host_socket_requests(fd, events, requests, visited);
    };
    if (number == darwin::syscall::poll && registers[1] <= 1024U) {
        for (std::uint32_t i = 0; i < registers[1]; ++i) {
            const auto address = registers[0] + i * darwin::poll::pollfd_size;
            const auto fd = memory_.read32(address);
            const auto events = memory_.read16(address + darwin::poll::events_offset);
            if (!fd || !events)
                return {};
            if (static_cast<std::int32_t>(*fd) < 0)
                continue;
            std::uint8_t mask = 0;
            if (*events & (darwin::poll::in | darwin::poll::read_normal | darwin::poll::read_band | darwin::poll::hangup))
                mask |= SocketReadable;
            if (*events & (darwin::poll::out | darwin::poll::write_normal | darwin::poll::write_band))
                mask |= SocketWritable;
            add(*fd, mask);
        }
    } else if (number == 93U && registers[0] <= 1024U) {
        for (std::uint32_t base = 0; base < registers[0]; base += 32U) {
            const auto word = [&](std::uint32_t address) {
                return address ? memory_.read32(address + base / 8U) : std::optional { 0U };
            };
            const auto reads = word(registers[1]);
            if (!reads)
                return {};
            const auto writes = word(registers[2]);
            if (!writes)
                return {};
            add_select_word(base, registers[0], *reads, *writes, add);
        }
    } else if ((number == 363U || number == 369U || number == 374U) &&
               registers[2] <= 4096U && registers[4] != 0) {
        auto fd = registers[0];
        if (number == 374U) {
            const auto flags = memory_.read32(registers[13] + 28U);
            if (flags && (*flags & 0x20U))
                fd = darwin::kqueue::workqueue_descriptor;
        }
        add(fd, SocketReadable);
        const KeventWireFormat wire { number == 374U
            ? darwin::kqueue::WireFormat::QualityOfService
            : number == 369U ? darwin::kqueue::WireFormat::Extended64
                             : darwin::kqueue::WireFormat::Legacy32 };
        for (std::uint32_t i = 0; i < registers[2]; ++i) {
            const auto change = wire.read(memory_, registers[1] + i * wire.size());
            if (!change)
                return {};
            if (const auto interest = socket_interest(change->filter))
                add(static_cast<std::uint32_t>(change->ident), interest);
        }
    }
    return requests;
}

void CompatibilityKernel::update_host_socket_watches(std::size_t processor,
    const HostSocketRequests& requests, bool snapshot)
{
    auto found = host_socket_watches_.find(processor);
    if (!snapshot && found != host_socket_watches_.end() &&
        found->second.size() == requests.size() &&
        std::equal(found->second.begin(), found->second.end(), requests.begin(),
            [](const auto& watch, const auto& request) {
                return watch.fd == request.first && watch.socket == request.second.first &&
                       watch.events == request.second.second;
            }))
        return;
    if (requests.empty()) {
        if (found != host_socket_watches_.end())
            host_socket_watches_.erase(found);
        return;
    }
    std::vector<HostSocketWatch> watches;
    watches.reserve(requests.size());
    for (const auto& [fd, request] : requests) {
        auto subscription = request.first->observe(request.second);
        if (auto signal = poll_gate_.signal())
            subscription->set_commit_wake([signal] { signal->notify(); });
        watches.push_back({ fd, request.first, request.second, std::move(subscription) });
    }
    host_socket_watches_.insert_or_assign(processor, std::move(watches));
}

void CompatibilityKernel::refresh_host_socket_watches(std::size_t processor)
{
    if (pending_host_readiness_.contains(processor) ||
        (host_sockets_.empty() && !host_socket_watches_.contains(processor)))
        return;
    const auto kevent = pending_kevents_.find(processor);
    if (kevent != pending_kevents_.end()) {
        const SocketWatchStamp stamp { host_poll_descriptor_generation_, host_sockets_generation_,
            kevent->second.queue_fd };
        const auto cached = socket_watch_stamps_.find(processor);
        if (cached != socket_watch_stamps_.end() && cached->second == stamp)
            return;
    } else if (!host_socket_watches_.contains(processor) &&
        (!non_empty_wait_maps_ || (!pending_host_connects_.contains(processor) &&
            !pending_host_accepts_.contains(processor) && !pending_host_writes_.contains(processor) &&
            !pending_socket_reads_.contains(processor) && !pending_recvmsgs_.contains(processor) &&
            !pending_polls_.contains(processor) && !pending_selects_.contains(processor)))) {
        return;
    }
    HostSocketRequests requests;
    VisitedDescriptors visited;
    const auto add = [&](std::uint32_t fd, std::uint8_t events) {
        collect_host_socket_requests(fd, events, requests, visited);
    };
    if (const auto wait = pending_host_connects_.find(processor); wait != pending_host_connects_.end())
        add(wait->second.fd, SocketWritable);
    if (const auto wait = pending_host_accepts_.find(processor); wait != pending_host_accepts_.end())
        add(wait->second.fd, SocketReadable);
    if (const auto wait = pending_host_writes_.find(processor); wait != pending_host_writes_.end())
        requests[wait->second.fd] = { wait->second.socket, SocketWritable };
    if (const auto wait = pending_socket_reads_.find(processor); wait != pending_socket_reads_.end())
        add(wait->second.fd, SocketReadable);
    if (const auto wait = pending_recvmsgs_.find(processor); wait != pending_recvmsgs_.end())
        add(wait->second.fd, SocketReadable);
    if (kevent != pending_kevents_.end())
        add(kevent->second.queue_fd, SocketReadable);
    if (const auto wait = pending_polls_.find(processor); wait != pending_polls_.end()) {
        for (const auto& entry : wait->second.entries) {
            if (entry.fd < 0)
                continue;
            std::uint8_t events = 0;
            if (entry.events & (darwin::poll::in | darwin::poll::read_normal | darwin::poll::read_band | darwin::poll::hangup))
                events |= SocketReadable;
            if (entry.events & (darwin::poll::out | darwin::poll::write_normal | darwin::poll::write_band))
                events |= SocketWritable;
            add(static_cast<std::uint32_t>(entry.fd), events);
        }
    }
    if (const auto wait = pending_selects_.find(processor); wait != pending_selects_.end()) {
        const auto& select = wait->second;
        for (std::uint32_t base = 0; base < select.descriptor_count; base += 32U)
            add_select_word(base, select.descriptor_count, select.read_words[base / 32U],
                select.write_words[base / 32U], add);
    }
    update_host_socket_watches(processor, requests);
    if (kevent != pending_kevents_.end())
        socket_watch_stamps_[processor] = { host_poll_descriptor_generation_, host_sockets_generation_,
            kevent->second.queue_fd };
    else
        socket_watch_stamps_.erase(processor);
}

bool CompatibilityKernel::defer_host_readiness(Cpu& cpu, std::uint32_t number)
{
    if (host_sockets_.empty())
        return false;
    if (number != 93U && number != darwin::syscall::poll &&
        number != 363U && number != 369U && number != 374U)
        return false;
    const auto requests = host_readiness_requests(cpu.registers(), number);
    if (requests.empty())
        return false;
    // Positive levels survive until socket I/O advances the resource version.
    // Reuse them for repeated queries; a negative/unknown observation requires
    // a fresh asynchronous snapshot, including for a zero-timeout syscall.
    if (std::all_of(requests.begin(), requests.end(), [](const auto& request) {
            const auto events = request.second.second;
            const auto ready = request.second.first->readiness();
            return events != 0 && ((ready & events) == events ||
                (ready & (SocketDisconnected | SocketError)) != 0);
        }))
        return false;
    const auto processor = cpu.processor_id();
    socket_watch_stamps_.erase(processor);
    update_host_socket_watches(processor, requests, true);
    pending_host_readiness_[processor] = { number, cpu.registers(), shared_state_->clock.now() };
    process_.waiting_for_events = true;
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
    return true;
}

std::optional<bool> CompatibilityKernel::deliver_host_readiness(Cpu& cpu)
{
    const auto processor = cpu.processor_id();
    const auto pending = pending_host_readiness_.find(processor);
    if (pending == pending_host_readiness_.end())
        return std::nullopt;
    // A close/dup2 while the snapshot was in flight must never let an old
    // resource's result describe a newly allocated socket with the same fd.
    update_host_socket_watches(processor,
        host_readiness_requests(pending->second.registers, pending->second.number));
    const auto watches = host_socket_watches_.find(processor);
    if (watches != host_socket_watches_.end() &&
        !std::all_of(watches->second.begin(), watches->second.end(),
            [](const auto& watch) { return watch.subscription->sampled(); }))
        return false;
    const auto invocation = pending->second;
    pending_host_readiness_.erase(pending);
    // Redispatch can replace this snapshot with a different pending wait.
    pending_io_poll_cache_.erase(processor);
    cpu.registers() = invocation.registers;
    cpu.clear_halt();
    process_.waiting_for_events = false;
    if (invocation.number == 93U || invocation.number == darwin::syscall::poll)
        dispatch_bsd_events(cpu, invocation.number);
    else
        dispatch_bsd_kqueue(cpu, invocation.number);
    const auto elapsed = shared_state_->clock.now() - invocation.guest_time;
    const auto preserve_deadline = [elapsed](auto& waits, std::size_t slot) {
        if (const auto wait = waits.find(slot); wait != waits.end() && wait->second.deadline)
            *wait->second.deadline -= std::min(*wait->second.deadline, elapsed);
    };
    preserve_deadline(pending_polls_, processor);
    preserve_deadline(pending_selects_, processor);
    preserve_deadline(pending_kevents_, processor);
    // Replacing the snapshot continuation can introduce a virtual deadline
    // without changing the processor's membership in the pending wait set.
    note_timer_deadline_transition();
    ++pending_event_topology_generation_;
    invalidate_event_poll();
    return !has_pending_event_locked(processor);
}

void CompatibilityKernel::close_host_socket_waits(std::uint32_t fd)
{
    const auto cancel = [&](const auto& waits) {
        for (const auto& [processor, wait] : waits) {
            if (wait.fd == fd) {
                closed_host_socket_waits_.insert(processor);
                host_socket_watches_.erase(processor);
            }
        }
    };
    cancel(pending_host_connects_);
    cancel(pending_host_accepts_);
    cancel(pending_socket_reads_);
    cancel(pending_recvmsgs_);
}

} // namespace ilemu
