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

void CompatibilityKernel::notify_kqueue_change(std::uint32_t fd)
{
    if (fd == darwin::kqueue::workqueue_descriptor) {
        note_workqueue_kevent_transition();
    }
    if (const auto source = files_.get<&KqueueBackend::events>(fd); source != nullptr)
        (*source).signal();
}

void CompatibilityKernel::refresh_knote(std::uint32_t queue_fd,
    KeventRegistration& registration)
{
    auto& queue = files_.require<&KqueueBackend::queue>(queue_fd);
    auto& links = queue.links(registration);
    links = {};
    MultiplexSources sources;
    std::set<std::uint32_t> visited { queue_fd };
    if (registration.enabled && !registration.deferred_delete)
        collect_kevent_sources(registration, sources, visited);
    const auto activate = queue.activator(registration);
    for (const auto& source : sources.events) {
        source.bind(shared_state_->io_events);
        links.subscriptions.push_back(source.observe(activate));
    }
    for (const auto& [fd, request] : sources.hosts) {
        (void)fd;
        links.subscriptions.push_back(request.first->observe(request.second,
            activate, HostSocketEvents::Notification::Sampled));
    }
    if (registration.filter == darwin::kqueue::filter_read ||
        registration.filter == darwin::kqueue::filter_write ||
        registration.filter == darwin::kqueue::filter_vnode) {
        if (auto* proc = files_.find(static_cast<std::uint32_t>(registration.ident))) {
            links.descriptor = std::make_shared<DescriptorKnote>(DescriptorKnote {
                process_.pid, static_cast<std::uint32_t>(registration.ident),
                queue_fd, queue.detacher(registration) });
            std::erase_if(proc->glob->klist, [](const auto& note) { return note.expired(); });
            proc->glob->klist.push_back(links.descriptor);
        }
    }
    queue.schedule(registration, sources.deadline);
    queue.activate(registration);
    files_.ensure<&KqueueBackend::events>(queue_fd) = queue.events();
}

void CompatibilityKernel::begin_host_socket_wait(Cpu& cpu, WaitKind kind)
{
    auto& record = thread_wait_record(cpu.processor_id());
    const auto bind = [&](auto& pending) {
        shared_state_->waitq.assert_wait(record, wait_completions_, kind,
            { kind, reinterpret_cast<std::uintptr_t>(pending.socket.get()) });
        if (kind != WaitKind::HostWrite)
            socket_descriptor_waiters_[pending.fd].insert(cpu.processor_id());
    };
    if (kind == WaitKind::HostConnect)
        bind(std::get<PendingHostConnect>(record.continuation));
    else if (kind == WaitKind::HostAccept)
        bind(std::get<PendingHostAccept>(record.continuation));
    else {
        assert(kind == WaitKind::HostWrite);
        bind(std::get<PendingHostWrite>(record.continuation));
    }
    subscribe_host_socket_wait(record);
    bsd_success(cpu, 0);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::subscribe_host_socket_wait(WaitRecord& record)
{
    const auto subscribe = [&](auto& pending, std::uint8_t events) {
        pending.subscription.reset();
        const HostCompletionToken token { record.processor, record.generation };
        const auto& socket = pending.socket;
        if (events == SocketReadable ? socket->readable() : socket->writable()) {
            host_completions_->publish(token);
            return;
        }
        pending.subscription = socket->observe(events,
            [queue = host_completions_, token] { queue->publish(token); });
    };
    if (record.kind == WaitKind::HostConnect)
        subscribe(std::get<PendingHostConnect>(record.continuation), SocketWritable);
    else if (record.kind == WaitKind::HostAccept)
        subscribe(std::get<PendingHostAccept>(record.continuation), SocketReadable);
    else {
        assert(record.kind == WaitKind::HostWrite);
        subscribe(std::get<PendingHostWrite>(record.continuation), SocketWritable);
    }
}

bool CompatibilityKernel::service_host_socket_wait(WaitRecord& record)
{
    std::uint32_t error = 0;
    if (record.kind == WaitKind::HostConnect) {
        auto& pending = std::get<PendingHostConnect>(record.continuation);
        if (!pending.socket->writable()) {
            subscribe_host_socket_wait(record);
            return false;
        }
        const auto result = pending.socket->finish_connect();
        if (result.status == HostSocketStatus::WouldBlock) {
            subscribe_host_socket_wait(record);
            return false;
        }
        error = result.darwin_error;
    } else if (record.kind == WaitKind::HostAccept) {
        auto& pending = std::get<PendingHostAccept>(record.continuation);
        if (const auto terminal = pending.options->defunct_accept_error(
                (pending.status_flags & darwin::open_flag::non_block) != 0,
                pending.socket->preserved_accept_count() != 0)) {
            error = *terminal;
        } else {
            if (!pending.socket->readable()) {
                subscribe_host_socket_wait(record);
                return false;
            }
            auto result = pending.socket->accept();
            if (result.status == HostSocketStatus::WouldBlock) {
                subscribe_host_socket_wait(record);
                return false;
            }
            error = result.darwin_error;
            pending.accepted = std::move(result);
        }
    } else {
        assert(record.kind == WaitKind::HostWrite);
        auto& pending = std::get<PendingHostWrite>(record.continuation);
        if (pending.options->defunct()) {
            error = darwin::error::broken_pipe;
        } else {
            if (!pending.socket->writable()) {
                subscribe_host_socket_wait(record);
                return false;
            }
            const auto result = pending.socket->send(pending.bytes, pending.destination);
            if (result.status == HostSocketStatus::WouldBlock) {
                subscribe_host_socket_wait(record);
                return false;
            }
            error = result.darwin_error;
            pending.transferred = static_cast<std::uint32_t>(result.transferred);
        }
    }
    shared_state_->waitq.clear_wait(record, WaitResult::Awakened, error);
    return true;
}

void CompatibilityKernel::detach_host_socket_wait(WaitRecord& record)
{
    const auto detach = [&](auto& pending) {
        pending.subscription.reset();
        if (record.kind == WaitKind::HostWrite)
            return;
        detach_socket_descriptor_wait(record, pending.fd);
    };
    if (record.kind == WaitKind::HostConnect)
        detach(std::get<PendingHostConnect>(record.continuation));
    else if (record.kind == WaitKind::HostAccept)
        detach(std::get<PendingHostAccept>(record.continuation));
    else {
        assert(record.kind == WaitKind::HostWrite);
        detach(std::get<PendingHostWrite>(record.continuation));
    }
}

bool CompatibilityKernel::complete_host_socket_wait(Cpu& cpu)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    const auto kind = record.kind;
    const auto error = record.result == WaitResult::Awakened
        ? record.value : darwin::error::interrupted;
    detach_host_socket_wait(record);
    if (kind == WaitKind::HostAccept) {
        auto pending = std::get<PendingHostAccept>(std::move(record.continuation));
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (error)
            bsd_error(cpu, error);
        else
            finish_host_accept(cpu, std::move(pending));
    } else if (kind == WaitKind::HostWrite) {
        auto pending = std::get<PendingHostWrite>(std::move(record.continuation));
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (error)
            bsd_error(cpu, error);
        else {
            bsd_success(cpu, pending.transferred);
            output_.line("[network] write wake pid=" + std::to_string(process_.pid) +
                " fd=" + std::to_string(pending.fd) +
                " bytes=" + std::to_string(pending.transferred));
        }
        cpu.clear_halt();
        signal_socket_write_error(error, pending.options.get());
        return true;
    } else {
        assert(kind == WaitKind::HostConnect);
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (error)
            bsd_error(cpu, error);
        else
            bsd_success(cpu, 0);
    }
    cpu.clear_halt();
    return true;
}

