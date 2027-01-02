// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/arm64_wait_sources.hpp"

#include "arm64_network_socket.hpp"
#include "arm64_wait_compaction.hpp"
#include "bsd/filesystem/fsevents.hpp"
#include "bsd/pthread_priority.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/kevent_notifications.hpp"
#include "kernel/kevent_wire.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/support.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <ranges>
#include <set>
#include <span>
#include <unordered_map>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ilemu {

struct Arm64DarwinKernel::KqueueProbe {
    std::uint64_t mach_generation;
    bool timers_clean, reuse;
    static constexpr std::size_t capacity = 16;
    std::array<std::size_t, capacity> changed {};
    std::size_t changed_count {};
    bool rescan_timer {};

    void include(std::size_t index)
    {
        // Preserve registration order even for reversed or repeated changes.
        const auto end = changed.begin() + static_cast<std::ptrdiff_t>(changed_count);
        if (!changed_count || changed[changed_count - 1] < index) {
            changed[changed_count++] = index;
            return;
        }
        const auto pos = std::lower_bound(changed.begin(), end, index);
        if (pos != end && *pos == index)
            return;
        std::move_backward(pos, end, end + 1);
        *pos = index;
        ++changed_count;
    }
};

struct Arm64DarwinKernel::Kqueue {
    struct Activation {
        std::uint64_t source_generation;
        std::int64_t data;
        std::uint32_t filter_flags;
        std::uint16_t flags;
        bool operator==(const Activation&) const = default;
    };

    struct Registration : KeventRegistration {
        std::shared_ptr<KeventNotifications::Signal> signal;
        std::shared_ptr<KeventNotifications::Filesystem> filesystem;
        std::shared_ptr<KeventNotifications::VmPressure> vm_pressure;
        std::uint64_t process_fork_generation { };
        std::uint32_t mach_receive_object { };
        std::shared_ptr<Kqueue> watched_queue;
        std::optional<Activation> activation;
        std::uint64_t clean_process_generation {};
        std::uint64_t clean_vnode_generation {};
        std::uint64_t empty_mach_global_generation {};
        bool socket_hint {};
        std::uint32_t empty_socket_pid {};
        std::uint64_t empty_socket_generation {};
        const NetworkSocket* empty_socket {};
    };
    struct NegativeScan {
        using Generation = xnu::ipc::ReceiveQueueGeneration;
        bool valid {};
        bool has_cacheable_notes {};
        bool tracks_mach {};
        bool tracks_notifications {};
        bool tracks_vnode {};
        std::uint64_t file_generation {};
        bool tracks_guest_io {};
        std::uint32_t pid {};
        std::uint64_t mach_generation {};
        std::uint64_t notification_generation {};
        std::uint64_t guest_io_generation {};
        Generation::DependencyMask mach_dependencies;
        std::optional<std::uint64_t> timer_deadline;
        std::optional<std::size_t> sole_timer;
        std::uint64_t timer_tick {};
        std::uint32_t timer_frequency {};
        std::vector<std::size_t> dynamic_notes;

        // Sorted (bucket, registration) pairs keep collisions contiguous.
        std::vector<std::pair<std::size_t, std::size_t>> mach_bucket_notes;
        bool mach_bucket_index_valid {};

        void drop_index()
        {
            mach_bucket_notes.clear();
            mach_bucket_index_valid = false;
        }

        bool timers_current(std::uint32_t task, std::uint64_t now, std::uint32_t frequency) const
        {
            return valid && pid == task &&
                (!timer_deadline || (timer_frequency == frequency && now < timer_tick));
        }

        bool other_sources_current(const KernelSharedState& shared) const
        {
            if ((tracks_vnode && file_generation !=
                    shared.guest_file_generation_registry->mutation_generation()) ||
                (tracks_guest_io && guest_io_generation !=
                    shared.guest_io_event_generation_snapshot()) ||
                (tracks_notifications && (!shared.kevent_notifications ||
                    notification_generation != shared.kevent_notifications->generation())))
                return false;
            return true;
        }

        // Kqueues are task-local. Only unchanged atomic stamps can prove an
        // immediate poll empty outside mach_mutex. Notifications and the
        // Mach change journal still require the locked probe.
        bool empty_poll(const KernelSharedState& shared, std::uint32_t task,
            std::uint64_t now, std::uint32_t frequency) const
        {
            return timers_current(task, now, frequency) && dynamic_notes.empty() &&
                !tracks_notifications && other_sources_current(shared) &&
                (!tracks_mach || mach_generation == shared.mach_queue_generation_snapshot());
        }

        bool sources_current(const KernelSharedState& shared, std::uint64_t global_mach_gen)
        {
            if (!other_sources_current(shared))
                return false;
            if (tracks_mach && mach_generation != global_mach_gen) {
                // A long gap between probes need not force a full knote
                // walk. Per-bucket stamps include topology invalidations
                // and survive journal wrap. The IPC lock pins this snapshot.
                const auto& queues = shared.mach_queue_generation;
                if (global_mach_gen < mach_generation ||
                    (global_mach_gen - mach_generation > 32
                        ? queues.latest(mach_dependencies) > mach_generation
                        : queues.changed_since(mach_generation, mach_dependencies, 32)))
                    return false;
                mach_generation = global_mach_gen;
            }
            return true;
        }

        void begin(const KernelSharedState& shared, std::uint32_t task,
            std::uint64_t global_mach_gen, bool keep_timers = false)
        {
            valid = false;
            drop_index();
            mach_bucket_index_valid = true;
            tracks_mach = false;
            tracks_notifications = false;
            tracks_vnode = false;
            file_generation = shared.guest_file_generation_registry->mutation_generation();
            tracks_guest_io = false;
            pid = task;
            mach_generation = global_mach_gen;
            guest_io_generation = shared.guest_io_event_generation_snapshot();
            notification_generation = shared.kevent_notifications
                ? shared.kevent_notifications->generation() : 0;
            mach_dependencies.reset();
            if (!keep_timers) {
                timer_deadline.reset();
                sole_timer.reset();
            }
            dynamic_notes.clear();
        }
    };
    NegativeScan negative;
    bool may_have_timers {};
    bool may_watch_queues {};
    bool may_watch_descriptors {};
    bool may_watch_specific_descriptors {};
    std::vector<Registration> registrations;
    struct Key {
        std::uint64_t ident;
        std::int16_t filter;
        std::optional<std::uint64_t> user_data {};
        bool operator==(const Key&) const = default;
    };
    Key key(const auto& event) const
    {
        // Only kevent_qos interprets EV_UDATA_SPECIFIC here. The same
        // flag bit has a different meaning on the legacy interface.
        if (wire_format == darwin::kqueue::WireFormat::QualityOfService &&
            (event.flags & darwin::kqueue::event_udata_specific))
            return { event.ident, event.filter, event.user_data };
        return { event.ident, event.filter };
    }
    struct Hash {
        std::size_t operator()(Key key) const noexcept
        {
            return std::hash<std::uint64_t> {}(key.ident ^ std::rotl(key.user_data.value_or(0), 17) ^
                (std::uint64_t { static_cast<std::uint16_t>(key.filter) } << 48));
        }
    };
    std::unordered_map<Key, std::size_t, Hash> indices;

    void reindex(std::size_t start = 0)
    try {
        // Appending preserves all existing registration offsets, including
        // the Mach bucket index. Erasers invalidate it at the mutation.
        if (!start || registrations.size() <= 16)
            indices.clear();
        if (registrations.size() <= 16)
            return;
        if (indices.empty())
            start = 0;
        for (auto i = start; i < registrations.size(); ++i)
            indices[key(registrations[i])] = i;
    } catch (const std::bad_alloc&) {
        // The registration change has already committed. Fall back to linear search.
        indices.clear();
    }

    auto erase_registration(std::vector<Registration>::iterator note)
    {
        negative.drop_index();
        const auto removed = key(*note);
        const auto next = registrations.erase(note);
        if (registrations.size() <= 16) {
            indices.clear();
        } else if (!indices.empty()) {
            indices.erase(removed);
            // Every remaining key already has a slot. Update only shifted
            // registrations, without allocating even on the one-shot path.
            for (auto it = next; it != registrations.end(); ++it)
                indices.at(key(*it)) =
                    static_cast<std::size_t>(it - registrations.begin());
        }
        return next;
    }

    // A hint only. Erasure can shift indices, so verify the key on every hit.
    std::size_t last_change {};
    std::optional<darwin::kqueue::WireFormat> wire_format;
    std::uint32_t level { };
    std::uint64_t activation_generation { };

