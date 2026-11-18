// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/transport/message_trace.hpp"

namespace ilemu {

void CompatibilityKernel::retire_waits()
{
    for (const auto& record : thread_waits_) {
        if (record && record->kind == WaitKind::Psynch)
            apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(
                { record->pid, record->processor }, true));
    }
    cancel_thread_waits();
    cancel_workqueue_kevent_wait();
    host_completions_->set_wake({});
    userland_hle_.set_host_completion_wake({});
    regular_file_open_descriptions_.clear();
}

void CompatibilityKernel::service_host_wait_completions()
{
    for (const auto object : shared_state_->io_events->take())
        shared_state_->waitq.notify({ WaitKind::SocketRead, object });
    if (!host_completions_->pending())
        return;
    for (const auto token : host_completions_->take()) {
        auto& record = *thread_waits_[token.processor];
        if (record.generation != token.generation || record.result != WaitResult::Waiting)
            continue;
        if (record.kind == WaitKind::Select || record.kind == WaitKind::Poll ||
            record.kind == WaitKind::Kevent) {
            service_multiplex_wait(record);
            continue;
        }
        if (record.kind == WaitKind::HostConnect || record.kind == WaitKind::HostAccept ||
            record.kind == WaitKind::HostWrite) {
            static_cast<void>(service_host_socket_wait(record));
            continue;
        }
        if (record.kind == WaitKind::FilesystemDispatch) {
            if (subscribe_filesystem_dispatch(record))
                continue;
        } else if (record.kind == WaitKind::FileMapping) {
            if (shared_state_->shared_file_writer->subscribe_pending(host_completions_, token))
                continue;
        } else if (record.kind == WaitKind::FileIo) {
            const auto& operation = std::get<std::shared_ptr<FileIoOperation>>(record.continuation);
            if (const auto& sync = operation->mapping_sync) {
                operation->result = 0;
                operation->error = sync->succeeded() ? 0U : darwin::error::io;
                operation->complete();
            }
            assert(operation->committed);
        } else {
            assert(record.kind == WaitKind::MachReceive || record.kind == WaitKind::ProcessImage || record.kind == WaitKind::FilePageFault ||
                record.kind == WaitKind::AioSuspend || record.kind == WaitKind::FileRename);
        }
        shared_state_->waitq.clear_wait(record, WaitResult::Awakened);
    }
}

CompatibilityKernel::WaitRecord& CompatibilityKernel::thread_wait_record(
    std::size_t processor)
{
    if (processor >= thread_waits_.size())
        thread_waits_.resize(processor + 1U);
    auto& record = thread_waits_[processor];
    if (!record) {
        record = std::make_unique<WaitRecord>();
        record->owner = this;
        record->pid = process_.pid;
        record->processor = static_cast<std::uint32_t>(processor);
    }
    assert(record->kind == WaitKind::None);
    return *record;
}

WaitKind CompatibilityKernel::thread_wait_kind(std::size_t processor) const
{
    return processor < thread_waits_.size() && thread_waits_[processor]
        ? thread_waits_[processor]->kind : WaitKind::None;
}

void CompatibilityKernel::cancel_thread_wait(std::size_t processor)
{
    if (thread_wait_kind(processor) == WaitKind::None)
        return;
    auto& record = *thread_waits_[processor];
    if ((record.kind == WaitKind::Flock || record.kind == WaitKind::RecordLock) &&
        record.result == WaitResult::Waiting)
        shared_state_->advisory_file_locks->cancel_wait(record);
    if (record.kind == WaitKind::HostConnect || record.kind == WaitKind::HostAccept ||
        record.kind == WaitKind::HostWrite)
        detach_host_socket_wait(record);
    if (record.kind == WaitKind::Exception)
        exception_delivery_.cancel(*shared_state_, processor);
    if (record.kind == WaitKind::MachSend) {
        std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->cancel_mach_sends_locked(record.pid, record.processor);
    }
    if (record.kind == WaitKind::MachReceive) {
        std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->cancel_mach_receives_locked(record.pid, record.processor);
    }
    if (record.kind == WaitKind::FileIo) {
        const auto& operation = std::get<std::shared_ptr<FileIoOperation>>(record.continuation);
        operation->abandoned = true;
        if (!operation->request && !operation->sync_request && !operation->host_work)
            operation->cancelled = true;
    }
    if (record.kind == WaitKind::Select || record.kind == WaitKind::Poll ||
        record.kind == WaitKind::Kevent)
        detach_multiplex_wait(record);
    if (record.kind == WaitKind::SocketRead || record.kind == WaitKind::Recvmsg)
        detach_socket_receive_wait(record);
    if (record.kind == WaitKind::UnixAccept)
        detach_socket_descriptor_wait(record, std::get<PendingUnixAccept>(record.continuation).fd);
    if (record.kind == WaitKind::Ulock)
        finish_ulock_wait(processor);
    shared_state_->waitq.cancel(record);
    record.continuation = std::monostate {};
}

