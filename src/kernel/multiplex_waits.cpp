// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/baseband_device.hpp"
#include "kernel/darwin_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include <algorithm>

namespace ilemu {
namespace {
    void consider_deadline(std::optional<std::uint64_t>& deadline,
        std::optional<std::uint64_t> candidate)
    {
        if (candidate && (!deadline || *candidate < *deadline))
            deadline = candidate;
    }

    std::uint8_t poll_interest(std::uint16_t events)
    {
        std::uint8_t interest = 0;
        if (events & (darwin::poll::in | darwin::poll::read_normal |
                darwin::poll::read_band | darwin::poll::hangup))
            interest |= SocketReadable;
        if (events & (darwin::poll::out | darwin::poll::write_normal |
                darwin::poll::write_band))
            interest |= SocketWritable;
        return interest;
    }
}

void CompatibilityKernel::collect_multiplex_sources(std::uint32_t fd,
    std::uint8_t events, MultiplexSources& sources,
    std::set<std::uint32_t>& visited)
{
    sources.descriptors.insert(fd);
    if (!visited.insert(fd).second)
        return;
    const auto add = [&](const IoEventSource& source) {
        sources.events.push_back(source);
    };
    if (const auto options = socket_options_.find(fd); options != socket_options_.end())
        add(options->second->events);
    if (const auto host = host_sockets_.find(fd); host != host_sockets_.end()) {
        auto& request = sources.hosts[fd];
        request.first = host->second;
        request.second |= events;
    } else if (const auto policy = network_policy_descriptors_.find(fd);
        policy != network_policy_descriptors_.end()) {
        add(policy->second->events());
    } else if (const auto queue = kqueues_.find(fd); queue != kqueues_.end()) {
        add(kqueue_events_[fd]);
        if (events & SocketReadable) {
            for (const auto& registration : queue->second) {
                if (!registration.enabled || registration.deferred_delete)
                    continue;
                const auto deadline = sources.deadline;
                collect_kevent_sources(registration, sources, visited);
                if (fd == darwin::kqueue::workqueue_descriptor &&
                    (workqueue_kevent_queued_ || workqueue_kevent_bucket_active(
                        workqueue_kevent_qos(registration, { }).bucket)))
                    sources.deadline = deadline;
            }
        }
    } else if (const auto listener = unix_listener_states_.find(fd);
        listener != unix_listener_states_.end()) {
        add(listener->second->events);
    } else if (virtual_udp_sockets_.contains(fd) || bpf_descriptors_.contains(fd) ||
        kernel_control_endpoints_.contains(fd) || socket_pair_endpoints_.contains(fd) ||
        wifi_driver_event_streams_.contains(fd)) {
        add(socket_receive_events(fd));
    } else if (const auto kind = virtual_descriptors_.find(fd);
        kind != virtual_descriptors_.end()) {
        if (kind->second == bsd::baseband_device::descriptor_kind ||
            kind->second == bsd::offline_serial_device::descriptor_kind ||
            kind->second == "system-event-socket" || kind->second == "route-socket")
            add(socket_receive_events(fd));
        else if (kind->second == CompassDevice::descriptor_kind) {
            add(shared_state_->compass.receive_events);
            if (shared_state_->sensors) {
                add(shared_state_->sensors->motion_events(MotionSensor::MagneticField));
                if (events & SocketReadable)
                    consider_deadline(sources.deadline,
                        shared_state_->compass.next_receive_deadline(*shared_state_->sensors));
            }
        }
    } else if (const auto duplicate = duplicated_descriptors_.find(fd);
        duplicate != duplicated_descriptors_.end()) {
        collect_multiplex_sources(duplicate->second, events, sources, visited);
    }
    visited.erase(fd);
}

void CompatibilityKernel::collect_kevent_sources(const KeventRegistration& registration,
    MultiplexSources& sources, std::set<std::uint32_t>& visited)
{
    const auto add = [&](const IoEventSource& source) { sources.events.push_back(source); };
    if (registration.timer)
        consider_deadline(sources.deadline, registration.timer->deadline());
    switch (registration.filter) {
    case darwin::kqueue::filter_read:
    case darwin::kqueue::filter_write:
        collect_multiplex_sources(static_cast<std::uint32_t>(registration.ident),
            registration.filter == darwin::kqueue::filter_read
                ? SocketReadable : SocketWritable, sources, visited);
        break;
    case darwin::kqueue::filter_vnode:
        if (registration.vnode_watch)
            add(registration.vnode_watch->events());
        break;
    case darwin::kqueue::filter_process: {
        std::lock_guard lock { shared_state_->mach_mutex };
        add(shared_state_->process_kevent_states[
            static_cast<std::uint32_t>(registration.ident)].events);
        break;
    }
    case darwin::kqueue::filter_mach_port: {
        std::lock_guard lock { shared_state_->mach_mutex };
        if (const auto object = shared_state_->mach_namespaces.resolve(
                process_.pid, static_cast<std::uint32_t>(registration.ident)))
            add(shared_state_->mach_queue_events[*object]);
        break;
    }
    default:
        break;
    }
}

void CompatibilityKernel::begin_multiplex_wait(Cpu& cpu, WaitKind kind, bool poll_only)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    auto& pending = std::get<PendingMultiplex>(record.continuation);
    pending.poll_only = poll_only;
    record.service = [](WaitNode& node) {
        auto& wait = static_cast<WaitRecord&>(node);
        wait.owner->service_multiplex_wait(wait);
    };
    // sys_generic.c: selrecord links the sources before the final readiness scan.
    shared_state_->waitq.assert_wait(record, wait_completions_, kind,
        { kind, reinterpret_cast<std::uintptr_t>(&record) });
    bsd_success(cpu, 0);
    service_multiplex_wait(record);
    if (record.result != WaitResult::Waiting) {
        complete_multiplex_wait(cpu);
        return;
    }
    record_bsd_sleep();
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::service_multiplex_wait(WaitRecord& record)
{
    auto& pending = std::get<PendingMultiplex>(record.continuation);
    MultiplexSources sources;
    std::set<std::uint32_t> visited;
    std::optional<std::uint64_t> timeout;
    const auto add = [&](std::uint32_t fd, std::uint8_t events) {
        collect_multiplex_sources(fd, events, sources, visited);
    };
    if (record.kind == WaitKind::Select) {
        const auto& invocation = std::get<PendingSelect>(pending.invocation);
        timeout = invocation.deadline;
        for (std::uint32_t fd = 0; fd < invocation.descriptor_count; ++fd) {
            const auto word = fd / 32U;
            const auto bit = 1U << (fd % 32U);
            const auto requested = (invocation.read_words[word] |
                invocation.write_words[word] | invocation.exception_words[word]) & bit;
            if (!requested)
                continue;
            if (!descriptor_valid(fd) || pending.closed_descriptors.contains(fd)) {
                shared_state_->waitq.clear_wait(record, WaitResult::Awakened,
                    darwin::error::bad_file_descriptor);
                return;
            }
            add(fd, ((invocation.read_words[word] & bit) ? SocketReadable : 0) |
                ((invocation.write_words[word] & bit) ? SocketWritable : 0));
        }
    } else if (record.kind == WaitKind::Poll) {
        const auto& invocation = std::get<PendingPoll>(pending.invocation);
        timeout = invocation.deadline;
        for (const auto& entry : invocation.entries)
            if (entry.fd >= 0 && !pending.closed_descriptors.contains(entry.fd))
                add(static_cast<std::uint32_t>(entry.fd), poll_interest(entry.events));
    } else {
        assert(record.kind == WaitKind::Kevent);
        const auto& invocation = std::get<PendingKevent>(pending.invocation);
        timeout = invocation.deadline;
        if (!kqueues_.contains(invocation.queue_fd) ||
            pending.closed_descriptors.contains(invocation.queue_fd)) {
            shared_state_->waitq.clear_wait(record, WaitResult::Awakened,
                darwin::error::bad_file_descriptor);
            return;
        }
        add(invocation.queue_fd, SocketReadable);
    }
    if (sources.descriptors != pending.descriptors) {
        for (const auto fd : pending.descriptors)
            detach_socket_descriptor_wait(record, fd);
        pending.descriptors = std::move(sources.descriptors);
        for (const auto fd : pending.descriptors)
            socket_descriptor_waiters_[fd].insert(record.processor);
    }
    std::sort(sources.events.begin(), sources.events.end(),
        [](const auto& left, const auto& right) { return left.object() < right.object(); });
    sources.events.erase(std::unique(sources.events.begin(), sources.events.end(),
        [](const auto& left, const auto& right) { return left.object() == right.object(); }),
        sources.events.end());
    if (sources.events.size() != pending.sources.size() ||
        !std::equal(sources.events.begin(), sources.events.end(), pending.sources.begin(),
            [](const auto& left, const auto& right) { return left.object() == right.object(); })) {
        shared_state_->waitq.unwatch(record);
        pending.sources = std::move(sources.events);
        for (const auto& source : pending.sources) {
            source.bind(shared_state_->io_events);
            shared_state_->waitq.watch(record, { WaitKind::SocketRead, source.object() });
        }
    }
    std::vector<HostSocketWatch> watches;
    for (const auto& [fd, request] : sources.hosts) {
        const auto found = std::find_if(pending.watches.begin(), pending.watches.end(),
            [&](const auto& watch) {
                return watch.fd == fd && watch.socket == request.first &&
                    watch.events == request.second;
            });
        if (found != pending.watches.end())
            watches.push_back(std::move(*found));
        else {
            const HostCompletionToken token { record.processor, record.generation };
            watches.push_back({ fd, request.first, request.second,
                request.first->observe(request.second,
                    [queue = host_completions_, token] { queue->publish(token); },
                    HostSocketEvents::Notification::Sampled) });
        }
    }
    pending.watches = std::move(watches);
    if (!std::all_of(pending.watches.begin(), pending.watches.end(),
            [](const auto& watch) { return watch.subscription->sampled(); })) {
        shared_state_->waitq.update_deadline(record, std::nullopt);
        return;
    }
    pending.ready_count = 0;
    if (record.kind == WaitKind::Select) {
        const auto& invocation = std::get<PendingSelect>(pending.invocation);
        pending.read_words.assign(invocation.read_words.size(), 0U);
        pending.write_words.assign(invocation.write_words.size(), 0U);
        for (std::uint32_t fd = 0; fd < invocation.descriptor_count; ++fd) {
            const auto word = fd / 32U;
            const auto bit = 1U << (fd % 32U);
            if ((invocation.read_words[word] & bit) && descriptor_readable(fd)) {
                pending.read_words[word] |= bit;
                ++pending.ready_count;
            }
            if ((invocation.write_words[word] & bit) && descriptor_writable(fd)) {
                pending.write_words[word] |= bit;
                ++pending.ready_count;
            }
        }
    } else if (record.kind == WaitKind::Poll) {
        const auto& invocation = std::get<PendingPoll>(pending.invocation);
        pending.revents.clear();
        for (const auto& entry : invocation.entries) {
            const auto revents = pending.closed_descriptors.contains(entry.fd)
                ? darwin::poll::invalid : descriptor_poll_revents(entry.fd, entry.events);
            pending.revents.push_back(revents);
            if (revents != 0U)
                ++pending.ready_count;
        }
    } else {
        const auto& invocation = std::get<PendingKevent>(pending.invocation);
        pending.kevents.clear();
        const auto ready = collect_ready_kevents(record.processor, invocation.queue_fd,
            invocation.event_address, invocation.event_count, invocation.format,
            true, nullptr, nullptr, std::nullopt, &pending.kevents);
        if (!ready) {
            shared_state_->waitq.clear_wait(record, WaitResult::Awakened,
                darwin::error::bad_address);
            return;
        }
        pending.ready_count = *ready;
    }
    if (pending.ready_count != 0U || pending.poll_only) {
        shared_state_->waitq.clear_wait(record, WaitResult::Awakened);
        return;
    }
    const auto now = shared_state_->clock.now();
    if (timeout && now >= *timeout) {
        shared_state_->waitq.clear_wait(record, WaitResult::TimedOut);
        return;
    }
    // Source probes can advance a sensor's next sample or consume a timer.
    sources.deadline.reset();
    sources.events.clear();
    sources.hosts.clear();
    sources.descriptors.clear();
    for (const auto fd : pending.descriptors)
        if (kqueues_.contains(fd) || (virtual_descriptors_.contains(fd) &&
                virtual_descriptors_.at(fd) == CompassDevice::descriptor_kind))
            collect_multiplex_sources(fd, SocketReadable, sources, visited);
    consider_deadline(timeout, sources.deadline);
    shared_state_->waitq.update_deadline(record, timeout);
}

void CompatibilityKernel::detach_multiplex_wait(WaitRecord& record)
{
    auto& pending = std::get<PendingMultiplex>(record.continuation);
    pending.watches.clear();
    pending.sources.clear();
    for (const auto fd : pending.descriptors)
        detach_socket_descriptor_wait(record, fd);
    pending.descriptors.clear();
}

bool CompatibilityKernel::complete_multiplex_wait(Cpu& cpu)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    const auto error = record.result == WaitResult::Awakened ? record.value :
        record.result == WaitResult::TimedOut ? 0U : darwin::error::interrupted;
    detach_multiplex_wait(record);
    auto pending = std::get<PendingMultiplex>(std::move(record.continuation));
    wait_completions_.consume(record);
    record.continuation = std::monostate {};
    bool copied = true;
    if (const auto* invocation = std::get_if<PendingSelect>(&pending.invocation)) {
        if (!error) {
            for (std::size_t word = 0; word < invocation->read_words.size(); ++word) {
                const auto offset = static_cast<std::uint32_t>(word * 4U);
                if (invocation->read_address != 0U)
                    copied &= memory_.write32(invocation->read_address + offset, pending.read_words[word]);
                if (invocation->write_address != 0U)
                    copied &= memory_.write32(invocation->write_address + offset, pending.write_words[word]);
                if (invocation->exception_address != 0U)
                    copied &= memory_.write32(invocation->exception_address + offset, 0U);
            }
        }
        if (invocation->temporary_mask)
            signal_state_.resume(cpu.processor_id());
    } else if (const auto* poll = std::get_if<PendingPoll>(&pending.invocation)) {
        if (!error)
            for (std::size_t i = 0; i < pending.revents.size(); ++i)
                copied &= memory_.write16(poll->address + static_cast<std::uint32_t>(
                    i * darwin::poll::pollfd_size + darwin::poll::revents_offset), pending.revents[i]);
    } else if (!error) {
        const auto& kevent = std::get<PendingKevent>(pending.invocation);
        const KeventWireFormat wire { kevent.format };
        for (std::size_t i = 0; i < pending.kevents.size(); ++i)
            copied &= wire.write(memory_, kevent.event_address +
                static_cast<std::uint32_t>(i * wire.size()), pending.kevents[i]);
    }
    if (error || !copied)
        bsd_error(cpu, error ? error : darwin::error::bad_address);
    else
        bsd_success(cpu, pending.ready_count);
    cpu.clear_halt();
    return true;
}

void CompatibilityKernel::close_multiplex_descriptor(WaitRecord& record, std::uint32_t fd)
{
    auto& pending = std::get<PendingMultiplex>(record.continuation);
    pending.closed_descriptors.insert(fd);
    if (record.kind == WaitKind::Select) {
        const auto& invocation = std::get<PendingSelect>(pending.invocation);
        if (fd < invocation.descriptor_count &&
            ((invocation.read_words[fd / 32U] | invocation.write_words[fd / 32U] |
                 invocation.exception_words[fd / 32U]) & (1U << (fd % 32U)))) {
            shared_state_->waitq.clear_wait(record, WaitResult::Awakened,
                darwin::error::bad_file_descriptor);
            return;
        }
    } else if (record.kind == WaitKind::Kevent &&
        std::get<PendingKevent>(pending.invocation).queue_fd == fd) {
        shared_state_->waitq.clear_wait(record, WaitResult::Awakened,
            darwin::error::bad_file_descriptor);
        return;
    }
    host_completions_->publish({ record.processor, record.generation });
}

} // namespace ilemu
