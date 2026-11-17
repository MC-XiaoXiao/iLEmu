// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/baseband_device.hpp"
#include "kernel/darwin_abi.hpp"
#include "network/darwin_network_abi.hpp"

namespace ilemu {

IoEventSource CompatibilityKernel::socket_receive_events(std::uint32_t fd) const
{
    if (const auto host = host_sockets_.find(fd); host != host_sockets_.end())
        return host->second->receive_events;
    if (const auto udp = virtual_udp_sockets_.find(fd); udp != virtual_udp_sockets_.end())
        return udp->second->receive_events;
    if (const auto bpf = bpf_descriptors_.find(fd); bpf != bpf_descriptors_.end())
        return bpf->second->receive_events;
    if (const auto control = kernel_control_endpoints_.find(fd); control != kernel_control_endpoints_.end())
        return control->second->receive_events;
    if (const auto endpoint = socket_pair_endpoints_.find(fd); endpoint != socket_pair_endpoints_.end())
        return endpoint->second.receive_queue().events;
    if (const auto wifi = wifi_driver_event_streams_.find(fd); wifi != wifi_driver_event_streams_.end())
        return wifi->second->receive_events;
    const auto& kind = virtual_descriptors_.at(fd);
    if (kind == bsd::baseband_device::descriptor_kind)
        return baseband_open_description(fd)->receive_events();
    if (kind == bsd::offline_serial_device::descriptor_kind)
        return offline_serial_state_.receive_events;
    if (kind == CompassDevice::descriptor_kind)
        return shared_state_->compass.receive_events;
    if (kind == "system-event-socket")
        return shared_state_->kernel_event_source;
    assert(kind == "route-socket");
    return shared_state_->route_event_source;
}

void CompatibilityKernel::begin_socket_receive_wait(Cpu& cpu, WaitKind kind)
{
    auto& record = thread_wait_record(cpu.processor_id());
    std::uint32_t fd;
    SocketReceiveWait* receive;
    std::optional<std::uint64_t> deadline;
    if (kind == WaitKind::Recvmsg) {
        auto& pending = std::get<PendingRecvmsg>(record.continuation);
        fd = pending.fd;
        receive = &pending.wait;
    } else {
        assert(kind == WaitKind::SocketRead);
        auto& pending = std::get<PendingSocketRead>(record.continuation);
        fd = pending.fd;
        deadline = pending.deadline;
        receive = &pending.wait;
    }
    receive->events = socket_receive_events(fd);
    receive->events->bind(shared_state_->io_events);
    if (const auto host = host_sockets_.find(fd); host != host_sockets_.end())
        receive->socket = host->second;
    record.service = [](WaitNode& node) {
        auto& wait = static_cast<WaitRecord&>(node);
        wait.owner->service_socket_receive_wait(wait);
    };
    // uipc_socket2.c: sbwait queues on the receive sockbuf before dropping its lock.
    shared_state_->waitq.assert_wait(record, wait_completions_, kind,
        { WaitKind::SocketRead, receive->events->object() }, deadline);
    socket_descriptor_waiters_[fd].insert(record.processor);
    shared_state_->waitq.notify(record.event);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::service_socket_receive_wait(WaitRecord& record)
{
    std::uint32_t fd;
    SocketReceiveWait* receive;
    std::optional<SocketReceiveResult> result;
    if (record.kind == WaitKind::Recvmsg) {
        auto& pending = std::get<PendingRecvmsg>(record.continuation);
        fd = pending.fd;
        receive = &pending.wait;
        result = receive_socket_message(fd, pending.message);
    } else {
        assert(record.kind == WaitKind::SocketRead);
        auto& pending = std::get<PendingSocketRead>(record.continuation);
        fd = pending.fd;
        receive = &pending.wait;
        result = receive_socket_bytes(fd, pending.address, pending.size,
            pending.source, pending.vectors);
    }
    receive->subscription.reset();
    if (result) {
        receive->result = *result;
        shared_state_->waitq.clear_wait(record, WaitResult::Awakened);
        return;
    }
    if (receive->socket) {
        receive->subscription = receive->socket->observe(SocketReadable,
            [events = *receive->events] { events.signal(); });
    }
    if (virtual_descriptors_.at(fd) == CompassDevice::descriptor_kind && shared_state_->sensors)
        shared_state_->waitq.update_deadline(record,
            shared_state_->compass.next_receive_deadline(*shared_state_->sensors));
}

void CompatibilityKernel::detach_socket_receive_wait(WaitRecord& record)
{
    if (record.kind == WaitKind::Recvmsg) {
        auto& pending = std::get<PendingRecvmsg>(record.continuation);
        pending.wait.subscription.reset();
        detach_socket_descriptor_wait(record, pending.fd);
    } else {
        auto& pending = std::get<PendingSocketRead>(record.continuation);
        pending.wait.subscription.reset();
        detach_socket_descriptor_wait(record, pending.fd);
    }
}

bool CompatibilityKernel::complete_socket_receive_wait(Cpu& cpu)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    SocketReceiveResult result;
    if (record.result == WaitResult::Awakened) {
        result = record.kind == WaitKind::Recvmsg
            ? std::get<PendingRecvmsg>(record.continuation).wait.result
            : std::get<PendingSocketRead>(record.continuation).wait.result;
        if (record.value)
            result.error = record.value;
    } else if (record.result != WaitResult::TimedOut) {
        result.error = darwin::error::interrupted;
    }
    detach_socket_receive_wait(record);
    wait_completions_.consume(record);
    record.continuation = std::monostate {};
    complete_socket_receive(cpu, result);
    cpu.clear_halt();
    return true;
}

} // namespace ilemu
