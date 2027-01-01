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
#include <bit>
#include <chrono>
#include <sstream>
#include <algorithm>
#include <limits>
#include <type_traits>

namespace ilemu {
namespace {
    class KeventProbeDiagnostics {
    public:
        static bool sample(KeventProbeSampleBatch& batch)
        {
            if (!performance_counters().cpu_source_diagnostics_enabled())
                return false;
            batch.random = batch.random * 6364136223846793005ULL +
                            1442695040888963407ULL;
            return (batch.random >> 58U) == 0U;
        }
        KeventProbeDiagnostics(Output& output, KeventProbeSampleBatch& batch)
            : batch_ { batch }, output_ { output } { }
        struct Disabled {
            Disabled(Output&, KeventProbeSampleBatch&) { }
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
        KeventProbeSampleBatch& batch_;
        Output& output_;
    };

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
    if (const auto bit = workqueue_bucket_bit(bucket)) {
        if (!(workqueue_assigned_mask_ & bit))
            return nullptr;
        if (assignments.size() == 1U)
            return &assignments.begin()->second;
        // With only canonical keys, flat_map order is the order of
        // the set bits, including the unspecified class in slot zero.
        if (assignments.size() == static_cast<std::size_t>(std::popcount(workqueue_assigned_mask_))) {
            const auto offset = std::popcount(workqueue_assigned_mask_ & (bit - 1));
            return &assignments.nth(static_cast<std::size_t>(offset))->second;
        }
    }
    const auto assigned = assignments.find(bucket);
    return assigned == assignments.end() ? nullptr : &assigned->second;
}

bool CompatibilityKernel::workqueue_kevent_bucket_active(
    std::uint32_t bucket, const WorkqueueProcessors* processors, WorkqueueActivity& activity) const
{
    if (!processors)
        return false;
    if (bucket == darwin::kqueue::event_manager_qos_flag)
        return true;
    const auto bit = workqueue_bucket_bit(bucket);
    if (bit) {
        if (activity.sampled & bit)
            return (activity.active & bit) != 0;
    } else {
        for (const auto& [id, active] : activity.composite)
            if (id == bucket)
                return active;
    }
    // A blocked worker releases its concurrency slot until it becomes runnable.
    const bool active = std::ranges::any_of(*processors, [&](std::uint32_t processor) {
        const auto state =
            thread_scheduling_state_query_
                ? thread_scheduling_state_query_(process_.pid, processor)
                : std::optional<XnuThreadState> { };
        return !state || *state != XnuThreadState::Waiting;
    });
    if (bit) {
        activity.sampled |= bit;
        if (active)
            activity.active |= bit;
    } else {
        activity.composite.emplace_back(bucket, active);
    }
    return active;
}

std::optional<std::uint64_t>
CompatibilityKernel::refresh_workqueue_deadline_locked(WorkqueueActivity* activity) const
{
    std::optional<std::uint64_t> deadline;
    const auto queue = workqueue_entry_locked();
    const auto& cache = workqueue_mach_poll_cache_;
    if (pthread_runtime_.workqueue_open() && !workqueue_kevent_queued_ &&
        queue != kqueues_.end() && !queue->second.empty() &&
        !(cache && !cache->has_deadlines && cache->matches(queue->second, workqueue_observation_generation_))) {
        WorkqueueActivity local;
        auto& eligibility = activity ? *activity : local;
        for (const auto index : queue_deadline_indices_locked(queue)) {
            const auto& event = queue->second[index];
            if (!event.enabled || event.deferred_delete || (!event.timer && !poll_gate_.attached()) ||
                workqueue_kevent_bucket_active(darwin::kqueue::workqueue_qos_bucket(event.qos), eligibility))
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
    if (workqueue_mach_poll_cache_ ||
        queue == kqueues_.end() || !poll_gate_.attached())
        return false;

    std::unique_lock lock { shared_state_->mach_mutex, std::defer_lock };
    auto& queues = shared_state_->mach_queue_generation;
    MachKeventSnapshot snapshot {};
    xnu::ipc::ReceiveQueueGeneration::DependencyMask mask;
    // Assignment collects live levels and owes a second eligibility pass.
    // While the item is queued only a Mach donation can affect its workers.
    // Do not replace links owned by a cached readiness index (guard above).
    const bool donations_only = workqueue_kevent_queued_ && workqueue_kevent_deferred_redrive_ &&
        !workqueue_kevent_redrive_;
    for (const auto& registration : queue->second) {
        if (!registration.enabled && (!registration.workqueue_servicer || registration.deferred_delete))
            continue;
        if (donations_only && (registration.deferred_delete || !needs_boost_probe(registration)))
            continue;
        if (registration.deferred_delete)
            continue; // A synthetic deletion has no external producer.
        const auto name = static_cast<std::uint32_t>(registration.ident);
        if (registration.filter == filter_read || registration.filter == filter_write) {
            if (kqueues_.contains(name) || duplicated_descriptors_.contains(name))
                return false;
        } else if (registration.filter == filter_mach_port) {
            if (!lock.owns_lock()) {
                lock.lock();
                snapshot = mach_kevent_snapshot_locked();
            }
            auto object = registration.empty_mach_queue_object;
            if (!mach_kevent_observation_current_with_topology(registration, snapshot.topology)) {
                const auto entry = resolve_mach_kevent_locked(registration, snapshot);
                if (!entry && (!name || !observe_missing_mach_name_locked(registration, snapshot)))
                    return false;
                object = entry ? entry->object : registration.empty_mach_queue_object;
            }
            xnu::ipc::ReceiveQueueGeneration::add_dependency(mask, object);
        }
    }
    // The pre-poll sample must cover every dependency, including topology.
    // On a race retain the broad epoch wake. Later sends notify the slot
    // directly, even between releasing mach_mutex and publishing the gate.
    if (!mask.none() && queues.latest(mask) > pending_event_poll_mach_generation_)
        return false;
    auto& links = workqueue_mach_subscription_;
    if (!mask.none() || !links.mask.none()) {
        if (queues.subscribed(links, mask))
            return true;
        if (!lock.owns_lock())
            lock.lock();
        queues.update_subscription(links, mask);
    }
    return true;
}

void CompatibilityKernel::index_workqueue_mach_buckets_locked() const
{
    auto& heads = workqueue_mach_bucket_heads_;
    const auto count = workqueue_mach_indices_.size();
    // Small queues are cheaper to stream. Keep the link in the existing
    // index's padding and use the same scan for unusually large queues.
    if (count < 8 || count > UINT16_MAX) {
        heads.clear();
        return;
    }
    heads.assign(std::min(std::bit_ceil(count), xnu::ipc::ReceiveQueueGeneration::bucket_count), 0);
    for (std::size_t i = 0; i < count; ++i) {
        auto& port = workqueue_mach_indices_[i];
        auto& head = heads[port.bucket & (heads.size() - 1)];
        port.next = std::exchange(head, static_cast<std::uint16_t>(i + 1));
    }
}

bool CompatibilityKernel::workqueue_mach_changes_locked(
    std::uint64_t observed, std::uint64_t sampled, WorkqueueMachChanges& changes) const
{
    const auto& heads = workqueue_mach_bucket_heads_;
    if (heads.empty())
        return false;
    const auto& queues = shared_state_->mach_queue_generation;
    const auto append = [&](std::uint16_t bucket) {
        for (auto link = heads[bucket & (heads.size() - 1)]; link;) {
            const auto pos = static_cast<std::uint16_t>(link - 1);
            const auto& port = workqueue_mach_indices_[pos];
            link = port.next;
            if (port.bucket != bucket)
                continue;
            if (changes.count == changes.positions.size())
                return false;
            changes.positions[changes.count++] = pos;
        }
        return true;
    };
    // Stream the validated journal directly into the compact index.
    // Concurrent overwrite, topology edits or dirty links newer than the
    // pre-probe sample all fall back to the ordinary registration walk.
    if (sampled - observed > std::min<std::size_t>(32, workqueue_mach_indices_.size() / 2) ||
        !queues.visit_changed_buckets(observed, sampled, [&](std::uint16_t bucket) {
            return !workqueue_mach_subscription_.mask.test(bucket) || append(bucket);
        }) || queues.dirty_since(workqueue_mach_subscription_, sampled))
        return false;
    // A bucket may cover multiple knotes, including hash collisions.
    // Restore registration order before merging with the QoS ranks.
    if (changes.count > 1)
        std::sort(changes.positions.begin(), changes.positions.begin() + changes.count);
    return true;
}

bool CompatibilityKernel::workqueue_kevent_poll_required(
    std::span<const KeventRegistration> registrations,
    std::optional<std::uint64_t>& sampled_guest_time,
    std::uint64_t io_generation, bool io_changed, const IoSample* probe_start,
    std::optional<std::uint64_t> mach_start, WorkqueueActivity* activity) const
{
    WorkqueueActivity local;
    auto& eligibility = activity ? *activity : local;
    if (KeventProbeDiagnostics::sample(kevent_probe_samples_)) [[unlikely]]
        return probe_workqueue_kevents_locked<true>(registrations, sampled_guest_time,
            io_generation, io_changed, probe_start, mach_start, eligibility);
    return probe_workqueue_kevents_locked<false>(registrations, sampled_guest_time,
        io_generation, io_changed, probe_start, mach_start, eligibility);
}

template<bool Sampled>
bool CompatibilityKernel::probe_workqueue_kevents_locked(
    std::span<const KeventRegistration> registrations,
    std::optional<std::uint64_t>& sampled_guest_time,
    std::uint64_t io_generation, bool io_changed, const IoSample* probe_start,
    std::optional<std::uint64_t> mach_start, WorkqueueActivity& activity) const
{
    std::conditional_t<Sampled, KeventProbeDiagnostics, KeventProbeDiagnostics::Disabled>
        diagnostics { output_, kevent_probe_samples_ };
    auto& queues = shared_state_->mach_queue_generation;
    const auto generation = mach_start ? *mach_start : queues.snapshot();
    auto& cached = workqueue_mach_poll_cache_;
    const bool indexed = poll_gate_.attached();
    // A waiting worker releases its bucket. Use the actual eligibility
    // decision from collection, not the presence of assigned processors.
    const auto blocked = [&](std::uint32_t bucket) {
        return mach_start && workqueue_bucket_blocked(bucket);
    };
    const bool same_queue = cached && cached->matches(registrations, workqueue_observation_generation_);
    const bool mach_current = same_queue && !(mach_start && cached->busy_mach) &&
        !workqueue_mach_dirty_locked(*cached);
    // A busy edge needs a QoS pass. A rearm has already run that pass.
    if (!mach_start && same_queue && cached->busy_mach && !mach_current)
        return true;

    // Borrow the root mask under the task lock. Only a completed rebuild
    // needs to copy it into a new negative observation.
    const auto* sources = indexed && !same_queue
        ? &descriptor_sources_locked(darwin::kqueue::workqueue_descriptor) : nullptr;
    const auto interest = same_queue ? cached->interest : sources ? sources->sources : std::uint8_t { };
    const bool has_fsevents = !fsevent_descriptors_.empty();
    const bool has_read_sources = has_fsevents || !network_policy_descriptors_.empty();
    const bool direct_descriptors = same_queue ? cached->direct_descriptors :
        sources && sources->workqueue_descriptors && !sources->workqueue_indirect;
    // A cold ordinary descriptor necessarily needs a zero-capacity scan.
    // Do not build a partial Mach/QoS index only to discard it at that fd.
    if (sources && !probe_start && sources->workqueue_descriptors && !has_read_sources) {
        cached.reset();
        return true;
    }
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
        // Every ordinary fd needs collection after an I/O edge. Preserve
        // the compact index for that pass instead of probing its prefix.
        if (!probe_start && io_changed && direct_descriptors && !has_read_sources)
            return true;
        // A device write can schedule a future reply without making the
        // descriptor readable during the zero-capacity scan.
        if (probe_start && same_queue && cached->host_probe_possible &&
            (cached->scoped_generation != scoped ||
                cached->host_probe == std::chrono::steady_clock::time_point::min()))
            cached->host_probe = descriptor_host_probe_deadline_locked(
                darwin::kqueue::workqueue_descriptor, true, false);
    }
    std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
    const auto renew = [&](WorkqueueMachPollCache& observation, bool mask_changed) {
        auto& links = workqueue_mach_subscription_;
        const auto& dependencies = observation.dependencies;
        const bool no_ports = indexed && dependencies.none();
        const bool subscribe = mask_changed && !(no_ports && links.mask.none()) &&
            !queues.subscribed(links, dependencies);
        if (subscribe && !mach_lock.owns_lock())
            mach_lock.lock();
        // New links need the bucket history. Existing links already carry
        // the maximum dirty stamp, published before the global generation.
        if (subscribe) {
            const auto latest = indexed ? queues.latest(dependencies) : queues.snapshot();
            queues.update_subscription(links, dependencies, latest);
        }
        if (mach_start && !no_ports && queues.dirty_since(links, *mach_start))
            return true;
        observation.generation = generation;
        observation.object_generation = object_generation;
        observation.scoped_generation = scoped;
        // An edge during collection can be suppressed by a worker that
        // wasn't active in the request's bucket pass. Retain the source
        // index, but don't certify that older eligibility observation.
        if (mach_start || io_changed)
            observation.request_checked = mach_start.has_value() && !io_changed;
        if (observation.direct_descriptors) {
            // The stamp covers only buckets outside workqueue_blocked_buckets_.
            // A Mach servicer or an unrelated EV_CLEAR drain doesn't invalidate
            // the negative read/write levels in those eligible buckets.
            if (mach_start && !io_changed && probe_start &&
                !(interest & EventPollGate::Fsevents))
                observation.descriptors_checked_at = probe_start->local;
            else if (io_changed || probe_start)
                observation.descriptors_checked_at.reset();
        }
        return false;
    };
    // A blocked nested queue may have been ready, with no negative Mach
    // observation to subscribe to. Rebuild its links on the release pass.
    const bool recheck_nested = mach_start && same_queue && cached->indirect_descriptors;
    if (mach_current) {
        diagnostics.mach_batch();
        if (indexed && !io_changed && !recheck_nested)
            return renew(*cached, false);
    }
    // A stale queue can hide local readiness (e.g. NOTE_TRIGGER on a
    // nested kqueue) with no shared I/O edge. Request one descriptor scan.
    // The zero-capacity probe already did that scan before rearming here.
    const bool rebuild_descriptors = indexed && !same_queue && !probe_start;
    const bool has_duplicates = !duplicated_descriptors_.empty();
    const auto indirect = [&](std::uint32_t fd) {
        return (kqueues_.size() == 1U ? fd == darwin::kqueue::workqueue_descriptor : kqueues_.contains(fd)) ||
            (has_duplicates && duplicated_descriptors_.contains(fd));
    };
    std::optional<MachPollDependencies> nested_mach;
    // Separate retained readiness checks from source queries, passing the
    // registration directly through the common evaluation path.
    const auto source_generation = [&](const KeventRegistration& registration) {
        using namespace darwin::kqueue;
        if (registration.filter == filter_timer ||
            (registration.filter == filter_vnode && registration.vnode_watch))
            return std::uint64_t { 0 }; // Own generation guard or deadline.
        if (has_fsevents && (registration.filter == filter_read || registration.filter == filter_vnode) &&
            fsevent_descriptors_.contains(static_cast<std::uint32_t>(registration.ident)))
            return shared_state_->fsevents.generation();
        // NECP owns its descriptor epoch in kevent_source_state. Never
        // compare that stamp against the sum of unrelated I/O generations.
        if (registration.filter == filter_read)
            return std::uint64_t { 0 };
        // Retained descriptor levels use the same shared stamp on a poll
        // and a QoS rearm. Object buckets are checked separately above.
        return io_generation;
    };
    const auto query_source = [&](const KeventRegistration& registration, std::uint64_t stamp) {
        // Quiet Mach observations and untimed sources do not need to sample
        // the host-mapped Guest clock. Timers share the outer poll's lazy
        // sample when their readiness actually needs to be queried.
        if (registration.filter == darwin::kqueue::filter_timer) {
            const auto deadline = registration.timer ? registration.timer->deadline() : std::nullopt;
            if (!deadline)
                return true;
            if (!sampled_guest_time)
                sampled_guest_time = shared_state_->clock.now();
            return *sampled_guest_time < *deadline ||
                workqueue_kevent_bucket_active(darwin::kqueue::workqueue_qos_bucket(registration.qos), activity);
        }
        // Only FSEvents and NECP provide retained read state. Other
        // descriptors still need the generation and nested Mach checks below.
        const auto source = registration.filter == darwin::kqueue::filter_write ||
                (registration.filter == darwin::kqueue::filter_read && !has_read_sources)
            ? std::nullopt : kevent_source_state(registration, sampled_guest_time);
        if (source) {
            if (!source->ready && stamp)
                registration.inactive_source_io_generation = stamp;
            return !source->ready ||
                workqueue_kevent_bucket_active(darwin::kqueue::workqueue_qos_bucket(registration.qos), activity);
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
            if (!direct_descriptors && indirect(fd)) {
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
    // Process levels and Mach queues share the IPC lock. Never enter a
    // descriptor, timer, or scheduler query while holding it.
    MachKeventSnapshot snapshot {};
    // The end-of-probe publication checks the pre-probe generation. A
    // concurrent topology edit will invalidate the entire observation.
    const auto topology = !mach_current ? queues.topology_snapshot() : 0;
    const auto lock_mach = [&] {
        if (!mach_lock.owns_lock()) {
            mach_lock.lock();
            snapshot = mach_kevent_snapshot_locked();
        }
    };
    const auto current = [&](const KeventRegistration& registration) {
        return mach_kevent_observation_current_with_topology(
            registration, mach_lock.owns_lock() ? snapshot.topology : topology);
    };
    bool busy_mach = false;
    const auto mach_quiet = [&](const KeventRegistration& registration) {
        // A zero-capacity scan can skip a knote. Its last empty stamp
        // must still match the bound object before we advance the watermark.
        if (current(registration))
            return true;
        lock_mach();
        MachMessageQos qos;
        const bool promoted = mach_start && registration.enabled && needs_boost_probe(registration);
        if (!probe_mach_kevent_locked(registration, promoted ? &qos : nullptr, snapshot))
            return registration.empty_mach_queue_generation != 0 ||
                (indexed && observe_missing_mach_name_locked(registration, snapshot));
        // Only suppress a positive level after the request has applied QoS
        // overrides. Keep generation zero: this is never an empty observation.
        if (!mach_start)
            return false;
        // The successful probe resolved this name under the same lock.
        // For a set the dependency is the set object, even on a member hit.
        registration.empty_mach_queue_object = registration.resolved_mach_object;
        busy_mach = true;
        // A disabled dispatch knote can donate to its bound worker but
        // cannot request a worker in the message's promoted bucket.
        if (!registration.enabled)
            return true;
        // Only the promoted bucket actually excluded from collection can
        // suppress this hit. Its release redrives QoS under the task lock.
        return blocked(promoted ? workqueue_kevent_qos(registration, qos).bucket
                                : darwin::kqueue::workqueue_qos_bucket(registration.qos));
    };
    const auto evaluate = [&](const KeventRegistration& registration) {
        if (!registration.enabled && (!registration.workqueue_servicer || registration.deferred_delete))
            return true;
        // Reuse collection's eligibility decision, including for synthetic
        // deletes. A blocked level is not an empty source. Its bucket stays
        // in the request's exclusion list until a live eligibility check.
        if (registration.deferred_delete)
            return blocked(darwin::kqueue::workqueue_qos_bucket(registration.qos));
        if (registration.filter == darwin::kqueue::filter_mach_port)
            return mach_quiet(registration);
        if (blocked(darwin::kqueue::workqueue_qos_bucket(registration.qos)))
            return true;
        if (registration.filter == darwin::kqueue::filter_filesystem ||
            registration.filter == darwin::kqueue::filter_vm ||
            (registration.filter == darwin::kqueue::filter_user && !registration.user_triggered) ||
            (registration.filter == darwin::kqueue::filter_signal && registration.data <= 0))
            return true;
        if (mach_start && !io_changed && registration.enabled) {
            using namespace darwin::kqueue;
            if (registration.filter == filter_process || registration.filter == filter_vnode ||
                registration.filter == filter_timer)
                return true;
            // Collection also applied EV_CLEAR. A retained positive level
            // alone cannot overturn its negative edge comparison.
            if (direct_descriptors && (registration.filter == filter_read || registration.filter == filter_write))
                return true;
        }
        if (registration.filter == darwin::kqueue::filter_process) {
            using namespace darwin::kqueue;
            const auto epoch = shared_state_->io_generations->process.load(std::memory_order_acquire);
            if (epoch && registration.inactive_process_generation == epoch)
                return true;
            if (!(registration.filter_flags & (process_note_exec | process_note_exit))) {
                registration.inactive_process_generation = epoch;
                return true;
            }
            lock_mach();
            if (!process_kevent_source_locked(registration, epoch).ready)
                return true;
            mach_lock.unlock();
            return workqueue_kevent_bucket_active(workqueue_qos_bucket(registration.qos), activity);
        }
        if (mach_lock.owns_lock())
            mach_lock.unlock();
        if (registration.filter == darwin::kqueue::filter_vnode && inactive_vnode_locked(registration))
            return true;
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
                observation.dependencies.set(dependency.bucket);
    };
    if (same_queue) {
        // A mixed I/O and IPC wake can reuse both index lists. Only a
        // rebound name or a nested Mach dependency changes the reverse links.
        bool rebound = false;
        if (!mach_current) {
            // Rights changes can be scoped to one object. Revalidate the
            // binding of each affected knote even after collection.
            WorkqueueMachChanges changes;
            const bool sparse = indexed && !cached->busy_mach && !cached->nested_mach &&
                workqueue_mach_changes_locked(cached->generation, generation, changes);
            const auto count = sparse ? changes.count : workqueue_mach_indices_.size();
            for (std::size_t i = 0; i < count; ++i) {
                const auto& port = workqueue_mach_indices_[sparse ? changes.positions[i] : i];
                const auto& registration = registrations[port.index];
                if (!diagnostics.check(registration, [&] { return mach_quiet(registration); }))
                    return true;
                rebound |= port.object != registration.empty_mach_queue_object;
            }
        }
        if (!indexed || io_changed || cached->nested_mach || recheck_nested) {
            for (const auto index : workqueue_other_indices_)
                if (!probe(registrations[index]))
                    return true;
        }
        const bool rebuild = rebound || cached->nested_mach || nested_mach.has_value();
        if (rebuild) {
            cached->dependencies.reset();
            for (auto& port : workqueue_mach_indices_) {
                port.object = registrations[port.index].empty_mach_queue_object;
                port.bucket = static_cast<std::uint16_t>(queues.bucket(port.object));
                cached->dependencies.set(port.bucket);
            }
            index_workqueue_mach_buckets_locked();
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
    workqueue_mach_qos_indices_.clear();
    workqueue_servicer_indices_.clear();
    struct SeenBucket {
        std::uint32_t id;
        bool fixed;
    };
    // Canonical QoS buckets are single bits. The low byte is outside
    // the class/manager masks, so bit zero can represent unspecified QoS.
    static_assert(((darwin::kqueue::workqueue_qos_class_mask |
        darwin::kqueue::event_manager_qos_flag) & 1U) == 0);
    std::uint32_t seen_buckets = 0, fixed_buckets = 0;
    boost::container::small_vector<SeenBucket, 2> composite_buckets;
    const auto representative = [&](std::uint32_t bucket, bool fixed) {
        if (const auto bit = workqueue_bucket_bit(bucket)) {
            const bool first = !((fixed ? fixed_buckets : seen_buckets) & bit);
            seen_buckets |= bit;
            if (fixed)
                fixed_buckets |= bit;
            return first;
        }
        // Noncanonical guest masks still have distinct ranks.
        auto seen = std::ranges::find(composite_buckets, bucket, &SeenBucket::id);
        if (seen == composite_buckets.end()) {
            composite_buckets.push_back({ bucket, fixed });
            return true;
        }
        return fixed && !std::exchange(seen->fixed, true);
    };
    WorkqueueMachPollCache candidate;
    for (const auto& registration : registrations) {
        // A deferred deletion also suppresses Mach QoS until EV_ENABLE.
        const bool live = registration.enabled ||
            (registration.workqueue_servicer && !registration.deferred_delete);
        // Disabled notes still participate in first-seen bucket ordering,
        // but have no readiness or dependency work outside diagnostics.
        if ((Sampled || live) && !probe(registration))
            return true;
        const auto index = static_cast<std::size_t>(&registration - registrations.data());
        const auto bucket = darwin::kqueue::workqueue_qos_bucket(registration.qos);
        const bool mach = registration.filter == darwin::kqueue::filter_mach_port;
        const bool fixed = !mach || !live;
        // A message can promote the first Mach knote out of its bucket.
        // Keep the first fixed representative too, even when disabled.
        const bool live_other = registration.enabled && !mach &&
            registration.filter != darwin::kqueue::filter_filesystem &&
            registration.filter != darwin::kqueue::filter_vm &&
            !(registration.filter == darwin::kqueue::filter_user && !registration.user_triggered);
        // A disabled deferred delete becomes deliverable only on enable,
        // which invalidates these indices. Keep EV_CLEAR resets and the
        // first fixed rank even when the note itself has no level.
        const bool drain = registration.clear_delivered || (registration.enabled && registration.deferred_delete);
        const bool rank_or_drain = representative(bucket, fixed) || drain;
        if (rank_or_drain)
            workqueue_mach_qos_indices_.push_back(index);
        if (rank_or_drain || live_other)
            workqueue_qos_indices_.push_back(index);
        if (registration.workqueue_servicer)
            workqueue_servicer_indices_.push_back(index);
        // A disabled note has no level until an enable changes the
        // registration generation. Keep it in the clear/delete pass.
        candidate.has_drains |= registration.enabled && drain;
        candidate.has_deadlines |= registration.enabled && registration.timer.has_value();
        // Closing an fd can detach even a disabled knote and shift indices.
        candidate.watches_descriptors |= registration.filter == darwin::kqueue::filter_read ||
            registration.filter == darwin::kqueue::filter_write ||
            registration.filter == darwin::kqueue::filter_vnode;
        if (registration.workqueue_servicer || drain)
            candidate.reusable = false;
        if (!candidate.reusable || live_other)
            candidate.mach_only = false;
        if (!live || registration.deferred_delete)
            continue;
        if (registration.filter == darwin::kqueue::filter_mach_port) {
            const auto object = registration.empty_mach_queue_object;
            const auto hash = static_cast<std::uint16_t>(queues.bucket(object));
            candidate.dependencies.set(hash);
            workqueue_mach_indices_.push_back({ index, object, hash });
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
            // Direct object-indexed sockets and FSEvents have no host
            // timer. Aliases and cycles retain their conservative walk.
            if (sources && sources->host_probe_possible &&
                (!direct_descriptors || registration.filter == darwin::kqueue::filter_read))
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
    candidate.host_probe_possible = sources && sources->host_probe_possible;
    candidate.direct_descriptors = direct_descriptors;
    candidate.indirect_descriptors = sources && sources->workqueue_indirect;
    candidate.busy_mach = busy_mach;
    candidate.has_deadlines |= candidate.indirect_descriptors;
    add_nested(candidate);
    candidate.registrations = registrations.data();
    candidate.registration_count = registrations.size();
    candidate.interest = interest;
    if (sources)
        candidate.io_objects = sources->objects;
    candidate.local_generation = workqueue_observation_generation_;
    if (renew(candidate, true))
        return true;
    index_workqueue_mach_buckets_locked();
    cached = std::move(candidate);
    return false;
}

void CompatibilityKernel::note_workqueue_kevent_transition()
{
    workqueue_kevent_redrive_ = true;
    // Eligibility changes require a fresh bucket pass, not a new source
    // index. Servicer removal can drop disabled Mach knotes from the mask.
    // Knote and descriptor mutations invalidate the generation separately.
    auto& cache = workqueue_mach_poll_cache_;
    if (cache) {
        // A negative still describes the same eligible buckets. The next
        // request checks every previously blocked bucket live. Assignment
        // revokes the proof in prepare_workqueue_kevent_upcall().
        if (cache->busy_mach)
            cache->request_checked = false;
        cache->queued_qos_generation = 0;
    } else {
        ++workqueue_observation_generation_;
    }
    workqueue_timer_snapshot_.reset();
    note_timer_deadline_transition();
}

bool CompatibilityKernel::indexed_kevent_change_safe(const KeventValue& change)
{
    // The owner refreshes descriptor watches. A new vnode watch is the
    // exception because apply_kevent_change can consult the filesystem.
    return change.filter != darwin::kqueue::filter_vnode ||
        !(change.flags & darwin::kqueue::event_add) || (change.flags & darwin::kqueue::event_delete);
}

bool CompatibilityKernel::request_workqueue_kevents(Cpu* requesting_cpu, PollClockSample* clock)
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
    if (queue->second.empty() && poll_gate_.attached()) {
        // Socket retirement above must still run after deleting the last
        // knote. The serial publisher retires any remaining Mach links.
        workqueue_mach_poll_cache_.reset();
        workqueue_kevent_deferred_redrive_ = workqueue_kevent_queued_;
        return true;
    }
    // The queued upcall will collect live levels. With no assigned worker
    // there is nobody to boost. Legacy buckets never carry message QoS.
    if (queued_workqueue_needs_no_boost_locked()) {
        workqueue_kevent_deferred_redrive_ = true;
        return true;
    }
    const auto& registrations = queue->second;
    auto& cached = workqueue_mach_poll_cache_;
    // Sample before testing any port. Even a completed negative pass
    // may only advance to this watermark, so a racing send stays dirty.
    const auto& queues = shared_state_->mach_queue_generation;
    const auto generation = queues.snapshot();
    const bool indexed = poll_gate_.attached();
    const auto mach_start = indexed ? std::optional { generation } : std::nullopt;
    const bool same_queue = cached && cached->matches(registrations, workqueue_observation_generation_);
    const bool mach_current = same_queue && !workqueue_mach_dirty_locked(*cached);
    const bool mach_sources_empty = mach_current && !cached->busy_mach;
    WorkqueueActivity activity;
    const auto boosts_current = [&] {
        // A failed return receipt can reset donations without unbinding
        // the worker. Never replay an old message's QoS after a drain.
        for (const auto processor : workqueue_boosted_processors_)
            if (!pthread_runtime_.resource_qos_overrides(processor).workqueue_active())
                return false;
        return true;
    };
    // A negative request may have skipped levels behind running workers.
    // Only those buckets can expose a level by changing to Waiting. An
    // assignment/return invalidates the request even if its bucket survives.
    const auto eligibility_current = [&] {
        if (!cached->request_checked)
            return cached->reusable && workqueue_kevent_processors_.empty() && !cached->busy_mach;
        for (const auto bucket : workqueue_blocked_buckets_) {
            if (!workqueue_kevent_bucket_active(bucket, activity)) {
                workqueue_timer_snapshot_.reset();
                return false;
            }
        }
        return boosts_current();
    };
    // Mark expiry before deciding which descriptors to collect. A deadline
    // crossing during an otherwise quiet pass must remain due for the next poll.
    PollClockSample local_clock;
    auto& times = clock ? *clock : local_clock;
    if (same_queue && cached->host_probe != std::chrono::steady_clock::time_point::max() &&
        cached->host_probe != std::chrono::steady_clock::time_point::min()) {
        if (times.host == std::chrono::steady_clock::time_point::max())
            times.host = std::chrono::steady_clock::now();
        if (times.host >= cached->host_probe)
            cached->host_probe = std::chrono::steady_clock::time_point::min();
    }
    auto& now = times.guest;
    const auto other_sources_current = [&] {
        if (cached->host_probe == std::chrono::steady_clock::time_point::min())
            return false;
        if (cached->has_deadlines) {
            const auto deadline = workqueue_kevent_deadline(&activity);
            if (deadline) {
                if (!now)
                    now = shared_state_->clock.now();
                if (*now >= *deadline)
                    return false;
            }
        }
        return workqueue_sources_current_locked(*cached);
    };
    const auto finish_negative = [&] {
        workqueue_kevent_deferred_redrive_ = workqueue_kevent_queued_;
        // Worker transitions can invalidate only the deadline, leaving a
        // reusable source index. Restore the deadline for lane probes and
        // publication even when no source scan was necessary.
        if (indexed && !workqueue_kevent_queued_)
            static_cast<void>(workqueue_kevent_deadline(&activity));
        return true;
    };
    // A last-message drain need not publish a send epoch. Reuse only
    // "no eligible work", never a positive name, message or priority.
    if (mach_sources_empty && (cached->mach_only || (indexed && workqueue_kevent_queued_)))
        return finish_negative();
    const bool quiet = same_queue && indexed && !workqueue_kevent_queued_ &&
        (!redrive || workqueue_redrive_reusable_locked(*cached, true)) &&
        eligibility_current() && (!cached->nested_mach || mach_current) && other_sources_current();
    if ((same_queue && indexed && !redrive && workqueue_kevent_queued_ &&
            cached->queued_qos_generation &&
            !queues.dirty_since(workqueue_mach_subscription_, cached->queued_qos_generation) &&
            boosts_current()) ||
        (quiet && mach_current && !cached->has_drains))
        return finish_negative();
    if (cached) {
        cached->request_checked = false;
        cached->queued_qos_generation = 0;
    }
    auto& blocked = workqueue_blocked_buckets_;
    auto& boosted = workqueue_boosted_processors_;
    boosted.clear();
    const auto record_boost = [&](std::uint32_t processor) {
        if (indexed && (boosted.empty() || boosted.back() != processor))
            boosted.push_back(processor);
    };
    struct Bucket {
        std::uint32_t id;
        const WorkqueueProcessors* processors;
        std::optional<std::int32_t> priority;
        bool ready {};
        bool active {};
        bool check_after_batch {};
    };
    // Store one-based positions, not pointers into a growing small_vector.
    // Zero, manager and the single-bit class masks have distinct slots.
    std::array<std::uint32_t, std::numeric_limits<std::uint32_t>::digits + 1> positions {};
    const auto bucket_position = [&](std::uint32_t bucket) {
        return !bucket || std::has_single_bit(bucket)
            ? &positions[static_cast<std::size_t>(std::countr_zero(bucket))] : nullptr;
    };
    boost::container::small_vector<Bucket, 8> buckets;
    Bucket* last_bucket = nullptr;
    WorkqueueQosProbe qos_probe { workqueue_qos_buckets_, workqueue_qos_candidates_ };
    qos_probe.indexed = indexed;
    qos_probe.mach_sources_empty = mach_sources_empty;
    // The I/O watermark must precede any negative process observation above
    // the zero-capacity collection, just like mach_start covers Mach probes.
    // A queued donation pass does no collection. A Mach-only index cannot
    // introduce a descriptor dependency while the task lock is held.
    const bool compact = indexed && same_queue;
    const auto before = indexed && !workqueue_kevent_queued_ && !(same_queue && cached->mach_only)
        ? sample_io_locked() : IoSample {};
    const bool io_current = compact && !workqueue_kevent_queued_ && workqueue_io_current_locked(*cached, before);
    // A Mach edge or worker transition need not re-enter every pipe or
    // socket backend. Require the original task-local, shared and object
    // observations. Exclude previously blocked buckets and EV_CLEAR below.
    const bool descriptors_quiet = io_current &&
        cached->descriptors_checked_at == before.local &&
        cached->host_probe != std::chrono::steady_clock::time_point::min();
    const bool message_priorities = shared_state_->pthread_contract.priority_encoding !=
        PthreadPriorityEncoding::QueueIndex;
    std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
    MachKeventSnapshot snapshot {};
    const auto mach_count = compact && !mach_sources_empty ? workqueue_mach_indices_.size() : 0U;
    WorkqueueMachChanges changes;
    bool sparse = mach_count && !cached->busy_mach && !cached->nested_mach &&
        workqueue_mach_changes_locked(cached->generation, generation, changes);
    auto port_count = sparse ? changes.count : mach_count;
    // Recheck the actual pre-scan sample before omitting sources. A race
    // between the quick check and this sample must not advance their stamp.
    const bool skip_other = compact && (workqueue_kevent_queued_ || (quiet && io_current));
    const auto& qos_indices = skip_other ? workqueue_mach_qos_indices_ : workqueue_qos_indices_;
    const auto qos_count = sparse && workqueue_kevent_queued_ ? 0U :
        compact ? qos_indices.size() : registrations.size();
    const auto topology = mach_count || (indexed && !compact) ? queues.topology_snapshot() : 0U;
    const auto current = [&](const KeventRegistration& registration) {
        if (!indexed && !mach_lock.owns_lock())
            return mach_kevent_observation_current(registration);
        return mach_kevent_observation_current_with_topology(registration,
            mach_lock.owns_lock() ? snapshot.topology : topology);
    };
    bool donation_links_current = workqueue_kevent_queued_ && mach_count && !cached->nested_mach;
    bool promoted = false;
    bool all_candidates_ready = indexed;
    // Only attached NECP reads and FSEvents retain a read-source stamp.
    // Exclude FSEvents (its epoch can lag the readable level). A negative
    // NECP stamp survives unrelated socket and Mach changes. Sample after
    // the pre-scan I/O watermark so an update during this batch stays dirty.
    std::uint64_t policy_revision = 0;
    const auto inactive_read = [&](const KeventRegistration& note) {
        const auto fd = static_cast<std::uint32_t>(note.ident);
        if (!note.inactive_source_io_generation || network_policy_descriptors_.empty() ||
            !network_policy_descriptors_.contains(fd))
            return inactive_pair_read_locked(fd);
        if (!policy_revision)
            policy_revision = shared_state_->network_policy_clients->revision.load(std::memory_order_acquire);
        return note.inactive_source_io_generation == policy_revision;
    };
    const auto future_timer = [&](const KeventRegistration& note, bool& expired) {
        if (note.filter != darwin::kqueue::filter_timer || (!now && mach_lock.owns_lock()))
            return false;
        const auto deadline = note.timer ? note.timer->deadline() : std::nullopt;
        if (!deadline)
            return true;
        if (!now)
            now = shared_state_->clock.now();
        expired = *now >= *deadline;
        return !expired;
    };
    // Merge in registration order. Representatives and clear drains
    // appear in the QoS list even when their port is unchanged.
    for (std::size_t m = 0, q = 0; m < port_count || q < qos_count;) {
        const auto qos_index = !compact ? q :
            q < qos_count ? qos_indices[q] : registrations.size();
        const auto* port = m < port_count ? &workqueue_mach_indices_[sparse ? changes.positions[m] : m] : nullptr;
        const auto index = port ? std::min(qos_index, port->index) : qos_index;
        if (index == qos_index)
            ++q;
        const bool indexed_port = port && index == port->index;
        bool empty_port = false;
        if (indexed_port) {
            ++m;
            // One bucket load covers both lists. A busy subscription can
            // still certify individual negatives, including representatives
            // and bound servicers. A positive never has an empty stamp.
            const auto& note = registrations[index];
            empty_port = note.empty_mach_queue_object == port->object &&
                note.empty_mach_queue_pid == process_.pid &&
                queues.bucket_current(port->bucket, topology, note.empty_mach_queue_generation);
            if (empty_port && (workqueue_kevent_queued_ || (index != qos_index && !promoted)))
                continue;
        }
        const auto& registration = registrations[index];
        MachMessageQos message_qos;
        bool mach_ready = false;
        const auto registered_bucket =
            darwin::kqueue::workqueue_qos_bucket(registration.qos);
        // A disabled, unbound knote contributes only its bucket's rank.
        // Retain the first occurrence and any pending EV_CLEAR reset.
        if (!registration.enabled && !registration.workqueue_servicer &&
            !registration.clear_delivered && last_bucket && last_bucket->id == registered_bucket)
            continue;
        if (registration.filter == darwin::kqueue::filter_mach_port &&
            (registration.enabled || registration.workqueue_servicer) && !registration.deferred_delete) {
            const bool probe_qos = message_priorities && needs_boost_probe(registration);
            // A queued upcall selects live levels on delivery. Only
            // donation-capable sources matter to this pass's watermark.
            if (workqueue_kevent_queued_ && !probe_qos)
                continue;
            if (!indexed_port)
                empty_port = mach_sources_empty || sparse || ((indexed || probe_qos) &&
                    registration.empty_mach_queue_generation && current(registration));
            // An empty binding has no donation. Keep the first rank (a
            // prior promotion may have displaced it) and every clear edge.
            if (empty_port && !registration.clear_delivered) {
                const auto* position = bucket_position(registered_bucket);
                if (position && *position)
                    continue;
            }
            // On an indexed request also resolve ordinary Mach levels in
            // this batch. Otherwise the zero-capacity collector has to take
            // mach_mutex again just to ask whether this same port is ready.
            if (!empty_port && (probe_qos || (indexed && registration.enabled))) {
                if (!mach_lock.owns_lock()) {
                    mach_lock.lock();
                    snapshot = mach_kevent_snapshot_locked();
                }
                const auto name = probe_mach_kevent_locked(registration, probe_qos ? &message_qos : nullptr, snapshot);
                mach_ready = name.has_value();
                empty_port = registration.empty_mach_queue_generation != 0 ||
                    (indexed && !name && observe_missing_mach_name_locked(registration, snapshot));
                if (name && registration.enabled)
                    qos_probe.ports.push_back({ index, *name, message_qos });
            }
        }
        if (donation_links_current && indexed_port) {
            donation_links_current = mach_ready ? registration.resolved_mach_object == port->object
                : empty_port && registration.empty_mach_queue_object == port->object;
        }
        if (workqueue_kevent_queued_ && !mach_ready)
            continue;
        if (index != qos_index && empty_port && !promoted)
            continue;
        const auto qos = mach_ready
            ? workqueue_kevent_qos(registration, message_qos)
            : WorkqueueKeventQos { registered_bucket, std::nullopt };
        promoted |= qos.bucket != registered_bucket;
        if (sparse && promoted && !workqueue_kevent_queued_) {
            // A promoted first representative can leave its original
            // bucket without a rank. Resume at the very next port, even
            // if clean, so its first remaining occurrence wins as usual.
            m = static_cast<std::size_t>(changes.positions[m - 1]) + 1;
            port_count = mach_count;
            sparse = false;
        }
        // Workqueue donations retain their peak until worker return. An
        // absent override cannot change it or call the scheduler.
        if (registration.workqueue_servicer && qos.override_priority) {
            if (mach_lock.owns_lock())
                mach_lock.unlock();
            if (!boost_workqueue_qos(*registration.workqueue_servicer, qos.override_priority))
                return false;
            record_boost(*registration.workqueue_servicer);
        }
        if (!last_bucket || last_bucket->id != qos.bucket) {
            auto* position = bucket_position(qos.bucket);
            if (position) {
                last_bucket = *position ? &buckets[*position - 1U] : nullptr;
            } else {
                // Preserve noncanonical guest masks as distinct buckets.
                const auto found = std::ranges::find(buckets, qos.bucket, &Bucket::id);
                last_bucket = found == buckets.end() ? nullptr : &*found;
            }
            if (!last_bucket) {
                const auto* processors = workqueue_processors(qos.bucket);
                buckets.push_back({ qos.bucket, processors, std::nullopt });
                last_bucket = &buckets.back();
                if (position)
                    *position = static_cast<std::uint32_t>(buckets.size());
                // Filter assigned levels as soon as it is safe to query the
                // scheduler. A waiting worker may have released its slot.
                if (processors && !workqueue_kevent_queued_) {
                    // Use the same eligibility sample that justified
                    // omitting levels in this bucket, including on rearm.
                    if (skip_other && workqueue_bucket_blocked(qos.bucket))
                        last_bucket->active = true;
                    else if (mach_lock.owns_lock())
                        last_bucket->check_after_batch = true;
                    else
                        last_bucket->active = workqueue_kevent_bucket_active(qos.bucket, processors, activity);
                }
            }
        }
        // Preserve EV_CLEAR resets and deferred deletions. A racing send
        // after a negative observation remains covered by mach_start.
        if (indexed && !workqueue_kevent_queued_ &&
            (registration.clear_delivered || (registration.enabled && !empty_port))) {
            bool expired_timer = false;
            const bool inactive = !registration.deferred_delete && !registration.clear_delivered &&
                (((skip_other || last_bucket->active) && registration.filter != darwin::kqueue::filter_mach_port) ||
                    (descriptors_quiet && (registration.filter == darwin::kqueue::filter_read ||
                        registration.filter == darwin::kqueue::filter_write) &&
                        !workqueue_bucket_blocked(registered_bucket)) ||
                    (registration.filter == darwin::kqueue::filter_read && inactive_read(registration)) ||
                    future_timer(registration, expired_timer) ||
                    (registration.filter == darwin::kqueue::filter_user && !registration.user_triggered) ||
                    (registration.filter == darwin::kqueue::filter_signal && registration.data <= 0) ||
                    registration.filter == darwin::kqueue::filter_filesystem ||
                    registration.filter == darwin::kqueue::filter_vm ||
                    (registration.filter == darwin::kqueue::filter_vnode && inactive_vnode_locked(registration)) ||
                    (registration.filter == darwin::kqueue::filter_process && registration.inactive_process_generation &&
                        registration.inactive_process_generation == before.process));
            if (!inactive) {
                qos_probe.candidates.push_back(index);
                // These levels are final for a zero-capacity query. A
                // disabled note or an unresolved EV_CLEAR drain still
                // needs the ordinary collector in registration order.
                const bool ready = registration.enabled && (mach_ready || registration.deferred_delete || expired_timer ||
                    (!registration.clear_delivered &&
                        (registration.filter == darwin::kqueue::filter_user ||
                            registration.filter == darwin::kqueue::filter_signal)));
                all_candidates_ready &= ready;
                last_bucket->ready |= ready;
            }
        }
        if (registration.enabled && mach_ready)
            last_bucket->priority = std::max(last_bucket->priority, qos.override_priority);
    }
    if (mach_lock.owns_lock())
        mach_lock.unlock();
    // On a Mach edge defer scheduler queries until the entire batch has
    // released mach_mutex. Retain first-seen order for the readiness scan.
    // The old stamp belongs to the old blocked set. Only a completed
    // negative rearm can certify the replacement (including on errors).
    if (cached)
        cached->descriptors_checked_at.reset();
    blocked.clear();
    workqueue_blocked_mask_ = 0;
    if (!workqueue_kevent_queued_) {
        for (const auto& bucket : buckets) {
            if (bucket.active || (bucket.check_after_batch &&
                    workqueue_kevent_bucket_active(bucket.id, bucket.processors, activity))) {
                if (indexed) {
                    blocked.push_back(bucket.id);
                    workqueue_blocked_mask_ |= workqueue_bucket_bit(bucket.id);
                }
                continue;
            }
            qos_probe.add_bucket(bucket.id);
            // Record each eligible positive bucket once, preserving
            // first-seen ordering and multi-bucket redrive.
            if (all_candidates_ready && bucket.ready)
                qos_probe.record_ready(workqueue_qos_buckets_.size() - 1U);
        }
    }
    // The bucket's current servicer also protects ready knotes it has not
    // taken yet. An override need not belong to the knote being processed.
    for (const auto& bucket : buckets) {
        if (!bucket.priority || !bucket.processors)
            continue;
        for (const auto processor : *bucket.processors) {
            if (!boost_workqueue_qos(processor, bucket.priority))
                return false;
            record_boost(processor);
        }
    }
    if (workqueue_kevent_queued_) {
        // Only use the subscription if every donation-capable name still
        // refers to its indexed object. A rebound needs a live QoS pass.
        // Never advance the negative readiness watermark here.
        if (donation_links_current)
            cached->queued_qos_generation = generation;
        workqueue_kevent_deferred_redrive_ = true;
        return true;
    }
    const auto ready = qos_probe.empty() || all_candidates_ready
        ? std::optional { qos_probe.selected_bucket() ? 1U : 0U }
        : collect_ready_kevents(0U, queue, 0U, 0U, darwin::kqueue::WireFormat::QualityOfService,
              false, &qos_probe, nullptr, std::nullopt, &now);
    if (!ready)
        return false;
    if (*ready == 0U) {
        // Reuse a clean negative observation. Rearm timed devices when
        // probing consumed an edge or a producer raced the scan.
        if (indexed) {
            // Only the rearm can certify a negative. A zero-capacity
            // collection may have skipped blocked or ineligible sources.
            if (workqueue_kevent_poll_required(registrations, now,
                    before.scoped(EventPollGate::SharedIo), false, &before, mach_start, &activity)) {
                // A send during this scan leaves an existing subscription
                // dirty. Keep its indices, never its negative result: force
                // another live QoS pass even if the outer epoch caught up.
                // Missing, changed or nested sources still need a rebuild.
                if (cached && cached->matches(registrations, workqueue_observation_generation_) &&
                    !cached->nested_mach && queues.dirty_since(workqueue_mach_subscription_, *mach_start) &&
                    queues.subscribed(workqueue_mach_subscription_, cached->dependencies) &&
                    !queues.topology_changed_since(cached->generation)) {
                    cached->busy_mach = true;
                } else {
                    workqueue_mach_poll_cache_.reset();
                }
                workqueue_kevent_redrive_ = true;
                if (requesting_cpu)
                    invalidate_event_poll();
            }
        }
        return finish_negative();
    }

    workqueue_kevent_deferred_redrive_ = false;
    const auto qos_bucket = *qos_probe.selected_bucket();
    const bool event_manager =
        qos_bucket == darwin::kqueue::event_manager_qos_flag;
    const auto workqueue_class = class_for_kevent_qos(
        shared_state_->pthread_contract, qos_bucket);

    const auto* position = bucket_position(qos_bucket);
    const auto& selected = position ? buckets[*position - 1U]
        : *std::ranges::find(buckets, qos_bucket, &Bucket::id);
    const DarwinWorkqueueItem request {
        .address = 0U,
        .priority = workqueue_class.priority,
        .affinity = 0U,
        .overcommit = false,
        .delivery = DarwinWorkqueueDelivery::Kevent,
        .thread_class = workqueue_class.thread_class,
        .event_manager = event_manager,
        .kevent_qos_bucket = qos_bucket,
        .kevent_qos_override = selected.priority,
    };
    if (!pthread_runtime_.enqueue_workitem(request))
        return false;
    workqueue_kevent_queued_ = true;
    note_workqueue_kevent_transition();
    workqueue_kevent_redrive_ = qos_probe.needs_redrive();
    const bool serviced = service_bsd_workqueue(requesting_cpu);
    if (indexed && workqueue_kevent_queued_) {
        // A full worker pool can decline admission without an error. Retry
        // the existing item, and revisit other buckets after it is assigned.
        workqueue_reuse_pending_ = true;
        workqueue_kevent_deferred_redrive_ = true;
    }
    return serviced;
}

bool CompatibilityKernel::prepare_workqueue_kevent_upcall(
    std::array<std::uint32_t, 16>& state,
    const DarwinWorkqueueWorker& worker,
    const DarwinWorkqueueItem& item)
{
    // Assignment can add a processor even if copyout leaves every knote
    // unchanged. The new worker has not received the previous boosts.
    if (workqueue_mach_poll_cache_) {
        workqueue_mach_poll_cache_->request_checked = false;
        workqueue_mach_poll_cache_->queued_qos_generation = 0;
    }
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