    // Check source stamps once per queue, including nested peek scans.
    // Only a fully reusable scan with no dynamic notes proves emptiness.
    std::optional<KqueueProbe> probe(const KernelSharedState& shared, std::uint32_t task,
        std::uint64_t now, std::uint32_t frequency)
    {
        if (registrations.empty()) {
            // Only a changelist can make this queue readable. Publish an
            // empty dependency set for blocked waits as well as peekers.
            if (!negative.valid || negative.pid != task) {
                negative.begin(shared, task, 0);
                negative.valid = true;
            }
            return std::nullopt;
        }
        const auto mach = shared.mach_queue_generation_snapshot();
        const bool timers = negative.timers_current(task, now, frequency);
        // A single dispatch timer often shares a queue with many idle Mach
        // rights. Recompute the minimum from that timer and still poll all
        // dynamic sources in registration order.
        if (!timers && negative.valid && negative.pid == task && negative.timer_deadline &&
            negative.sole_timer && negative.dynamic_notes.size() < KqueueProbe::capacity &&
            negative.sources_current(shared, mach)) {
            KqueueProbe probe { mach, false, false };
            probe.rescan_timer = true;
            probe.include(*negative.sole_timer);
            for (const auto index : negative.dynamic_notes)
                probe.include(index);
            return probe;
        }
        if (timers && negative.tracks_mach && negative.mach_bucket_index_valid &&
            negative.mach_generation != mach) {
            if (!negative.other_sources_current(shared))
                return KqueueProbe { mach, true, false };
            KqueueProbe probe { mach, true, false };
            const auto& notes = negative.mach_bucket_notes;
            const auto& queues = shared.mach_queue_generation;
            if (notes.size() == 1) {
                // One receive right or port set needs just one bucket stamp
                // plus topology, regardless of unrelated IPC or journal wrap.
                if (mach < negative.mach_generation ||
                    queues.latest(negative.mach_dependencies) > negative.mach_generation)
                    probe.include(notes.front().second);
            } else {
                std::array<std::uint16_t, 256> buckets;
                std::size_t count;
                if (!queues.collect_changed_buckets_since(negative.mach_generation, buckets, count)) {
                    if (mach < negative.mach_generation ||
                        queues.latest(negative.mach_dependencies) > negative.mach_generation)
                        return KqueueProbe { mach, true, false };
                    count = 0;
                }
                for (std::size_t i = 0; i < count; ++i) {
                    const auto bucket = buckets[i];
                    if (!negative.mach_dependencies.test(bucket))
                        continue;
                    auto it = std::lower_bound(notes.begin(), notes.end(), bucket,
                        [](auto entry, auto key) { return entry.first < key; });
                    for (; it != notes.end() && it->first == bucket; ++it) {
                        if (probe.changed_count == KqueueProbe::capacity)
                            return KqueueProbe { mach, true, false };
                        probe.include(it->second);
                    }
                }
            }
            if (probe.changed_count) {
                // Host descriptors, nested peeks and previously ready levels
                // must still run, in registration order, on a sparse scan.
                if (negative.dynamic_notes.size() > KqueueProbe::capacity - probe.changed_count)
                    return KqueueProbe { mach, true, false };
                for (const auto index : negative.dynamic_notes)
                    probe.include(index);
                return probe;
            }
            negative.mach_generation = mach;
            if (negative.dynamic_notes.empty())
                return std::nullopt;
            return KqueueProbe { mach, true, true };
        }
        const bool reuse = timers && negative.sources_current(shared, mach);
        if (reuse && negative.dynamic_notes.empty())
            return std::nullopt;
        return KqueueProbe { mach, timers, reuse };
    }

    bool can_watch(const Kqueue& child) const
    {
        // Darwin's ceiling is retained even after an edge is removed.
        if (this == &child || (level != 0 && level < child.level))
            return false;
        std::vector<const Kqueue*> pending { &child };
        std::set<const Kqueue*> visited;
        while (!pending.empty()) {
            const auto* queue = pending.back();
            pending.pop_back();
            if (queue == this)
                return false;
            if (!visited.insert(queue).second)
                continue;
            for (const auto& note : queue->registrations) {
                if (note.watched_queue)
                    pending.push_back(note.watched_queue.get());
            }
        }
        return true;
    }
};

struct Arm64DarwinKernel::WorkqueueKqueue : Kqueue {
    bool request_pending { };
    std::map<std::uint32_t, std::uint32_t> servicers;
};

struct Arm64DarwinKernel::KqueueScan {
    // Keep references stable across recursive scans. Most graphs have
    // only one or two children, so avoid allocating tree nodes for them.
    std::array<std::pair<const Kqueue*, std::uint32_t>, 4> children {};
    std::size_t used {};
    std::map<const Kqueue*, std::uint32_t> overflow;
    // Nested peeks use the same counter sample and frequency as the root.
    std::optional<std::uint64_t> now_ns;
    // A workqueue readiness probe selects one class. Copyout may only
    // consume that class, even if a new event arrives before the upcall.
    std::optional<std::uint32_t> workqueue_bucket;
    std::uint64_t data_address { };
    std::uint64_t data_remaining { };

    void forget_children()
    {
        used = 0;
        overflow.clear();
    }

    std::pair<std::uint32_t&, bool> readable(const Kqueue* child)
    {
        for (std::size_t i = 0; i < used; ++i)
            if (children[i].first == child)
                return { children[i].second, false };
        if (used < children.size()) {
            auto& entry = children[used++];
            entry = { child, 0 };
            return { entry.second, true };
        }
        const auto [it, inserted] = overflow.try_emplace(child);
        return { it->second, inserted };
    }
};

namespace {

    using namespace darwin::kqueue;
    constexpr std::uint16_t event_dispatch2 = event_dispatch | event_udata_specific;
    namespace error = darwin::error;
    namespace mach_message = darwin::mach_message;
    constexpr std::uint32_t receive_large_identity = 0x0000'0008U;
    constexpr std::uint32_t maximum_events = 4096;
    constexpr auto maximum_time = std::numeric_limits<std::uint64_t>::max();
    static_assert(std::endian::native == std::endian::little);

    std::uint64_t add_time(std::uint64_t left, std::uint64_t right)
    {
        return left + std::min(right, maximum_time - left);
    }

    std::uint64_t convert_time(std::uint64_t value, std::uint64_t source,
        std::uint64_t destination, bool round_up = false)
    {
        const auto seconds = value / source;
        if (seconds > maximum_time / destination)
            return maximum_time;
        const auto fraction =
            ((value % source) * destination + (round_up ? source - 1U : 0U)) /
            source;
        return add_time(seconds * destination, fraction);
    }

    bool socket_readiness_uses_guest_io(const Arm64SocketDescription& socket)
    {
        // System event filters apply at publication, and only a new event
        // can make an empty subscription readable.
        return socket.family == darwin::socket::local || socket.system_events ||
               socket.control;
    }

