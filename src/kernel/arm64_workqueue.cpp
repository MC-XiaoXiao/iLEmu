/* SPDX-License-Identifier: MPL-2.0 */
#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t thread_return = 4U;
    constexpr std::uint32_t query_dispatch_spi = 0x10U;
    constexpr std::uint32_t request_dispatch_threads = 0x20U;
    constexpr std::uint32_t dispatch_spi = 0x00040000U;
    constexpr std::uint32_t thread_reuse = 0x00020000U;
    constexpr std::uint32_t priority_mask = 0x0000ffffU;
    constexpr auto overcommit = DarwinPthreadRuntime::workqueue_overcommit;
    constexpr auto priority_count = DarwinPthreadRuntime::maximum_workqueue_priority_count;
    constexpr std::uint64_t stack_size = 512U * 1024U;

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
                device_.processor.topology.logical_cpu_count, priority_count))
            return ReturnValue::failure(invalid_argument);
    }
    output_.line("[pthread] arm64 workqueue open pid=" + std::to_string(pid()));
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::workqueue_return(
    const Arguments& args)
{
    using namespace darwin::error;
    const auto operation = static_cast<std::uint32_t>(args[0]);
    if (operation == query_dispatch_spi) {
        return pthread_runtime_.registration() ? ReturnValue { }
                                               : ReturnValue::failure(invalid_argument);
    }
    if (!pthread_runtime_.workqueue_open())
        return ReturnValue::failure(invalid_argument);

    if (operation == thread_return) {
        if (!pthread_runtime_.worker(current_thread_slot_))
            return ReturnValue::failure(invalid_argument);
        signals_.reset_workqueue_thread(current_thread_slot_);
        pthread_runtime_.park_worker(current_thread_slot_);
        thread_blocked_ = true;
        return { };
    }
    if (operation != request_dispatch_threads)
        return ReturnValue::failure(invalid_argument);
    const auto count = static_cast<std::uint32_t>(args[2]);
    const auto encoded = static_cast<std::uint32_t>(args[3]);
    const auto priority = encoded & priority_mask;
    if (count == 0 || count > INT32_MAX ||
        priority >= priority_count || (encoded & ~(priority_mask | overcommit)) != 0)
        return ReturnValue::failure(invalid_argument);
    if (!pthread_runtime_.request_dispatch_threads(
            count, priority, (encoded & overcommit) != 0, priority))
        return ReturnValue::failure(no_memory);
    return { };
}

std::optional<Arm64ThreadStart> Arm64DarwinKernel::take_workqueue_start(
    const XnuScheduler& scheduler)
{
    if (!pthread_runtime_.has_pending_workitems())
        return std::nullopt;

    DarwinPthreadRuntime::ActiveWorkers active;
    for (const auto slot : pthread_runtime_.active_worker_processors()) {
        const auto scheduling = scheduler.info({ pid(), slot });
        if (scheduling && (scheduling->state == XnuThreadState::Runnable ||
                           scheduling->state == XnuThreadState::Running)) {
            const auto worker = pthread_runtime_.worker(slot);
            ++active.classes[worker->thread_class];
        }
    }
    auto worker = pthread_runtime_.idle_worker();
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
    pthread_runtime_.mark_worker_running(
        slot, item->priority, item->overcommit, item->thread_class);
    Arm64ThreadStart start { .slot = slot, .state = { }, .reuse = reuse };
    start.state.pc = pthread_runtime_.registration()->workqueue_thread_start;
    start.state.sp = worker->pthread_address;
    start.state.x[0] = worker->pthread_address;
    start.state.x[1] = worker->port_name;
    start.state.x[2] = worker->stack_bottom;
    // Darwin 13 passes the dispatch priority and reuse flags in X4.
    start.state.x[4] = dispatch_spi | item->priority |
                       (item->overcommit ? overcommit : 0U) |
                       (reuse ? thread_reuse : 0U);
    if (!reuse) {
        output_.line("[pthread] arm64 workqueue create pid=" +
            std::to_string(pid()) + " slot=" + std::to_string(slot));
    }
    return start;
}

} // namespace ilemu