void CompatibilityKernel::detach_socket_descriptor_wait(WaitRecord& record, std::uint32_t fd)
{
    const auto found = socket_descriptor_waiters_.find(fd);
    found->second.erase(record.processor);
    if (found->second.empty())
        socket_descriptor_waiters_.erase(found);
}

void CompatibilityKernel::wait_on_unix_accept(Cpu& cpu, std::uint32_t fd,
    const GuestSocketAddressOutput& output)
{
    auto& record = thread_wait_record(cpu.processor_id());
    const auto found = files_.get<&SocketBackend::listener>(fd);
    auto listener = found == nullptr
        ? std::shared_ptr<KernelSharedState::UnixListener> {} : (*found);
    auto options = files_.require<&FileGlob::socket_options>(fd);
    const auto object = listener ? reinterpret_cast<std::uintptr_t>(listener.get())
        : reinterpret_cast<std::uintptr_t>(options.get());
    record.continuation = PendingUnixAccept { fd, output, listener, std::move(options),
        files_.require<&FileGlob::status_flags>(fd), std::nullopt };
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::UnixAccept,
        { WaitKind::UnixAccept, object });
    socket_descriptor_waiters_[fd].insert(cpu.processor_id());
    if (listener) {
        std::lock_guard lock { shared_state_->socket_mutex };
        service_unix_accept_waits(*listener);
    }
    bsd_success(cpu, 0);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::service_unix_accept_waits(KernelSharedState::UnixListener& listener)
{
    const WaitEvent event { WaitKind::UnixAccept, reinterpret_cast<std::uintptr_t>(&listener) };
    while (auto* node = shared_state_->waitq.first(event)) {
        auto& pending = std::get<PendingUnixAccept>(static_cast<WaitRecord*>(node)->continuation);
        const auto queued = !listener.pending_endpoints.empty();
        if (const auto error = pending.options->defunct_accept_error(false, queued)) {
            shared_state_->waitq.clear_wait(*node, WaitResult::Awakened, *error);
            continue;
        }
        if (!queued)
            break;
        pending.accepted = std::move(listener.pending_endpoints.front());
        listener.pending_endpoints.pop_front();
        listener.events.signal();
        shared_state_->waitq.clear_wait(*node, WaitResult::Awakened);
    }
}

bool CompatibilityKernel::complete_unix_accept_wait(Cpu& cpu)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    const auto error = record.result == WaitResult::Awakened
        ? record.value : darwin::error::interrupted;
    auto pending = std::get<PendingUnixAccept>(std::move(record.continuation));
    detach_socket_descriptor_wait(record, pending.fd);
    wait_completions_.consume(record);
    record.continuation = std::monostate {};
    if (error)
        bsd_error(cpu, error);
    else
        finish_unix_accept(cpu, std::move(pending));
    cpu.clear_halt();
    return true;
}

void CompatibilityKernel::close_socket_waits(std::uint32_t fd)
{
    if (const auto waiters = socket_descriptor_waiters_.find(fd); waiters != socket_descriptor_waiters_.end()) {
        for (const auto processor : waiters->second) {
            auto& record = *thread_waits_[processor];
            if (record.result != WaitResult::Waiting)
                continue;
            if (record.kind == WaitKind::Select || record.kind == WaitKind::Poll ||
                record.kind == WaitKind::Kevent)
                close_multiplex_descriptor(record, fd);
            else
                shared_state_->waitq.clear_wait(record, WaitResult::Awakened, 9U);
        }
    }
}

} // namespace ilemu
