/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/darwin_pthread_runtime.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"
#include "bsd/pthread_priority.hpp"

#include <algorithm>
#include <limits>
#include <mutex>
#include <utility>

namespace ilemu {
namespace {

    namespace error = darwin::error;
    namespace ipc = xnu::ipc;

    constexpr std::uint32_t custom_stack_flag = 0x01000000U;
    constexpr std::uint32_t set_scheduling_flag = 0x02000000U;
    constexpr std::uint32_t qos_class_flag = 0x08000000U;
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
    const auto& contract = shared_state_->pthread_contract;
    DarwinPthreadRegistration registration {
        .thread_start = args[0], .workqueue_thread_start = args[1],
        .pthread_size = static_cast<std::uint32_t>(args[2]),
        .dispatch_queue_offset = static_cast<std::uint32_t>(args[5]) };
    if (!registration.pthread_size || pthread_runtime_.registration() ||
        registration.pthread_size > DarwinPthreadRuntime::maximum_pthread_size)
        return ReturnValue::failure(error::invalid_argument);
    if (contract.registration_data_size && args[3]) {
        // The registration record uses fixed-width version and priority fields.
        std::array<std::byte, 28> data { };
        const auto size = std::min<std::uint64_t>(args[4], contract.registration_data_size);
        const auto bytes = std::span { data }.first(size);
        if (!memory_.copy_out(args[3], bytes))
            return ReturnValue::failure(error::invalid_argument);
        registration.dispatch_queue_offset = mach_support::read_little_word(data, 8);
        const auto tsd = mach_support::read_little_word(data, 24);
        if (size >= 28 && mach_support::read_little_word(data, 0) > 24 &&
            tsd < registration.pthread_size)
            registration.tsd_offset = tsd;
        const XnuThreadId thread { pid(), current_thread_slot_ };
        const auto* info = scheduler_ ? scheduler_->find_info(thread) : nullptr;
        auto qos = info ? info->requested_qos : XnuThreadQosPolicy {};
        if (qos.tier == XnuQosTier::Unspecified)
            qos = execution_policy().main_thread_qos();
        mach_support::write_little_word(data, 0, contract.registration_data_size);
        mach_support::write_little_word(data, 4, 0);
        mach_support::write_little_word(data, 16, PthreadPriority::qos_bucket(contract, qos.tier) | 0xffU);
        mach_support::write_little_word(data, 20, 0);
        if (!memory_.copy_to_user(args[3], bytes))
            return ReturnValue::failure(error::invalid_argument);
        if (scheduler_ && !scheduler_->set_requested_qos(thread, qos))
            return ReturnValue::failure(error::invalid_argument);
    }
    if (!pthread_runtime_.register_process(registration))
        return ReturnValue::failure(error::invalid_argument);
    constexpr std::uint32_t set_self_feature = 0x8U;
    return { contract.registration_features |
             (contract.supports_bsdthread_ctl ? set_self_feature : 0U) };
}

std::uint32_t Arm64DarwinKernel::set_current_thread_qos(std::uint32_t priority)
{
    const auto& contract = shared_state_->pthread_contract;
    const auto slot = current_thread_slot_;
    const XnuThreadId thread { pid(), slot };
    const auto worker = pthread_runtime_.worker(slot);
    const auto* info = scheduler_ ? scheduler_->find_info(thread) : nullptr;
    if (!worker && info && info->requested_qos.tier == XnuQosTier::Unspecified)
        return error::operation_not_permitted;
    if (worker &&
        workqueue_kevent_bucket(slot) == darwin::kqueue::event_manager_qos_flag)
        return error::invalid_argument;
    const auto qos = PthreadPriority::decode_requested_qos(contract, priority);
    if (qos.tier == XnuQosTier::Unspecified || !qos.valid() || !scheduler_ ||
        !scheduler_->set_requested_qos(thread, qos))
        return error::invalid_argument;
    if (worker) {
        const auto decoded =
            PthreadPriority::decode_dispatch_workqueue_priority(
                contract, priority);
        auto& bucket = dispatch_classes_[decoded->thread_class];
        bucket.queue = decoded->queue;
        std::erase(dispatch_classes_[worker->thread_class].workers, slot);
        bucket.workers.push_back(slot);
        pthread_runtime_.mark_worker_running(
            slot, decoded->queue, decoded->overcommit, decoded->thread_class);
        ++wait_summary_revision_;
    }
    return 0;
}

std::uint32_t Arm64DarwinKernel::set_thread_voucher(std::uint32_t name)
{
    const std::lock_guard lock { shared_state_->mach_mutex };
    auto& state = *shared_state_;
    std::uint32_t next = ipc::null_name;
    if (name != ipc::null_name) {
        const auto object = mach_support::resolve_name_with_right(
            state, pid(), name, ipc::Right::Send);
        if (!object || !state.mach_vouchers.contains(*object))
            return error::no_entry;
        next = *object;
    }
    // Keep a reference independent of the caller's port name.
    const auto slot = current_thread_slot_;
    const auto old = thread_vouchers_.find(slot);
    if (old != thread_vouchers_.end()) {
        if (old->second == next)
            return 0;
        mach_support::release_kernel_send_right_locked(state, old->second);
        thread_vouchers_.erase(old);
    }
    if (next != ipc::null_name) {
        thread_vouchers_.emplace(slot, next);
        mach_support::retain_kernel_send_right_locked(state, next);
    }
    return 0;
}

void Arm64DarwinKernel::clear_thread_vouchers_locked()
{
    for (const auto& [slot, object] : thread_vouchers_)
        mach_support::release_kernel_send_right_locked(*shared_state_, object);
    thread_vouchers_.clear();
}

std::uint32_t Arm64DarwinKernel::bsdthread_set_self(const Arguments& args)
{
    constexpr auto set_qos = 1U, set_voucher = 2U, fixed = 4U, timeshare = 8U,
                   unbind = 0x10U;
    const auto flags = static_cast<std::uint32_t>(args[3]);
    if (flags & ~(set_qos | set_voucher | fixed | timeshare | unbind))
        return error::invalid_argument;
    const auto slot = current_thread_slot_;
    const auto worker = pthread_runtime_.worker(slot);
    std::uint32_t unbind_error = 0, qos_error = 0, voucher_error = 0,
                  policy_error = 0;
    // These operations can succeed independently. In particular, libpthread
    // updates its cached QoS even when installing the voucher failed.
    if (flags & unbind) {
        const auto bucket = workqueue_kevent_bucket(slot);
        if (!worker || bucket == darwin::kqueue::event_manager_qos_flag)
            unbind_error = error::invalid_argument;
        else if (!bucket)
            unbind_error = error::already_in_progress;
        else
            release_workqueue_kevents(slot);
    }
    if (flags & set_qos)
        qos_error = set_current_thread_qos(static_cast<std::uint32_t>(args[1]));
    if (flags & set_voucher)
        voucher_error = set_thread_voucher(static_cast<std::uint32_t>(args[2]));
    if (!qos_error && (flags & (fixed | timeshare))) {
        if (worker)
            policy_error = error::not_supported;
        else if (!scheduler_ ||
                 !scheduler_->set_timeshare({ pid(), slot }, !(flags & fixed)))
            policy_error = error::invalid_argument;
    }
    if (qos_error && voucher_error)
        return 94U; // EBADMSG
    if (unbind_error)
        return unbind_error;
    if (qos_error)
        return qos_error;
    return voucher_error ? voucher_error : policy_error;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::bsdthread_control(
    const Arguments& args)
{
    const auto& contract = shared_state_->pthread_contract;
    if (!contract.supports_bsdthread_ctl)
        return ReturnValue::failure(error::no_syscall);
    constexpr auto set_qos = 0x10U, start = 0x40U, end = 0x80U,
                   reset = 0x200U, dispatch = 0x400U;
    const auto op = static_cast<std::uint32_t>(args[0]);
    if (op == 0x100U) // BSDTHREAD_CTL_SET_SELF
        return ReturnValue::failure(bsdthread_set_self(args));
    if ((op != set_qos && op != start && op != end && op != reset && op != dispatch) ||
        (op == reset && (args[1] || args[2] || args[3])) ||
        (op == dispatch && !contract.dispatch_override_owner_check && args[3]) ||
        (op == start && !contract.resource_qos_overrides && args[3]) ||
        (op == end && (args[3] || (!contract.resource_qos_overrides && args[2]))) ||
        (op == set_qos && args[3]))
        return ReturnValue::failure(error::invalid_argument);

    auto slot = current_thread_slot_;
    if (op != reset) {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto object = mach_support::resolve_name_with_right(*shared_state_, pid(),
            static_cast<std::uint32_t>(args[1]), ipc::Right::Send);
        const auto owner = object ? mach_support::find_thread_owner(*shared_state_, *object)
                                  : std::nullopt;
        if (!owner || owner->first != pid())
            return ReturnValue::failure(error::no_such_process);
        slot = owner->second;
    }
    const XnuThreadId thread { pid(), slot };
    if (op == set_qos) {
        const auto encoded = memory_.read32(args[2]);
        if (!encoded)
            return ReturnValue::failure(error::bad_address);
        if (slot != current_thread_slot_)
            return ReturnValue::failure(error::operation_not_permitted);
        return ReturnValue::failure(set_current_thread_qos(*encoded));
    }
    if ((op == reset || op == dispatch) && !pthread_runtime_.worker(slot))
        return ReturnValue::failure(error::operation_not_permitted);
    if (op == dispatch && args[3]) {
        const auto owner = memory_.read32(args[3]);
        if (!owner)
            return ReturnValue::failure(error::bad_address);
        if ((*owner | 3U) != args[1])
            return ReturnValue::failure(70U); // ESTALE
    }
    auto anonymous = pthread_runtime_.qos_override(slot);
    auto resources = pthread_runtime_.resource_qos_overrides(slot);
    const auto priority = PthreadPriority::qos_override_priority(contract,
        static_cast<std::uint32_t>(args[2]));
    if (op == reset) {
        resources.reset_dispatch();
        anonymous.clear_peak_if_balanced();
    } else if (op == dispatch) {
        resources.boost_dispatch(priority);
        if (!contract.resource_qos_overrides)
            anonymous.observe_priority(priority);
    } else if (contract.resource_qos_overrides) {
        if (op == start)
            resources.start(args[3], priority);
        else
            resources.end(args[2]);
    } else if (op == start) {
        if (!anonymous.start(priority))
            return ReturnValue::failure(error::no_memory);
    } else if (!anonymous.end(resources.dispatch_active())) {
        return ReturnValue::failure(error::bad_address);
    }
    if (!scheduler_ || !scheduler_->set_qos_override_priority(thread,
            std::max(anonymous.priority(), resources.priority())))
        return ReturnValue::failure(error::no_such_process);
    pthread_runtime_.set_qos_override(slot, anonymous);
    pthread_runtime_.set_resource_qos_overrides(slot, std::move(resources));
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
    XnuThreadQosPolicy qos {};
    if (!(flags & set_scheduling_flag) && (flags & qos_class_flag) &&
        shared_state_->pthread_contract.supports_bsdthread_ctl) {
        qos = PthreadPriority::decode_requested_qos(
            shared_state_->pthread_contract, flags & 0x00ffffffU);
        if (!qos.valid())
            return ReturnValue::failure(error::invalid_argument);
    }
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
    start.qos = qos;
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
    release_workqueue_kevents(current_thread_slot_);
    if (thread_vouchers_.contains(current_thread_slot_))
        set_thread_voucher(ipc::null_name);
    for (auto& [address, lock] : user_locks_) {
        if (lock.owner == current_thread_slot_)
            drop_ulock_owner(lock);
    }
    if (const auto worker = pthread_runtime_.worker(current_thread_slot_))
        std::erase(dispatch_classes_[worker->thread_class].workers, current_thread_slot_);
    pthread_runtime_.reset_qos_overrides(current_thread_slot_);
    pthread_runtime_.remove_worker(current_thread_slot_);
    thread_names_.erase(current_thread_slot_);
    thread_working_directories_.erase(current_thread_slot_);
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
