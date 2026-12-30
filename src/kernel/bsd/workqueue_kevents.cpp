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
#include "foundation/performance.hpp"
#include <chrono>
#include <sstream>
#include <algorithm>
#include <limits>
#include <type_traits>

namespace ilemu {
namespace {
    class KeventProbeDiagnostics {
    public:
        static bool sample()
        {
            if (!performance_counters().cpu_source_diagnostics_enabled())
                return false;
            batch_.random = batch_.random * 6364136223846793005ULL +
                            1442695040888963407ULL;
            return (batch_.random >> 58U) == 0U;
        }
        explicit KeventProbeDiagnostics(Output& output) : output_ { output } { }
        struct Disabled {
            explicit Disabled(Output&) { }
            bool check(const KeventRegistration&, auto evaluate) const { return evaluate(); }
            void mach_batch() const { }
        };
        template <typename Evaluate>
        bool check(const KeventRegistration& registration, Evaluate evaluate)
        {
            const auto index = kind(registration);
            const auto started = std::chrono::steady_clock::now();
            const auto current = evaluate();
            const auto elapsed = std::chrono::duration_cast<
                std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count();
            ++batch_.calls[index];
            batch_.misses[index] += !current;
            batch_.nanoseconds[index] += static_cast<std::uint64_t>(elapsed);
            return current;
        }
        void mach_batch() { ++batch_.mach_batches; }
        ~KeventProbeDiagnostics()
        {
            if (++batch_.samples < 8192U)
                return;
            std::ostringstream report;
            report << "[perf] kevent-probe-sample count=" << batch_.samples
                   << " mach-batches=" << batch_.mach_batches;
            constexpr std::array names { "disabled", "mach", "process", "vnode", "timer", "user", "read", "write", "other" };
            for (std::size_t i = 0; i < names.size(); ++i)
                report << ' ' << names[i] << '=' << batch_.calls[i] << '/'
                       << batch_.misses[i] << '/' << batch_.nanoseconds[i];
            output_.line(report.str());
            batch_.samples = batch_.mach_batches = 0;
            batch_.calls.fill(0);
            batch_.misses.fill(0);
            batch_.nanoseconds.fill(0);
        }
    private:
        static std::size_t kind(const KeventRegistration& registration)
        {
            using namespace darwin::kqueue;
            if (!registration.enabled && !registration.workqueue_servicer)
                return 0;
            switch (registration.filter) {
            case filter_mach_port: return 1;
            case filter_process: return 2;
            case filter_vnode: return 3;
            case filter_timer: return 4;
            case filter_user: return 5;
            case filter_read: return 6;
            case filter_write: return 7;
            default: return 8;
            }
        }
        struct Batch {
            std::uint64_t random { 1 }, samples { }, mach_batches { };
            std::array<std::uint64_t, 9> calls { }, misses { }, nanoseconds { };
        };
        static thread_local Batch batch_;
        Output& output_;
    };
    thread_local KeventProbeDiagnostics::Batch KeventProbeDiagnostics::batch_;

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

const CompatibilityKernel::WorkqueueProcessors*
CompatibilityKernel::workqueue_processors(std::uint32_t bucket) const
{
    const auto& assignments = workqueue_kevent_processors_;
    if (assignments.empty())
        return nullptr;
    const auto assigned = assignments.find(bucket);
    return assigned == assignments.end() ? nullptr : &assigned->second;
}

bool CompatibilityKernel::workqueue_kevent_bucket_active(
    std::uint32_t bucket, const WorkqueueProcessors* processors) const
{
    if (!processors)
        return false;
    if (bucket == darwin::kqueue::event_manager_qos_flag)
        return true;
    // A blocked worker releases its concurrency slot until it becomes runnable.
    return std::ranges::any_of(*processors, [&](std::uint32_t processor) {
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
    if (workqueue_timer_snapshot_ &&
        workqueue_timer_snapshot_->generation == workqueue_observation_generation_)
        return workqueue_timer_snapshot_->deadline;
    std::optional<std::uint64_t> deadline;
    const auto queue = workqueue_entry_locked();
    if (pthread_runtime_.workqueue_open() && !workqueue_kevent_queued_ &&
        queue != kqueues_.end()) {
        for (const auto index : queue_deadline_indices_locked(queue)) {
            const auto& event = queue->second[index];
            if (!event.enabled || event.deferred_delete || (!event.timer && !poll_gate_.attached()) ||
                workqueue_kevent_bucket_active(darwin::kqueue::workqueue_qos_bucket(event.qos)))
                continue;
            if (!event.timer) {
                if (!event.clear_delivered || !(event.flags & darwin::kqueue::event_clear))
                    consider_queue_deadline_locked(static_cast<std::uint32_t>(event.ident), deadline);
                continue;
            }
            const auto next = event.timer->deadline();
            if (next && (!deadline || *next < *deadline))
                deadline = next;
        }
    }
    workqueue_timer_snapshot_ =
        TimerDeadlineSnapshot { workqueue_observation_generation_, deadline };
    return deadline;
}

// A busy bucket or a non-Mach knote can prevent an all-empty observation.
// Index the sources independently of readiness. This does not certify an
// empty queue or change the bounded retry, QoS, or descriptor checks.
bool CompatibilityKernel::subscribe_workqueue_sources_locked()
{
    using namespace darwin::kqueue;
    const auto queue = workqueue_entry_locked();
    if (workqueue_mach_poll_cache_ || workqueue_kevent_redrive_ ||
        queue == kqueues_.end() || !poll_gate_.attached())
        return false;

    std::lock_guard lock { shared_state_->mach_mutex };
    auto& queues = shared_state_->mach_queue_generation;
    const auto snapshot = mach_kevent_snapshot_locked();
    xnu::ipc::ReceiveQueueGeneration::DependencyMask mask;
    for (const auto& registration : queue->second) {
        if (!registration.enabled && !registration.workqueue_servicer)
            continue;
        if (registration.deferred_delete)
            return false;
        const auto name = static_cast<std::uint32_t>(registration.ident);
        if (registration.filter == filter_read || registration.filter == filter_write) {
            if (find_descriptor(kqueues_, name) != kqueues_.end() ||
                find_descriptor(duplicated_descriptors_, name) != duplicated_descriptors_.end())
                return false;
        } else if (registration.filter == filter_mach_port) {
            const auto entry = resolve_mach_kevent_locked(registration, snapshot);
            if (!entry || !entry->object)
                return false;
            xnu::ipc::ReceiveQueueGeneration::add_dependency(mask, entry->object);
        }
    }
    // The pre-poll sample must cover every dependency, including topology.
    // On a race retain the broad epoch wake. Later sends notify the slot
    // directly, even between releasing mach_mutex and publishing the gate.
    if (queues.latest(mask) > pending_event_poll_mach_generation_)
        return false;
    auto& links = workqueue_mach_subscription_;
    if (!queues.subscribed(links, mask))
        queues.update_subscription(links, mask);
    return true;
}

bool CompatibilityKernel::workqueue_kevent_poll_required(
    std::span<const KeventRegistration> registrations,
    std::optional<std::uint64_t>& sampled_guest_time,
    std::uint64_t io_generation, bool io_changed, const IoSample* probe_start,
    std::optional<std::uint64_t> mach_start) const
{
    if (KeventProbeDiagnostics::sample()) [[unlikely]]
        return probe_workqueue_kevents_locked<true>(registrations, sampled_guest_time,
            io_generation, io_changed, probe_start, mach_start);
    return probe_workqueue_kevents_locked<false>(registrations, sampled_guest_time,
        io_generation, io_changed, probe_start, mach_start);
}

template<bool Sampled>
bool CompatibilityKernel::probe_workqueue_kevents_locked(
    std::span<const KeventRegistration> registrations,
    std::optional<std::uint64_t>& sampled_guest_time,
    std::uint64_t io_generation, bool io_changed, const IoSample* probe_start,
    std::optional<std::uint64_t> mach_start) const
{
    std::conditional_t<Sampled, KeventProbeDiagnostics, KeventProbeDiagnostics::Disabled>
        diagnostics { output_ };
    auto& queues = shared_state_->mach_queue_generation;
    const auto generation = queues.snapshot();
    auto& cached = workqueue_mach_poll_cache_;
    const bool indexed = poll_gate_.attached();
    const bool same_queue = cached && cached->matches(registrations, workqueue_observation_generation_);
    const bool mach_current = same_queue && !(mach_start && cached->busy_mach) &&
        !queues.dirty_since(workqueue_mach_subscription_, cached->generation);
    // A busy edge needs a QoS pass. A rearm has already run that pass.
    if (!mach_start && same_queue && cached->busy_mach && !mach_current)
        return true;

    // Borrow the root mask under the task lock. Only a completed rebuild
    // needs to copy it into a new negative observation.
    const auto* sources = indexed && !same_queue
        ? &descriptor_sources_locked(darwin::kqueue::workqueue_descriptor) : nullptr;
    const auto interest = same_queue ? cached->interest : sources ? sources->sources : std::uint8_t { };
    std::uint64_t scoped = 0, object_generation = 0;
    if (indexed) {
        const auto& before = probe_start ? *probe_start : previous_poll_io_;
        // A QoS rearm must cover the zero-capacity scan, even if an older
        // negative observation predates the I/O edge that triggered it.
        const bool reuse_io = same_queue && !probe_start;
        const auto prior = reuse_io ? cached->scoped_generation : before.scoped(interest) - before.local;
        if (interest & EventPollGate::SharedIo)
            scoped = scoped_io_generation_locked(interest) - local_io_event_generation_;
        io_changed = prior != scoped;
        const auto& objects = same_queue ? cached->io_objects : sources->objects;
        if (!objects.none()) {
            const auto observed = reuse_io ? cached->object_generation : before.objects;
            object_generation = shared_state_->io_object_generation->snapshot();
            if (!io_changed && object_generation != observed)
                io_changed = shared_state_->io_object_generation->latest(objects) > observed;
        }
        // A device write can schedule a future reply without making the
        // descriptor readable during the zero-capacity scan.
        if (probe_start && same_queue && (interest & EventPollGate::Io) &&
            cached->scoped_generation != scoped)
            cached->host_probe = descriptor_host_probe_deadline_locked(
                darwin::kqueue::workqueue_descriptor, true, false);
    }
    std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
    const auto renew = [&](WorkqueueMachPollCache& observation, bool mask_changed) {
        auto& links = workqueue_mach_subscription_;
        const auto& dependencies = observation.dependencies;
        const bool subscribe = mask_changed && !queues.subscribed(links, dependencies);
        if (subscribe && !mach_lock.owns_lock())
            mach_lock.lock();
        // New links need the bucket history. Existing links already carry
        // the maximum dirty stamp, published before the global generation.
        if (subscribe) {
            const auto latest = indexed ? queues.latest(dependencies) : queues.snapshot();
            queues.update_subscription(links, dependencies, latest);
        }
        if (mach_start && queues.dirty_since(links, *mach_start))
            return true;
        observation.generation = mach_start.value_or(generation);
        observation.object_generation = object_generation;
        observation.scoped_generation = scoped;
        return false;
    };
    if (mach_current) {
        diagnostics.mach_batch();
        if (indexed && !io_changed)
            return renew(*cached, false);
    }
    // A stale queue can hide local readiness (e.g. NOTE_TRIGGER on a
    // nested kqueue) with no shared I/O edge. Request one descriptor scan.
    // The zero-capacity probe already did that scan before rearming here.
    const bool rebuild_descriptors = indexed && !same_queue && !probe_start;
    const bool has_fsevents = !fsevent_descriptors_.empty();
    const bool has_read_sources = has_fsevents || !network_policy_descriptors_.empty();
    const bool has_duplicates = !duplicated_descriptors_.empty();
    std::optional<MachPollDependencies> nested_mach;
    // Separate retained readiness checks from source queries, passing the
    // registration directly through the common evaluation path.
    const auto source_generation = [&](const KeventRegistration& registration) {
        using namespace darwin::kqueue;
        if (registration.filter == filter_process || registration.filter == filter_timer ||
            (registration.filter == filter_vnode && registration.vnode_watch))
            return std::uint64_t { 0 }; // Own generation guard or deadline.
        if (has_fsevents && (registration.filter == filter_read || registration.filter == filter_vnode) &&
            fsevent_descriptors_.contains(static_cast<std::uint32_t>(registration.ident)))
            return shared_state_->fsevents.generation();
        // Retained descriptor levels use the same shared stamp on a poll
        // and a QoS rearm. Object buckets are checked separately above.
        return io_generation;
    };
    const auto query_source = [&](const KeventRegistration& registration, std::uint64_t stamp) {
        // Quiet Mach observations and untimed sources do not need to sample
        // the host-mapped Guest clock. Timers share the outer poll's lazy
        // sample when their readiness actually needs to be queried.
        if (registration.filter == darwin::kqueue::filter_timer &&
            !sampled_guest_time)
            sampled_guest_time = shared_state_->clock.now();
        // Only FSEvents and NECP provide retained read state. Other
        // descriptors still need the generation and nested Mach checks below.
        const auto source = registration.filter == darwin::kqueue::filter_write ||
                (registration.filter == darwin::kqueue::filter_read && !has_read_sources)
            ? std::nullopt : kevent_source_state(registration, sampled_guest_time);
        if (source) {
            if (!source->ready && stamp)
                registration.inactive_source_io_generation = stamp;
            return !source->ready ||
                workqueue_kevent_bucket_active(darwin::kqueue::workqueue_qos_bucket(registration.qos));
        }
        if (io_changed)
            return false;
        if (registration.filter == darwin::kqueue::filter_read ||
            registration.filter == darwin::kqueue::filter_write) {
            if (rebuild_descriptors)
                return false;
            const auto fd = static_cast<std::uint32_t>(registration.ident);
            // A nested readable queue can also be woken by a Mach message.
            // Do not publish its negative result without those reverse links.
            const bool nested = kqueues_.size() == 1U
                ? fd == darwin::kqueue::workqueue_descriptor : kqueues_.contains(fd);
            if (nested || (has_duplicates && duplicated_descriptors_.contains(fd))) {
                if (!indexed)
                    return false;
                if (!nested_mach)
                    nested_mach.emplace();
                return !kevent_mach_poll_required(fd, &*nested_mach);
            }
            return indexed || !descriptor_requires_host_poll(fd);
        }
        return true;
    };
    // Only stale Mach knotes need serialization. Never enter a descriptor,
    // timer, or QoS query with the IPC lock held.
    MachKeventSnapshot snapshot {};
    const auto current = [&](const KeventRegistration& registration) {
        return mach_lock.owns_lock()
            ? mach_kevent_observation_current_with_topology(registration, snapshot.topology)
            : mach_kevent_observation_current(registration);
    };
    // With no assigned buckets, the preceding zero-capacity collection
    // checked every enabled knote. Retain its original producer samples.
    const bool scanned_all = mach_start && workqueue_kevent_processors_.empty();
    bool busy_mach = false;
    const auto mach_quiet = [&](const KeventRegistration& registration) {
        if (scanned_all && registration.enabled && registration.empty_mach_queue_generation)
            return true;
        if (current(registration))
            return true;
        if (!mach_lock.owns_lock()) {
            mach_lock.lock();
            snapshot = mach_kevent_snapshot_locked();
        }
        MachMessageQos qos;
        if (!probe_mach_kevent_locked(registration, &qos, snapshot))
            return registration.empty_mach_queue_generation != 0;
        // Only suppress a positive level after the request has applied QoS
        // overrides. Keep generation zero: this is never an empty observation.
        if (!mach_start)
            return false;
        // The successful probe resolved this name under the same lock.
        // For a set the dependency is the set object, even on a member hit.
        registration.empty_mach_queue_object = registration.resolved_mach_object;
        mach_lock.unlock();
        if (!workqueue_kevent_bucket_active(workqueue_kevent_qos(registration, qos).bucket))
            return false;
        busy_mach = true;
        return true;
    };
    const auto evaluate = [&](const KeventRegistration& registration) {
        if (!registration.enabled && !registration.workqueue_servicer)
            return true;
        if (registration.deferred_delete)
            return false;
        if (registration.filter == darwin::kqueue::filter_mach_port)
            return mach_quiet(registration);
        if ((registration.filter == darwin::kqueue::filter_user && !registration.user_triggered) ||
            (registration.filter == darwin::kqueue::filter_signal && registration.data <= 0))
            return true;
        if (scanned_all && !io_changed && registration.enabled &&
            (registration.filter == darwin::kqueue::filter_process ||
                registration.filter == darwin::kqueue::filter_vnode ||
                registration.filter == darwin::kqueue::filter_timer))
            return true;
        if (mach_lock.owns_lock())
            mach_lock.unlock();
        const auto stamp = source_generation(registration);
        if (stamp && registration.inactive_source_io_generation == stamp &&
            !(rebuild_descriptors && (registration.filter == darwin::kqueue::filter_read ||
                registration.filter == darwin::kqueue::filter_write)))
            return true;
        return query_source(registration, stamp);
    };
    const auto probe = [&](const KeventRegistration& registration) {
        return diagnostics.check(registration, [&] {
            return evaluate(registration);
        });
    };
    const auto add_nested = [&](WorkqueueMachPollCache& observation) {
        observation.nested_mach = nested_mach && !nested_mach->empty();
        if (observation.nested_mach)
            for (const auto& dependency : *nested_mach)
                xnu::ipc::ReceiveQueueGeneration::add_dependency(observation.dependencies, dependency.object);
    };
    if (same_queue) {
        // A mixed I/O and IPC wake can reuse both index lists. Only a
        // rebound name or a nested Mach dependency changes the reverse links.
        bool rebound = false;
        if (!mach_current) {
            for (const auto& [index, object] : workqueue_mach_indices_) {
                const auto& registration = registrations[index];
                if (!diagnostics.check(registration, [&] { return mach_quiet(registration); }))
                    return true;
                rebound |= object != registration.empty_mach_queue_object;
            }
        }
        if (!indexed || io_changed || cached->nested_mach) {
            for (const auto index : workqueue_other_indices_)
                if (!probe(registrations[index]))
                    return true;
        }
        const bool rebuild = rebound || cached->nested_mach || nested_mach.has_value();
        if (rebuild) {
            cached->dependencies.reset();
            for (auto& [index, object] : workqueue_mach_indices_) {
                object = registrations[index].empty_mach_queue_object;
                xnu::ipc::ReceiveQueueGeneration::add_dependency(cached->dependencies, object);
            }
            add_nested(*cached);
        }
        if (renew(*cached, rebuild))
            return true;
        if (!mach_current)
            cached->busy_mach = busy_mach;
        return false;
    }

    // The old indices belong to a different registration set. Build their
    // replacement during the probe and publish only a complete observation.
    cached.reset();
    workqueue_mach_indices_.clear();
    workqueue_other_indices_.clear();
    workqueue_qos_indices_.clear();
    boost::container::small_vector<std::uint32_t, 8> seen_buckets;
    WorkqueueMachPollCache candidate;
    for (const auto& registration : registrations) {
        if (!probe(registration))
            return true;
        const auto index = static_cast<std::size_t>(&registration - registrations.data());
        const auto bucket = darwin::kqueue::workqueue_qos_bucket(registration.qos);
        const bool first = std::ranges::find(seen_buckets, bucket) == seen_buckets.end();
        if (first)
            seen_buckets.push_back(bucket);
        // Even a disabled knote establishes its bucket's first-seen order.
        // Servicers and EV_CLEAR drains always go through the live pass.
        if (first || registration.workqueue_servicer || registration.clear_delivered ||
            (registration.enabled && registration.filter != darwin::kqueue::filter_mach_port))
            workqueue_qos_indices_.push_back(index);
        if (registration.workqueue_servicer || registration.clear_delivered || registration.deferred_delete)
            candidate.reusable = false;
        if (!candidate.reusable || (registration.enabled &&
                registration.filter != darwin::kqueue::filter_mach_port &&
                !(registration.filter == darwin::kqueue::filter_user && !registration.user_triggered)))
            candidate.mach_only = false;
        if (!registration.enabled && !registration.workqueue_servicer)
            continue;
        if (registration.filter == darwin::kqueue::filter_mach_port) {
            xnu::ipc::ReceiveQueueGeneration::add_dependency(
                candidate.dependencies, registration.empty_mach_queue_object);
            workqueue_mach_indices_.push_back({ index, registration.empty_mach_queue_object });
            continue;
        }
        // Only sources that can change without a knote mutation need another
        // poll. Changes, including NOTE_TRIGGER/EV_ENABLE, invalidate this
        // index in apply_kevent_change; delivery does likewise. Keep ready
        // user sources for bucket-release checks.
        switch (registration.filter) {
        case darwin::kqueue::filter_user:
            if (!registration.user_triggered)
                continue;
            break;
        case darwin::kqueue::filter_read:
        case darwin::kqueue::filter_write: {
            const auto fd = static_cast<std::uint32_t>(registration.ident);
            if (indexed)
                candidate.host_probe = std::min(candidate.host_probe,
                    descriptor_host_probe_deadline_locked(fd,
                        registration.filter == darwin::kqueue::filter_read,
                        registration.filter == darwin::kqueue::filter_write));
            break;
        }
        case darwin::kqueue::filter_process:
        case darwin::kqueue::filter_vnode:
        case darwin::kqueue::filter_timer:
            break;
        default:
            // kevent_source_state has no asynchronous source for these
            // filters. Deferred deletes failed the readiness probe above.
            continue;
        }
        workqueue_other_indices_.push_back(index);
    }
    candidate.busy_mach = busy_mach;
    add_nested(candidate);
    candidate.registrations = registrations.data();
    candidate.registration_count = registrations.size();
    candidate.interest = interest;
    if (sources)
        candidate.io_objects = sources->objects;
    candidate.local_generation = workqueue_observation_generation_;
    if (renew(candidate, true))
        return true;
    cached = std::move(candidate);
    return false;
}

void CompatibilityKernel::note_workqueue_kevent_transition()
{
    workqueue_kevent_redrive_ = true;
    // Eligibility changes require a fresh bucket pass, not a new source
    // index. Servicer removal can drop disabled Mach knotes from the mask.
    // Knote and descriptor mutations invalidate the generation separately.
    const auto& cache = workqueue_mach_poll_cache_;
    if (!cache || !cache->reusable)
        ++workqueue_observation_generation_;
    workqueue_timer_snapshot_.reset();
    note_timer_deadline_transition();
}

bool CompatibilityKernel::request_workqueue_kevents(Cpu* requesting_cpu)
{
    const bool redrive = std::exchange(workqueue_kevent_redrive_, false);
    const auto stamp = std::pair { socket_watch_generation(), host_sockets_generation_ };
    if (stamp != workqueue_socket_watch_stamp_) {
        auto& requests = workqueue_socket_requests_;
        requests.clear();
        // Nested queues and duplicates cannot resolve a host socket when the
        // process owns none. Still refresh watches below to remove stale ones.
        if (!host_sockets_.empty()) {
            auto& visited = workqueue_visited_;
            visited.clear();
            collect_host_socket_requests(darwin::kqueue::workqueue_descriptor,
                SocketReadable, requests, visited);
        }
        if (!requests.empty() || !host_socket_watches_.empty())
            update_host_socket_watches(std::numeric_limits<std::size_t>::max(), requests);
        requests.clear(); // Retain capacity without keeping sockets alive.
        workqueue_socket_watch_stamp_ = stamp;
    }
    if (!pthread_runtime_.workqueue_open())
        return true;
    const auto queue = workqueue_entry_locked();
    if (queue == kqueues_.end())
        return true;
    // The queued upcall will collect live levels. With no assigned worker
    // there is nobody to boost. Legacy buckets never carry message QoS.
    if (workqueue_kevent_queued_ && (workqueue_kevent_processors_.empty() ||
            shared_state_->pthread_contract.priority_encoding == PthreadPriorityEncoding::QueueIndex)) {
        workqueue_kevent_deferred_redrive_ = true;
        return true;
    }
    const auto& registrations = queue->second;
    const auto& cached = workqueue_mach_poll_cache_;
    // Reuse the poll's all-empty Mach observation, without advancing its
    // generation: an enqueue racing this request must still redrive the next
    // poll. JIT subscriptions survive arbitrary unrelated journal traffic.
    const auto generation = shared_state_->mach_queue_generation_snapshot();
    const bool indexed = poll_gate_.attached();
    const auto mach_start = indexed ? std::optional { generation } : std::nullopt;
    const bool mach_sources_empty = cached && !cached->busy_mach &&
        cached->matches(registrations, workqueue_observation_generation_) &&
        (indexed
            ? !shared_state_->mach_queue_generation.dirty_since(
                  workqueue_mach_subscription_, cached->generation)
            : !shared_state_->mach_queue_generation.changed_since(
                  cached->generation, cached->dependencies, workqueue_mach_indices_.size()));
    // A completed negative probe also covers mixed queues until a producer,
    // timer, host probe or worker transition can make a knote eligible.
    // Busy buckets and servicers still need their live QoS pass.
    const auto other_sources_empty = [&] {
        if (redrive || !cached->reusable || workqueue_kevent_queued_ || !workqueue_kevent_processors_.empty())
            return false;
        if (cached->host_probe != std::chrono::steady_clock::time_point::max() &&
            std::chrono::steady_clock::now() >= cached->host_probe)
            return false;
        if (const auto deadline = workqueue_kevent_deadline(); deadline && shared_state_->clock.now() >= *deadline)
            return false;
        return cached->scoped_generation == scoped_io_generation_locked(cached->interest) - local_io_event_generation_ &&
            shared_state_->io_object_generation->latest(cached->io_objects) <= cached->object_generation;
    };
    // A queued request needs only live Mach overrides. Descriptor and
    // timer levels will be collected by the upcall and deferred redrive.
    if (mach_sources_empty && (cached->mach_only ||
            (indexed && (workqueue_kevent_queued_ || other_sources_empty())))) {
        workqueue_kevent_deferred_redrive_ = workqueue_kevent_queued_;
        return true;
    }
    struct Bucket {
        std::uint32_t id;
        const WorkqueueProcessors* processors;
        std::optional<std::int32_t> priority;
        bool ready {};
    };
    // Preserve first-seen order and support noncanonical guest QoS masks.
    boost::container::small_vector<Bucket, 8> buckets;
    Bucket* last_bucket = nullptr;
    WorkqueueQosProbe qos_probe { workqueue_qos_buckets_, workqueue_qos_candidates_ };
    qos_probe.indexed = indexed;
    qos_probe.mach_sources_empty = mach_sources_empty;
    // The I/O watermark must precede any negative process observation above
    // the zero-capacity collection, just like mach_start covers Mach probes.
    const auto before = indexed ? sample_io_locked() : IoSample {};
    const bool message_priorities = shared_state_->pthread_contract.priority_encoding !=
        PthreadPriorityEncoding::QueueIndex;
    std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
    MachKeventSnapshot snapshot {};
    const auto current = [&](const KeventRegistration& registration) {
        return mach_lock.owns_lock()
            ? mach_kevent_observation_current_with_topology(registration, snapshot.topology)
            : mach_kevent_observation_current(registration);
    };
    const bool compact = indexed && mach_sources_empty;
    const auto count = compact ? workqueue_qos_indices_.size() : registrations.size();
    for (std::size_t i = 0; i < count; ++i) {
        const auto index = compact ? workqueue_qos_indices_[i] : i;
        const auto& registration = registrations[index];
        MachMessageQos message_qos;
        bool mach_ready = false;
        const auto registered_bucket =
            darwin::kqueue::workqueue_qos_bucket(registration.qos);
        bool empty_port = false;
        if (registration.filter == darwin::kqueue::filter_mach_port &&
            (registration.enabled || registration.workqueue_servicer) && !registration.deferred_delete) {
            const bool probe_qos = message_priorities && registered_bucket != 0U &&
                registered_bucket != darwin::kqueue::event_manager_qos_flag &&
                (registration.filter_flags & darwin::mach_message::option_receive) != 0U;
            empty_port = mach_sources_empty || ((indexed || probe_qos) &&
                registration.empty_mach_queue_generation && current(registration));
            if (!empty_port && probe_qos) {
                if (!mach_lock.owns_lock()) {
                    mach_lock.lock();
                    snapshot = mach_kevent_snapshot_locked();
                }
                const auto name = probe_mach_kevent_locked(registration, &message_qos, snapshot);
                mach_ready = name.has_value();
                empty_port = registration.empty_mach_queue_generation != 0;
                if (name && registration.enabled)
                    qos_probe.ports.push_back({ index, *name, message_qos });
            }
        }
        const auto qos = mach_ready
            ? workqueue_kevent_qos(registration, message_qos)
            : WorkqueueKeventQos { registered_bucket, std::nullopt };
        if (registration.workqueue_servicer && mach_lock.owns_lock())
            mach_lock.unlock();
        if (registration.workqueue_servicer &&
            !boost_workqueue_qos(
                *registration.workqueue_servicer, qos.override_priority))
            return false;
        if (!last_bucket || last_bucket->id != qos.bucket) {
            const auto it = buckets.size() > 1U ? std::find_if(buckets.begin(), buckets.end(),
                [&](const Bucket& item) { return item.id == qos.bucket; }) : buckets.end();
            if (it != buckets.end()) {
                last_bucket = &*it;
            } else {
                const auto* processors = workqueue_processors(qos.bucket);
                if (processors && mach_lock.owns_lock())
                    mach_lock.unlock();
                buckets.push_back({ qos.bucket, processors, std::nullopt });
                last_bucket = &buckets.back();
                if (!workqueue_kevent_bucket_active(qos.bucket, processors))
                    qos_probe.add_bucket(qos.bucket);
            }
        }
        // Preserve EV_CLEAR resets and deferred deletions. A racing send
        // after a negative observation remains covered by mach_start.
        if (indexed && (registration.clear_delivered || (registration.enabled && !empty_port))) {
            const bool inactive = !registration.deferred_delete && !registration.clear_delivered &&
                ((registration.filter == darwin::kqueue::filter_user && !registration.user_triggered) ||
                    (registration.filter == darwin::kqueue::filter_signal && registration.data <= 0) ||
                    (registration.filter == darwin::kqueue::filter_process && registration.inactive_process_generation &&
                        registration.inactive_process_generation == before.process));
            if (!inactive)
                qos_probe.candidates.push_back(index);
        }
        if (registration.enabled && mach_ready) {
            last_bucket->ready = true;
            last_bucket->priority = std::max(last_bucket->priority, qos.override_priority);
        }
    }
    if (mach_lock.owns_lock())
        mach_lock.unlock();
    // The bucket's current servicer also protects ready knotes it has not
    // taken yet. An override need not belong to the knote being processed.
    for (const auto& bucket : buckets) {
        if (!bucket.ready || !bucket.processors)
            continue;
        for (const auto processor : *bucket.processors)
            if (!boost_workqueue_qos(processor, bucket.priority))
                return false;
    }
    if (workqueue_kevent_queued_) {
        workqueue_kevent_deferred_redrive_ = true;
        return true;
    }
    std::optional<std::uint64_t> now;
    const bool no_candidates = qos_probe.empty() || (indexed && qos_probe.candidates.empty());
    const auto ready = no_candidates ? std::optional { 0U } : collect_ready_kevents(0U,
        queue, 0U, 0U,
        darwin::kqueue::WireFormat::QualityOfService, false, &qos_probe, nullptr, std::nullopt, &now);
    if (!ready)
        return false;
    workqueue_kevent_deferred_redrive_ = false;
    if (*ready == 0U) {
        // Reuse a clean negative observation. Rearm timed devices when
        // probing consumed an edge or a producer raced the scan.
        if (indexed) {
            // Collection retires the cache on an actual EV_CLEAR reset.
            // A Mach edge alone leaves the indices and subscription intact.
            if (workqueue_kevent_poll_required(registrations, now,
                    before.scoped(EventPollGate::SharedIo), false, &before, mach_start)) {
                // Missing knote observations retain their sources and a
                // bounded probe in the outer gate. A rebuild is not a new
                // registration mutation and must not redirty every pass.
                workqueue_mach_poll_cache_.reset();
                if (requesting_cpu)
                    invalidate_event_poll();
            }
        }
        return true;
    }

    const auto qos_bucket = *qos_probe.selected_bucket();
    const bool event_manager =
        qos_bucket == darwin::kqueue::event_manager_qos_flag;
    const auto workqueue_class = class_for_kevent_qos(
        shared_state_->pthread_contract, qos_bucket);

    const auto selected = std::find_if(buckets.begin(), buckets.end(),
        [&](const Bucket& item) { return item.id == qos_bucket; });
    const DarwinWorkqueueItem request {
        .address = 0U,
        .priority = workqueue_class.priority,
        .affinity = 0U,
        .overcommit = false,
        .delivery = DarwinWorkqueueDelivery::Kevent,
        .thread_class = workqueue_class.thread_class,
        .event_manager = event_manager,
        .kevent_qos_bucket = qos_bucket,
        .kevent_qos_override = selected->priority,
    };
    if (!pthread_runtime_.enqueue_workitem(request))
        return false;
    workqueue_kevent_queued_ = true;
    note_workqueue_kevent_transition();
    workqueue_kevent_redrive_ = qos_probe.needs_redrive();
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
    const auto list_address = static_cast<std::uint32_t>(worker.pthread_address - list_size);
    const auto data_address = list_address - upcall_data_capacity;
    KeventDataBuffer data_buffer { data_address, upcall_data_capacity };
    const auto events = collect_ready_kevents(worker.processor,
        workqueue_entry_locked(), list_address,
        upcall_event_capacity, darwin::kqueue::WireFormat::QualityOfService,
        false, nullptr, &data_buffer, item.kevent_qos_bucket);
    if (!events)
        return false;
    state[3] = *events == 0U ? 0U : list_address;
    state[5] = *events;
    const auto stack_top = data_buffer.remaining == upcall_data_capacity
        ? list_address : data_address;
    state[13] = (stack_top - upcall_stack_gap) & ~std::uint32_t { 0x0fU };
    if (output_.enabled("[pthread] workqueue kevents "))
        output_.write("[pthread] workqueue kevents pid=" +
            std::to_string(process_.pid) + " count=" +
            std::to_string(*events) + "\n");
    return true;
}

} // namespace ilemu
