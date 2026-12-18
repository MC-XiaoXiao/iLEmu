// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "foundation/camera_input.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>

namespace ilemu {
namespace {
    using Clock = std::chrono::steady_clock;
    constexpr unsigned index(CameraFacing facing)
    {
        return static_cast<unsigned>(facing);
    }
    struct Channel {
        CameraDeviceDescriptor device;
        CameraStreamConfig config;
        unsigned leases { };
        bool failed { };
        std::uint64_t published { };
        Clock::time_point received { };
        // The ISP, display and encoder can each pin a different exposure.
        // Allocate slots on demand and leave one free for the producer.
        std::array<std::shared_ptr<CameraFrameView>, 7> slots;
        CameraFrameSnapshot latest;
        std::vector<std::weak_ptr<CameraInput::FrameHandler>> listeners;
    };
}

class CameraStreamLease {
public:
    explicit CameraStreamLease(std::function<void()> release)
        : release_(std::move(release))
    {
    }
    ~CameraStreamLease() { release_(); }

private:
    std::function<void()> release_;
};

struct CameraInput::State {
    mutable std::mutex mutex;
    std::array<Channel, index(CameraFacing::Count)> channels;
    std::shared_ptr<CameraStreamController> controller;
    std::uint64_t generation { };
    std::deque<std::function<void()>> pending;
    bool dispatching { };

