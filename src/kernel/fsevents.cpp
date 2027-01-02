/* SPDX-License-Identifier: GPL-3.0-or-later */
// Bounded process-shared subscriptions; wire format follows XNU 2050.
#include "kernel/fsevents.hpp"

#include <algorithm>
#include <utility>

namespace ilemu {
namespace {
    template<class T> void append(std::vector<std::byte>& out, T value)
    {
        for (std::size_t i = 0; i < sizeof(T); ++i)
            out.push_back(static_cast<std::byte>(value >> (i * 8U)));
    }

    template<class T> void argument(std::vector<std::byte>& out,
        std::uint16_t type, T value)
    {
        append(out, type);
        append(out, static_cast<std::uint16_t>(sizeof(T)));
        append(out, value);
    }

    void append_path(std::vector<std::byte>& out, const FseventPath& path,
        bool compact)
    {
        // XNU MAXPATHLEN includes the trailing NUL.
        const auto length = std::min<std::size_t>(path.path.size(), 1023);
        append(out, std::uint16_t {2}); // FSE_ARG_STRING
        append(out, static_cast<std::uint16_t>(length + 1));
        for (std::size_t i = 0; i < length; ++i)
            out.push_back(static_cast<std::byte>(path.path[i]));
        out.push_back(std::byte {});
        if (!path.info)
            return;
        const auto& info = *path.info;
        const auto mode = info.mode |
            (length != path.path.size() ? 1U << 28U : 0U);
        if (compact) {
            append(out, std::uint16_t {12}); // FSE_ARG_FINFO
            append(out, std::uint16_t {24});
            append(out, info.inode);
            append(out, info.device);
            append(out, mode);
            append(out, info.uid);
            append(out, info.gid);
        } else {
            argument(out, 9, info.device);
            // XNU's kernel ino_t is the legacy 32-bit type; compact FINFO
            // carries ino64_t independently of the user's stat ABI.
            argument(out, 7, static_cast<std::uint32_t>(info.inode));
            argument(out, 10, mode);
            argument(out, 8, info.uid);
            argument(out, 11, info.gid);
        }
    }

    std::vector<std::byte> encode(const FseventRecord& record, bool compact)
    {
        std::vector<std::byte> out;
        out.reserve(128 + record.source.path.size() +
            (record.destination ? record.destination->path.size() : 0));
        append(out, static_cast<std::uint32_t>(record.type));
        append(out, record.pid);
        append_path(out, record.source, compact);
        if (record.destination)
            append_path(out, *record.destination, compact);
        argument(out, 5, record.timestamp);
        append(out, std::uint16_t {0xb33f});
        return out;
    }

