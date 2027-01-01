// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Maintain guest pthread registration, workqueue threads and pending
// work items.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/bsd/kern/pthread_support.c

#include "kernel/darwin_pthread_runtime.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_proc_info_abi.hpp"
#include "device_state/pthread_contract.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "pthread_priority.hpp"

#include "../mach/support.hpp"
#include "support.hpp"

#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <array>
#include <cassert>
#include <limits>
#include <string_view>
#include <utility>

namespace ilemu {
namespace {

    constexpr std::uint32_t workqueue_stack_size = 512U * 1024U;
    constexpr std::uint32_t pthread_dynamic_base = 0x1000'0000U;
    [[nodiscard]] std::uint32_t thread_pointer_for_pthread(
        const DarwinPthreadRegistration& registration, std::uint64_t pthread_address) noexcept
    {
        return static_cast<std::uint32_t>(pthread_address) + registration.tsd_offset;
    }

    std::uint32_t pthread_start_cpsr(std::uint64_t entry)
    {
        return (entry & 1U) != 0U ? std::uint32_t { 0x30U }
                                  : std::uint32_t { 0x10U };
    }

    std::array<std::uint32_t, 16> workqueue_thread_state(
        const DarwinPthreadRegistration& registration,
        const DarwinWorkqueueWorker& worker, const DarwinWorkqueueItem& item,
        bool reuse)
    {
        std::array<std::uint32_t, 16> state { };
        state[0] = static_cast<std::uint32_t>(worker.pthread_address);
        state[1] = worker.port_name;
        state[2] = static_cast<std::uint32_t>(worker.stack_bottom);
        state[3] = item.address;
        state[4] = reuse ? 1U : 0U;
        if (item.delivery == DarwinWorkqueueDelivery::DispatchThread ||
            item.delivery == DarwinWorkqueueDelivery::Kevent) {
            // The requested-thread SPI passes no workitem. Userland owns the
            // work queues and receives priority/reuse/overcommit in flags.
            constexpr std::uint32_t dispatch_spi = 0x00040000U;
            constexpr std::uint32_t reused_thread = 0x00020000U;
            state[3] = 0;
            state[4] = dispatch_spi | item.thread_class |
                (item.delivery == DarwinWorkqueueDelivery::Kevent
                        ? 0x0008'0000U : 0U) |
                (item.event_manager ? 0x0010'0000U : 0U) |
                (reuse ? reused_thread : 0U) |
                (item.overcommit ? DarwinPthreadRuntime::workqueue_overcommit : 0U);
        }
        state[5] = 0;
        state[13] = state[0] & ~std::uint32_t { 0x0fU };
        state[15] = static_cast<std::uint32_t>(registration.workqueue_thread_start) &
                    ~std::uint32_t { 1U };
        return state;
    }

} // namespace

bool CompatibilityKernel::apply_workqueue_qos_policy(
    std::uint32_t processor, const DarwinWorkqueueItem& item)
{
    const auto& contract = shared_state_->pthread_contract;
    const auto legacy_daemon =
        process_.execution_policy->type() == DarwinProcessType::LegacyAppleDaemon;
    if (legacy_daemon || shared_state_->darwin_version == DarwinGeneration::Ios7) {
        // Darwin 13 still requests the legacy high/default/low/background
        // buckets. Apply their precedence before entering the worker upcall.
        static constexpr std::array<std::int32_t, 4> importance {
            2, 0, -2, INT32_MIN };
        if (item.priority >= importance.size())
            return false;
        const auto previous = pthread_runtime_.worker(processor);
        if (previous && previous->priority == item.priority)
            return true;
        if (legacy_daemon) {
            // A self-backgrounded Apple daemon saves the requested precedence
            // until it restores itself.
            if (!legacy_daemon_thread_policy_handler_)
                return false;
            if (legacy_daemon_thread_policy_handler_(processor,
                    LegacyDaemonThreadAction::SaveImportance, importance[item.priority]))
                return true;
            if (item.priority == 3U &&
                !legacy_daemon_thread_policy_handler_(processor,
                    LegacyDaemonThreadAction::Background, 0))
                return false;
        }
        // All four legacy buckets use timeshare. Darwin 13 caches the
        // workqueue mode on first assignment, then updates only precedence.
        if (legacy_daemon || !previous) {
            const std::array<std::uint32_t, 1> extended { 1U };
            if (!thread_policy_handler_ ||
                !thread_policy_handler_(process_.pid, processor,
                    darwin::mach::thread_policy::extended_policy, extended))
                return false;
        }
        const std::array<std::uint32_t, 1> precedence {
            static_cast<std::uint32_t>(importance[item.priority]) };
        return thread_policy_handler_ &&
            thread_policy_handler_(process_.pid, processor,
                darwin::mach::thread_policy::precedence_policy, precedence);
    }
    if (!contract.supports_bsdthread_ctl || item.event_manager ||
        item.delivery == DarwinWorkqueueDelivery::WorkItem)
        return true;
    const std::array<std::uint32_t, 2> policy {
        static_cast<std::uint32_t>(PthreadPriority::qos_tier_for_class(item.thread_class)), 0U };
    if (!thread_policy_handler_ ||
        !thread_policy_handler_(process_.pid, processor,
            darwin::mach::thread_policy::qos_policy, policy))
        return false;
    return boost_workqueue_qos(processor, item.kevent_qos_override);
}

DarwinPthreadRuntime::ActiveWorkers CompatibilityKernel::workqueue_active_workers(
    std::optional<std::uint32_t> returning_processor) const
{
    DarwinPthreadRuntime::ActiveWorkers counts;
    for (const auto processor :
        pthread_runtime_.active_worker_processors()) {
        if (returning_processor == processor)
            continue;
        const auto scheduling_state =
            thread_scheduling_state_query_
                ? thread_scheduling_state_query_(process_.pid, processor)
                : std::optional<XnuThreadState> { };
        // A worker blocked in a Mach/BSD wait is still assigned to the
        // workqueue, but XNU removes it from the active concurrency count.
        // Missing scheduler information is conservatively treated as active.
        if (!scheduling_state ||
            *scheduling_state != XnuThreadState::Waiting) {
            const auto worker = *pthread_runtime_.worker(processor);
            ++counts.priorities[worker.priority];
            ++counts.classes[worker.thread_class];
        }
    }
    return counts;
}

bool CompatibilityKernel::service_bsd_workqueue(Cpu* requesting_cpu)
{
    const auto& registration = pthread_runtime_.registration();
    if (!registration || !pthread_runtime_.workqueue_open())
        return false;
    if (!pthread_runtime_.has_pending_workitems())
        return true;

    const auto idle_worker = pthread_runtime_.idle_worker();
    const auto next_item = pthread_runtime_.take_workitem(
        workqueue_active_workers(), std::nullopt, !idle_worker);
    if (!next_item)
        return true;
    // Commit eligibility changes only after a successful assignment.
    const auto finish_assignment = [&] {
        if (next_item->delivery != DarwinWorkqueueDelivery::Kevent ||
            std::exchange(workqueue_kevent_deferred_redrive_, false))
            note_workqueue_kevent_transition();
        // A higher-priority assignment can leave the kevent behind. Its
        // queued flag suppresses another request, so retain a service pass.
        if (workqueue_kevent_queued_ && poll_gate_.attached())
            workqueue_reuse_pending_ = true;
        else if (workqueue_reuse_pending_ && !pthread_runtime_.has_pending_workitems())
            workqueue_reuse_pending_ = false;
    };
    if (next_item->delivery == DarwinWorkqueueDelivery::Kevent) {
        workqueue_kevent_queued_ = false;
        workqueue_timer_snapshot_.reset();
    }
    const auto requeue = [&] {
        static_cast<void>(pthread_runtime_.enqueue_workitem(*next_item, true));
        if (next_item->delivery == DarwinWorkqueueDelivery::Kevent)
            workqueue_kevent_queued_ = true;
        if (poll_gate_.attached()) {
            workqueue_reuse_pending_ = true;
            invalidate_event_poll();
        }
    };

    const auto cpsr = pthread_start_cpsr(registration->workqueue_thread_start);
    // Collection can consume one-shot knotes and Mach messages. Complete
    // worker admission and policy setup before preparing the final state.
    const auto install_state = [&](const DarwinWorkqueueWorker& worker, bool reuse) {
        auto state = workqueue_thread_state(*registration, worker, *next_item, reuse);
        if (next_item->delivery == DarwinWorkqueueDelivery::Kevent &&
            !prepare_workqueue_kevent_upcall(state, worker, *next_item))
            return false;
        darwin::arm_thread::GeneralState guest_state { };
        std::copy(state.begin(), state.end(), guest_state.begin());
        guest_state[darwin::arm_thread::cpsr_index] = cpsr;
        return thread_state_update_handler_(process_.pid, worker.processor,
            darwin::arm_thread::general_state_flavor, guest_state);
    };

    if (idle_worker) {
        // A reused worker retains the TLS base installed by libpthread.
        // Only a new thread needs the provisional kernel-supplied base.
        const auto updated =
            thread_state_update_handler_ && thread_wake_handler_ &&
            apply_workqueue_qos_policy(idle_worker->processor, *next_item) &&
            install_state(*idle_worker, true);
        const auto wake_result =
            updated ? thread_wake_handler_(process_.pid, idle_worker->processor)
                    : XnuThreadWakeResult { };
        if (!updated || !wake_result.handled) {
            requeue();
            pthread_runtime_.park_worker(idle_worker->processor);
            return false;
        }
        pthread_runtime_.mark_worker_running(
            idle_worker->processor, next_item->priority, next_item->overcommit,
            next_item->event_manager ? 0U : next_item->thread_class);
        finish_assignment();
        if (next_item->delivery == DarwinWorkqueueDelivery::Kevent)
            assign_workqueue_processor(next_item->kevent_qos_bucket, idle_worker->processor);
        if (output_.enabled("[pthread]")) {
            output_.write(
                "[pthread] workqueue reuse pid=" + std::to_string(process_.pid) +
                " slot=" + std::to_string(idle_worker->processor) +
                " port=" + std::to_string(idle_worker->port_name) +
                " item=" + std::to_string(next_item->address) +
                " priority=" + std::to_string(next_item->priority) +
                " class=" + std::to_string(next_item->thread_class) +
                " delivery=" + std::to_string(
                    static_cast<unsigned>(next_item->delivery)) + "\n");
        }
        if (requesting_cpu && wake_result.preemption_needed &&
            scheduler_preemption_query_ &&
            scheduler_preemption_query_(requesting_cpu->processor_id())) {
            requesting_cpu->request_guest_preemption();
        }
        return true;
    }

    constexpr std::uint32_t guard_size = AddressSpace::page_size;
    const auto total_size64 = static_cast<std::uint64_t>(guard_size) +
                              workqueue_stack_size + registration->pthread_size;
    if (total_size64 > std::numeric_limits<std::uint32_t>::max()) {
        requeue();
        return false;
    }
    const auto total_size = static_cast<std::uint32_t>(total_size64);
    const auto base = mach_support::find_free_guest_region(
        memory_, pthread_dynamic_base, total_size);
    if (!base || !memory_.map(*base, guard_size, MemoryPermission::None) ||
        !memory_.map(*base + guard_size, total_size - guard_size,
            MemoryPermission::Read | MemoryPermission::Write)) {
        if (base)
            static_cast<void>(memory_.unmap(*base, total_size));
        requeue();
        return false;
    }

    DarwinWorkqueueWorker worker {
        .allocation_base = *base,
        .allocation_size = total_size,
        .pthread_address = *base + guard_size + workqueue_stack_size,
        .stack_bottom = *base + guard_size,
        .priority = next_item->priority,
        .overcommit = next_item->overcommit,
        .thread_class = next_item->event_manager ? 0U : next_item->thread_class,
    };
    const auto state =
        workqueue_thread_state(*registration, worker, *next_item, false);
    std::uint32_t create_error { };
    const auto created = create_guest_thread(state, cpsr, false,
        DarwinSignalState::workqueue_mask, create_error);
    if (!created) {
        static_cast<void>(memory_.unmap(*base, total_size));
        requeue();
        return false;
    }
    worker.processor = static_cast<std::uint32_t>(created->processor);
    worker.port_name = created->port_name;
    const bool added = thread_state_update_handler_ &&
        (!thread_pointer_update_handler_ ||
            thread_pointer_update_handler_(
                process_.pid, worker.processor,
                thread_pointer_for_pthread(
                    *registration, worker.pthread_address))) &&
        apply_workqueue_qos_policy(worker.processor, *next_item) &&
        pthread_runtime_.add_worker(worker);
    if (!added || !install_state(worker, false)) {
        if (added)
            pthread_runtime_.remove_worker(worker.processor);
        if (thread_terminate_handler_)
            static_cast<void>(
                thread_terminate_handler_(process_.pid, worker.processor));
        static_cast<void>(memory_.unmap(*base, total_size));
        requeue();
        return false;
    }

    finish_assignment();
    if (next_item->delivery == DarwinWorkqueueDelivery::Kevent)
        assign_workqueue_processor(next_item->kevent_qos_bucket, worker.processor);

    output_.write(
        "[pthread] workqueue create pid=" + std::to_string(process_.pid) +
        " slot=" + std::to_string(worker.processor) +
        " port=" + std::to_string(worker.port_name) +
        " item=" + std::to_string(next_item->address) +
        " pthread=" + std::to_string(worker.pthread_address) +
        " priority=" + std::to_string(next_item->priority) +
        " class=" + std::to_string(next_item->thread_class) +
        " delivery=" + std::to_string(
            static_cast<unsigned>(next_item->delivery)) + "\n");
    if (requesting_cpu && scheduler_preemption_query_ &&
        scheduler_preemption_query_(requesting_cpu->processor_id())) {
        requesting_cpu->request_guest_preemption();
    }
    return true;
}

void CompatibilityKernel::clear_workqueue_servicer_locked(std::size_t processor)
{
    const auto queue = workqueue_entry_locked();
    if (queue == kqueues_.end())
        return;
    auto& registrations = queue->second;
    // Delivery invalidates the index before assigning a new servicer.
    // Include disabled and deferred bindings even without live levels.
    const auto& cache = workqueue_mach_poll_cache_;
    if (cache && cache->matches(registrations, workqueue_observation_generation_)) {
        auto& bindings = workqueue_servicer_indices_;
        bool dropped_disabled = false;
        const auto end = std::remove_if(bindings.begin(), bindings.end(), [&](std::size_t index) {
            auto& note = registrations[index];
            if (note.workqueue_servicer != processor)
                return false;
            dropped_disabled |= !note.enabled;
            note.workqueue_servicer.reset();
            return true;
        });
        bindings.erase(end, bindings.end());
        // A disabled dispatch knote loses its last source dependency
        // here. Other transitions need no second walk to count bindings.
        if (dropped_disabled)
            ++workqueue_observation_generation_;
    } else {
        for (auto& registration : registrations)
            if (registration.workqueue_servicer == processor)
                registration.workqueue_servicer.reset();
    }
}

void CompatibilityKernel::assign_workqueue_processor(std::uint32_t bucket, std::uint32_t processor)
{
    workqueue_kevent_processors_[bucket].insert(processor);
    workqueue_assigned_mask_ |= workqueue_bucket_bit(bucket);
}

bool CompatibilityKernel::release_workqueue_processor(std::uint32_t processor)
{
    bool removed = false;
    for (auto bucket = workqueue_kevent_processors_.begin();
        bucket != workqueue_kevent_processors_.end();) {
        removed |= bucket->second.erase(processor) != 0;
        if (bucket->second.empty()) {
            workqueue_assigned_mask_ &= ~workqueue_bucket_bit(bucket->first);
            bucket = workqueue_kevent_processors_.erase(bucket);
        } else {
            ++bucket;
        }
    }
    return removed;
}

void CompatibilityKernel::clear_thread_pthread_state(std::size_t processor)
{
    clear_workqueue_servicer_locked(processor);
    note_workqueue_kevent_transition();
    thread_working_directories_.erase(processor);
    if (processor <= std::numeric_limits<std::uint32_t>::max()) {
        release_workqueue_processor(static_cast<std::uint32_t>(processor));
        pending_lane_qos_.erase(static_cast<std::uint32_t>(processor));
        pthread_runtime_.remove_worker(static_cast<std::uint32_t>(processor));
    }
}

void CompatibilityKernel::publish_lane_qos_locked()
{
    // Multiple handoffs can precede a poll. Read the current override so
    // an intervening serial change cannot be overwritten by a stale value.
    if (thread_qos_override_handler_)
        for (const auto processor : pending_lane_qos_)
            static_cast<void>(thread_qos_override_handler_(processor,
                pthread_runtime_.effective_qos_override_priority(processor)));
    pending_lane_qos_.clear();
}

void CompatibilityKernel::reset_pthread_runtime()
{
    publish_lane_qos_locked();
    if (thread_qos_override_handler_) {
        for (const auto& [processor, port] : thread_ports_) {
            if (pthread_runtime_.effective_qos_override_priority(
                    static_cast<std::uint32_t>(processor))) {
                static_cast<void>(thread_qos_override_handler_(
                    processor, std::nullopt));
            }
        }
    }
    pthread_runtime_.prepare_exec();
    workqueue_reuse_pending_ = false;
    workqueue_kevent_queued_ = false;
    workqueue_kevent_deferred_redrive_ = false;
    workqueue_kevent_processors_.clear();
    workqueue_assigned_mask_ = 0;
    workqueue_blocked_buckets_.clear();
    workqueue_blocked_mask_ = 0;
    workqueue_boosted_processors_.clear();
    workqueue_mach_poll_cache_.reset();
    note_workqueue_kevent_transition();
}

void CompatibilityKernel::notify_thread_blocked(std::size_t processor)
{
    if (processor > std::numeric_limits<std::uint32_t>::max())
        return;

    std::lock_guard lock { mutex_ };
    if (!pending_lane_qos_.empty())
        publish_lane_qos_locked();
    const auto worker_processor = static_cast<std::uint32_t>(processor);
    if (!pthread_runtime_.worker(worker_processor))
        return;

    // complete_slice can consume a pending wake instead of transitioning the
    // thread to Waiting. Confirm the committed state so that race does not
    // temporarily exceed the workqueue's requested concurrency.
    const auto state =
        thread_scheduling_state_query_
            ? thread_scheduling_state_query_(process_.pid, worker_processor)
            : std::optional<XnuThreadState> { };
    if (!state || *state != XnuThreadState::Waiting)
        return;

    bool kevents_serviced = true;
    if (std::ranges::any_of(workqueue_kevent_processors_, [&](const auto& bucket) {
            return bucket.second.contains(worker_processor);
        }) && !workqueue_worker_transition_quiet_locked()) {
        note_workqueue_kevent_transition();
        kevents_serviced = request_workqueue_kevents(nullptr);
    }
    const auto workitems_serviced = service_bsd_workqueue(nullptr);
    if (!kevents_serviced || !workitems_serviced) {
        if (native_thread_execution_ && poll_gate_.attached() &&
            !kevents_serviced && !workqueue_kevent_queued_)
            note_workqueue_kevent_transition();
        output_.write(
            "[pthread] workqueue blocked-worker redrive failed pid=" +
            std::to_string(process_.pid) +
            " slot=" + std::to_string(worker_processor) + "\n");
    }
}

bool CompatibilityKernel::dispatch_bsd_pthread(Cpu& cpu, std::uint32_t number,
    bool thread_only, std::optional<XnuThreadQosPolicy> requested_qos)
{
    const auto& contract = shared_state_->pthread_contract;
    // The thread identity query is independent of the registration layout.
    const bool supports_thread_identity =
        number == 372 && contract.supports_thread_identity;
    if (!contract.supports_registration_v1() && !supports_thread_identity)
        return false;

    // The task lock pins the target until the override is committed. The
    // poll owner reads the latest value, including a reset before that poll.
    const auto defer_override = [&](std::uint32_t processor) {
        if (!native_thread_execution_ || !poll_gate_.attached())
            return false;
        pending_lane_qos_.insert(processor);
        invalidate_event_poll();
        cpu.request_host_checkpoint();
        return true;
    };
    const auto reset_dispatch_override = [&](std::uint32_t processor,
                                             bool workqueue_return) {
        auto resources = pthread_runtime_.resource_qos_overrides(processor);
        if (!resources.dispatch_active() &&
            (!workqueue_return || !resources.workqueue_active()))
            return true;
        auto anonymous = pthread_runtime_.qos_override(processor);
        const auto previous = thread_only ? std::max(anonymous.priority(), resources.priority()) : std::nullopt;
        resources.reset_dispatch();
        if (workqueue_return)
            resources.reset_workqueue();
        if (!contract.resource_qos_overrides)
            anonymous.clear_peak_if_balanced();
        const auto priority = std::max(anonymous.priority(), resources.priority());
        if (!thread_qos_override_handler_)
            return false;
        if (thread_only) {
            if (priority != previous && !defer_override(processor))
                return false;
        } else if (!thread_qos_override_handler_(processor, priority)) {
            return false;
        }
        pthread_runtime_.set_qos_override(processor, anonymous);
        pthread_runtime_.set_resource_qos_overrides(processor, std::move(resources));
        return true;
    };

    auto& registers = cpu.registers();
    switch (number) {
    case 360: { // bsdthread_create, Darwin 10 ARM32 v1
        constexpr std::uint32_t guard_size = AddressSpace::page_size;
        constexpr std::uint32_t dynamic_base = 0x1000'0000U;
        constexpr std::uint32_t custom_stack = 0x0100'0000U;
        constexpr std::uint32_t set_scheduling = 0x0200'0000U;
        constexpr std::uint32_t qos_class = 0x0800'0000U;
        constexpr std::uint32_t scheduling_policy_shift = 16U;
        constexpr std::uint32_t scheduling_policy_mask = 0xffU;
        constexpr std::uint32_t scheduling_priority_mask = 0xffffU;
        constexpr std::uint32_t scheduling_other = 1U;
        const auto& registration = pthread_runtime_.registration();
        if (!registration) {
            output_.write("[pthread] create-failed pid=" +
                          std::to_string(process_.pid) +
                          " stage=unregistered\n");
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }

        const auto user_function = registers[0];
        const auto user_argument = registers[1];
        const auto stack_argument = registers[2];
        const auto pthread_argument = registers[3];
        const auto flags = registers[4];
        const auto fail_create = [&](std::string_view stage,
                                     std::uint32_t error) {
            output_.write("[pthread] create-failed pid=" +
                          std::to_string(process_.pid) +
                          " stage=" + std::string { stage } +
                          " function=" + std::to_string(user_function) +
                          " stack=" + std::to_string(stack_argument) +
                          " flags=" + std::to_string(flags) +
                          " error=" + std::to_string(error) + "\n");
            bsd_error(cpu, error);
        };
        std::uint32_t pthread_address = pthread_argument;
        std::uint32_t stack_pointer = stack_argument;
        std::optional<std::pair<std::uint32_t, std::uint32_t>> allocation;

        if ((flags & custom_stack) == 0) {
            const auto total_size64 = static_cast<std::uint64_t>(guard_size) +
                                      stack_argument +
                                      registration->pthread_size;
            if (stack_argument == 0 ||
                total_size64 > std::numeric_limits<std::uint32_t>::max()) {
                fail_create("stack", bsd_support::invalid_argument);
                return true;
            }
            const auto total_size = static_cast<std::uint32_t>(total_size64);
            const auto base = mach_support::find_free_guest_region(
                memory_, dynamic_base, total_size);
            if (!base ||
                !memory_.map(*base, guard_size, MemoryPermission::None) ||
                !memory_.map(*base + guard_size, total_size - guard_size,
                    MemoryPermission::Read | MemoryPermission::Write)) {
                if (base)
                    static_cast<void>(memory_.unmap(*base, total_size));
                fail_create("map", darwin::error::no_memory);
                return true;
            }
            allocation = std::pair { *base, total_size };
            pthread_address = *base + guard_size + stack_argument;
            stack_pointer = pthread_address;
        } else if (stack_pointer == 0 || pthread_address == 0) {
            fail_create("custom-stack", bsd_support::invalid_argument);
            return true;
        }

        std::array<std::uint32_t, 16> state { };
        state[0] = pthread_address;
        state[2] = user_function;
        state[3] = user_argument;
        state[4] = stack_argument;
        state[5] = flags;
        state[13] = stack_pointer & ~std::uint32_t { 0x0fU };
        state[15] = static_cast<std::uint32_t>(registration->thread_start) &
                    ~std::uint32_t { 1U };
        const auto cpsr = (registration->thread_start & 1U) != 0U
                              ? std::uint32_t { 0x30U }
                              : std::uint32_t { 0x10U };
        std::uint32_t create_error { };
        const auto created =
            create_guest_thread(state, cpsr, false,
                signal_state_.inherited_mask(cpu.processor_id()), create_error);
        if (!created) {
            if (allocation)
                static_cast<void>(
                    memory_.unmap(allocation->first, allocation->second));
            fail_create("thread",
                create_error == darwin::mach::resource_shortage
                    ? darwin::error::no_memory
                    : bsd_support::invalid_argument);
            return true;
        }

        state[1] = created->port_name;
        if (!thread_state_update_handler_ ||
            !thread_state_update_handler_(process_.pid,
                static_cast<std::uint32_t>(created->processor),
                darwin::arm_thread::general_state_flavor,
                darwin::arm_thread::GeneralState { state[0], state[1], state[2],
                    state[3], state[4], state[5], state[6], state[7], state[8],
                    state[9], state[10], state[11], state[12], state[13],
                    state[14], state[15], cpsr }) ||
            (thread_pointer_update_handler_ &&
                !thread_pointer_update_handler_(process_.pid,
                    static_cast<std::uint32_t>(created->processor),
                    thread_pointer_for_pthread(*registration, pthread_address)))) {
            if (thread_terminate_handler_)
                static_cast<void>(thread_terminate_handler_(
                    process_.pid, created->processor));
            if (allocation)
                static_cast<void>(
                    memory_.unmap(allocation->first, allocation->second));
            fail_create("thread-state", bsd_support::invalid_argument);
            return true;
        }
        // libpthread kern_support.c: PTHREAD_START_SETSCHED takes precedence
        // over PTHREAD_START_QOSCLASS. Scheduling attributes are installed
        // before the new thread starts executing its userspace trampoline.
        bool scheduling_applied = true;
        if ((flags & set_scheduling) != 0U) {
            using namespace darwin::mach::thread_policy;
            const auto policy = (flags >> scheduling_policy_shift) & scheduling_policy_mask;
            const auto priority = static_cast<std::int32_t>(flags & scheduling_priority_mask);
            const std::array<std::uint32_t, 1> extended {
                policy == scheduling_other ? 1U : 0U };
            const std::array<std::uint32_t, 1> precedence {
                static_cast<std::uint32_t>(
                    priority - xnu::scheduler::default_base_priority) };
            // Preserve the 2050 bsdthread_create argument as written: its
            // saved-importance call precedes the BASEPRI_DEFAULT subtraction.
            const auto saved = legacy_daemon_thread_policy_handler_ &&
                legacy_daemon_thread_policy_handler_(created->processor,
                    LegacyDaemonThreadAction::SaveImportance, priority);
            scheduling_applied = saved || (thread_policy_handler_ &&
                thread_policy_handler_(process_.pid,
                    static_cast<std::uint32_t>(created->processor),
                    extended_policy, extended) &&
                thread_policy_handler_(process_.pid,
                    static_cast<std::uint32_t>(created->processor),
                    precedence_policy, precedence));
            output_.write("[process] pthread-scheduling pid=" +
                std::to_string(process_.pid) + " cpu=" +
                std::to_string(created->processor) + " policy=" +
                std::to_string(policy) + " priority=" +
                std::to_string(priority) + " applied=" +
                std::to_string(scheduling_applied) + "\n");
        } else if (contract.supports_bsdthread_ctl && (flags & qos_class) != 0U) {
            const auto qos = PthreadPriority::decode_requested_qos(contract, flags & 0x00ff'ffffU);
            const std::array<std::uint32_t, 2> policy {
                static_cast<std::uint32_t>(qos.tier),
                static_cast<std::uint32_t>(qos.relative_priority) };
            scheduling_applied = thread_policy_handler_ && thread_policy_handler_(process_.pid,
                    static_cast<std::uint32_t>(created->processor),
                    darwin::mach::thread_policy::qos_policy, policy);
        }
        if (!scheduling_applied) {
            if (thread_terminate_handler_)
                static_cast<void>(thread_terminate_handler_(process_.pid, created->processor));
            if (allocation)
                static_cast<void>(memory_.unmap(allocation->first, allocation->second));
            fail_create("scheduling", bsd_support::invalid_argument);
            return true;
        }
        output_.write("[pthread] create pid=" + std::to_string(process_.pid) +
                      " slot=" + std::to_string(created->processor) +
                      " start=" + std::to_string(registration->thread_start) +
                      " function=" + std::to_string(user_function) +
                      " pthread=" + std::to_string(pthread_address) + "\n");
        bsd_success(cpu, pthread_address);
        if (scheduler_preemption_query_ &&
            scheduler_preemption_query_(cpu.processor_id()))
            cpu.request_guest_preemption();
        return true;
    }
    case 361: { // bsdthread_terminate, Darwin 10 ARM32 v1
        const auto stack_address = registers[0];
        const auto stack_size = registers[1];
        const auto thread_port = registers[2];
        const auto semaphore = registers[3];
        const auto processor = static_cast<std::uint32_t>(cpu.processor_id());
        const auto thread_object = thread_object_for_processor(processor);
        if (thread_terminate_handler_ &&
            !thread_terminate_handler_(process_.pid, processor)) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }

        // Retire the current CPU before releasing its guest stack mapping.
        // The syscall dispatcher still unwinds on this CPU until the halt
        // below, so unmapping first can turn normal teardown into a fault.
        if (stack_address != 0 && stack_size != 0 &&
            !memory_.unmap(stack_address, stack_size)) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }

        retire_thread_continuations(processor);
        thread_ports_.erase(processor);
        std::optional<WokenThread> woken_thread;
        std::uint32_t semaphore_result = darwin::mach::success;
        {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            shared_state_->cancel_mach_sends_locked(process_.pid, processor);
            if (thread_object) {
                process_.thread_disk_io_policies.erase(*thread_object);
                shared_state_->task_thread_port_objects.erase_slot(
                    process_.pid, processor);
                mach_support::terminate_receive_object_locked(
                    *shared_state_, *thread_object);
            }
            if (semaphore != xnu::ipc::null_name) {
                semaphore_result = signal_semaphore_locked(
                    semaphore, false, true, &woken_thread);
            }
            if (thread_port != xnu::ipc::null_name &&
                thread_port != xnu::ipc::dead_name) {
                const auto entry = shared_state_->mach_namespaces.lookup(
                    process_.pid, thread_port);
                if (entry) {
                    const auto has = [&](xnu::ipc::Right right) {
                        return (entry->type & xnu::ipc::type_mask(right)) !=
                               0;
                    };
                    const auto right = has(xnu::ipc::Right::Send)
                                           ? xnu::ipc::Right::Send
                                       : has(xnu::ipc::Right::SendOnce)
                                           ? xnu::ipc::Right::SendOnce
                                           : xnu::ipc::Right::DeadName;
                    static_cast<void>(
                        mach_support::modify_port_references_locked(
                            *shared_state_, process_.pid, thread_port, right,
                            -1));
                }
            }
        }
        wake_thread_and_maybe_preempt(cpu, woken_thread);
        output_.write(
            "[pthread] terminate pid=" + std::to_string(process_.pid) +
            " slot=" + std::to_string(processor) +
            " stack=" + std::to_string(stack_address) +
            " size=" + std::to_string(stack_size) + "\n");
        if (semaphore_result != darwin::mach::success) {
            bsd_error(cpu, bsd_support::invalid_argument);
        } else {
            bsd_success(cpu, 0);
        }
        cpu.halt(Dynarmic::HaltReason::UserDefined1);
        return true;
    }
    case 366: // bsdthread_register
        return register_bsd_pthread(cpu);
    case 367: { // workq_open, Darwin 10 ARM32 v1
        if (!pthread_runtime_.open_workqueue(virtual_processor_count_,
                contract.workqueue_priority_count)) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        note_workqueue_kevent_transition();
        output_.write("[pthread] workqueue open pid=" +
                      std::to_string(process_.pid) + "\n");
        bsd_success(cpu, 0);
        return true;
    }
    case 368: { // workq_kernreturn, Darwin 10 ARM32 v1
        constexpr std::uint32_t queue_add = 1U;
        constexpr std::uint32_t queue_remove = 2U;
        constexpr std::uint32_t thread_return = 4U;
        constexpr std::uint32_t thread_kevent_return = 0x40U;
        constexpr std::uint32_t thread_set_concurrency = 8U;
        constexpr std::uint32_t query_dispatch_spi = 16U;
        constexpr std::uint32_t request_dispatch_threads = 32U;
        // Feature discovery precedes workq_open. XNU only requires that the
        // process has registered its pthread entry points at this stage.
        if (registers[0] == query_dispatch_spi) {
            if (pthread_runtime_.registration())
                bsd_success(cpu, 0);
            else
                bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        if (!pthread_runtime_.workqueue_open()) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }

        const auto operation = registers[0];
        const auto item_address = registers[1];
        // workq_kernreturn's Darwin 10 ABI is (options, item, affinity, prio).
        // Keep affinity opaque and decode the queue/overcommit bits from prio.
        const auto affinity = registers[2];
        const auto raw_priority = registers[3];
        const auto priority =
            raw_priority & ~DarwinPthreadRuntime::workqueue_overcommit;
        // When scheduling state is external, the caller is the only
        // worker known to be active without invoking a scheduler callback.
        const auto minimum_active = [&] {
            if (!thread_scheduling_state_query_)
                return workqueue_active_workers();
            DarwinPthreadRuntime::ActiveWorkers active;
            if (const auto current = pthread_runtime_.worker(
                    static_cast<std::uint32_t>(cpu.processor_id())); current && !current->idle) {
                ++active.priorities[current->priority];
                ++active.classes[current->thread_class];
            }
            return active;
        };
        if (operation == request_dispatch_threads || operation == queue_add) {
            const bool dispatch = operation == request_dispatch_threads;
            const auto count = dispatch ? affinity : 1U;
            const auto decoded = dispatch
                ? PthreadPriority::decode_dispatch_workqueue_priority(contract, raw_priority)
                : std::optional { PthreadPriority::DispatchWorkqueuePriority { priority, 0U,
                      (raw_priority & DarwinPthreadRuntime::workqueue_overcommit) != 0U } };
            if (!count || count > INT32_MAX || !decoded ||
                decoded->queue >= pthread_runtime_.workqueue_priority_count()) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return true;
            }
            if (count > DarwinPthreadRuntime::maximum_workqueue_items_per_priority) {
                bsd_error(cpu, darwin::error::no_memory);
                return true;
            }
            DarwinPthreadRuntime::ActiveWorkers active;
            bool needs_worker = false;
            // Queue a single dispatch request for an existing idle worker.
            // The poll owner re-evaluates actual concurrency and priority
            // under mutex_. A return may consume the request before then.
            const bool defer_reuse = thread_only && dispatch && count == 1U &&
                native_thread_execution_ && poll_gate_.attached() &&
                thread_state_update_handler_ && thread_wake_handler_ && thread_policy_handler_ &&
                process_.execution_policy->type() != DarwinProcessType::LegacyAppleDaemon &&
                !pthread_runtime_.has_pending_workitems() && pthread_runtime_.idle_worker();
            if (thread_only && !defer_reuse) {
                active = minimum_active();
                needs_worker = !pthread_runtime_.idle_worker();
                // At minimum activity the most requests are eligible. Check
                // older requests as well as the new batch before enqueueing.
                const bool pending = pthread_runtime_.has_pending_workitems();
                if (pending && pthread_runtime_.take_workitem(active, std::nullopt, needs_worker, true))
                    return false;
                std::size_t running = active.classes[decoded->thread_class];
                if (!dispatch) {
                    running = 0;
                    for (unsigned i = 0; i <= priority; ++i)
                        running += active.priorities[i];
                }
                const bool eligible = decoded->overcommit ||
                    running < pthread_runtime_.target_concurrency(decoded->queue);
                if (eligible && (needs_worker
                        ? pthread_runtime_.should_create_worker(decoded->queue, decoded->overcommit, running)
                        : pthread_runtime_.can_schedule_workitem(decoded->overcommit)))
                    return false;
                // When no worker can run, take_workitem still publishes
                // pool-limit bits. At a hard cap the bit is unambiguous if
                // already set, or the new request qualifies even with every
                // assigned peer running. Never query the scheduler here.
                if (thread_scheduling_state_query_ && needs_worker && (pending || eligible)) {
                    const bool total = pthread_runtime_.workqueue_worker_count() >=
                        DarwinPthreadRuntime::maximum_workqueue_workers;
                    const auto bit = total ? darwin::proc_info::workqueue_total_limit :
                        darwin::proc_info::workqueue_constrained_limit;
                    if ((total || !pthread_runtime_.can_schedule_workitem(false)) &&
                        !(pthread_runtime_.workqueue_limit_flags() & bit) && !decoded->overcommit) {
                        std::size_t maximum_running = 0;
                        for (const auto peer : pthread_runtime_.active_worker_processors()) {
                            const auto other = *pthread_runtime_.worker(peer);
                            if (dispatch ? other.thread_class == decoded->thread_class : other.priority <= priority)
                                ++maximum_running;
                        }
                        if (maximum_running >= pthread_runtime_.target_concurrency(decoded->queue))
                            return false;
                    }
                }
            }
            const bool queued = dispatch
                ? pthread_runtime_.request_dispatch_threads(count, decoded->queue,
                      decoded->overcommit, decoded->thread_class)
                : pthread_runtime_.enqueue_workitem(DarwinWorkqueueItem {
                      .address = item_address, .priority = priority, .affinity = affinity,
                      .overcommit = decoded->overcommit, .kevent_qos_override = std::nullopt });
            if (!queued) {
                bsd_error(cpu, darwin::error::no_memory);
                return true;
            }
            if (defer_reuse) {
                workqueue_reuse_pending_ = true;
                invalidate_event_poll();
                cpu.request_host_checkpoint();
            } else if (thread_only) {
                // No item can run. Commit the same pool-limit observations
                // as service_bsd_workqueue, once for the identical batch.
                static_cast<void>(pthread_runtime_.take_workitem(active, std::nullopt, needs_worker));
            } else {
                for (std::uint32_t index = 0; index < count; ++index) {
                    if (!service_bsd_workqueue(&cpu)) {
                        bsd_error(cpu, darwin::error::no_memory);
                        return true;
                    }
                }
            }
            bsd_success(cpu, 0);
            return true;
        }
        if (operation == queue_remove) {
            if (priority >= pthread_runtime_.workqueue_priority_count()) {
                bsd_error(cpu, bsd_support::invalid_argument);
            } else if (!pthread_runtime_.remove_workitem(
                           item_address, priority)) {
                bsd_error(cpu, darwin::error::no_such_process);
            } else {
                if (workqueue_reuse_pending_ && !pthread_runtime_.has_pending_workitems())
                    workqueue_reuse_pending_ = false;
                bsd_success(cpu, 0);
            }
            return true;
        }
        if (operation == thread_set_concurrency) {
            if (thread_only && pthread_runtime_.has_pending_workitems() &&
                priority <= pthread_runtime_.workqueue_priority_count()) {
                // Probe the requested targets with minimum activity. Even
                // an increase can leave every queued bucket ineligible.
                // Only these task-local counters change before the peek.
                if (!pthread_runtime_.can_schedule_workitem(false))
                    return false;
                const auto queues = pthread_runtime_.workqueue_priority_count();
                std::array<std::uint32_t, DarwinPthreadRuntime::maximum_workqueue_priority_count> saved;
                for (auto i = 0U; i < queues; ++i)
                    saved[i] = pthread_runtime_.target_concurrency(i);
                const auto active = minimum_active();
                static_cast<void>(pthread_runtime_.set_target_concurrency(priority, affinity));
                if (pthread_runtime_.take_workitem(active, std::nullopt, false, true)) {
                    for (auto i = 0U; i < queues; ++i)
                        static_cast<void>(pthread_runtime_.set_target_concurrency(i, saved[i]));
                    return false;
                }
                static_cast<void>(pthread_runtime_.take_workitem(active, std::nullopt, !pthread_runtime_.idle_worker()));
                bsd_success(cpu, 0);
                return true;
            }
            if (!pthread_runtime_.set_target_concurrency(priority, affinity)) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return true;
            }
            if (!thread_only && pthread_runtime_.has_pending_workitems()) {
                // Service returns true even if every remaining item is
                // blocked. Under the task lock each assignment adds exactly
                // one non-idle worker, whether reused or newly created.
                auto assigned = pthread_runtime_.active_worker_processors().size();
                do {
                    if (!service_bsd_workqueue(&cpu)) {
                        bsd_error(cpu, darwin::error::no_memory);
                        return true;
                    }
                    const auto current = pthread_runtime_.active_worker_processors().size();
                    if (current <= assigned)
                        break;
                    assigned = current;
                } while (pthread_runtime_.has_pending_workitems());
            }
            bsd_success(cpu, 0);
            return true;
        }
        if (operation == thread_return || operation == thread_kevent_return) {
            const auto processor =
                static_cast<std::uint32_t>(cpu.processor_id());
            const auto worker = pthread_runtime_.worker(processor);
            if (!worker) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return true;
            }
            DarwinPthreadRuntime::ActiveWorkers lane_active;
            boost::container::small_vector<KeventValue, 2> lane_changes;
            if (thread_only) {
                // Only recycle the calling frame. A different idle worker
                // requires a thread-state update and scheduler wake.
                const bool can_park = native_thread_execution_ && poll_gate_.attached();
                if (worker->idle || has_pending_event_locked(processor) ||
                    pending_thread_aborts_.contains(processor) ||
                    (signal_state_.pending(processor) & ~DarwinSignalState::workqueue_mask))
                    return false;
                if (operation == thread_kevent_return && affinity) {
                    const KeventWireFormat wire { darwin::kqueue::WireFormat::QualityOfService };
                    if (affinity > 4096U || !item_address ||
                        !memory_.writable_private_data_range(item_address, affinity * wire.size()))
                        return false;
                    for (std::uint32_t i = 0; i < affinity; ++i) {
                        const auto change = wire.read(memory_, item_address + i * wire.size());
                        if (!change || (can_park ? !indexed_kevent_change_safe(*change) :
                                (change->filter != darwin::kqueue::filter_user &&
                                change->filter != darwin::kqueue::filter_timer &&
                                change->filter != darwin::kqueue::filter_mach_port &&
                                change->filter != darwin::kqueue::filter_signal)))
                            return false;
                        lane_changes.push_back(*change);
                    }
                }
                if (std::ranges::any_of(workqueue_kevent_processors_,
                        [processor](const auto& bucket) { return bucket.second.contains(processor); })) {
                    // A queued upcall without another servicer collects live
                    // levels itself. Otherwise rule out both wakes and boosts.
                    const bool last = workqueue_kevent_processors_.size() == 1U &&
                        workqueue_kevent_processors_.begin()->second.size() == 1U;
                    if (!can_park && (!last || !workqueue_kevent_queued_) &&
                        !lane_workqueue_quiet_locked({ lane_changes.data(), lane_changes.size() }))
                        return false;
                    if (!can_park && (!host_sockets_.empty() || !host_socket_watches_.empty()) &&
                        workqueue_socket_watch_stamp_ != std::pair { socket_watch_generation(), host_sockets_generation_ })
                        return false;
                }
                const bool pending = pthread_runtime_.has_pending_workitems();
                if (pending) {
                    for (const auto peer : pthread_runtime_.active_worker_processors()) {
                        if (peer == processor)
                            continue;
                        const auto other = *pthread_runtime_.worker(peer);
                        ++lane_active.priorities[other.priority];
                        ++lane_active.classes[other.thread_class];
                    }
                }
                const auto next = pending
                    ? pthread_runtime_.take_workitem(lane_active, processor, false, true)
                    : std::nullopt;
                if (!next && !can_park)
                    return false;
                if (next && (next->delivery == DarwinWorkqueueDelivery::Kevent || next->kevent_qos_override))
                    return false;
                // Match apply_workqueue_qos_policy. Older queue-index ABIs
                // can switch buckets without touching scheduler policy.
                const bool legacy_policy = shared_state_->darwin_version == DarwinGeneration::Ios7 ||
                    process_.execution_policy->type() == DarwinProcessType::LegacyAppleDaemon;
                if (next && legacy_policy) {
                    if (next->priority >= 4U || worker->priority != next->priority)
                        return false;
                } else if (next && contract.supports_bsdthread_ctl && !next->event_manager &&
                    next->delivery == DarwinWorkqueueDelivery::DispatchThread &&
                    (!thread_policy_handler_ || requested_qos != XnuThreadQosPolicy {
                        PthreadPriority::qos_tier_for_class(next->thread_class), 0 })) {
                    return false;
                }
                // A blocked peer can change eligibility. Both extremes must
                // select the same FIFO bucket without querying the scheduler.
                if (pending && thread_scheduling_state_query_) {
                    const auto first = pthread_runtime_.take_workitem({}, processor, false, true);
                    if (first.has_value() != next.has_value() ||
                        (first && (first->priority != next->priority || first->thread_class != next->thread_class ||
                        first->delivery != next->delivery || first->overcommit != next->overcommit ||
                        first->event_manager != next->event_manager)))
                        return false;
                }
                // No fallback after resetting donations. Leave the item
                // queued until all change receipts have been handled.
                if (!reset_dispatch_override(processor, true))
                    return false;
            }
            // Workqueue return also retires dispatch donations when userspace
            // has not issued a separate reset. Explicit lock donations survive.
            if (!thread_only && !reset_dispatch_override(processor, true)) {
                bsd_error(cpu, darwin::error::no_such_process);
                return true;
            }
            if (operation == thread_kevent_return && affinity != 0U) {
                const KeventWireFormat wire {
                    darwin::kqueue::WireFormat::QualityOfService };
                const auto bytes = static_cast<std::uint64_t>(affinity) *
                    wire.size();
                if (affinity > 4096U || item_address == 0U ||
                    static_cast<std::uint64_t>(item_address) + bytes >
                        (1ULL << 32U) ||
                    !memory_.accessible(item_address,
                        static_cast<std::uint32_t>(bytes),
                        MemoryPermission::Read | MemoryPermission::Write)) {
                    bsd_error(cpu, bsd_support::bad_address);
                    return true;
                }
                ensure_workqueue_entry();
                if (thread_only) {
                    note_workqueue_kevent_transition();
                    if (native_thread_execution_)
                        cpu.request_host_checkpoint();
                }
                std::uint32_t errors = 0U;
                for (std::uint32_t index = 0U; index < affinity; ++index) {
                    const auto value = thread_only ? std::optional { lane_changes[index] } :
                        wire.read(memory_, item_address + index * wire.size());
                    if (!value) {
                        bsd_error(cpu, bsd_support::bad_address);
                        return true;
                    }
                    const auto error = apply_kevent_change(
                        darwin::kqueue::workqueue_descriptor, *value);
                    if (error != 0U ||
                        (value->flags & darwin::kqueue::event_receipt) != 0U) {
                        auto receipt = *value;
                        receipt.flags |= darwin::kqueue::event_error;
                        receipt.data = error;
                        if (!wire.write(memory_, item_address +
                                errors * wire.size(), receipt)) {
                            bsd_error(cpu, bsd_support::bad_address);
                            return true;
                        }
                        ++errors;
                    }
                }
                note_local_io_event_transition_locked(true);
                if (errors != 0U) {
                    bsd_success(cpu, errors);
                    return true;
                }
            }
            // A receipt returns to the same servicer. Drop its knote
            // bindings only when we also relinquish the bucket below.
            clear_workqueue_servicer_locked(processor);
            if (release_workqueue_processor(processor) && !workqueue_worker_transition_quiet_locked()) {
                note_workqueue_kevent_transition();
                if (!thread_only)
                    static_cast<void>(request_workqueue_kevents(&cpu));
                else if (workqueue_kevent_queued_)
                    workqueue_kevent_deferred_redrive_ = true;
            }
            // XNU workq_kernreturn resets masks before recycling a worker.
            static_cast<void>(signal_state_.update(processor, 3,
                DarwinSignalState::workqueue_mask, DarwinSignalState::Scope::Thread));
            const auto next_item = pthread_runtime_.take_workitem(
                thread_only ? lane_active : workqueue_active_workers(processor), processor);
            // The task lock pins the peeked item through the receipt loop.
            assert(!thread_only || !next_item || next_item->delivery != DarwinWorkqueueDelivery::Kevent);
            if (next_item) {
                if (next_item->delivery == DarwinWorkqueueDelivery::Kevent)
                    workqueue_timer_snapshot_.reset();
                else
                    note_workqueue_kevent_transition();
                if (!thread_only && !apply_workqueue_qos_policy(processor, *next_item)) {
                    static_cast<void>(pthread_runtime_.enqueue_workitem(*next_item, true));
                    bsd_error(cpu, darwin::error::no_such_process);
                    return true;
                }
                if (next_item->delivery == DarwinWorkqueueDelivery::Kevent) {
                    workqueue_kevent_queued_ = false;
                    if (std::exchange(workqueue_kevent_deferred_redrive_, false))
                        note_workqueue_kevent_transition();
                }
                const auto& registration = *pthread_runtime_.registration();
                cpu.registers() = workqueue_thread_state(
                    registration, *worker, *next_item, true);
                if (next_item->delivery == DarwinWorkqueueDelivery::Kevent &&
                    !prepare_workqueue_kevent_upcall(
                        cpu.registers(), *worker, *next_item)) {
                    static_cast<void>(pthread_runtime_.enqueue_workitem(
                        *next_item, true));
                    workqueue_kevent_queued_ = true;
                    bsd_error(cpu, darwin::error::no_memory);
                    return true;
                }
                cpu.set_cpsr(
                    pthread_start_cpsr(registration.workqueue_thread_start));
                pthread_runtime_.mark_worker_running(
                    processor, next_item->priority, next_item->overcommit,
                    next_item->event_manager ? 0U : next_item->thread_class);
                if (workqueue_reuse_pending_ && !pthread_runtime_.has_pending_workitems())
                    workqueue_reuse_pending_ = false;
                if (next_item->delivery == DarwinWorkqueueDelivery::Kevent)
                    assign_workqueue_processor(next_item->kevent_qos_bucket, processor);
                if (output_.enabled("[pthread]")) {
                    output_.write(
                        "[pthread] workqueue continue pid=" +
                        std::to_string(process_.pid) +
                        " slot=" + std::to_string(processor) +
                        " port=" + std::to_string(worker->port_name) +
                        " item=" + std::to_string(next_item->address) +
                        " priority=" + std::to_string(next_item->priority) +
                        " class=" + std::to_string(next_item->thread_class) +
                        " delivery=" + std::to_string(
                            static_cast<unsigned>(next_item->delivery)) + "\n");
                }
                return true;
            }
            // The native executor retires this SVC and propagates the halt
            // to complete_slice. No scheduler callback runs on this lane.
            pthread_runtime_.park_worker(processor);
            process_.waiting_for_events = true;
            if (output_.enabled("[pthread]")) {
                output_.write(
                    "[pthread] workqueue park pid=" + std::to_string(process_.pid) +
                    " slot=" + std::to_string(processor) + "\n");
            }
            cpu.halt(Dynarmic::HaltReason::UserDefined5);
            return true;
        }

        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    case 372: { // thread_selfid
        const auto thread_object =
            thread_object_for_processor(cpu.processor_id());
        if (!thread_object) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        bsd_success(cpu, *thread_object, 0);
        return true;
    }
    case 478: { // bsdthread_ctl, split-libpthread QoS contract
        if (!contract.supports_bsdthread_ctl)
            return false;
        constexpr std::uint32_t set_qos = 0x10U;
        if (registers[0] == set_qos) {
            if (!thread_only || registers[3])
                return set_bsd_pthread_qos(cpu);
            // Use one resident snapshot for both scheduler and pool policy.
            // A matching request can still change the worker's overcommit bit.
            const auto encoded = memory_.read_resident_u32(registers[2]);
            if (!encoded)
                return false;
            const auto processor = static_cast<std::uint32_t>(cpu.processor_id());
            const std::lock_guard lock { shared_state_->mach_mutex };
            const auto object = mach_support::resolve_name_with_right(
                *shared_state_, process_.pid, registers[1], xnu::ipc::Right::Send);
            const auto target = object ? mach_support::find_thread_owner(*shared_state_, *object) : std::nullopt;
            if (!target) {
                bsd_error(cpu, darwin::error::no_such_process);
                return true;
            }
            if (*target != std::pair { process_.pid, processor } ||
                (thread_statistics_query_ && requested_qos && requested_qos->tier == XnuQosTier::Unspecified)) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return true;
            }
            if (!shared_state_->mach_port_objects.contains(*object) || (!requested_qos && thread_statistics_query_))
                return false;
            const auto qos = PthreadPriority::decode_requested_qos(contract, *encoded);
            if (!qos.valid() || qos.tier == XnuQosTier::Unspecified || !thread_policy_handler_) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return true;
            }
            // Compare the requested policy, including relative priority.
            // A task clamp or donation can mask a change until a later reset.
            if (requested_qos != qos)
                return false;
            if (const auto worker = pthread_runtime_.worker(processor)) {
                const auto decoded = PthreadPriority::decode_dispatch_workqueue_priority(contract, *encoded);
                if (!decoded || worker->idle)
                    return false;
                pthread_runtime_.mark_worker_running(
                    processor, decoded->queue, decoded->overcommit, decoded->thread_class);
            }
            bsd_success(cpu, 0);
            return true;
        }
        constexpr std::uint32_t qos_override_start = 0x40U;
        constexpr std::uint32_t qos_override_end = 0x80U;
        constexpr std::uint32_t qos_override_reset = 0x200U;
        constexpr std::uint32_t qos_override_dispatch = 0x400U;
        const auto operation = registers[0];
        const auto reset = operation == qos_override_reset;
        const auto dispatch = operation == qos_override_dispatch;
        if (operation != qos_override_start && operation != qos_override_end &&
            !reset && !dispatch) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        if ((reset && (registers[1] != 0U || registers[2] != 0U || registers[3] != 0U)) ||
            (dispatch && !contract.dispatch_override_owner_check && registers[3] != 0U) ||
            (operation == qos_override_start && !contract.resource_qos_overrides && registers[3] != 0U) ||
            (operation == qos_override_end &&
                (registers[3] != 0U || (!contract.resource_qos_overrides && registers[2] != 0U)))) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        std::optional<std::pair<std::uint32_t, std::uint32_t>> target;
        // Pin a peer's live Mach identity through the donation commit.
        // Serial scheduler callbacks always run outside the IPC lock.
        std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
        if (reset) {
            target = { process_.pid, static_cast<std::uint32_t>(cpu.processor_id()) };
        } else {
            mach_lock.lock();
            const auto object = mach_support::resolve_name_with_right(
                *shared_state_, process_.pid, registers[1], xnu::ipc::Right::Send);
            if (object)
                target = mach_support::find_thread_owner(*shared_state_, *object);
            if (!thread_only)
                mach_lock.unlock();
            else if (target && target->first == process_.pid &&
                (!shared_state_->mach_port_objects.contains(*object) || !thread_ports_.contains(target->second)))
                return false;
        }
        if (!target || target->first != process_.pid) {
            bsd_error(cpu, darwin::error::no_such_process);
            return true;
        }
        const auto processor = target->second;
        if ((reset || dispatch) && !pthread_runtime_.worker(processor)) {
            bsd_error(cpu, darwin::error::operation_not_permitted);
            return true;
        }
        if (reset) {
            if (thread_only) {
                if (!reset_dispatch_override(processor, false))
                    return false;
                bsd_success(cpu, 0);
                return true;
            }
            if (!reset_dispatch_override(processor, false)) {
                bsd_error(cpu, darwin::error::no_such_process);
                return true;
            }
            if (scheduler_preemption_query_ &&
                scheduler_preemption_query_(cpu.processor_id()))
                cpu.request_guest_preemption();
            bsd_success(cpu, 0);
            return true;
        }
        if (dispatch && registers[3] != 0U) {
            const auto owner = thread_only ? memory_.read_resident_u32(registers[3])
                                           : memory_.read32(registers[3]);
            if (!owner) {
                if (thread_only)
                    return false;
                bsd_error(cpu, bsd_support::bad_address);
                return true;
            }
            // XNU reconstructs the Mach name from an unfair-lock owner word;
            // its low two bits belong to userspace lock flags.
            if ((*owner | 3U) != registers[1]) {
                bsd_error(cpu, 70U); // ESTALE: the lock changed owners.
                return true;
            }
        }
        auto anonymous = pthread_runtime_.qos_override(processor);
        auto resources = pthread_runtime_.resource_qos_overrides(processor);
        const auto previous = thread_only ? std::max(anonymous.priority(), resources.priority()) : std::nullopt;
        if (dispatch) {
            const auto priority = PthreadPriority::qos_override_priority(contract, registers[2]);
            resources.boost_dispatch(priority);
            // The anonymous ABI coalesces explicit and dispatch peaks until
            // both source counts are balanced; resource ABIs keep them separate.
            if (!contract.resource_qos_overrides)
                anonymous.observe_priority(priority);
        } else if (contract.resource_qos_overrides) {
            if (operation == qos_override_start)
                resources.start(registers[3], PthreadPriority::qos_override_priority(contract, registers[2]));
            else
                resources.end(registers[2]);
        } else if (operation == qos_override_start) {
            if (!anonymous.start(PthreadPriority::qos_override_priority(contract, registers[2]))) {
                bsd_error(cpu, darwin::error::no_memory);
                return true;
            }
        } else if (!anonymous.end(resources.dispatch_active())) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
        if (thread_only && thread_qos_override_handler_) {
            if (std::max(anonymous.priority(), resources.priority()) != previous &&
                !defer_override(processor))
                return false;
            // Even a balanced peak can change the number of live donations.
            pthread_runtime_.set_qos_override(processor, anonymous);
            pthread_runtime_.set_resource_qos_overrides(processor, std::move(resources));
            bsd_success(cpu, 0);
            return true;
        }
        // Publish only after accepting the live target. Dispatch reset leaves
        // independent explicit donations intact, including the legacy resource.
        const auto priority = std::max(anonymous.priority(), resources.priority());
        if (!thread_qos_override_handler_ ||
            !thread_qos_override_handler_(processor, priority)) {
            bsd_error(cpu, darwin::error::no_such_process);
            return true;
        }
        pthread_runtime_.set_qos_override(processor, anonymous);
        pthread_runtime_.set_resource_qos_overrides(processor, std::move(resources));
        if (scheduler_preemption_query_ &&
            scheduler_preemption_query_(cpu.processor_id()))
            cpu.request_guest_preemption();
        bsd_success(cpu, 0);
        return true;
    }
    default:
        return false;
    }
}

} // namespace ilemu
