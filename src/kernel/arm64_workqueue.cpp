/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "foundation/virtual_clock.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"
#include "bsd/pthread_priority.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <new>

namespace ilemu {
namespace {

    constexpr std::uint32_t thread_return = 4U;
    constexpr std::uint32_t thread_kevent_return = 0x40U;
    constexpr std::uint32_t query_dispatch_spi = 0x10U;
    constexpr std::uint32_t request_dispatch_threads = 0x20U;
    constexpr std::uint32_t dispatch_spi = 0x00040000U;
    constexpr std::uint32_t thread_reuse = 0x00020000U;
    constexpr auto overcommit = DarwinPthreadRuntime::workqueue_overcommit;
    constexpr auto priority_count = DarwinPthreadRuntime::maximum_workqueue_priority_count;
    constexpr std::uint64_t stack_size = 512U * 1024U;
    // N51 pthread.kext applies THREAD_PRECEDENCE_POLICY after updating
    // the worker's background policy on transitions to or from class 3.
    constexpr std::array<std::int32_t, priority_count> workqueue_importance {
        2, 0, -2, std::numeric_limits<std::int32_t>::min()
    };

} // namespace

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::workqueue_open()
{
    using namespace darwin::error;
    if (pthread_runtime_.workqueue_open())
        return { };
    const auto& registration = pthread_runtime_.registration();
    if (!registration || registration->workqueue_thread_start % 4U != 0 ||
        !memory_.accessible(registration->workqueue_thread_start, 4,
            MemoryPermission::Execute))
        return ReturnValue::failure(invalid_argument);
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->arm64_workqueues.insert_or_assign(pid(), &pthread_runtime_);
        if (!pthread_runtime_.open_workqueue(
                device_.processor.topology.logical_cpu_count,
                shared_state_->pthread_contract.workqueue_priority_count))
            return ReturnValue::failure(invalid_argument);
    }
    // An exec discards the previous runtime before the next open.
    for (auto& bucket : dispatch_classes_) {
        bucket.workers.clear();
        bucket.constrained_requests = 0;
    }
    overcommit_requests_ = 0;
    if (output_.verbose())
        output_.line("[pthread] arm64 workqueue open pid=" + std::to_string(pid()));
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::workqueue_return(
    Cpu64& cpu, const Arguments& args)
{
    using namespace darwin::error;
    const auto operation = static_cast<std::uint32_t>(args[0]);
    if (operation == query_dispatch_spi) {
        return pthread_runtime_.registration() ? ReturnValue { }
                                               : ReturnValue::failure(invalid_argument);
    }
    if (!pthread_runtime_.workqueue_open())
        return ReturnValue::failure(invalid_argument);

    if (operation == thread_return || operation == thread_kevent_return) {
        const auto worker = pthread_runtime_.worker(current_thread_slot_);
        if (!worker || worker->idle)
            return ReturnValue::failure(invalid_argument);
        if (operation == thread_kevent_return && args[2]) {
            // libdispatch returns the rearm list in place. On error the
            // worker stays bound so it can inspect the change receipts.
            constexpr std::uint32_t workq_errors = 0x20U | 2U;
            const auto result = kevent(cpu,
                { UINT32_MAX, args[1], args[2], args[1], args[2], 0, 0,
                    workq_errors },
                374);
            if (result.error || result.first)
                return result;
        }
        {
            // Darwin 13 uses the idle count before insertion. Use the
            // earliest expiry when timer coalescing is not modelled.
            constexpr std::uint64_t idle_interval_us = 5'000'000;
            constexpr std::uint64_t idle_step_us = 50'000;
            const auto idle_count = std::min<std::uint64_t>(
                workqueue_idle_threads_.size(), idle_interval_us / idle_step_us - 1);
            const auto duration = VirtualClock::scale_ticks(
                idle_interval_us - idle_count * idle_step_us, 1'000'000,
                cpu.counter_frequency(), true);
            const auto now = cpu.counter_ticks();
            const auto deadline = std::min(now, UINT64_MAX - duration) + duration;
            const auto position = workqueue_idle_threads_.empty() ||
                    workqueue_idle_threads_.back().deadline <= deadline
                ? workqueue_idle_threads_.end()
                : std::ranges::upper_bound(workqueue_idle_threads_,
                      deadline, {}, &IdleWorkqueueThread::deadline);
            try {
                workqueue_idle_threads_.insert(position, { deadline, current_thread_slot_ });
            } catch (const std::bad_alloc&) {
                return ReturnValue::failure(no_memory);
            }
        }
        // Dispatch donations end with the work item. Explicit resource
        // donations remain in effect until the corresponding override ends.
        auto resources = pthread_runtime_.resource_qos_overrides(current_thread_slot_);
        if (resources.dispatch_active() || resources.workqueue_active()) {
            resources.reset_dispatch();
            resources.reset_workqueue();
            auto anonymous = pthread_runtime_.qos_override(current_thread_slot_);
            anonymous.clear_peak_if_balanced();
            if (!scheduler_ || !scheduler_->set_qos_override_priority(
                    { pid(), current_thread_slot_ },
                    std::max(anonymous.priority(), resources.priority()))) {
                cancel_workqueue_idle(current_thread_slot_);
                return ReturnValue::failure(no_such_process);
            }
            pthread_runtime_.set_qos_override(current_thread_slot_, anonymous);
            pthread_runtime_.set_resource_qos_overrides(current_thread_slot_, std::move(resources));
        }
        signals_.reset_workqueue_thread(current_thread_slot_);
        if (thread_vouchers_.contains(current_thread_slot_))
            set_thread_voucher(0);
        release_workqueue_kevents(current_thread_slot_);
        ++wait_summary_revision_;
        std::erase(dispatch_classes_[worker->thread_class].workers, current_thread_slot_);
        pthread_runtime_.park_worker(current_thread_slot_);
        thread_blocked_ = true;
        return { };
    }
    if (operation != request_dispatch_threads)
        return ReturnValue::failure(invalid_argument);
    const auto count = static_cast<std::uint32_t>(args[2]);
    const auto encoded = static_cast<std::uint32_t>(args[3]);
    const auto decoded = PthreadPriority::decode_dispatch_workqueue_priority(
        shared_state_->pthread_contract, encoded);
    if (!count || count > INT32_MAX || !decoded ||
        decoded->queue >= pthread_runtime_.workqueue_priority_count())
        return ReturnValue::failure(invalid_argument);
    if (!pthread_runtime_.request_dispatch_threads(count, decoded->queue,
            decoded->overcommit, decoded->thread_class))
        return ReturnValue::failure(no_memory);
    auto& bucket = dispatch_classes_[decoded->thread_class];
    bucket.queue = decoded->queue;
    if (decoded->overcommit)
        overcommit_requests_ += count;
    else
        bucket.constrained_requests += count;
    ++wait_summary_revision_;
    // Dispatch can request work without parking its caller. Start eligible
    // workers at the slice boundary, before the session considers sleeping.
    const std::lock_guard lock { shared_state_->mach_mutex };
    shared_state_->note_task_wait_locked(pid());
    return { };
}

void Arm64DarwinKernel::expire_workqueue_idle_locked(std::uint64_t now)
{
    if (!scheduler_ || exited() || workqueue_idle_threads_.empty() ||
        workqueue_idle_threads_.front().deadline > now)
        return;

    const auto due = std::ranges::upper_bound(workqueue_idle_threads_,
        now, {}, &IdleWorkqueueThread::deadline);
    for (auto entry = workqueue_idle_threads_.begin(); entry != due; ++entry) {
        // Finish the saved workq_kernreturn. Libpthread owns the exit
        // continuation and releases the pthread stack and port itself.
        static_cast<void>(scheduler_->wake_thread({ pid(), entry->slot }));
        pthread_runtime_.remove_worker(entry->slot);
    }
    ++wait_summary_revision_;
    workqueue_idle_threads_.erase(workqueue_idle_threads_.begin(), due);
}

void Arm64DarwinKernel::cancel_workqueue_idle(std::uint32_t slot)
{
    // A parked worker has exactly one deadline. Reuse often removes the
    // most recently appended entry without shifting any other workers.
    if (workqueue_idle_threads_.empty())
        return;
    if (workqueue_idle_threads_.back().slot == slot) {
        workqueue_idle_threads_.pop_back();
    } else {
        const auto entry = std::ranges::find(workqueue_idle_threads_, slot,
            &IdleWorkqueueThread::slot);
        if (entry == workqueue_idle_threads_.end())
            return;
        workqueue_idle_threads_.erase(entry);
    }
    ++wait_summary_revision_;
}

std::optional<Arm64ThreadStart> Arm64DarwinKernel::take_workqueue_start(
    const XnuScheduler& scheduler, std::uint64_t now)
{
    if (!workqueue_kqueue_ && !pthread_runtime_.has_pending_workitems())
        return std::nullopt;
    {
        // The session polls workqueues even while a task is stopped. Leave
        // the request queued until a new worker can join the runnable task.
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto& task = shared_state_->processes.at(pid());
        if (exited() || task.task_user_stop_count != 0 || task.signal_stopped)
            return std::nullopt;
        if (workqueue_kqueue_ && pthread_runtime_.workqueue_open())
            request_workqueue_kevents_locked(now);
    }
    if (!pthread_runtime_.has_pending_workitems())
        return std::nullopt;

    // Only constrained requests can be blocked by class concurrency. If
    // even counting every assigned worker cannot saturate a class, its
    // runnable count cannot change take_workitem's admission decision.
    std::size_t assigned = 0;
    std::size_t candidates = 0;
    for (std::uint32_t priority = 0; priority < dispatch_classes_.size(); ++priority) {
        const auto& bucket = dispatch_classes_[priority];
        assigned += bucket.workers.size();
        if (bucket.constrained_requests &&
            bucket.workers.size() >= pthread_runtime_.target_concurrency(bucket.queue))
            candidates += bucket.workers.size();
    }
    DarwinPthreadRuntime::ActiveWorkers active;
    const auto runnable = candidates ? scheduler.process_runnable_count(pid()) : 0U;
    // For a mostly blocked pool use the task's ready index. Reserved and
    // running threads are absent from that index, so require an exact count.
    const bool sparse = runnable && runnable <= 8 && runnable < candidates;
    if (sparse)
        scheduler.queued_threads_by_age(pid(), queued_threads_);
    const bool indexed = sparse && queued_threads_.size() == runnable;
    if (indexed) {
        for (const auto thread : queued_threads_) {
            const auto worker = pthread_runtime_.worker(thread.thread);
            if (worker && !worker->idle)
                ++active.classes[worker->thread_class];
        }
    }
    bool eligible = overcommit_requests_ != 0;
    for (std::uint32_t priority = 0; priority < dispatch_classes_.size(); ++priority) {
        const auto& bucket = dispatch_classes_[priority];
        if (!bucket.constrained_requests)
            continue;
        // Admission only compares against target concurrency. Stop once the
        // class is saturated, regardless of the number of overcommit workers.
        const auto target = pthread_runtime_.target_concurrency(bucket.queue);
        auto& count = active.classes[priority];
        if (runnable && !indexed && bucket.workers.size() >= target) {
            for (const auto slot : bucket.workers) {
                const auto* info = scheduler.find_info({ pid(), slot });
                if (info && (info->state == XnuThreadState::Running ||
                                info->state == XnuThreadState::Runnable) &&
                    ++count >= target)
                    break;
            }
        }
        eligible |= count < target;
    }
    // take_workitem also maintains the process-info limit flags.
    if (!eligible && !pthread_runtime_.workqueue_limit_flags())
        return std::nullopt;
    std::optional<DarwinWorkqueueWorker> worker;
    const auto workers = pthread_runtime_.workqueue_worker_count();
    if (assigned != workers) {
        // For a sole idle worker the expiry list gives the exact slot.
        // Preserve the runtime's selection order when several are parked.
        if (assigned + 1 == workers && workqueue_idle_threads_.size() == 1)
            worker = pthread_runtime_.worker(workqueue_idle_threads_.front().slot);
        if (!worker || !worker->idle)
            worker = pthread_runtime_.idle_worker();
    }
    const bool reuse = worker.has_value();
    if (!reuse && next_thread_slot_ == 0)
        return std::nullopt;
    const auto item = pthread_runtime_.take_workitem(active, std::nullopt, !reuse);
    if (!item)
        return std::nullopt;
    if (!reuse) {
        const auto stack = allocate_pthread_stack(stack_size);
        if (!stack) {
            static_cast<void>(pthread_runtime_.enqueue_workitem(*item, true));
            return std::nullopt;
        }
        const auto slot = next_thread_slot_;
        const auto port = create_pthread_port(slot);
        if (port == xnu::ipc::null_name) {
            static_cast<void>(memory_.unmap(stack->base, stack->size));
            static_cast<void>(pthread_runtime_.enqueue_workitem(*item, true));
            return std::nullopt;
        }
        worker = DarwinWorkqueueWorker { .processor = slot, .port_name = port,
            .allocation_base = stack->base,
            .allocation_size = static_cast<std::uint32_t>(stack->size),
            .pthread_address = stack->pthread, .stack_bottom = stack->bottom };
        if (!pthread_runtime_.add_worker(*worker)) {
            std::lock_guard lock { shared_state_->mach_mutex };
            const auto pid = process_->pid;
            const auto& ports = shared_state_->task_thread_port_objects;
            const auto object = ports.find(pid)->second.at(slot);
            shared_state_->task_thread_port_objects.erase_slot(pid, slot);
            static_cast<void>(namespace_.deallocate(pid, port));
            mach_support::terminate_receive_object_locked(*shared_state_, object);
            static_cast<void>(memory_.unmap(stack->base, stack->size));
            static_cast<void>(pthread_runtime_.enqueue_workitem(*item, true));
            return std::nullopt;
        }
        ++next_thread_slot_;
        signals_.initialize_thread(slot, current_thread_slot_);
        signals_.reset_workqueue_thread(slot);
    }

    const auto slot = worker->processor;
    if (reuse)
        cancel_workqueue_idle(slot);
    Arm64ThreadStart start { .slot = slot, .state = { }, .reuse = reuse };
    if (shared_state_->pthread_contract.supports_bsdthread_ctl &&
        execution_policy().type() != DarwinProcessType::LegacyAppleDaemon)
        start.qos = { PthreadPriority::qos_tier_for_class(item->thread_class) };
    else if (!reuse || worker->thread_class != item->thread_class)
        start.workqueue_importance = workqueue_importance[item->priority];
    ++wait_summary_revision_;
    auto& bucket = dispatch_classes_[item->thread_class];
    // Both newly allocated and idle slots are absent from the active list.
    bucket.workers.push_back(slot);
    if (item->overcommit || item->event_manager)
        --overcommit_requests_;
    else
        --bucket.constrained_requests;
    pthread_runtime_.mark_worker_running(
        slot, item->priority, item->overcommit, item->thread_class);
    start.state.pc = pthread_runtime_.registration()->workqueue_thread_start;
    start.state.sp = worker->pthread_address;
    start.state.x[0] = worker->pthread_address;
    start.state.x[1] = worker->port_name;
    start.state.x[2] = worker->stack_bottom;
    // X4 carries the public class (a queue index for legacy callers).
    start.state.x[4] = dispatch_spi | item->thread_class |
                       (item->overcommit ? overcommit : 0U) |
                       (reuse ? thread_reuse : 0U);
    if (item->delivery == DarwinWorkqueueDelivery::Kevent)
        deliver_workqueue_kevents(start, *item, now);
    if (!reuse && output_.verbose()) {
        output_.line("[pthread] arm64 workqueue create pid=" +
            std::to_string(pid()) + " slot=" + std::to_string(slot));
    }
    return start;
}

} // namespace ilemu