void CompatibilityKernel::cancel_thread_waits()
{
    for (std::size_t processor = 0; processor < thread_waits_.size(); ++processor)
        cancel_thread_wait(processor);
}

void CompatibilityKernel::expire_thread_waits(std::uint64_t now)
{
    const auto deadline = wait_completions_.next_deadline();
    if (!deadline || *deadline > now)
        return;
    for (auto* record : wait_completions_.due(now)) {
        if (record->result != WaitResult::Waiting)
            continue;
        if (record->kind == WaitKind::Select || record->kind == WaitKind::Poll ||
            record->kind == WaitKind::Kevent) {
            service_multiplex_wait(*thread_waits_[record->processor]);
            continue;
        }
        if (record->kind == WaitKind::SocketRead) {
            auto& receive = *thread_waits_[record->processor];
            const auto& pending = std::get<PendingSocketRead>(receive.continuation);
            if (!pending.deadline) {
                shared_state_->waitq.notify(receive.event);
                continue;
            }
        }
        if (record->kind == WaitKind::MachSend) {
            std::lock_guard lock { shared_state_->mach_mutex };
            const auto& ticket = std::get<PendingMachSend>(thread_waits_[record->processor]->continuation).ticket;
            shared_state_->mach_send_waiters.interrupt(ticket,
                KernelSharedState::MachSendWaiters::State::TimedOut);
            continue;
        }
        if (record->kind == WaitKind::MachReceive) {
            std::lock_guard lock { shared_state_->mach_mutex };
            const auto& receive = std::get<PendingMachReceive>(thread_waits_[record->processor]->continuation);
            auto& ticket = *shared_state_->mach_receive_waiters.find(receive.wait_queue_sequence);
            if (ticket.state == KernelSharedState::MachReceiveWaiters::State::Waiting)
                shared_state_->mach_receive_waiters.complete(ticket, KernelSharedState::MachReceiveWaiters::State::TimedOut);
            shared_state_->waitq.clear_wait(*record, WaitResult::TimedOut);
            continue;
        }
        if (record->kind == WaitKind::RecordLock)
            shared_state_->advisory_file_locks->cancel_wait(*record);
        if (record->kind == WaitKind::Psynch) {
            apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(
                { record->pid, record->processor }));
        }
        if (record->kind == WaitKind::Ulock)
            detach_ulock_wait(*thread_waits_[record->processor]);
        shared_state_->waitq.clear_wait(*record, WaitResult::TimedOut);
    }
}

bool CompatibilityKernel::clear_thread_wait(std::size_t processor, WaitResult result)
{
    auto& record = *thread_waits_[processor];
    const bool waiting = record.result == WaitResult::Waiting;
    if (record.kind == WaitKind::MachReceive) {
        // ipc_mqueue.c: only the selected IPC result wins an interrupted receive.
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto& receive = std::get<PendingMachReceive>(record.continuation);
        auto& ticket = *shared_state_->mach_receive_waiters.find(receive.wait_queue_sequence);
        using State = KernelSharedState::MachReceiveWaiters::State;
        if (ticket.state == State::Waiting)
            shared_state_->mach_receive_waiters.complete(ticket,
                record.deadline && shared_state_->clock.now() >= *record.deadline
                    ? State::TimedOut : State::Interrupted);
        if (waiting)
            shared_state_->waitq.clear_wait(record, result);
        return waiting;
    }
    if (record.result == WaitResult::Waiting) {
        if (record.kind == WaitKind::Flock || record.kind == WaitKind::RecordLock)
            shared_state_->advisory_file_locks->cancel_wait(record);
        if (record.kind == WaitKind::Psynch) {
            apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(
                { record.pid, record.processor }));
        }
        if (record.kind == WaitKind::Ulock)
            detach_ulock_wait(record);
        if (record.kind == WaitKind::MachSend) {
            std::lock_guard lock { shared_state_->mach_mutex };
            shared_state_->mach_send_waiters.interrupt(
                std::get<PendingMachSend>(record.continuation).ticket,
                record.deadline && shared_state_->clock.now() >= *record.deadline
                    ? KernelSharedState::MachSendWaiters::State::TimedOut
                    : KernelSharedState::MachSendWaiters::State::Interrupted);
        } else if (record.kind == WaitKind::SignalWait)
            finish_signal_wait(record, std::nullopt, darwin::error::interrupted);
        else
            shared_state_->waitq.clear_wait(record, result);
    }
    return waiting;
}