    bool excluded(const std::vector<std::uint32_t>& devices,
        const FseventRecord& event)
    {
        const auto device = event.source.info ? event.source.info->device : 0;
        return std::find(devices.begin(), devices.end(), device) != devices.end();
    }
}

FseventRead::FseventRead(std::weak_ptr<FseventSubscription> subscription)
    : subscription_ {std::move(subscription)} {}

FseventRead::~FseventRead()
{
    if (const auto subscription = subscription_.lock()) {
        const std::lock_guard lock {subscription->mutex_};
        subscription->reading_ = false;
    }
}

FseventRead::Result FseventRead::read(std::size_t maximum,
    const std::function<bool(std::span<const std::byte>)>& copy)
{
    if (maximum < 2048)
        return {true, 22, 0}; // fmod_watch: EINVAL
    const auto subscription = subscription_.lock();
    if (!subscription)
        return {true, 0, 0}; // last close drains a sleeping reader
    const std::lock_guard lock {subscription->mutex_};
    auto& queue = subscription->queue_;
    if (waiting_ && observed_notification_ == subscription->notification_generation_)
        return {};
    // Device exclusions can change after events have been queued.
    while (!queue.empty() && excluded(subscription->excluded_devices_, *queue.front()))
        queue.pop_front();
    if (queue.empty() && !subscription->dropped_) {
        waiting_ = true;
        observed_notification_ = subscription->notification_generation_;
        return {};
    }
    std::vector<std::byte> bytes;
    bytes.reserve(std::min<std::size_t>(maximum, 65536));
    if (subscription->dropped_) {
        append(bytes, std::uint32_t {999});
        append(bytes, std::uint32_t {});
        append(bytes, std::uint16_t {0xb33f});
    }
    std::size_t consumed = 0;
    for (const auto& event : queue) {
        if (excluded(subscription->excluded_devices_, *event)) {
            ++consumed;
            continue;
        }
        const auto encoded = encode(*event, subscription->compact_);
        if (encoded.size() > maximum - bytes.size())
            break;
        bytes.insert(bytes.end(), encoded.begin(), encoded.end());
        ++consumed;
    }
    // Preserve the first complete event if it cannot fit in the user's buffer.
    if (bytes.empty())
        return {true, 0, 0};
    if (!copy(bytes))
        return {true, 14, 0};
    while (consumed-- != 0)
        queue.pop_front();
    subscription->dropped_ = false;
    ++subscription->queue_generation_;
    subscription->generation_->fetch_add(1, std::memory_order_release);
    return {true, 0, static_cast<std::uint32_t>(bytes.size())};
}

FseventSubscription::FseventSubscription(std::span<const std::byte> actions,
    std::size_t capacity, std::shared_ptr<std::atomic_uint64_t> generation)
    : capacity_ {capacity}, generation_ {std::move(generation)}
{
    for (std::size_t i = 0; i < std::min(actions.size(), actions_.size()); ++i)
        actions_[i] = static_cast<std::int8_t>(actions[i]);
}

FseventSubscription::~FseventSubscription()
{
    generation_->fetch_add(1, std::memory_order_release);
}

FseventSubscription::State FseventSubscription::state() const
{
    const std::lock_guard lock {mutex_};
    return {static_cast<std::uint32_t>(queue_.size() + (dropped_ ? 1 : 0)),
        queue_generation_, current_id_, notification_generation_};
}

std::shared_ptr<FseventRead> FseventSubscription::begin_read()
{
    const std::lock_guard lock {mutex_};
    if (reading_)
        return {};
    auto read = std::shared_ptr<FseventRead> {new FseventRead {weak_from_this()}};
    reading_ = true;
    return read;
}

void FseventSubscription::set_compact()
{
    const std::lock_guard lock {mutex_};
    compact_ = true;
}

void FseventSubscription::set_extended()
{
    const std::lock_guard lock {mutex_};
    // Uncombined events have no extended high-bit flags to add.
    extended_ = true;
}

void FseventSubscription::exclude_devices(std::vector<std::uint32_t> devices)
{
    const std::lock_guard lock {mutex_};
    excluded_devices_ = std::move(devices);
    // XNU applies a changed device filter again while reading retained
    // records; changing the filter itself does not publish a new event.
}

std::shared_ptr<FseventSubscription> Fsevents::subscribe(
    std::span<const std::byte> actions, std::int32_t queue_depth)
{
    const std::lock_guard lock {mutex_};
    std::erase_if(subscriptions_, [](const auto& weak) {return weak.expired();});
    if (subscriptions_.size() >= 8)
        return {};
    // XNU's circular queue reserves one entry to distinguish full and empty.
    const auto depth = queue_depth <= 0 || queue_depth > 409600
        ? 4096 : queue_depth;
    auto subscription = std::shared_ptr<FseventSubscription> {
        new FseventSubscription {actions, static_cast<std::size_t>(depth - 1), generation_}};
    subscriptions_.push_back(subscription);
    std::uint32_t types = 0;
    for (std::size_t i = 0; i < subscription->actions_.size(); ++i) {
        if (subscription->actions_[i] == 1)
            types |= 1U << i;
    }
    interested_types_.fetch_or(types, std::memory_order_release);
    return subscription;
}

bool Fsevents::interested(FseventType type) const
{
    const auto index = static_cast<std::uint32_t>(type);
    if (index >= 11)
        return false;
    // Last close may leave a conservative bit until the next publication
    // prunes weak entries. No mutation metadata work occurs before subscribe.
    return (interested_types_.load(std::memory_order_acquire) & (1U << index)) != 0;
}

void Fsevents::publish(FseventRecord event)
{
    const auto index = static_cast<std::uint32_t>(event.type);
    if (index >= 11)
        return;
    const std::lock_guard lock {mutex_};
    std::shared_ptr<const FseventRecord> shared;
    while (!records_.empty() && records_.front().first.expired()) {
        retained_slots_ -= records_.front().second;
        records_.pop_front();
    }
    const auto slots = event.destination ? 2U : 1U;
    if (retained_slots_ + slots > 4096) {
        std::erase_if(records_, [&](const auto& retained) {
            if (!retained.first.expired())
                return false;
            retained_slots_ -= retained.second;
            return true;
        });
    }
    if (retained_slots_ + slots > 4096) {
        // XNU's bounded event zone drops the new event and notifies every
        // watcher of the gap without discarding their older queued records.
        for (const auto& weak : subscriptions_) {
            if (const auto subscription = weak.lock()) {
                const std::lock_guard queue_lock {subscription->mutex_};
                subscription->dropped_ = true;
                ++subscription->queue_generation_;
                ++subscription->notification_generation_;
            }
        }
        generation_->fetch_add(1, std::memory_order_release);
        return;
    }
    std::uint32_t types = 0;
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();) {
        const auto subscription = it->lock();
        if (!subscription) {
            it = subscriptions_.erase(it);
            continue;
        }
        ++it;
        for (std::size_t i = 0; i < subscription->actions_.size(); ++i) {
            if (subscription->actions_[i] == 1)
                types |= 1U << i;
        }
        if (subscription->actions_[index] != 1)
            continue;
        const std::lock_guard queue_lock {subscription->mutex_};
        if (excluded(subscription->excluded_devices_, event))
            continue;
        subscription->current_id_ = std::max(subscription->current_id_, event.timestamp);
        if (subscription->queue_.size() >= subscription->capacity_) {
            subscription->dropped_ = true;
        } else {
            if (!shared) {
                shared = std::make_shared<const FseventRecord>(event);
                records_.emplace_back(shared, slots);
                retained_slots_ += slots;
            }
            subscription->queue_.push_back(shared);
        }
        ++subscription->queue_generation_;
        // XNU wakes immediately above MAX_NUM_PENDING or on overflow;
        // smaller batches share the real ten-millisecond delivery timer.
        if (subscription->dropped_ || subscription->queue_.size() > 16) {
            ++subscription->notification_generation_;
            generation_->fetch_add(1, std::memory_order_release);
        } else if (delivery_deadline_.load(std::memory_order_relaxed) == 0) {
            delivery_deadline_.store(event.timestamp + 10'000'000ULL,
                std::memory_order_release);
        }
    }
    interested_types_.store(types, std::memory_order_release);
}

std::optional<std::uint64_t> Fsevents::next_deadline() const
{
    const auto deadline = delivery_deadline_.load(std::memory_order_acquire);
    return deadline != 0 ? std::optional {deadline} : std::nullopt;
}

bool Fsevents::service(std::uint64_t now)
{
    const auto deadline = delivery_deadline_.load(std::memory_order_acquire);
    if (deadline == 0 || now < deadline)
        return false;
    const std::lock_guard lock {mutex_};
    const auto current = delivery_deadline_.load(std::memory_order_relaxed);
    if (current == 0 || now < current)
        return false;
    delivery_deadline_.store(0, std::memory_order_release);
    for (const auto& weak : subscriptions_) {
        if (const auto subscription = weak.lock()) {
            const std::lock_guard queue_lock {subscription->mutex_};
            if (!subscription->queue_.empty() || subscription->dropped_)
                ++subscription->notification_generation_;
        }
    }
    generation_->fetch_add(1, std::memory_order_release);
    return true;
}

std::uint64_t Fsevents::generation() const noexcept
{
    return generation_->load(std::memory_order_acquire);
}

} // namespace ilemu
