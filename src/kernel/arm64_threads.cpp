/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_pthread_runtime.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"

#include <limits>
#include <mutex>
#include <utility>

namespace ilemu {
namespace {

    namespace error = darwin::error;
    namespace ipc = xnu::ipc;

    constexpr std::uint32_t custom_stack_flag = 0x01000000U;
    constexpr std::uint32_t set_scheduling_flag = 0x02000000U;
    constexpr std::uint32_t scheduling_other = 1U;
    constexpr std::uint64_t arm64_stack_hint = 0x30000000U;
    constexpr std::uint64_t stack_alignment = 16U;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;

} // namespace

void Arm64DarwinKernel::select_thread(std::uint32_t slot) noexcept
{
    current_thread_slot_ = slot;
}

std::optional<Arm64ThreadStart> Arm64DarwinKernel::take_started_thread() noexcept
{
    return std::exchange(started_thread_, std::nullopt);
}

bool Arm64DarwinKernel::take_thread_termination() noexcept
{
    return std::exchange(thread_terminated_, false);
}

std::uint32_t Arm64DarwinKernel::current_thread_object() const
{
    const auto& registry = shared_state_->task_thread_port_objects;
    const auto process = registry.find(process_->pid);
    if (process == registry.end())
        return ipc::null_name;
    const auto thread = process->second.find(current_thread_slot_);
    return thread == process->second.end() ? ipc::null_name : thread->second;
}

std::uint64_t Arm64DarwinKernel::current_thread_id() const
{
    std::lock_guard lock { shared_state_->mach_mutex };
    // Each thread uses one shared Mach object for its lifetime. The object
    // ordinal remains stable across changes to its task-local port name.
    return current_thread_object() / KernelSharedState::synthetic_mach_object_stride;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::bsdthread_register(
    const Arguments& args)
{
    const auto pthread_size = static_cast<std::uint32_t>(args[2]);
    if (pthread_size == 0 || !pthread_runtime_.register_process(
            { .thread_start = args[0], .workqueue_thread_start = args[1],
                .pthread_size = pthread_size }))
        return ReturnValue::failure(error::invalid_argument);
    return { };
}

std::optional<Arm64DarwinKernel::PthreadStack>
Arm64DarwinKernel::allocate_pthread_stack(std::uint64_t stack_size)
{
    constexpr auto guard_size = AddressSpace64::user_page_size;
    const auto size = guard_size + stack_size +
                      pthread_runtime_.registration()->pthread_size;
    const auto base = memory_.allocate(size, rw, arm64_stack_hint, guard_size);
    if (!base)
        return std::nullopt;
    if (!memory_.protect(*base, guard_size, MemoryPermission::None)) {
        static_cast<void>(memory_.unmap(*base, size));
        return std::nullopt;
    }
    return PthreadStack { *base, size, *base + guard_size,
        *base + guard_size + stack_size };
}

std::uint32_t Arm64DarwinKernel::create_pthread_port(std::uint32_t slot)
{
    const std::scoped_lock lock { shared_state_->mach_mutex };
    const auto object = shared_state_->allocate_mach_object();
    if (!shared_state_->mach_port_objects.create(object))
        return ipc::null_name;
    const auto port = mach_self_port(object);
    if (port != ipc::null_name)
        shared_state_->task_thread_port_objects.set(process_->pid, slot, object);
    else
        mach_support::remove_port_object_locked(*shared_state_, object);
    return port;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::bsdthread_create(
    const Arguments& args)
{
    const auto& registration = pthread_runtime_.registration();
    if (!registration)
        return ReturnValue::failure(error::invalid_argument);
    if (started_thread_ || next_thread_slot_ == 0)
        return ReturnValue::failure(error::would_block);

    if (registration->thread_start % sizeof(std::uint32_t) != 0 ||
        !memory_.accessible(registration->thread_start, sizeof(std::uint32_t),
            MemoryPermission::Execute))
        return ReturnValue::failure(error::invalid_argument);

    const auto flags = static_cast<std::uint32_t>(args[4]);
    std::uint64_t pthread_address = args[3];
    std::uint64_t stack_pointer = args[2] & ~(stack_alignment - 1U);
    std::optional<PthreadStack> allocation;
    if ((flags & custom_stack_flag) != 0) {
        if (stack_pointer < stack_alignment || pthread_address == 0 ||
            !memory_.accessible(stack_pointer - stack_alignment,
                stack_alignment, MemoryPermission::Write) ||
            !memory_.accessible(pthread_address, registration->pthread_size,
                MemoryPermission::Write))
            return ReturnValue::failure(error::invalid_argument);
    } else {
        constexpr auto guard_size = AddressSpace64::user_page_size;
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        const auto stack_size = args[2];
        if (stack_size < stack_alignment ||
            stack_size > maximum - guard_size - registration->pthread_size)
            return ReturnValue::failure(error::invalid_argument);
        allocation = allocate_pthread_stack(stack_size);
        if (!allocation)
            return ReturnValue::failure(error::no_memory);
        pthread_address = allocation->pthread;
        stack_pointer = pthread_address & ~(stack_alignment - 1U);
    }

    const auto slot = next_thread_slot_;
    const auto port = create_pthread_port(slot);
    if (port == ipc::null_name) {
        if (allocation)
            static_cast<void>(memory_.unmap(allocation->base, allocation->size));
        return ReturnValue::failure(error::no_memory);
    }

    Arm64ThreadStart start { .slot = slot, .state = { } };
    start.state.pc = registration->thread_start;
    start.state.sp = stack_pointer;
    start.state.x[0] = pthread_address;
    start.state.x[1] = port;
    start.state.x[2] = args[0];
    start.state.x[3] = args[1];
    start.state.x[4] = args[2];
    start.state.x[5] = flags;
    // Darwin 13 initializes TPIDRRO_EL0 in libpthread's guest trampoline.
    if ((flags & set_scheduling_flag) != 0) {
        start.timeshare = ((flags >> 16U) & 0xffU) == scheduling_other;
        start.priority = static_cast<std::int32_t>(flags & 0xffffU);
    }
    signals_.initialize_thread(slot, current_thread_slot_);
    if (const auto parent = assumed_thread_ids_.find(current_thread_slot_);
        parent != assumed_thread_ids_.end())
        assumed_thread_ids_.emplace(slot, parent->second);
    started_thread_ = start;
    ++next_thread_slot_;
    if (output_.verbose())
        output_.line("[pthread] arm64 create pid=" + std::to_string(process_->pid) +
            " slot=" + std::to_string(slot));
    return { pthread_address };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::bsdthread_terminate(
    const Arguments& args)
{
    const auto pid = process_->pid;
    const auto port = static_cast<std::uint32_t>(args[2]);
    const auto semaphore = static_cast<std::uint32_t>(args[3]);
    bool last_thread;
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto object = current_thread_object();
        if (object == ipc::null_name)
            return ReturnValue::failure(error::invalid_argument);

        auto signal = shared_state_->mach_semaphores.end();
        if (semaphore != ipc::null_name) {
            const auto right = mach_support::resolve_name_with_right(
                *shared_state_, pid, semaphore, ipc::Right::Send);
            if (right)
                signal = shared_state_->mach_semaphores.find(*right);
            if (signal == shared_state_->mach_semaphores.end())
                return ReturnValue::failure(error::invalid_argument);
        }

        if (args[0] != 0 && args[1] != 0 && !memory_.unmap(args[0], args[1]))
            return ReturnValue::failure(error::invalid_argument);
        if (signal != shared_state_->mach_semaphores.end()) {
            static_cast<void>(mach_support::signal_one_semaphore_locked(
                *shared_state_, signal->second, true));
        }
        if (port != ipc::null_name)
            static_cast<void>(namespace_.deallocate(pid, port));

        process_->thread_disk_io_policies.erase(object);
        shared_state_->cancel_mach_sends_locked(pid, current_thread_slot_);
        shared_state_->task_thread_port_objects.erase_slot(pid, current_thread_slot_);
        mach_support::terminate_receive_object_locked(*shared_state_, object);
        last_thread = shared_state_->task_thread_port_objects.find(pid) ==
                      shared_state_->task_thread_port_objects.end();
    }

    retire_thread_signals(current_thread_slot_);
    static_cast<void>(shared_state_->psynch_runtime->cancel_wait(
        { pid, current_thread_slot_ }, true));
    cancel_workqueue_idle(current_thread_slot_);
    if (const auto worker = pthread_runtime_.worker(current_thread_slot_))
        std::erase(dispatch_classes_[worker->thread_class].workers, current_thread_slot_);
    pthread_runtime_.remove_worker(current_thread_slot_);
    thread_names_.erase(current_thread_slot_);
    assumed_thread_ids_.erase(current_thread_slot_);
    thread_terminated_ = true;
    if (last_thread)
        terminate_process(0);
    if (output_.verbose())
        output_.line("[pthread] arm64 terminate pid=" + std::to_string(pid) +
            " slot=" + std::to_string(current_thread_slot_));
    return { };
}

} // namespace ilemu