bool CompatibilityKernel::interrupt_wait_record(Cpu& cpu, WaitResult result)
{
    static_cast<void>(clear_thread_wait(cpu.processor_id(), result));
    return complete_thread_wait(cpu);
}

bool CompatibilityKernel::complete_thread_wait(Cpu& cpu)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    if (record.result == WaitResult::Waiting)
        return false;
    if (record.kind == WaitKind::Exception) {
        assert(record.result == WaitResult::Awakened);
        wait_completions_.consume(record);
        return complete_cpu_exception(cpu,
            exception_delivery_.complete_reply(*shared_state_, process_, cpu));
    }
    if (record.kind == WaitKind::HostConnect || record.kind == WaitKind::HostAccept ||
        record.kind == WaitKind::HostWrite)
        return complete_host_socket_wait(cpu);
    if (record.kind == WaitKind::Select || record.kind == WaitKind::Poll ||
        record.kind == WaitKind::Kevent)
        return complete_multiplex_wait(cpu);
    if (record.kind == WaitKind::UnixAccept)
        return complete_unix_accept_wait(cpu);
    if (record.kind == WaitKind::SocketRead || record.kind == WaitKind::Recvmsg)
        return complete_socket_receive_wait(cpu);
    if (record.kind == WaitKind::MachSend)
        return complete_pending_mach_send(cpu);
    if (record.kind == WaitKind::MachReceive)
        return complete_mach_receive_wait(cpu);
    if (record.kind == WaitKind::FilesystemDispatch) {
        assert(record.result == WaitResult::Awakened);
        const auto pending = std::get<PendingFilesystemDispatch>(record.continuation);
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        cpu.registers() = pending.registers;
        cpu.clear_halt();
        dispatch_bsd(cpu, pending.number);
        return !has_pending_event_locked(cpu.processor_id());
    }
    if (record.kind == WaitKind::FileRename) {
        assert(record.result == WaitResult::Awakened);
        const auto operation = std::get<std::shared_ptr<PendingFileRename>>(std::move(record.continuation));
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (operation->error)
            bsd_error(cpu, operation->error);
        else
            bsd_success(cpu, 0);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::FileMapping) {
        assert(record.result == WaitResult::Awakened);
        auto mapping = std::get<PendingFileMapping>(std::move(record.continuation));
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        cpu.clear_halt();
        complete_bsd_mapping(cpu, std::move(mapping));
        return true;
    }
    if (record.kind == WaitKind::FileIo) {
        const auto operation = std::get<std::shared_ptr<FileIoOperation>>(std::move(record.continuation));
        assert(record.result == WaitResult::Awakened && operation->committed);
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (operation->error)
            bsd_error(cpu, operation->error);
        else
            bsd_success(cpu, static_cast<std::uint32_t>(operation->result));
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::AioSuspend) {
        const auto result = record.result;
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result == WaitResult::Awakened)
            bsd_success(cpu, 0);
        else
            bsd_error(cpu, result == WaitResult::TimedOut ? darwin::error::would_block
                                                        : darwin::error::interrupted);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::ProcessImage) {
        assert(record.result == WaitResult::Awakened);
        auto pending = std::get<PendingProcessImage>(std::move(record.continuation));
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        cpu.clear_halt();
        if (const auto error = pending.preparation->error())
            bsd_error(cpu, error == 2U ? 2U : pending.invalid_image_error);
        else
            pending.commit(cpu, pending.preparation->take_image());
        return true;
    }
    if (record.kind == WaitKind::FilePageFault) {
        assert(record.result == WaitResult::Awakened);
        const auto pending = std::get<FilePageFault>(record.continuation);
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        cpu.complete_file_page_fault(pending);
        return true;
    }
    if (record.kind == WaitKind::SignalWait) {
        const auto error = record.value;
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        signal_state_.resume(cpu.processor_id());
        if (error)
            bsd_error(cpu, error);
        else
            bsd_success(cpu, 0);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::SignalSuspend) {
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (!caught_signal_ready(cpu.processor_id()))
            signal_state_.resume(cpu.processor_id());
        bsd_error(cpu, darwin::error::interrupted);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::Timer) {
        const auto result = record.result;
        const auto pending = std::get<PendingTimer>(record.continuation);
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result == WaitResult::Awakened && pending.bootstrap_retry)
            output_.line("[timer] bootstrap-retry-ready pid=" + std::to_string(process_.pid) +
                " service=" + pending.bootstrap_retry->service_name);
        complete_timer(cpu, pending,
            result == WaitResult::TimedOut || result == WaitResult::Awakened ||
                pending.kind == PendingTimerKind::ThreadSwitch
                ? darwin::mach::success : darwin::mach::aborted);
        return true;
    }
    if (record.kind == WaitKind::Flock || record.kind == WaitKind::RecordLock) {
        const auto result = record.result;
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result == WaitResult::Awakened)
            bsd_success(cpu, 0);
        else
            bsd_error(cpu, result == WaitResult::TimedOut ? 60U : darwin::error::interrupted);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::Child) {
        const auto result = record.result;
        const auto value = record.value;
        const auto error = std::get<PendingWait>(record.continuation).error;
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result != WaitResult::Awakened)
            bsd_error(cpu, darwin::error::interrupted);
        else if (error)
            bsd_error(cpu, error);
        else
            bsd_success(cpu, value);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::Psynch) {
        const auto result = record.result;
        const auto value = record.value;
        if (result == WaitResult::Awakened)
            shared_state_->psynch_runtime->finish_wait(
                { record.pid, record.processor });
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result == WaitResult::Awakened)
            bsd_success(cpu, value);
        else
            bsd_error(cpu, result == WaitResult::TimedOut ? 60U
                                                        : darwin::error::interrupted);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::Ulock) {
        const auto result = record.result;
        const auto pending = std::get<PendingUlockWait>(record.continuation);
        const auto remaining = finish_ulock_wait(cpu.processor_id());
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result == WaitResult::Awakened)
            bsd_success(cpu, static_cast<std::uint32_t>(remaining));
        else {
            const auto error = result == WaitResult::TimedOut ? 60U : darwin::error::interrupted;
            if ((pending.flags & 0x01000000U) != 0U)
                bsd_success(cpu, 0U - error);
            else
                bsd_error(cpu, error);
        }
        cpu.clear_halt();
        return true;
    }
    assert(record.kind == WaitKind::Semaphore);
    const auto pending = std::get<PendingSemaphoreWait>(record.continuation);
    const auto result = record.result;
    wait_completions_.consume(record);
    record.continuation = std::monostate {};
    if (pending.bsd_result) {
        if (result == WaitResult::Terminated)
            bsd_error(cpu, darwin::error::invalid_argument);
        else if (result == WaitResult::TimedOut)
            bsd_error(cpu, 60U);
        else if (result == WaitResult::Interrupted || result == WaitResult::Aborted)
            bsd_error(cpu, darwin::error::interrupted);
        else
            bsd_success(cpu, 0);
    } else {
        cpu.registers()[0] = result == WaitResult::Terminated ? darwin::mach::terminated
            : result == WaitResult::TimedOut ? darwin::mach::operation_timed_out
            : result == WaitResult::Awakened ? darwin::mach::success
                                            : darwin::mach::aborted;
    }
    if (mach_transport::flow_for_process(*shared_state_, process_.pid)) {
        output_.line("[perf] semaphore-flow phase=complete pid=" + std::to_string(process_.pid) +
            " cpu=" + std::to_string(cpu.processor_id()) +
            " object=" + std::to_string(pending.semaphore) +
            " time-ns=" + std::to_string(mach_transport::flow_timestamp()) +
            " awakened=" + std::to_string(result == WaitResult::Awakened) +
            " timed-out=" + std::to_string(result == WaitResult::TimedOut) +
            " terminated=" + std::to_string(result == WaitResult::Terminated));
    }
    cpu.clear_halt();
    return true;
}

} // namespace ilemu