    // Serialize transitions, including reentrant callbacks, outside the lock.
    void drain(std::unique_lock<std::mutex>& lock)
    {
        if (dispatching)
            return;
        dispatching = true;
        while (!pending.empty()) {
            auto call = std::move(pending.front());
            pending.pop_front();
            lock.unlock();
            call();
            lock.lock();
        }
        dispatching = false;
    }
    void open(CameraFacing f)
    {
        channels[index(f)].failed = false;
        if (controller && controller->on_open_stream)
            pending.emplace_back(
                [c = controller, f, config = channels[index(f)].config] {
                    c->on_open_stream(f, config);
                });
    }
    void close(CameraFacing f)
    {
        if (controller && controller->on_close_stream)
            pending.emplace_back(
                [c = controller, f] { c->on_close_stream(f); });
    }
};

CameraInput::CameraInput()
    : state_(std::make_shared<State>())
{
}

void CameraInput::reset()
{
    auto& s = *state_;
    std::unique_lock lock { s.mutex };
    for (unsigned i = 0; i < s.channels.size(); ++i)
        if (s.channels[i].leases)
            s.close(static_cast<CameraFacing>(i));
    ++s.generation;
    s.channels = { };
    s.controller.reset();
    s.drain(lock);
}

void CameraInput::set_controller(
    std::shared_ptr<CameraStreamController> controller)
{
    auto& s = *state_;
    std::unique_lock lock { s.mutex };
    if (controller == s.controller)
        return;
    for (unsigned i = 0; i < s.channels.size(); ++i)
        if (s.channels[i].leases)
            s.close(static_cast<CameraFacing>(i));
    s.controller = std::move(controller);
    for (unsigned i = 0; i < s.channels.size(); ++i)
        if (s.channels[i].leases)
            s.open(static_cast<CameraFacing>(i));
    s.drain(lock);
}

void CameraInput::set_device(CameraFacing f, CameraDeviceDescriptor d)
{
    if (f >= CameraFacing::Count)
        return;
    std::lock_guard lock { state_->mutex };
    auto& ch = state_->channels[index(f)];
    ch.device = d;
    if (!d.available) {
        ch.failed = false;
        ch.latest.reset();
        ch.slots = { };
    }
}

CameraDeviceDescriptor CameraInput::device(CameraFacing f) const
{
    std::lock_guard lock { state_->mutex };
    return f < CameraFacing::Count ? state_->channels[index(f)].device
                                   : CameraDeviceDescriptor { };
}

void CameraInput::prepare_stream(CameraFacing f, CameraStreamConfig config)
{
    auto& s = *state_;
    std::unique_lock lock { s.mutex };
    if (f >= CameraFacing::Count || !s.channels[index(f)].device.available ||
        !s.controller || !s.controller->on_prepare_stream ||
        std::ranges::any_of(
            s.channels, [](const auto& ch) { return ch.leases; }))
        return;
    s.pending.emplace_back(
        [c = s.controller, f, config] { c->on_prepare_stream(f, config); });
    s.drain(lock);
}

std::shared_ptr<CameraStreamLease> CameraInput::acquire_stream(
    CameraFacing f, CameraStreamConfig config)
{
    if (f >= CameraFacing::Count)
        return { };
    auto s = state_;
    std::unique_lock lock { s->mutex };
    auto lease =
        std::make_shared<CameraStreamLease>([s, f, generation = s->generation] {
            std::unique_lock guard { s->mutex };
            if (s->generation != generation)
                return;
            if (--s->channels[index(f)].leases == 0)
                s->close(f);
            s->drain(guard);
        });
    auto& ch = s->channels[index(f)];
    if (ch.leases++ == 0) {
        ch.config = config;
        s->open(f);
    } else if (config.width > ch.config.width ||
               config.height > ch.config.height || config.fps > ch.config.fps) {
        ch.config = { std::max(config.width, ch.config.width),
            std::max(config.height, ch.config.height),
            std::max(config.fps, ch.config.fps) };
        s->open(f);
    }
    s->drain(lock);
    return lease;
}

void CameraInput::request_still(CameraFacing f, unsigned w, unsigned h)
{
    auto& s = *state_;
    std::unique_lock lock { s.mutex };
    if (f >= CameraFacing::Count || !s.channels[index(f)].leases ||
        !s.controller || !s.controller->on_request_still)
        return;
    s.pending.emplace_back(
        [c = s.controller, f, w, h] { c->on_request_still(f, w, h); });
    s.drain(lock);
}

bool CameraInput::publish_nv12(CameraFacing f, unsigned w, unsigned h,
    unsigned orientation, std::uint64_t timestamp,
    std::span<const std::uint8_t> y, unsigned ys,
    std::span<const std::uint8_t> u, std::span<const std::uint8_t> v,
    unsigned stride, unsigned step)
{
    if (f >= CameraFacing::Count || !w || !h || ((w | h) & 1U) || w > 8192 ||
        h > 8192 || orientation >= 360 || orientation % 90 || !timestamp ||
        !step || ys < w || y.size() < std::uint64_t(h - 1) * ys + w)
        return false;
    const auto row = std::uint64_t(w / 2 - 1) * step + 1;
    if (stride < row ||
        std::min(u.size(), v.size()) < std::uint64_t(h / 2 - 1) * stride + row)
        return false;

    auto& s = *state_;
    std::unique_lock lock { s.mutex };
    auto& ch = s.channels[index(f)];
    if (!ch.device.available ||
        (ch.latest && timestamp <= ch.latest->timestamp_ns))
        return false;
    std::shared_ptr<CameraFrameView> slot;
    for (auto& candidate : ch.slots) {
        if (!candidate)
            candidate = std::make_shared<CameraFrameView>();
        if (candidate.use_count() == 1) {
            slot = candidate;
            break;
        }
    }
    if (!slot)
        return false; // All slots pinned. Never wait for a reader.
    lock.unlock();
    slot->width = w;
    slot->height = h;
    slot->facing = f;
    slot->sensor_orientation_degrees = orientation;
    slot->timestamp_ns = timestamp;
    slot->bytes.resize(w * h * 3 / 2);
    auto* out = slot->bytes.data();
    const auto copy_rows = [w](std::uint8_t* dst, const std::uint8_t* src,
                               unsigned pitch, unsigned rows) {
        if (pitch == w) {
            std::memcpy(dst, src, std::size_t(w) * rows);
            return;
        }
        for (unsigned i = 0; i < rows; ++i)
            std::memcpy(dst + i * w, src + std::size_t(i) * pitch, w);
    };
    copy_rows(out, y.data(), ys, h);
    out += w * h;
    // Camera2 often returns two views of the same interleaved plane.
    // Only use the full row if it fits the first view, including its
    // possibly unpadded last byte. Keep independent and planar views valid.
    const auto required = std::uint64_t(h / 2 - 1) * stride + w;
    if (step == 2 && stride >= w && u.size() >= required &&
        u.data() + 1 == v.data()) {
        copy_rows(out, u.data(), stride, h / 2);
    } else if (step == 2 && stride >= w && v.size() >= required &&
               v.data() + 1 == u.data()) {
        for (unsigned i = 0; i < h / 2; ++i) {
            const auto* in = v.data() + std::size_t(i) * stride;
            for (unsigned x = 0; x < w; x += 2) {
                out[x] = in[x + 1];
                out[x + 1] = in[x];
            }
            out += w;
        }
    } else {
        for (unsigned i = 0; i < h / 2; ++i) {
            const auto offset = std::size_t(i) * stride;
            for (unsigned x = 0; x < w / 2; ++x) {
                *out++ = u[offset + x * step];
                *out++ = v[offset + x * step];
            }
        }
    }
    lock.lock();
    if (!ch.device.available ||
        std::find(ch.slots.begin(), ch.slots.end(), slot) == ch.slots.end() ||
        (ch.latest && timestamp <= ch.latest->timestamp_ns))
        return false;
    ch.failed = false;
    slot->sequence = ++ch.published;
    ch.received = Clock::now();
    ch.latest = slot;
    if (!ch.listeners.empty()) {
        std::vector<std::shared_ptr<FrameHandler>> handlers;
        for (auto& weak : ch.listeners)
            if (auto listener = weak.lock())
                handlers.push_back(std::move(listener));
        lock.unlock();
        for (auto& handler : handlers)
            (*handler)(slot);
    }
    return true;
}

std::shared_ptr<void> CameraInput::subscribe(
    CameraFacing facing, FrameHandler handler)
{
    if (facing >= CameraFacing::Count || !handler)
        return { };
    auto subscriber = std::make_shared<FrameHandler>(std::move(handler));
    std::lock_guard lock { state_->mutex };
    auto& listeners = state_->channels[index(facing)].listeners;
    std::erase_if(listeners, [](const auto& weak) { return weak.expired(); });
    listeners.emplace_back(subscriber);
    return subscriber;
}

void CameraInput::clear_frames(CameraFacing f, bool failed)
{
    if (f >= CameraFacing::Count)
        return;
    std::lock_guard lock { state_->mutex };
    auto& ch = state_->channels[index(f)];
    ch.failed = failed;
    ch.latest.reset();
    // A producer copying outside the lock must not republish an old slot.
    ch.slots = { };
}

bool CameraInput::stream_failed(CameraFacing f) const
{
    std::lock_guard lock { state_->mutex };
    return f < CameraFacing::Count && state_->channels[index(f)].failed;
}

CameraFrameSnapshot CameraInput::acquire_latest(CameraFacing f) const
{
    if (f >= CameraFacing::Count)
        return { };
    std::lock_guard lock { state_->mutex };
    const auto& ch = state_->channels[index(f)];
    return Clock::now() - ch.received < std::chrono::seconds(1) ? ch.latest
                                                                : nullptr;
}

std::uint64_t CameraInput::published_frames(CameraFacing f) const
{
    if (f >= CameraFacing::Count)
        return 0;
    std::lock_guard lock { state_->mutex };
    const auto& ch = state_->channels[index(f)];
    return ch.published;
}

unsigned CameraInput::active_streams(CameraFacing f) const
{
    if (f >= CameraFacing::Count)
        return 0;
    std::lock_guard lock { state_->mutex };
    const auto& ch = state_->channels[index(f)];
    return ch.leases;
}

unsigned CameraInput::last_width(CameraFacing f) const
{
    if (f >= CameraFacing::Count)
        return 0;
    std::lock_guard lock { state_->mutex };
    const auto& ch = state_->channels[index(f)];
    return ch.latest ? ch.latest->width : 0;
}

unsigned CameraInput::last_height(CameraFacing f) const
{
    if (f >= CameraFacing::Count)
        return 0;
    std::lock_guard lock { state_->mutex };
    const auto& ch = state_->channels[index(f)];
    return ch.latest ? ch.latest->height : 0;
}

unsigned CameraInput::last_orientation(CameraFacing f) const
{
    if (f >= CameraFacing::Count)
        return 0;
    std::lock_guard lock { state_->mutex };
    const auto& ch = state_->channels[index(f)];
    return ch.latest ? ch.latest->sensor_orientation_degrees : 0;
}
} // namespace ilemu