    std::optional<std::uint32_t> ready_mach_name(
        KernelSharedState& state, std::uint32_t pid, std::uint32_t name,
        std::uint32_t object)
    {
        const auto queued = [&](std::uint32_t candidate) {
            const auto queue = state.mach_queues.find(candidate);
            return queue != state.mach_queues.end() && !queue->second.empty();
        };
        if (state.mach_port_sets.contains(object)) {
            const auto ready = state.mach_port_set_preposts.find(object);
            if (ready != state.mach_port_set_preposts.end()) {
                for (const auto member : ready->second) {
                    if (queued(member)) {
                        if (const auto member_name =
                                state.mach_namespaces.name_for(
                                    pid, member, xnu::ipc::Right::Receive))
                            return member_name;
                    }
                }
            }
            return std::nullopt;
        }
        return queued(object) ? std::optional { name } : std::nullopt;
    }

} // namespace

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::kqueue()
{
    const auto fd = available_descriptor();
    if (fd < 0)
        return ReturnValue::failure(error::too_many_open_files);
    kqueues_.emplace(fd, std::make_shared<Kqueue>());
    return { .first = static_cast<std::uint64_t>(fd) };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::kevent(
    Cpu64& cpu, const Arguments& args, std::uint32_t number)
{
    const bool qos = number == 374U;
    const bool extended = number != 363U;
    const auto format = qos ? WireFormat::QualityOfService
        : extended ? WireFormat::Extended64 : WireFormat::Legacy64;
    constexpr std::uint32_t immediate = 1U;
    constexpr std::uint32_t error_events = 2U;
    const auto flags_word = qos ? static_cast<std::uint32_t>(args[7]) : 0U;
    constexpr std::uint32_t workq = 0x20U;
    const bool workqueue = (flags_word & workq) != 0;
    if (flags_word & ~(immediate | error_events | workq))
        return ReturnValue::failure(error::operation_not_supported);
    if (qos && args[6]) {
        const auto available = memory_.read64(args[6]);
        if (!available)
            return ReturnValue::failure(error::bad_address);
        if (*available)
            return ReturnValue::failure(error::operation_not_supported);
    }
    const KeventWireFormat wire { format };
    const auto fd =
        std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[0]));
    const auto nchanges = static_cast<std::uint32_t>(args[2]);
    const auto capacity = static_cast<std::uint32_t>(args[4]);
    std::shared_ptr<Kqueue> queue;
    if (workqueue) {
        if (fd != -1 || (capacity && !(flags_word & error_events)) ||
            !pthread_runtime_.workqueue_open())
            return ReturnValue::failure(error::invalid_argument);
        if (!workqueue_kqueue_)
            workqueue_kqueue_ = std::make_shared<WorkqueueKqueue>();
        queue = workqueue_kqueue_;
    } else {
        const auto found = kqueues_.find(fd);
        if (found == kqueues_.end())
            return ReturnValue::failure(error::bad_file_descriptor);
        queue = found->second;
    }
    if (nchanges > maximum_events || capacity > maximum_events)
        return ReturnValue::failure(error::invalid_argument);
    if (nchanges && args[1] > UINT64_MAX - nchanges * wire.size())
        return ReturnValue::failure(error::bad_address);
    // Preflight the output before applying changes or consuming messages.
    // copy_out checks the entire input range when taking each snapshot.
    if (capacity != 0 && !memory_.accessible(args[3], capacity * wire.size(),
                             MemoryPermission::Write)) {
        return ReturnValue::failure(error::bad_address);
    }
    const auto now = cpu.counter_ticks();
    const auto frequency = cpu.counter_frequency();
    std::optional<std::uint64_t> deadline;
    // Darwin 13 ignores the kevent64 flags word. A zero timeval after
    // truncation to microseconds is its immediate-poll convention.
    if (flags_word & immediate)
        deadline = now;
    const auto timeout_address = qos ? 0 : args[extended ? 6 : 5];
    if (timeout_address != 0 && (extended || capacity != 0)) {
        std::array<std::uint64_t, 2> timespec;
        if (!memory_.copy_out(timeout_address, std::as_writable_bytes(std::span { timespec })))
            return ReturnValue::failure(error::bad_address);
        const auto [seconds, nanoseconds] = timespec;
        if ((seconds >> 63U) != 0 || nanoseconds >= nanoseconds_per_second ||
            (extended && seconds > 100'000'000U)) {
            // Preserve EFAULT precedence for an invalid changelist.
            if (nchanges && !memory_.accessible(args[1], nchanges * wire.size(), MemoryPermission::Read))
                return ReturnValue::failure(error::bad_address);
            return ReturnValue::failure(error::invalid_argument);
        }
        const auto fraction =
            extended ? nanoseconds / 1000U * 1000U : nanoseconds;
        const auto duration = seconds > maximum_time / nanoseconds_per_second
            ? maximum_time
            : add_time(seconds * nanoseconds_per_second, fraction);
        deadline = duration == 0 ? now : add_time(now,
            convert_time(duration, nanoseconds_per_second, frequency, true));
    }

    auto& kqueue = *queue;
    if (!nchanges && kqueue.wire_format == format) {
        if (!capacity)
            return {};
        if (deadline == now && kqueue.negative.empty_poll(*shared_state_, pid(), now, frequency)) {
            if (pid() == 1U)
                sandbox_audit_senders_[current_thread_slot_].clear();
            return {};
        }
    }

    // Snapshot before taking mach_mutex or writing aliased receipts. QoS
    // changes reorder udata, fflags and data relative to kevent64_s.
    std::array<KeventValue, KqueueProbe::capacity> local_changes;
    std::vector<KeventValue> overflow;
    if (nchanges > local_changes.size()) {
        if (!memory_.accessible(args[1], nchanges * wire.size(), MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        overflow.resize(nchanges);
    }
    const auto changes = overflow.empty() ? std::span { local_changes }.first(nchanges)
                                          : std::span { overflow };
    for (std::uint32_t index = 0; index < nchanges; ++index) {
        const auto change = wire.read(memory_, args[1] + index * wire.size());
        if (!change)
            return ReturnValue::failure(error::bad_address);
        changes[index] = *change;
    }

    // A single user change with no scan or waiter touches only this task's
    // queue. EV_RECEIPT guarantees an output even for a successful change.
    const bool local_change = !workqueue_kqueue_ && nchanges == 1 && kevent_waits_.empty() && select_waits_.empty() &&
        changes.front().filter == filter_user &&
        (!capacity || (changes.front().flags & event_receipt));
    std::unique_lock lock { shared_state_->mach_mutex, std::defer_lock };
    if (!local_change)
        lock.lock();
    if (kqueue.wire_format && *kqueue.wire_format != format)
        return ReturnValue::failure(error::invalid_argument);
    kqueue.wire_format = format;
    auto& notes = kqueue.registrations;
    // Updates and appends leave untouched indices and dependencies intact.
    // Timer replacement needs a full scan to recover a possibly later minimum.
    std::optional<KqueueProbe> incremental;
    if (!changes.empty() && changes.size() <= KqueueProbe::capacity &&
        capacity && std::ranges::all_of(changes, [](const auto& change) {
            return !(change.flags & (event_delete | event_receipt)) &&
                (change.filter == filter_mach_port || change.filter == filter_user ||
                    (change.filter == filter_timer && (change.flags & event_add)));
        })) {
        // Merge simultaneous IPC activity and rearms. A full invalidation,
        // timer expiry or an oversized union still uses the regular scan.
        const auto pending = kqueue.probe(*shared_state_, pid(), now, frequency);
        const auto room = KqueueProbe::capacity - changes.size();
        if (!pending) {
            incremental = KqueueProbe { shared_state_->mach_queue_generation_snapshot(), true, false };
        } else if (pending->timers_clean && pending->changed_count &&
                   pending->changed_count <= room) {
            incremental = *pending;
        } else if (pending->reuse && kqueue.negative.dynamic_notes.size() <= room) {
            incremental = KqueueProbe { pending->mach_generation, true, false };
            for (const auto index : kqueue.negative.dynamic_notes)
                incremental->include(index);
        }
    }
    const auto apply_change = [&](const KeventValue& event) -> std::uint32_t {
        const auto flags = event.flags;
        const auto ident = static_cast<std::uint32_t>(event.ident);
        const auto key = kqueue.key(event);
        const auto matches = [&](const auto& current) { return kqueue.key(current) == key; };
        auto note = kqueue.last_change < notes.size() && matches(notes[kqueue.last_change])
            ? notes.begin() + static_cast<std::ptrdiff_t>(kqueue.last_change)
            : notes.end();
        if (note == notes.end()) {
            if (kqueue.indices.empty()) {
                note = std::ranges::find_if(notes, matches);
            } else if (const auto it = kqueue.indices.find(key);
                       it != kqueue.indices.end()) {
                note = notes.begin() + static_cast<std::ptrdiff_t>(it->second);
            }
        }
        if ((flags & event_delete) != 0) {
            if (note == notes.end())
                return error::no_entry;
            // An EV_DISPATCH2 delivery can still be in userspace when a
            // different thread cancels the source. Keep its cookie alive
            // until the consumer acknowledges the delivery with EV_ENABLE.
            if (key.user_data && (note->flags & event_dispatch) && !note->enabled &&
                !(flags & event_enable)) {
                note->deferred_delete = true;
                return error::operation_in_progress;
            }
            kqueue.erase_registration(note);
            return 0;
        }
        if (note != notes.end() && note->deferred_delete) {
            // Acknowledge the old delivery without touching the filter.
            if (flags & event_disable)
                note->enabled = false;
            else if (flags & event_enable) {
                note->enabled = true;
                if (incremental)
                    incremental->include(static_cast<std::size_t>(note - notes.begin()));
            }
            return 0;
        }
        // Darwin 13 touches an existing user or port-set knote even on
        // EV_ADD. Replacing it loses pending triggers and can turn a clear
        // or dispatch registration into a continuously ready level.
        const bool touch = note != notes.end() && (event.filter == filter_user ||
            (extended && event.filter == filter_mach_port));
        if ((flags & event_add) != 0 && !touch) {
            Kqueue::Registration update { };
            update.ident = event.ident;
            update.filter = event.filter;
            update.flags = flags;
            update.filter_flags = event.filter_flags;
            update.data = event.data;
            update.user_data = event.user_data;
            update.extension = event.extension;
            update.qos = event.qos;
            switch (event.filter) {
            case filter_mach_port: {
                if ((!extended && event.filter_flags != 0) ||
                    event.ident > UINT32_MAX)
                    return error::invalid_argument;
                const auto object = mach_support::resolve_receive_object(
                    *shared_state_, process_->pid, ident);
                if (!object) {
                    if (extended &&
                        shared_state_->mach_namespaces.contains(process_->pid, ident))
                        return error::operation_not_supported;
                    return error::no_entry;
                }
                if (extended && !qos &&
                    !shared_state_->mach_port_sets.contains(*object))
                    return error::operation_not_supported;
                update.mach_receive_object = *object;
                break;
            }
            case filter_read:
            case filter_write:
            case filter_vnode: {
                kqueue.may_watch_descriptors = true;
                kqueue.may_watch_specific_descriptors |= key.user_data.has_value();
                if (event.ident > std::numeric_limits<int>::max())
                    return error::bad_file_descriptor;
                const auto watched_fd = static_cast<int>(ident);
                if (const auto watched = kqueues_.find(watched_fd); watched != kqueues_.end()) {
                    auto& child = *watched->second;
                    if (event.filter != filter_read ||
                        (note == notes.end() && !kqueue.can_watch(child)))
                        return error::operation_not_permitted;
                    update.watched_queue = watched->second;
                    if (note == notes.end()) {
                        kqueue.level = std::max(kqueue.level == 0 ? 2U : kqueue.level,
                            child.level + 1U);
                        if (child.level == 0)
                            child.level = 1;
                    }
                    break;
                }
                const auto file = files_.find(watched_fd);
                if (file != files_.end() && file->second.guest_path == bsd::fsevents_device_path &&
                    (event.filter != filter_read || !file->second.description->fsevent_watch()))
                    return error::invalid_argument;
                const auto socket = sockets_.find(watched_fd);
                if (file == files_.end() && socket == sockets_.end() &&
                    !console_fds_.contains(watched_fd))
                    return error::bad_file_descriptor;
                if (event.filter == filter_vnode && file != files_.end()) {
                    update.vnode_watch.emplace(file->second.path,
                        *shared_state_->guest_file_generation_registry);
                }
                update.socket_hint = socket != sockets_.end();
                break;
            }
            case filter_process: {
                const auto process = shared_state_->processes.find(ident);
                if (event.ident > UINT32_MAX ||
                    process == shared_state_->processes.end() ||
                    process->second.exited)
                    return error::no_such_process;
                constexpr auto wait_status = process_note_exit | process_note_exit_status;
                if ((event.filter_flags & wait_status) == wait_status &&
                    process->second.parent_pid != process_->pid)
                    return error::permission_denied;
                update.flags |= event_clear;
                if (!shared_state_->kevent_notifications)
                    shared_state_->kevent_notifications = std::make_shared<KeventNotifications>();
                if (const auto state = shared_state_->process_kevent_states.find(ident);
                    state != shared_state_->process_kevent_states.end()) {
                    update.process_exec_generation = state->second.exec_generation;
                    update.process_fork_generation = state->second.fork_generation;
                    update.process_exit_generation = state->second.exit_generation;
                }
                if (note != notes.end()) {
                    const auto retained = event.filter_flags & note->filter_flags;
                    if ((retained & process_note_exec) != 0)
                        update.process_exec_generation = note->process_exec_generation;
                    if ((retained & process_note_fork) != 0)
                        update.process_fork_generation = note->process_fork_generation;
                    if ((retained & process_note_exit) != 0)
                        update.process_exit_generation = note->process_exit_generation;
                }
                break;
            }
            case filter_signal:
            case filter_filesystem: {
                auto& notifications = shared_state_->kevent_notifications;
                if (!notifications)
                    notifications = std::make_shared<KeventNotifications>();
                update.flags |= event_clear;
                if (event.filter == filter_signal) {
                    update.signal = note == notes.end()
                        ? notifications->watch_signal(process_->pid, event.ident)
                        : note->signal;
                } else if (note == notes.end()) {
                    update.filesystem = notifications->watch_filesystem(event.filter_flags);
                } else {
                    update.filesystem = note->filesystem;
                    update.filesystem->interest = event.filter_flags;
                }
                break;
            }
            case filter_vm: {
                if ((event.filter_flags & vm_note_pressure) == 0)
                    return error::not_supported;
                auto& notifications = shared_state_->kevent_notifications;
                if (!notifications)
                    notifications = std::make_shared<KeventNotifications>();
                update.flags |= event_clear;
                update.vm_pressure = note == notes.end()
                    ? notifications->watch_vm_pressure(process_->pid)
                    : note->vm_pressure;
                break;
            }
            case filter_timer: {
                if (incremental) {
                    if (note != notes.end())
                        incremental.reset();
                    else
                        incremental->timers_clean = false;
                }
                if (event.data < 0)
                    return error::invalid_argument;
                const auto now_ns =
                    convert_time(now, frequency, nanoseconds_per_second);
                VirtualClock clock(now_ns);
                clock.synchronize_wall_time(
                    add_time(shared_state_->clock.boot_time(), now_ns));
                update.timer = KeventTimer::create(event.data,
                    event.filter_flags, clock, (flags & event_one_shot) != 0);
                if (!update.timer)
                    return error::invalid_argument;
                update.flags |= event_clear;
                if ((event.filter_flags & timer_note_absolute) != 0)
                    update.flags |= event_one_shot;
                break;
            }
            case filter_user:
                update.filter_flags &= user_note_flags_mask;
                update.user_triggered =
                    (event.filter_flags & user_note_trigger) != 0;
                break;
            default:
                return error::invalid_argument;
            }
            // A read-only queue can consist entirely of guest sockets.
            // The scan records genuinely dynamic descriptors separately.
            kqueue.negative.has_cacheable_notes = true;
            kqueue.may_have_timers |= update.timer.has_value();
            kqueue.may_watch_queues |= static_cast<bool>(update.watched_queue);
            if (note == notes.end()) {
                notes.push_back(std::move(update));
                kqueue.reindex(notes.size() - 1);
                note = std::prev(notes.end());
            } else {
                update.enabled = note->enabled;
                *note = std::move(update);
            }
        } else if (note == notes.end()) {
            return error::no_entry;
        } else if (extended && event.filter == filter_mach_port &&
                   (!workqueue || (flags & event_add))) {
            note->user_data = event.user_data;
            note->filter_flags = event.filter_flags;
            note->qos = event.qos;
            note->extension = event.extension;
        } else if (event.filter == filter_user) {
            note->user_data = event.user_data;
            note->data = event.data;
            if (extended && (!workqueue || (flags & event_add)))
                note->qos = event.qos;
            if ((event.filter_flags & user_note_trigger) != 0) {
                note->user_triggered = true;
                note->activation.reset();
            }
            const auto mask = event.filter_flags & user_note_flags_mask;
            switch (event.filter_flags & user_note_ff_control_mask) {
            case user_note_ff_and:
                note->filter_flags &= mask;
                break;
            case user_note_ff_or:
                note->filter_flags |= mask;
                break;
            case user_note_ff_copy:
                note->filter_flags = mask;
                break;
            }
        }
        kqueue.last_change = static_cast<std::size_t>(note - notes.begin());
        if (incremental)
            incremental->include(kqueue.last_change);
        if ((flags & event_disable) != 0) {
            note->enabled = false;
            note->activation.reset();
        } else if ((flags & event_enable) != 0) {
            if (!note->enabled)
                note->activation.reset();
            note->enabled = true;
        }
        return 0;
    };

    bool changed = false;
    std::uint32_t receipts = 0;
    for (auto change : changes) {
        if (extended)
            change.flags &= std::uint16_t { 0x0fff };
        const auto status = apply_change(change);
        if (!status && !changed) {
            changed = true;
            kqueue.negative.valid = false;
            // A trigger or timer change can affect a parent queue or select.
            if (workqueue_kqueue_ || !kevent_waits_.empty() ||
                !select_waits_.empty()) {
                invalidate_wait_summary();
                shared_state_->note_task_wait_locked(pid());
            }
        }
        if (status == 0 && (change.flags & event_receipt) == 0)
            continue;
        if (receipts == capacity) {
            if (extended && status == 0)
                continue;
            return ReturnValue::failure(
                status == 0 ? error::bad_address : status);
        }
        change.flags = event_error;
        change.data = status;
        if (!wire.write(memory_, args[3] + receipts * wire.size(), change))
            return ReturnValue::failure(error::bad_address);
        ++receipts;
    }
    if (receipts != 0 || capacity == 0 || (flags_word & error_events))
        return { .first = receipts };
    const auto result = [&] {
        if (incremental && incremental->changed_count) {
            KqueueScan scan;
            return scan_kevents(kqueue, args[3], capacity, now, frequency, false,
                current_thread_slot_, scan, *incremental);
        }
        return collect_kevents(kqueue, args[3], capacity, now, frequency, false,
            current_thread_slot_);
    }();
    if (result.error != 0 || result.first != 0 || deadline == now)
        return result;
    invalidate_wait_summary();
    kevent_waits_.emplace(current_thread_slot_,
        KeventWait { queue, args[3], capacity, frequency, deadline });
    thread_blocked_ = true;
    return { };
}

std::optional<Arm64DarwinKernel::KqueueStat> Arm64DarwinKernel::kqueue_stat(
    int fd, std::uint64_t now, std::uint32_t frequency)
{
    const auto queue = kqueues_.find(fd);
    if (queue == kqueues_.end())
        return std::nullopt;
    const std::lock_guard lock { shared_state_->mach_mutex };
    const KeventWireFormat wire {
        queue->second->wire_format.value_or(WireFormat::Legacy64)
    };
    const auto pending = collect_kevents(*queue->second, 0, UINT32_MAX, now,
        frequency, true);
    return KqueueStat { static_cast<std::uint32_t>(pending.first), wire.size() };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::collect_kevents(Kqueue& queue,
    std::uint64_t address, std::uint32_t capacity, std::uint64_t now,
    std::uint32_t frequency, bool peek, std::uint32_t slot)
{
    // Most top-level probes are empty. Avoid constructing recursion state
    // and entering the large filter dispatcher for a complete, fresh scan.
    const auto task = process_->pid;
    const auto probe = queue.probe(*shared_state_, task, now, frequency);
    if (!probe) {
        if (!peek && task == 1U)
            sandbox_audit_senders_[slot].clear();
        return {};
    }
    KqueueScan scan;
    return scan_kevents(queue, address, capacity, now, frequency, peek, slot, scan, *probe);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::scan_kevents(Kqueue& queue,
    std::uint64_t address, std::uint32_t capacity, std::uint64_t now,
    std::uint32_t frequency, bool peek, std::uint32_t slot, KqueueScan& scan, KqueueProbe probe)
{
    const auto task = process_->pid;
    auto* senders = peek ? nullptr : audit_senders(slot, true);
    const KeventWireFormat wire { queue.wire_format.value_or(WireFormat::Legacy64) };
    const bool extended = queue.wire_format == WireFormat::Extended64 ||
        queue.wire_format == WireFormat::QualityOfService;
    const auto timer_now = [&] {
        if (!scan.now_ns)
            scan.now_ns = convert_time(now, frequency, nanoseconds_per_second);
        return *scan.now_ns;
    };
    auto& negative = queue.negative;
    // A source generation change need not invalidate the timer minimum.
    // An in-place probe adds dependencies to the previous conservative set.
    auto& [global_mach_gen, timers_clean, reuse, changed, changed_count, rescan_timer] = probe;
    // Only parked kevent/select calls depend on a scan. A caller about
    // to block publishes its own wait summary after collection.
    const bool workqueue = &queue == workqueue_kqueue_.get();
    bool refresh_waits =
        workqueue || !kevent_waits_.empty() || !select_waits_.empty();
    const auto invalidate_waits = [&] {
        if (refresh_waits) {
            invalidate_wait_summary();
            refresh_waits = false;
        }
    };
    bool observe = negative.has_cacheable_notes && !reuse;
    if (observe && !changed_count) {
        invalidate_waits();
        negative.begin(*shared_state_, task, global_mach_gen, timers_clean);
    }
    // A truncated scan or copyout fault must never acknowledge the journal.
    if (changed_count)
        negative.valid = false;
    if (rescan_timer) {
        invalidate_waits();
        negative.timer_deadline.reset();
        negative.sole_timer.reset();
    }
    const auto observe_timer = [&](auto note) {
        if (const auto deadline = note->timer->deadline()) {
            if (!negative.timer_deadline)
                negative.sole_timer = static_cast<std::size_t>(note - queue.registrations.begin());
            else
                negative.sole_timer.reset();
            if (!negative.timer_deadline || *deadline < *negative.timer_deadline)
                negative.timer_deadline = deadline;
        }
    };
    const auto observe_mach = [&](std::uint32_t object, auto note) {
        using Generation = Kqueue::NegativeScan::Generation;
        const auto bucket = Generation::bucket(object);
        if (changed_count && !negative.mach_dependencies.test(bucket))
            invalidate_waits();
        negative.mach_dependencies.set(bucket);
        negative.tracks_mach = true;
        if (negative.mach_bucket_index_valid) {
            try {
                const auto entry = std::pair { bucket,
                    static_cast<std::size_t>(note - queue.registrations.begin()) };
                auto& notes = negative.mach_bucket_notes;
                if (!changed_count) {
                    notes.push_back(entry);
                } else {
                    // Re-enabling a dispatch note normally keeps its bucket.
                    // A newly enabled right can add a dependency in-place.
                    const auto pos = std::lower_bound(notes.begin(), notes.end(), entry);
                    if (pos == notes.end() || *pos != entry)
                        notes.insert(pos, entry);
                }
            } catch (const std::bad_alloc&) {
                negative.drop_index();
            }
        }
    };
    std::optional<std::uint64_t> process_generation;
    auto cursor = negative.dynamic_notes.cbegin();
    const auto next_dynamic = [&] {
        return cursor == negative.dynamic_notes.cend() ? queue.registrations.end()
            : queue.registrations.begin() + static_cast<std::ptrdiff_t>(*cursor++);
    };
    std::size_t position = 0;
    const auto next_change = [&] {
        return position == changed_count ? queue.registrations.end()
            : queue.registrations.begin() + static_cast<std::ptrdiff_t>(changed[position++]);
    };
    const auto advance = [&](auto note) {
        if (changed_count)
            return next_change();
        return reuse ? next_dynamic() : std::next(note);
    };
    const auto abandon = [&] {
        negative.valid = false;
        reuse = false;
        observe = false;
        changed_count = 0;
    };
    const auto activate = [&](auto& note, Kqueue::Activation activity) {
        if (note.activation != activity) {
            note.activation = activity;
            ++queue.activation_generation;
        }
    };
    const auto accepts_event = [&](const Kqueue::Registration& event) {
        if (!workqueue)
            return true;
        const auto bucket = workqueue_qos_bucket(event.qos);
        if (!peek)
            return scan.workqueue_bucket == bucket;
        // A blocked handler releases its class except for the unique
        // event manager, which serializes its sources until it returns.
        for (const auto& [worker, assigned] : workqueue_kqueue_->servicers) {
            if (assigned != bucket)
                continue;
            const auto* info =
                scheduler_ ? scheduler_->find_info({ task, worker }) : nullptr;
            if (bucket == event_manager_qos_flag || !info ||
                info->state != XnuThreadState::Waiting)
                return false;
        }
        scan.workqueue_bucket = bucket;
        return true;
    };
    std::uint32_t count = 0;
    auto note = changed_count ? next_change()
                              : reuse ? next_dynamic() : queue.registrations.begin();
    while (note != queue.registrations.end() && count < capacity) {
        if (note->enabled && note->deferred_delete) {
            // Final delivery is synthetic. Do not poll or consume another
            // message from the underlying source, even for Mach filters.
            constexpr std::uint16_t flags = event_delete | event_dispatch2 | event_one_shot;
            invalidate_waits();
            abandon();
            activate(*note, { 0, 0, 0, flags });
            if (!accepts_event(*note)) {
                ++note;
                continue;
            }
            if (peek) {
                ++count;
                ++note;
                continue;
            }
            const KeventValue deletion { note->ident, note->filter, flags,
                0, 0, note->user_data, {}, note->qos };
            if (!wire.write(memory_, address + count * wire.size(), deletion))
                return ReturnValue::failure(error::bad_address);
            ++count;
            note = queue.erase_registration(note);
            continue;
        }
        // An idle user note has no external dependency. Trigger delivery
        // already cleared its activation, and only a change can rearm it.
        if (!note->enabled || (timers_clean && note->filter == filter_timer) ||
            (note->filter == filter_user && !note->user_triggered)) {
            note = advance(note);
            continue;
        }
        // A changed sibling can force a full walk of a Mach-heavy queue.
        // Rebuild the dependency without constructing a wire event or
        // dispatching twice for every still-empty receive right.
        if (note->filter == filter_mach_port && note->empty_mach_queue_pid == task &&
            note->empty_mach_queue_object != 0 &&
            (note->empty_mach_global_generation == global_mach_gen ||
                note->empty_mach_queue_generation ==
                    shared_state_->mach_receive_generation_snapshot(note->empty_mach_queue_object))) {
            note->empty_mach_global_generation = global_mach_gen;
            if (observe)
                observe_mach(note->empty_mach_queue_object, note);
            note->clear_delivered = false;
            note->activation.reset();
            note = advance(note);
            continue;
        }
        const auto remember_dynamic = [&] {
            if (!observe)
                return;
            const auto index = static_cast<std::size_t>(note - queue.registrations.begin());
            auto& dynamic = negative.dynamic_notes;
            try {
                if (!changed_count) {
                    dynamic.push_back(index);
                } else {
                    const auto pos = std::lower_bound(dynamic.begin(), dynamic.end(), index);
                    if (pos == dynamic.end() || *pos != index) {
                        invalidate_waits();
                        dynamic.insert(pos, index);
                    }
                }
            } catch (const std::bad_alloc&) {
                observe = false;
            }
        };
        // Readiness and EV_CLEAR only need the payload. Defer the wire
        // header, user cookie and extension until an actual copyout.
        auto flags = static_cast<std::uint16_t>(
            note->flags & (event_one_shot | event_clear | event_dispatch));
        // Dispatch returns the delivered QoS event as its next change.
        // Preserve EV_ENABLE so a dispatched receive right is rearmed.
        if (queue.wire_format == WireFormat::QualityOfService)
            flags |=
                note->flags & (event_add | event_enable | event_udata_specific);
        std::uint32_t filter_flags = 0;
        std::int64_t data = 0;
        const KernelSharedState::ProcessKeventState* process_event = nullptr;
        const auto ident = static_cast<std::uint32_t>(note->ident);
        bool ready = false;
        bool tracks_guest_io = false;
        std::uint64_t source_generation = 0;
        std::uint32_t empty_mach_object = 0;
        switch (note->filter) {
        case filter_mach_port: {
            const auto object = mach_support::resolve_receive_object(
                *shared_state_, task, ident);
            if (!object || *object != note->mach_receive_object) {
                flags |= event_end_of_file | event_one_shot;
                ready = true;
                break;
            }
            source_generation =
                shared_state_->mach_receive_generation_snapshot(*object);
            if (const auto name = ready_mach_name(*shared_state_, task, ident, *object)) {
                data = *name;
                ready = true;
            } else {
                note->empty_mach_queue_object = *object;
                empty_mach_object = *object;
                note->empty_mach_queue_pid = task;
                note->empty_mach_queue_generation = source_generation;
                note->empty_mach_global_generation = global_mach_gen;
            }
            break;
        }
        case filter_process: {
            if (!process_generation)
                process_generation = shared_state_->process_kevent_generation.load(std::memory_order_acquire);
            const auto proc_gen = *process_generation;
            if (note->clean_process_generation == proc_gen)
                break;
            const auto state = shared_state_->process_kevent_states.find(ident);
            if (state == shared_state_->process_kevent_states.end()) {
                note->clean_process_generation = proc_gen;
                break;
            }
            process_event = &state->second;
            const auto& process = *process_event;
            if (process.exec_generation != note->process_exec_generation &&
                (note->filter_flags & process_note_exec) != 0) {
                filter_flags |= process_note_exec;
                source_generation += process.exec_generation;
            }
            if (process.fork_generation != note->process_fork_generation &&
                (note->filter_flags & process_note_fork) != 0) {
                filter_flags |= process_note_fork;
                source_generation += process.fork_generation;
            }
            if (process.exit_generation != note->process_exit_generation &&
                (note->filter_flags & process_note_exit) != 0) {
                source_generation += process.exit_generation;
                flags |= event_end_of_file | event_one_shot | event_clear;
                filter_flags |= process_note_exit |
                    (note->filter_flags &
                        (process_note_exit_detail | process_note_exit_status));
                if ((filter_flags & process_note_exit_status) != 0)
                    data = process.wait_status;
            }
            ready = filter_flags != 0;
            if (!ready)
                note->clean_process_generation = proc_gen;
            break;
        }
        case filter_signal:
            data = note->signal->pending;
            ready = data != 0;
            break;
        case filter_filesystem:
            filter_flags = note->filesystem->pending;
            ready = filter_flags != 0;
            break;
        case filter_vnode: {
            const auto vnode_gen = observe ? negative.file_generation
                : shared_state_->guest_file_generation_registry->mutation_generation();
            if (note->clean_vnode_generation != vnode_gen && note->vnode_watch) {
                filter_flags =
                    note->vnode_watch->pending(
                        *shared_state_->guest_file_generation_registry) &
                    note->filter_flags;
                ready = filter_flags != 0;
                if (!ready)
                    note->clean_vnode_generation = vnode_gen;
            }
            break;
        }
        case filter_timer:
            data = note->timer->expirations(timer_now());
            ready = data != 0;
            break;
        case filter_vm:
            ready = note->vm_pressure->pending;
            if (ready)
                filter_flags = vm_note_pressure;
            break;
        case filter_user:
            ready = true;
            data = note->data;
            filter_flags = note->filter_flags;
            break;
        case filter_read:
        case filter_write: {
            if (const auto& child = note->watched_queue) {
                const auto [cached, inserted] = scan.readable(child.get());
                if (inserted) {
                    if (const auto child_probe = child->probe(*shared_state_, task, now, frequency))
                        cached = static_cast<std::uint32_t>(scan_kevents(
                            *child, 0, UINT32_MAX, now, frequency, true, slot, scan, *child_probe).first);
                }
                data = cached;
                ready = data != 0;
                source_generation = child->activation_generation;
                break;
            }
            const auto fd = static_cast<int>(ident);
            // Revalidate the descriptor before using a cached socket. A close
            // or fd reuse can leave the old pointer dangling.
            auto socket = note->socket_hint ? sockets_.find(fd) : sockets_.end();
            const auto file = socket == sockets_.end() ? files_.find(fd) : files_.end();
            if (!note->socket_hint && file == files_.end())
                socket = sockets_.find(fd);
            note->socket_hint = socket != sockets_.end();
            if (file != files_.end()) {
                if (file->second.description->hfs_device_offset.has_value()) {
                    // Raw I/O completes synchronously, including failures.
                    ready = true;
                    break;
                }
                if (const auto& watch = file->second.description->fsevent_watch()) {
                    const std::shared_lock lock { shared_state_->filesystem_mutex };
                    data = static_cast<std::int64_t>(watch->queue.size() + watch->dropped);
                    ready = data != 0;
                    source_generation = watch->generation;
                    break;
                }
                if (file->second.description->is_regular_file()) {
                    // XNU's filt_vnode uses a signed, full-width distance
                    // from the shared offset. Only poll treats exact EOF as
                    // readable. Keep probing so dup/fork seeks remain visible.
                    data = 1;
                    if (note->filter == filter_read) {
                        const auto descriptor = file->second.descriptor();
                        const auto offset = ::lseek(descriptor, 0, SEEK_CUR);
                        struct stat attributes;
                        if (offset < 0 || ::fstat(descriptor, &attributes) != 0)
                            break;
                        data = attributes.st_size - offset;
                        source_generation = static_cast<std::uint64_t>(data);
                    }
                    ready = data != 0;
                    break;
                }
                const auto poll_event = static_cast<short>(
                    note->filter == filter_read ? POLLIN : POLLOUT);
                pollfd status { file->second.descriptor(), poll_event, 0 };
                if (status.fd >= 0 && ::poll(&status, 1, 0) > 0 &&
                    (status.revents & (poll_event | POLLHUP)) != 0) {
                    ready = true;
                    if ((status.revents & POLLHUP) != 0)
                        flags |= event_end_of_file;
                    int pending = 0;
                    if (note->filter == filter_read &&
                        ::ioctl(status.fd, FIONREAD, &pending) == 0)
                        data = pending;
                }
            } else if (socket != sockets_.end()) {
                const auto& description = *socket->second.socket;
                // Sample before the probe. A concurrent transition must
                // invalidate even a negative result in a non-empty scan.
                const bool guest = socket_readiness_uses_guest_io(description);
                const auto generation = description.system_events || description.control
                    ? shared_state_->guest_io_event_generation_snapshot()
                    : description.io_generation();
                if (task && note->empty_socket_pid == task && note->empty_socket == &description &&
                    generation && note->empty_socket_generation == generation) {
                    tracks_guest_io = true;
                    break;
                }
                note->empty_socket_pid = 0;
                if (const auto available = socket_kevent_ready(
                        description, note->filter == filter_read)) {
                    data = available->data;
                    if (available->eof)
                        flags |= event_end_of_file;
                    source_generation = available->generation;
                    ready = true;
                } else {
                    tracks_guest_io = guest;
                    if (guest && generation) {
                        note->empty_socket_pid = task;
                        note->empty_socket = &description;
                        note->empty_socket_generation = generation;
                    }
                }
            } else if (note->filter == filter_write) {
                const auto console = console_fds_.find(fd);
                ready = console != console_fds_.end() && console->second != 0;
            }
            break;
        }
        }
        if (!ready) {
            // A formerly ready EV_CLEAR socket can now join the empty cache.
            if (reuse && tracks_guest_io) {
                invalidate_waits();
                negative.valid = false;
            }
            if (observe) {
                switch (note->filter) {
                case filter_mach_port:
                    if (empty_mach_object != 0) {
                        observe_mach(empty_mach_object, note);
                    } else {
                        remember_dynamic();
                    }
                    break;
                case filter_vnode:
                    negative.tracks_vnode = true;
                    break;
                case filter_process:
                case filter_signal:
                case filter_filesystem:
                case filter_vm:
                    negative.tracks_notifications = true;
                    break;
                case filter_timer:
                    observe_timer(note);
                    break;
                case filter_user:
                    break;
                case filter_read:
                case filter_write:
                    // The guest generation covers enqueue and local EOF.
                    // Ready EV_CLEAR sources still track their level below.
                    if (tracks_guest_io) {
                        negative.tracks_guest_io = true;
                        break;
                    }
                    [[fallthrough]];
                default:
                    remember_dynamic();
                    break;
                }
            }
            note->clear_delivered = false;
            note->activation.reset();
            note = advance(note);
            continue;
        }
        const bool clear = (flags & event_clear) != 0;
        const bool level = note->filter == filter_mach_port ||
                           note->filter == filter_read ||
                           note->filter == filter_write;
        // When a watched queue only drains, its count changes without
        // posting an activation to its EV_CLEAR readers.
        const auto available = note->watched_queue ? 0U :
            static_cast<std::uint32_t>(data);
        if (clear && level && note->clear_delivered &&
            note->clear_source_generation == source_generation &&
            note->clear_available == available) {
            remember_dynamic();
            note = advance(note);
            continue;
        }

        // Disabled notes, cleared user triggers and consumed timers cannot
        // activate a sibling. Check Mach receive side effects below. Keep
        // observing the suffix, but never publish a truncated observation.
        invalidate_waits();
        const bool local = !peek && !(flags & event_one_shot) &&
            ((flags & event_dispatch) ||
                (clear && (note->filter == filter_user || note->filter == filter_timer)));
        if (!local)
            abandon();
        activate(*note, { source_generation, note->watched_queue ? 0 : data, filter_flags, flags });
        if (!accepts_event(*note)) {
            // The skipped event remains ready for a different worker.
            abandon();
            ++note;
            continue;
        }
        if (peek) {
            ++count;
            ++note;
            continue;
        }
        KeventValue event { note->ident, note->filter, flags, filter_flags,
            data, note->user_data, note->extension, note->qos };
        if (extended && note->filter == filter_mach_port &&
            (event.flags & event_end_of_file) == 0 &&
            (note->filter_flags & mach_message::option_receive) != 0) {
            const bool inline_data = workqueue && note->extension[1] == 0;
            constexpr auto size_header =
                darwin::mig_wire::header_remote_port_offset;
            if (inline_data && scan.data_remaining < size_header) {
                abandon();
                break;
            }
            if (inline_data)
                event.extension[0] = scan.data_address;
            event.extension[1] = 0;
            const auto result = receive_kevent_mach_message_locked(ident,
                event.extension[0],
                inline_data ? scan.data_remaining : note->extension[1],
                note->filter_flags, event.extension[1], senders, inline_data);
            // A plain dequeue can drain a nested watch without changing
            // the enqueue generation. Discard all memoized positive counts.
            if (scan.used)
                scan.forget_children();
            // Even failed copyout can discard the last send right and
            // enqueue a notification on a later (possibly nested) note.
            const auto generation = shared_state_->mach_queue_generation_snapshot();
            // A plain dequeue only removes readiness. Queue posts, sender
            // wakes and topology changes all advance the global stamp.
            const bool partial_scan = changed_count != 0;
            const bool generation_changed = generation != global_mach_gen;
            if (generation_changed) {
                abandon();
                global_mach_gen = generation;
            }
            if (!result) {
                abandon();
                if (partial_scan && generation_changed && !count) {
                    // A failed receive on a partial scan may have posted a
                    // notification to an earlier skipped registration.
                    note = queue.registrations.begin();
                    continue;
                }
                ++note;
                continue;
            }
            event.filter_flags = *result;
            if (inline_data &&
                (!*result || *result == mach_message::receive_too_large)) {
                // A large receive writes only the size header. Keep the
                // message queued and expose that header for the retry.
                const auto bytes = *result ? size_header : event.extension[1];
                const auto consumed = std::min(
                    scan.data_remaining, (bytes + 15) & ~std::uint64_t { 15 });
                scan.data_address += consumed;
                scan.data_remaining -= consumed;
            }
            if (*result != mach_message::receive_too_large ||
                (note->filter_flags & receive_large_identity) == 0)
                event.data = 0;
        }
        if (!wire.write(memory_, address + count * wire.size(), event)) {
            if (senders)
                senders->clear();
            return ReturnValue::failure(error::bad_address);
        }
        ++count;
        if ((event.flags & event_one_shot) != 0) {
            if ((event.flags & event_dispatch2) != event_dispatch2) {
                note = queue.erase_registration(note);
                continue;
            }
            note->deferred_delete = true;
        }
        if ((event.flags & event_dispatch) != 0) {
            note->enabled = false;
            note->activation.reset();
        }
        if (clear) {
            note->activation.reset();
            if (note->timer) {
                note->timer->consume(timer_now());
                if (observe && note->enabled)
                    observe_timer(note);
            }
            if (note->vnode_watch)
                note->vnode_watch->acknowledge(event.filter_flags);
            if (note->filter == filter_user)
                note->user_triggered = false;
            if (note->signal)
                note->signal->pending = 0;
            if (note->filesystem)
                note->filesystem->pending = 0;
            if (note->vm_pressure)
                note->vm_pressure->pending = false;
            if (process_event) {
                note->process_exec_generation = process_event->exec_generation;
                note->process_fork_generation = process_event->fork_generation;
            }
            if (level) {
                note->clear_delivered = true;
                note->clear_source_generation = source_generation;
                note->clear_available = available;
            }
        }
        note = advance(note);
    }
    if (observe && capacity != 0 && note == queue.registrations.end()) {
        if (!timers_clean && negative.timer_deadline) {
            // First counter tick whose floor-converted time reaches the
            // deadline. Saturation merely requests a last conservative scan.
            negative.timer_tick = convert_time(*negative.timer_deadline,
                nanoseconds_per_second, frequency, true);
            negative.timer_frequency = frequency;
        }
        if (!changed_count && negative.mach_bucket_index_valid && negative.mach_bucket_notes.size() > 1)
            std::ranges::sort(negative.mach_bucket_notes);
        negative.mach_generation = global_mach_gen;
        negative.valid = true;
    }
    return { .first = count };
}

void Arm64DarwinKernel::request_workqueue_kevents_locked(std::uint64_t now)
{
    auto& queue = *workqueue_kqueue_;
    if (queue.request_pending)
        return;
    const auto probe =
        queue.probe(*shared_state_, pid(), now, arm64_counter_frequency);
    if (!probe)
        return;
    KqueueScan scan;
    const auto ready = scan_kevents(
        queue, 0, 1, now, arm64_counter_frequency, true, 0, scan, *probe);
    if (!ready.first || !scan.workqueue_bucket)
        return;
    const auto bucket = *scan.workqueue_bucket;
    const auto priority =
        PthreadPriority::decode_dispatch_workqueue_priority(
            shared_state_->pthread_contract, bucket)
            .value_or(
                PthreadPriority::DispatchWorkqueuePriority { 1, 0x15, false });
    const bool manager = bucket == event_manager_qos_flag;
    const DarwinWorkqueueItem item {
        .priority = priority.queue,
        .delivery = DarwinWorkqueueDelivery::Kevent,
        .thread_class = priority.thread_class,
        .event_manager = manager,
        .kevent_qos_bucket = bucket,
        .kevent_qos_override = std::nullopt,
    };
    if (!pthread_runtime_.enqueue_workitem(item))
        return;
    queue.request_pending = true;
    auto& requests = dispatch_classes_[priority.thread_class];
    requests.queue = priority.queue;
    if (manager)
        ++overcommit_requests_;
    else
        ++requests.constrained_requests;
    invalidate_wait_summary();
}

void Arm64DarwinKernel::deliver_workqueue_kevents(
    Arm64ThreadStart& start, const DarwinWorkqueueItem& item, std::uint64_t now)
{
    // libpthread enters with x3 pointing at the event list and x5 holding
    // its count. Keep the list and inline Mach messages above the stack.
    constexpr std::uint32_t capacity = 16;
    constexpr std::uint32_t data_size = 32 * 1024;
    constexpr KeventWireFormat wire { WireFormat::QualityOfService };
    const auto list = start.state.sp - capacity * wire.size();
    const auto data = list - data_size;
    KqueueScan scan;
    scan.workqueue_bucket = item.kevent_qos_bucket;
    scan.data_address = data;
    scan.data_remaining = data_size;
    const std::lock_guard lock { shared_state_->mach_mutex };
    auto& queue = *workqueue_kqueue_;
    queue.request_pending = false;
    queue.servicers.emplace(start.slot, item.kevent_qos_bucket);
    const auto result = scan_kevents(queue, list, capacity, now,
        arm64_counter_frequency, false, start.slot, scan,
        { shared_state_->mach_queue_generation_snapshot(), false, false });
    start.state.x[3] = result.first ? list : 0;
    start.state.x[4] |= 0x0008'0000U | (item.event_manager ? 0x0010'0000U : 0U);
    start.state.x[5] = result.first;
    start.state.sp = (scan.data_remaining == data_size ? list : data) - 16;
    invalidate_wait_summary();
}

std::optional<std::uint32_t> Arm64DarwinKernel::workqueue_kevent_bucket(
    std::uint32_t slot) const
{
    if (workqueue_kqueue_) {
        const auto it = workqueue_kqueue_->servicers.find(slot);
        if (it != workqueue_kqueue_->servicers.end())
            return it->second;
    }
    return std::nullopt;
}

void Arm64DarwinKernel::release_workqueue_kevents(std::uint32_t slot)
{
    if (!workqueue_kqueue_ || !workqueue_kqueue_->servicers.erase(slot))
        return;
    invalidate_wait_summary();
    const std::lock_guard lock { shared_state_->mach_mutex };
    shared_state_->note_task_wait_locked(pid());
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::select(
    Cpu64& cpu, const Arguments& args)
{
    const auto descriptors = static_cast<std::uint32_t>(args[0]);
    if (descriptors > maximum_file_descriptors)
        return ReturnValue::failure(error::invalid_argument);
    SelectWait wait { };
    wait.addresses = { args[1], args[2], args[3] };
    wait.descriptors = descriptors;
    wait.frequency = cpu.counter_frequency();
    const auto now = cpu.counter_ticks();
    if (args[4] != 0) {
        if (!memory_.accessible(args[4], 16, MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        // Validate all 16 bytes above, but do not fault in timeval's four
        // trailing padding bytes, which can lie on a different page.
        std::array<std::uint64_t, 2> timeval {};
        if (!memory_.copy_out(args[4], std::as_writable_bytes(std::span { timeval }).first<12>()))
            return ReturnValue::failure(error::bad_address);
        const auto [seconds, microseconds] = timeval;
        if ((seconds >> 63U) != 0 || microseconds >= 1'000'000U)
            return ReturnValue::failure(error::invalid_argument);
        const auto seconds_ticks = seconds > maximum_time / wait.frequency
            ? maximum_time
            : seconds * wait.frequency;
        wait.deadline = add_time(add_time(now, seconds_ticks),
            convert_time(microseconds, 1'000'000U, wait.frequency, true));
    }

    const auto words = (descriptors + 31U) / 32U;
    for (std::size_t set = 0; set < wait.addresses.size(); ++set) {
        const auto address = wait.addresses[set];
        if (address == 0 || words == 0)
            continue;
        if (!memory_.accessible(address, words * sizeof(std::uint32_t),
                MemoryPermission::Read | MemoryPermission::Write))
            return ReturnValue::failure(error::bad_address);
        auto requested = std::span { wait.requested[set] }.first(words);
        if (!memory_.copy_out(address, std::as_writable_bytes(requested)))
            return ReturnValue::failure(error::bad_address);
        requested.back() &= UINT32_MAX >> (words * 32U - descriptors);
    }

    const std::lock_guard lock { shared_state_->mach_mutex };
    if (const auto result = collect_select(wait, now))
        return *result;
    invalidate_wait_summary();
    select_waits_.emplace(current_thread_slot_, std::move(wait));
    thread_blocked_ = true;
    return { };
}

std::optional<bool> Arm64DarwinKernel::select_ready(int fd,
    SelectInterest interest, std::uint64_t now, std::uint32_t frequency)
{
    if (const auto queue = kqueues_.find(fd); queue != kqueues_.end()) {
        return interest == SelectInterest::Read &&
               collect_kevents(*queue->second, 0, 1, now, frequency, true).first != 0;
    }
    if (const auto file = files_.find(fd); file != files_.end()) {
        if (file->second.description->hfs_device_offset.has_value())
            return interest != SelectInterest::Exception;
        if (const auto& watch = file->second.description->fsevent_watch()) {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            return interest == SelectInterest::Read && (watch->dropped || !watch->queue.empty());
        }
        constexpr std::array<short, 3> poll_interests { POLLIN, POLLOUT, POLLPRI };
        const auto requested = poll_interests[static_cast<std::size_t>(interest)];
        const auto result_flags = interest == SelectInterest::Exception
                                      ? requested : requested | POLLHUP | POLLERR;
        pollfd status { file->second.descriptor(), requested, 0 };
        return ::poll(&status, 1, 0) > 0 && (status.revents & result_flags) != 0;
    }
    if (const auto socket = sockets_.find(fd); socket != sockets_.end()) {
        return interest != SelectInterest::Exception &&
               socket_kevent_ready(*socket->second.socket,
                   interest == SelectInterest::Read).has_value();
    }
    if (const auto console = console_fds_.find(fd); console != console_fds_.end()) {
        return interest == (console->second == 0
                ? SelectInterest::Read : SelectInterest::Write);
    }
    return std::nullopt;
}

std::optional<Arm64DarwinKernel::ReturnValue> Arm64DarwinKernel::collect_select(
    const SelectWait& wait, std::uint64_t now)
{
    const auto words = (wait.descriptors + 31U) / 32U;
    decltype(wait.requested) results { };
    std::uint32_t count = 0;
    for (std::size_t set = 0; set < wait.addresses.size(); ++set) {
        if (!wait.addresses[set])
            continue;
        for (std::uint32_t word = 0; word < words; ++word) {
            auto pending = wait.requested[set][word];
            while (pending != 0) {
                const auto bit = static_cast<std::uint32_t>(std::countr_zero(pending));
                const auto fd = static_cast<int>(word * 32U + bit);
                pending &= pending - 1U;
                const auto ready = select_ready(fd, static_cast<SelectInterest>(set),
                    now, wait.frequency);
                if (!ready)
                    return ReturnValue::failure(error::bad_file_descriptor);
                if (*ready) {
                    results[set][word] |= std::uint32_t { 1 } << bit;
                    ++count;
                }
            }
        }
    }
    if (count == 0 && (!wait.deadline || *wait.deadline > now))
        return std::nullopt;

    for (const auto address : wait.addresses) {
        if (address != 0 && words != 0 &&
            !memory_.accessible(address, words * sizeof(std::uint32_t),
                MemoryPermission::Write))
            return ReturnValue::failure(error::bad_address);
    }
    for (std::size_t set = 0; set < wait.addresses.size(); ++set) {
        const auto address = wait.addresses[set];
        if (address == 0 || words == 0)
            continue;
        if (!memory_.write(address, std::as_bytes(std::span { results[set] }.first(words))))
            return ReturnValue::failure(error::bad_address);
    }
    return ReturnValue { .first = count };
}

Arm64WaitSources Arm64DarwinKernel::wait_sources() const
{
    // Work requests can change independently of the wait maps.
    const auto with_workitems = [&](Arm64WaitSources sources) {
        sources.host |= pthread_runtime_.has_pending_workitems();
        return sources;
    };
    if (cached_sources_)
        return with_workitems(*cached_sources_);
    Arm64WaitSources sources;
    sources.host =
        !socket_connect_waits_.empty() ||
        std::ranges::any_of(socket_read_waits_,
            [](const auto& entry) { return entry.second.socket->host != nullptr; });
    sources.guest_io = !fsevent_read_waits_.empty() || !socket_read_waits_.empty() ||
        !socket_message_waits_.empty() || !socket_accept_waits_.empty() ||
        !file_lock_waits_.empty() || !record_lock_waits_.empty() ||
        !child_waits_.empty() || !signal_suspends_.empty();
    sources.mach_send = !mach_send_waits_.empty();
    const auto watch = [&](const auto& queue) {
        if (!queue || !queue->negative.valid || queue->negative.pid != pid()) {
            sources.host = true;
            return;
        }
        const auto& scan = queue->negative;
        sources.host |= !scan.dynamic_notes.empty();
        sources.guest_io |= scan.tracks_guest_io;
        sources.notifications |= scan.tracks_notifications;
        sources.vnode |= scan.tracks_vnode;
        sources.ports.merge(scan.mach_dependencies);
    };
    if (workqueue_kqueue_)
        watch(workqueue_kqueue_);
    for (const auto& [slot, wait] : kevent_waits_)
        watch(wait.queue.lock());
    for (const auto& [slot, wait] : select_waits_) {
        for (std::size_t word = 0; word < (wait.descriptors + 31U) / 32U; ++word) {
            auto bits = wait.requested[0][word] | wait.requested[1][word] |
                wait.requested[2][word];
            while (bits) {
                const auto fd = static_cast<int>(word * 32U) + std::countr_zero(bits);
                bits &= bits - 1U;
                sources.guest_io = true;
                if (const auto queue = kqueues_.find(fd); queue != kqueues_.end())
                    watch(queue->second);
                else if (const auto socket = sockets_.find(fd); socket != sockets_.end())
                    sources.host |= !socket_readiness_uses_guest_io(*socket->second.socket);
                else if (const auto file = files_.find(fd); file != files_.end())
                    sources.host |= !file->second.description->fsevent_watch();
            }
        }
    }
    cached_sources_ = sources;
    return with_workitems(sources);
}

bool Arm64DarwinKernel::kevents_clean(std::uint64_t now) const
{
    if (!empty_kevents_)
        return false;
    const auto& scan = *empty_kevents_;
    return (!scan.deadline || now < *scan.deadline) &&
        (!scan.mach || *scan.mach == shared_state_->mach_queue_generation_snapshot()) &&
        (!scan.io || *scan.io == shared_state_->guest_io_event_generation_snapshot()) &&
        (!scan.files || *scan.files == shared_state_->guest_file_generation_registry->mutation_generation()) &&
        (!scan.notifications || (shared_state_->kevent_notifications &&
            *scan.notifications == shared_state_->kevent_notifications->generation()));
}

void Arm64DarwinKernel::collect_ready_kevents_locked(
    std::uint64_t now, Arm64WakeMask mask, std::vector<Arm64ThreadWake>& ready)
{
    using M = Arm64WakeMask;
    if (kevents_clean(now))
        return;
    empty_kevents_.reset();
    const auto first_wake = ready.size();
    const auto task = process_->pid;
    // Retain a task-wide negative only when every wait is covered. Stamps
    // come from the actual scans, never a fresh sample after an I/O race.
    EmptyKevents empty;
    bool cacheable = select_waits_.empty();
    const auto remember = [&](std::optional<std::uint64_t>& stamp, std::uint64_t value) {
        if (stamp && *stamp != value)
            cacheable = false;
        stamp = value;
    };
    const auto earlier = [&](std::uint64_t tick) {
        if (!empty.deadline || tick < *empty.deadline)
            empty.deadline = tick;
    };
    for (const auto& [slot, wait] : kevent_waits_) {
        const auto queue = wait.queue.lock();
        const bool timed_out = wait.deadline && *wait.deadline <= now;
        const auto skipped = [&] {
            if (!queue || timed_out || queue->may_watch_queues || intersects(mask, M::Direct))
                return false;
            auto& scan = queue->negative;
            return scan.dynamic_notes.empty() && scan.timers_current(task, now, wait.frequency) &&
                !(scan.tracks_mach && intersects(mask, M::Mach)) &&
                !(scan.tracks_guest_io && intersects(mask, M::Io)) &&
                !(scan.tracks_notifications && intersects(mask, M::Notes)) &&
                !(scan.tracks_vnode && intersects(mask, M::Files)) &&
                (!intersects(mask, M::Deadline) ||
                    scan.sources_current(*shared_state_, shared_state_->mach_queue_generation_snapshot()));
        }();
        if (!skipped) {
            const auto result = queue ? collect_kevents(*queue, wait.address, wait.capacity,
                now, wait.frequency, false, slot) : ReturnValue::failure(error::bad_file_descriptor);
            if (result.error || result.first || timed_out) {
                ready.push_back({ slot, result.error != 0 ? result.error : result.first,
                    result.error != 0 });
                cacheable = false;
                continue;
            }
        }
        if (!cacheable || !queue)
            continue;
        const auto& scan = queue->negative;
        if (queue->may_watch_queues || !scan.dynamic_notes.empty() ||
            !scan.timers_current(task, now, wait.frequency)) {
            cacheable = false;
            continue;
        }
        if (wait.deadline)
            earlier(*wait.deadline);
        if (scan.timer_deadline)
            earlier(scan.timer_tick);
        if (scan.tracks_mach)
            remember(empty.mach, scan.mach_generation);
        if (scan.tracks_guest_io)
            remember(empty.io, scan.guest_io_generation);
        if (scan.tracks_vnode)
            remember(empty.files, scan.file_generation);
        if (scan.tracks_notifications)
            remember(empty.notifications, scan.notification_generation);
    }
    if (cacheable)
        empty_kevents_ = empty;
    if (ready.size() != first_wake) {
        invalidate_wait_summary();
        erase_woken_slots(kevent_waits_, std::span { ready }.subspan(first_wake));
    }
    for (auto entry = select_waits_.begin(); entry != select_waits_.end();) {
        const auto result = collect_select(entry->second, now);
        if (!result) {
            ++entry;
            continue;
        }
        ready.push_back({ entry->first,
            result->error != 0 ? result->error : result->first,
            result->error != 0 });
        invalidate_wait_summary();
        entry = select_waits_.erase(entry);
    }
}

std::optional<std::uint64_t> Arm64DarwinKernel::next_kevent_deadline() const
{
    std::optional<std::uint64_t> deadline;
    const auto consider = [&](std::uint64_t candidate) {
        if (!deadline || candidate < *deadline)
            deadline = candidate;
    };
    std::set<std::pair<const Kqueue*, std::uint32_t>> visited;
    const auto consider_timers = [&](const auto& self, const Kqueue& queue,
                                     std::uint32_t frequency) -> void {
        // A complete empty scan records the earliest enabled local timer. A
        // child queue can change independently, so always visit nested queues.
        if (!queue.may_watch_queues && (!queue.may_have_timers || queue.negative.valid)) {
            if (queue.negative.timer_deadline && queue.negative.valid) {
                const auto& scan = queue.negative;
                consider(scan.timer_frequency == frequency ? scan.timer_tick :
                    convert_time(*scan.timer_deadline, nanoseconds_per_second, frequency, true));
            }
            return;
        }
        if (!visited.emplace(&queue, frequency).second)
            return;
        for (const auto& note : queue.registrations) {
            if (!note.enabled)
                continue;
            if (note.timer) {
                if (const auto timer = note.timer->deadline())
                    consider(convert_time(*timer, nanoseconds_per_second,
                        frequency, true));
            }
            if (note.watched_queue)
                self(self, *note.watched_queue, frequency);
        }
    };
    if (workqueue_kqueue_)
        consider_timers(
            consider_timers, *workqueue_kqueue_, arm64_counter_frequency);
    for (const auto& [slot, wait] : kevent_waits_) {
        if (wait.deadline)
            consider(*wait.deadline);
        if (const auto queue = wait.queue.lock())
            consider_timers(consider_timers, *queue, wait.frequency);
    }
    for (const auto& [slot, wait] : select_waits_) {
        if (wait.deadline)
            consider(*wait.deadline);
        constexpr auto read_set = static_cast<std::size_t>(SelectInterest::Read);
        if (kqueues_.empty() || !wait.addresses[read_set])
            continue;
        const auto& reads = wait.requested[read_set];
        for (std::size_t word = 0; word < (wait.descriptors + 31U) / 32U; ++word) {
            for (auto bits = reads[word]; bits; bits &= bits - 1U) {
                const auto fd = static_cast<int>(word * 32U) + std::countr_zero(bits);
                if (const auto queue = kqueues_.find(fd); queue != kqueues_.end())
                    consider_timers(consider_timers, *queue->second, wait.frequency);
            }
        }
    }
    return deadline;
}

void Arm64DarwinKernel::forget_kevent_descriptor(int fd)
{
    if (workqueue_kqueue_ || !kevent_waits_.empty() || !select_waits_.empty())
        invalidate_wait_summary();
    const auto forget = [&](const auto& queue) {
        // Most dispatch queues have no fd filters. For larger mixed queues
        // the existing registration index can also prove a close irrelevant.
        if (!queue->may_watch_descriptors)
            return;
        const auto ident = static_cast<std::uint64_t>(fd);
        if (!queue->may_watch_specific_descriptors && !queue->indices.empty() &&
            !queue->indices.contains({ ident, filter_read }) &&
            !queue->indices.contains({ ident, filter_write }) &&
            !queue->indices.contains({ ident, filter_vnode }))
            return;
        if (std::erase_if(queue->registrations, [&](const auto& note) {
                return note.ident == ident &&
                       (note.filter == filter_read || note.filter == filter_write ||
                           note.filter == filter_vnode);
            }) != 0) {
            queue->negative.drop_index();
            queue->reindex();
            queue->negative.valid = false;
        }
    };
    if (workqueue_kqueue_)
        forget(workqueue_kqueue_);
    for (auto& [number, queue] : kqueues_)
        forget(queue);
}

} // namespace ilemu
