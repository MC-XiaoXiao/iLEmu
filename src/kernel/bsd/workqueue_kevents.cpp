// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Deliver the process workqueue kqueue through libpthread's kevent upcall.
// XNU reference: bsd/kern/kern_event.c and libpthread kern/kern_support.c.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "pthread_priority.hpp"
#include "../workqueue_qos_probe.hpp"
#include "kernel/kevent_wire.hpp"
#include "device_state/pthread_contract.hpp"
#include <algorithm>
#include <set>

namespace ilemu {
namespace {
    constexpr std::uint32_t upcall_event_capacity = 16U;
    constexpr std::uint32_t upcall_data_capacity = 32U * 1024U;
    constexpr std::uint32_t upcall_stack_gap = 16U;
    constexpr std::uint32_t default_thread_class = 0x15U;
    constexpr std::uint32_t default_workqueue_priority = 1U;

    struct WorkqueueClass {
        std::uint32_t thread_class;
        std::uint32_t priority;
    };

    [[nodiscard]] WorkqueueClass class_for_kevent_qos(
        const PthreadContract& contract, std::uint32_t qos_bucket)
    {
        if (contract.priority_encoding == PthreadPriorityEncoding::QueueIndex) {
            return { default_thread_class, default_workqueue_priority };
        }
        // The workqueue upcall's low 16 flag bits contain a public QoS
        // class, while the kernel scheduler uses a compact queue index.
        // Both must describe the QoS bucket selected for this kevent.
        auto class_bucket = qos_bucket;
        if (contract.priority_encoding ==
            PthreadPriorityEncoding::FineClassBitsWithMaintenance) {
            if (class_bucket == 0x0100U)
                return { 0x05U, 3U }; // maintenance
            class_bucket >>= 1U;
        }
        switch (class_bucket) {
        case 0x1000U: return { 0x21U, 0U }; // user interactive
        case 0x0800U: return { 0x19U, 0U }; // user initiated
        case 0x0400U: return { 0x15U, 1U }; // default
        case 0x0200U: return { 0x11U, 2U }; // utility
        case 0x0100U: return { 0x09U, 3U }; // background
        default: return { default_thread_class, default_workqueue_priority };
        }
    }
}

CompatibilityKernel::WorkqueueKeventQos
CompatibilityKernel::workqueue_kevent_qos(
    const KeventRegistration& registration, MachMessageQos message_qos) const
{
    const auto& contract = shared_state_->pthread_contract;
    auto bucket = darwin::kqueue::workqueue_qos_bucket(registration.qos);
    if (contract.priority_encoding == PthreadPriorityEncoding::QueueIndex)
        return { bucket, std::nullopt };
    // Retain the existing unspecified fallback and explicit manager contract.
    if (bucket == 0U || bucket == darwin::kqueue::event_manager_qos_flag)
        return { bucket, std::nullopt };
    if (registration.filter != darwin::kqueue::filter_mach_port ||
        (registration.filter_flags & darwin::mach_message::option_receive) ==
            0U)
        return { bucket, std::nullopt };
    bucket = std::max(
        bucket, PthreadPriority::qos_bucket(contract, message_qos.requested));
    const auto override_priority =
        message_qos.override_tier == XnuQosTier::Unspecified
            ? std::nullopt
            : std::optional {
                  XnuThreadQosPolicy { message_qos.override_tier }.priority()
              };
    return { bucket, override_priority };
}

bool CompatibilityKernel::boost_workqueue_qos(
    std::uint32_t processor, std::optional<std::int32_t> priority)
{
    auto resources = pthread_runtime_.resource_qos_overrides(processor);
    const auto previous = resources.priority();
    resources.boost_workqueue(priority);
    if (previous != resources.priority()) {
        const auto effective =
            std::max(pthread_runtime_.qos_override(processor).priority(),
                resources.priority());
        if (!thread_qos_override_handler_ ||
            !thread_qos_override_handler_(processor, effective))
            return false;
    }
    pthread_runtime_.set_resource_qos_overrides(
        processor, std::move(resources));
    return true;
}

bool CompatibilityKernel::workqueue_kevent_bucket_active(
    std::uint32_t bucket) const
{
    const auto assigned = workqueue_kevent_processors_.find(bucket);
    if (assigned == workqueue_kevent_processors_.end())
        return false;
    if (bucket == darwin::kqueue::event_manager_qos_flag)
        return true;
    // A blocked worker releases its concurrency slot until it becomes runnable.
    return std::ranges::any_of(assigned->second, [&](std::uint32_t processor) {
        const auto state =
            thread_scheduling_state_query_
                ? thread_scheduling_state_query_(process_.pid, processor)
                : std::optional<XnuThreadState> { };
        return !state || *state != XnuThreadState::Waiting;
    });
}

std::optional<std::uint64_t>
CompatibilityKernel::workqueue_kevent_deadline() const
{
    return workqueue_kevent_deadline_;
}

void CompatibilityKernel::note_workqueue_kevent_transition()
{
    workqueue_kevent_redrive_ = true;
}

void CompatibilityKernel::cancel_workqueue_kevent_wait()
{
    shared_state_->waitq.cancel(workqueue_kevent_wait_);
    workqueue_socket_watches_.clear();
    workqueue_kevent_sources_.clear();
    if (workqueue_kevent_deadline_) {
        workqueue_kevent_deadline_.reset();
        note_timer_deadline_transition();
    }
}

void CompatibilityKernel::refresh_workqueue_kevent_sources()
{
    const auto queue = files_.get<&KqueueBackend::queue>(darwin::kqueue::workqueue_descriptor);
    if (!pthread_runtime_.workqueue_open() || queue == nullptr) {
        cancel_workqueue_kevent_wait();
        return;
    }
    auto& wait = workqueue_kevent_wait_;
    if (wait.result == WaitResult::None) {
        wait.service = [](WaitNode& node) {
            static_cast<WorkqueueKeventWait&>(node).owner->note_workqueue_kevent_transition();
        };
        shared_state_->waitq.assert_wait(wait, workqueue_kevent_completions_, WaitKind::Kevent,
            { WaitKind::Kevent, reinterpret_cast<std::uintptr_t>(&wait) });
    }
    MultiplexSources sources;
    std::set<std::uint32_t> visited;
    collect_multiplex_sources(darwin::kqueue::workqueue_descriptor,
        SocketReadable, sources, visited);
    // kern_event.c: a dispatch knote remains bound to its servicing worker.
    for (const auto& registration : (*queue))
        if (!registration.enabled && registration.workqueue_servicer &&
            !registration.deferred_delete &&
            registration.filter == darwin::kqueue::filter_mach_port)
            collect_kevent_sources(registration, sources, visited);
    sources.events.push_back(workqueue_host_events_);
    std::sort(sources.events.begin(), sources.events.end(),
        [](const auto& left, const auto& right) { return left.object() < right.object(); });
    sources.events.erase(std::unique(sources.events.begin(), sources.events.end(),
        [](const auto& left, const auto& right) { return left.object() == right.object(); }),
        sources.events.end());
    if (sources.events.size() != workqueue_kevent_sources_.size() ||
        !std::equal(sources.events.begin(), sources.events.end(), workqueue_kevent_sources_.begin(),
            [](const auto& left, const auto& right) { return left.object() == right.object(); })) {
        shared_state_->waitq.unwatch(wait);
        workqueue_kevent_sources_ = std::move(sources.events);
        for (const auto& source : workqueue_kevent_sources_) {
            source.bind(shared_state_->io_events);
            shared_state_->waitq.watch(wait, { WaitKind::SocketRead, source.object() });
        }
    }
    std::vector<HostSocketWatch> watches;
    for (const auto& [fd, request] : sources.hosts) {
        const auto found = std::find_if(workqueue_socket_watches_.begin(), workqueue_socket_watches_.end(),
            [&](const auto& watch) {
                return watch.fd == fd && watch.socket == request.first &&
                    watch.events == request.second;
            });
        if (found != workqueue_socket_watches_.end())
            watches.push_back(std::move(*found));
        else
            watches.push_back({ fd, request.first, request.second,
                request.first->observe(request.second,
                    [source = workqueue_host_events_] { source.signal(); },
                    HostSocketEvents::Notification::Sampled) });
    }
    workqueue_socket_watches_ = std::move(watches);
    std::optional<std::uint64_t> deadline;
    if (!workqueue_kevent_queued_ &&
        std::all_of(workqueue_socket_watches_.begin(), workqueue_socket_watches_.end(),
            [](const auto& watch) { return watch.subscription->sampled(); })) {
        deadline = queue->next_deadline([&](std::uint32_t bucket) {
            return !workqueue_kevent_bucket_active(bucket);
        });
    }
    if (workqueue_kevent_deadline_ != deadline) {
        workqueue_kevent_deadline_ = deadline;
        note_timer_deadline_transition();
    }
}

bool CompatibilityKernel::request_workqueue_kevents(Cpu* requesting_cpu)
{
    workqueue_kevent_redrive_ = false;
    refresh_workqueue_kevent_sources();
    if (!std::all_of(workqueue_socket_watches_.begin(), workqueue_socket_watches_.end(),
            [](const auto& watch) { return watch.subscription->sampled(); }))
        return true;
    const auto result = request_workqueue_kevents_ready(requesting_cpu);
    refresh_workqueue_kevent_sources();
    return result;
}

bool CompatibilityKernel::request_workqueue_kevents_ready(Cpu* requesting_cpu)
{
    if (!pthread_runtime_.workqueue_open() ||
        !files_.has<&KqueueBackend::queue>(darwin::kqueue::workqueue_descriptor))
        return true;
    const auto& registrations = files_.require<&KqueueBackend::queue>(darwin::kqueue::workqueue_descriptor);
    std::set<std::uint32_t> observed_buckets;
    std::map<std::uint32_t, std::optional<std::int32_t>> overrides;
    WorkqueueQosProbe qos_probe;
    for (const auto& registration : registrations) {
        MachMessageQos message_qos;
        bool mach_ready = false;
        const auto registered_bucket =
            darwin::kqueue::workqueue_qos_bucket(registration.qos);
        if (shared_state_->pthread_contract.priority_encoding !=
                PthreadPriorityEncoding::QueueIndex &&
            registered_bucket != 0U &&
            registered_bucket != darwin::kqueue::event_manager_qos_flag &&
            (registration.enabled || registration.workqueue_servicer) &&
            !registration.deferred_delete &&
            registration.filter == darwin::kqueue::filter_mach_port &&
            (registration.filter_flags &
                darwin::mach_message::option_receive) != 0U) {
            mach_ready =
                ready_mach_kevent_name(registration, &message_qos).has_value();
        }
        const auto qos = workqueue_kevent_qos(
            registration, mach_ready ? message_qos : MachMessageQos { });
        if (registration.workqueue_servicer &&
            !boost_workqueue_qos(
                *registration.workqueue_servicer, qos.override_priority))
            return false;
        if (registration.enabled && mach_ready)
            overrides[qos.bucket] =
                std::max(overrides[qos.bucket], qos.override_priority);
        const auto bucket = qos.bucket;
        if (!observed_buckets.insert(bucket).second)
            continue;
        if (workqueue_kevent_bucket_active(bucket))
            continue;
        qos_probe.add_bucket(bucket);
    }
    // The bucket's current servicer also protects ready knotes it has not
    // taken yet. An override need not belong to the knote being processed.
    for (const auto& [bucket, priority] : overrides) {
        if (const auto assigned = workqueue_kevent_processors_.find(bucket);
            assigned != workqueue_kevent_processors_.end()) {
            for (const auto processor : assigned->second)
                if (!boost_workqueue_qos(processor, priority))
                    return false;
        }
    }
    if (workqueue_kevent_queued_)
        return true;
    if (qos_probe.empty())
        return true;
    const auto ready = collect_ready_kevents(0U,
        darwin::kqueue::workqueue_descriptor, 0U, 0U,
        darwin::kqueue::WireFormat::QualityOfService, false, &qos_probe);
    if (!ready)
        return false;
    if (*ready == 0U)
        return true;

    const auto qos_bucket = *qos_probe.selected_bucket();
    const bool event_manager =
        qos_bucket == darwin::kqueue::event_manager_qos_flag;
    const auto workqueue_class = class_for_kevent_qos(
        shared_state_->pthread_contract, qos_bucket);

    const DarwinWorkqueueItem request {
        .address = 0U,
        .priority = workqueue_class.priority,
        .affinity = 0U,
        .overcommit = false,
        .delivery = DarwinWorkqueueDelivery::Kevent,
        .thread_class = workqueue_class.thread_class,
        .event_manager = event_manager,
        .kevent_qos_bucket = qos_bucket,
        .kevent_qos_override = overrides[qos_bucket],
    };
    if (!pthread_runtime_.enqueue_workitem(request))
        return false;
    workqueue_kevent_queued_ = true;
    note_workqueue_kevent_transition();
    return service_bsd_workqueue(requesting_cpu);
}

bool CompatibilityKernel::prepare_workqueue_kevent_upcall(
    std::array<std::uint32_t, 16>& state,
    const DarwinWorkqueueWorker& worker,
    const DarwinWorkqueueItem& item)
{
    const KeventWireFormat wire {
        darwin::kqueue::WireFormat::QualityOfService };
    const auto list_size = upcall_event_capacity * wire.size();
    if (worker.pthread_address < worker.stack_bottom + list_size +
            upcall_data_capacity +
            upcall_stack_gap) {
        return false;
    }
    const auto list_address = worker.pthread_address - list_size;
    const auto data_address = list_address - upcall_data_capacity;
    KeventDataBuffer data_buffer { data_address, upcall_data_capacity };
    const auto events = collect_ready_kevents(worker.processor,
        darwin::kqueue::workqueue_descriptor, list_address,
        upcall_event_capacity, darwin::kqueue::WireFormat::QualityOfService,
        false, nullptr, &data_buffer, item.kevent_qos_bucket);
    if (!events)
        return false;
    state[3] = *events == 0U ? 0U : list_address;
    state[5] = *events;
    const auto stack_top = data_buffer.remaining == upcall_data_capacity
        ? list_address : data_address;
    state[13] = (stack_top - upcall_stack_gap) & ~std::uint32_t { 0x0fU };
    output_.write("[pthread] workqueue kevents pid=" +
        std::to_string(process_.pid) + " count=" +
        std::to_string(*events) + "\n");
    return true;
}

} // namespace ilemu
