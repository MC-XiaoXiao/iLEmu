// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Represent shared guest HID event queues and their notification
// state.

#pragma once

#include "foundation/system_button_input.hpp"
#include "foundation/touch_input.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace ilemu {

class HidEventQueue {
public:
    HidEventQueue() = default;
    explicit HidEventQueue(std::function<bool(std::uint32_t)> launch_query)
        : launch_query_ { std::move(launch_query) }
    {
    }

    // The session knows the scanout owner. Bind its routing decision to the
    // accepted primary Down, so later display changes and extra fingers cannot
    // reclassify a gesture. The kernel owns the lifetime of the launch intent.
    void note_touch_target(bool system_ui) const
    {
        const std::lock_guard lock { mutex_ };
        next_down_on_system_ui_ = system_ui;
    }
    [[nodiscard]] bool system_ui_touch(std::uint64_t sequence) const
    {
        const std::lock_guard lock { mutex_ };
        return sequence && sequence == system_ui_touch_sequence_;
    }
    [[nodiscard]] bool matches_launch_gesture(std::uint32_t pid) const
    {
        // The query takes the Mach lock before inspecting the HID sequence.
        return launch_query_ && launch_query_(pid);
    }

    enum class ClientDelivery { Callback, NativeQueues };
    struct Consumer {
        std::uint32_t process;
        std::size_t processor;
        std::uint32_t system;
        bool keyboard_events { };
        bool digitizer_events { true };
        ClientDelivery client_delivery { ClientDelivery::Callback };
        std::uint32_t session_refcon { };
    };
    struct Observer {
        std::uint32_t process;
        std::size_t processor;
        std::uint32_t client;
        std::uint32_t callback;
        std::uint32_t target;
        std::uint32_t refcon;
        bool digitizer_events { };
    };
    struct KeyboardInput {
        std::uint32_t usage_page;
        std::uint32_t usage;
        bool down;
    };
    struct Acceleration {
        float x;
        float y;
        float z;
    };
    struct AmbientLight {
        std::uint32_t lux;
    };
    struct Contact {
        TouchInput input;
        std::uint32_t identity;
        // An unchanged contact is still in range at its reported position.
        bool changed;
        std::array<float, 2> origin { };
        std::uint32_t index { 1U };
    };
    struct Event {
        std::variant<TouchInput, KeyboardInput, Acceleration, AmbientLight>
            input;
        std::uint64_t timestamp;
        std::uint64_t input_sequence { };
        std::vector<Contact> contacts { };
        // Host age is independent of mach_absolute_time and its pacing.
        std::chrono::steady_clock::time_point pending_since {};
    };
    struct ObserverDelivery {
        Observer observer;
        Event event;
    };

    void open(Consumer consumer)
    {
        std::lock_guard lock { mutex_ };
        consumer_ = consumer;
        if (consumer.client_delivery == ClientDelivery::NativeQueues)
            observers_.clear();
        events_.clear();
        if (!has_digitizer_observer_locked())
            active_contacts_.clear();
        reset_native_touch_handoff_locked();
        refresh_pending_events_locked();
        receiver_generation_.fetch_add(1, std::memory_order_release);
    }
    void close(std::uint32_t process)
    {
        std::lock_guard lock { mutex_ };
        bool changed = false;
        if (consumer_ && consumer_->process == process) {
            consumer_.reset();
            events_.clear();
            reset_native_touch_handoff_locked();
            changed = true;
        }
        const auto removed = std::erase_if(observers_, [process](const ObserverState& state) {
            return state.observer.process == process;
        });
        if (changed || removed != 0U)
            receiver_generation_.fetch_add(1, std::memory_order_release);
        reset_unobserved_contacts_locked();
        refresh_pending_events_locked();
    }
    void observe(Observer observer)
    {
        std::lock_guard lock { mutex_ };
        // Native dispatch owns matching, connection state and delivery to
        // client queues. A direct callback would bypass that contract.
        if (consumer_ &&
            consumer_->client_delivery == ClientDelivery::NativeQueues)
            return;
        const auto existing = std::find_if(observers_.begin(), observers_.end(),
            [&](const ObserverState& state) {
                return state.observer.process == observer.process &&
                       state.observer.client == observer.client;
            });
        if (existing == observers_.end()) {
            observers_.push_back(ObserverState { observer, { } });
            receiver_generation_.fetch_add(1, std::memory_order_release);
            return;
        }
        if (existing->observer.processor != observer.processor)
            existing->events.clear();
        existing->observer = observer;
        reset_unobserved_contacts_locked();
        refresh_pending_events_locked();
        receiver_generation_.fetch_add(1, std::memory_order_release);
    }
    void unobserve(std::uint32_t process, std::uint32_t client)
    {
        std::lock_guard lock { mutex_ };
        const auto removed = std::erase_if(observers_, [&](const ObserverState& state) {
            return state.observer.process == process &&
                   state.observer.client == client;
        });
        if (removed != 0U)
            receiver_generation_.fetch_add(1, std::memory_order_release);
        reset_unobserved_contacts_locked();
        refresh_pending_events_locked();
    }
    [[nodiscard]] std::uint64_t receiver_generation_snapshot() const noexcept
    {
        return receiver_generation_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::optional<Consumer> consumer() const
    {
        std::lock_guard lock { mutex_ };
        return consumer_;
    }
    [[nodiscard]] bool enqueue(Event event, std::size_t* contact_count = nullptr)
    {
        std::lock_guard lock { mutex_ };
        const auto* touch = std::get_if<TouchInput>(&event.input);
        const auto primary =
            consumer_ && (!touch || consumer_->digitizer_events) &&
            (!std::holds_alternative<KeyboardInput>(event.input) ||
                             consumer_->keyboard_events);
        const auto observed = touch && has_digitizer_observer_locked();
        const bool system_ui_down = touch && touch->phase == TouchPhase::Down &&
            std::exchange(next_down_on_system_ui_, false);
        if (!primary && !observed)
            return false;
        if (touch) {
            if (event.pending_since == std::chrono::steady_clock::time_point {})
                event.pending_since = touch->host_sample_time.value_or(std::chrono::steady_clock::now());
            snapshot_contacts_locked(event, *touch);
            if (touch->phase == TouchPhase::Down && event.contacts.size() == 1)
                system_ui_touch_sequence_ = system_ui_down ? event.input_sequence : 0;
            if (contact_count)
                *contact_count = event.contacts.size();
            for (auto& state : observers_) {
                if (state.observer.digitizer_events)
                    append(state.events, event);
            }
        }
        if (primary)
            append(events_, std::move(event));
        events_pending_.store(true, std::memory_order_release);
        delivery_generation_.fetch_add(1, std::memory_order_release);
        return true;
    }
    [[nodiscard]] std::uint64_t delivery_generation_snapshot() const noexcept
    {
        return delivery_generation_.load(std::memory_order_acquire);
    }
    void redrive_pending(std::uint32_t process, std::size_t processor)
    {
        if (has_pending(process, processor))
            delivery_generation_.fetch_add(1, std::memory_order_release);
    }
    [[nodiscard]] std::optional<Event> take(
        std::uint32_t process, std::size_t processor)
    {
        std::lock_guard lock { mutex_ };
        if (!consumer_ || consumer_->process != process ||
            consumer_->processor != processor || events_.empty())
            return std::nullopt;
        prefer_recent_native_move_locked();
        auto event = std::move(events_.front());
        events_.pop_front();
        refresh_pending_events_locked();
        return event;
    }
    void note_native_touch_handoff(std::uint32_t process, std::size_t processor,
        const Event& event, bool delivered)
    {
        const auto* touch = std::get_if<TouchInput>(&event.input);
        if (!touch)
            return;
        std::lock_guard lock { mutex_ };
        if (!consumer_ || consumer_->process != process ||
            consumer_->processor != processor ||
            consumer_->client_delivery != ClientDelivery::NativeQueues)
            return;
        if (!delivered || event.contacts.size() != 1 ||
            touch->phase != TouchPhase::Move) {
            reset_native_touch_handoff_locked();
            if (delivered && event.contacts.size() == 1 &&
                touch->phase == TouchPhase::Down)
                last_native_touch_handoff_ = event;
            return;
        }
        if (!last_native_touch_handoff_ ||
            last_native_touch_handoff_->contacts.front().identity !=
                event.contacts.front().identity) {
            reset_native_touch_handoff_locked();
            return;
        }
        last_native_touch_handoff_ = event;
        if (native_touch_moves_delivered_ < initial_native_move_count)
            ++native_touch_moves_delivered_;
    }
    [[nodiscard]] std::optional<ObserverDelivery> take_observer(
        std::uint32_t process, std::size_t processor)
    {
        std::lock_guard lock { mutex_ };
        const auto observer = std::find_if(observers_.begin(), observers_.end(),
            [&](const ObserverState& state) {
                return state.observer.process == process &&
                       state.observer.processor == processor &&
                       !state.events.empty();
            });
        if (observer == observers_.end())
            return std::nullopt;
        ObserverDelivery delivery { observer->observer,
            std::move(observer->events.front()) };
        observer->events.pop_front();
        refresh_pending_events_locked();
        return delivery;
    }
    [[nodiscard]] bool has_pending_events() const
    {
        return events_pending_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::optional<std::size_t> pending_processor(
        std::uint32_t process) const
    {
        std::lock_guard lock { mutex_ };
        if (consumer_ && consumer_->process == process && !events_.empty())
            return consumer_->processor;
        const auto observer = std::find_if(observers_.begin(), observers_.end(),
            [&](const ObserverState& state) {
                return state.observer.process == process && !state.events.empty();
            });
        if (observer == observers_.end())
            return std::nullopt;
        return observer->observer.processor;
    }
    [[nodiscard]] bool has_pending(
        std::uint32_t process, std::size_t processor) const
    {
        std::lock_guard lock { mutex_ };
        if (consumer_ && consumer_->process == process &&
            consumer_->processor == processor && !events_.empty())
            return true;
        return std::any_of(observers_.begin(), observers_.end(),
            [&](const ObserverState& state) {
                return state.observer.process == process &&
                       state.observer.processor == processor &&
                       !state.events.empty();
            });
    }

    [[nodiscard]] bool has_receiver(std::uint32_t process, const auto& processors) const
    {
        if (processors.empty())
            return false;
        std::lock_guard lock { mutex_ };
        const auto matches = [&](const auto& receiver) {
            return receiver.process == process && processors.contains(receiver.processor);
        };
        if (consumer_ && matches(*consumer_))
            return true;
        return std::any_of(observers_.begin(), observers_.end(),
            [&](const ObserverState& state) {
                return matches(state.observer);
            });
    }

    [[nodiscard]] bool is_receiver(
        std::uint32_t process, std::size_t processor) const
    {
        std::lock_guard lock { mutex_ };
        if (consumer_ && consumer_->process == process &&
            consumer_->processor == processor) {
            return true;
        }
        return std::any_of(observers_.begin(), observers_.end(),
            [&](const ObserverState& state) {
                return state.observer.process == process &&
                       state.observer.processor == processor;
            });
    }

private:
    [[nodiscard]] bool has_digitizer_observer_locked() const
    {
        return std::any_of(observers_.begin(), observers_.end(),
            [](const ObserverState& state) {
                return state.observer.digitizer_events;
            });
    }

    void reset_unobserved_contacts_locked()
    {
        if ((!consumer_ || !consumer_->digitizer_events) &&
            !has_digitizer_observer_locked())
            active_contacts_.clear();
    }

    [[nodiscard]] Contact new_contact_locked(const TouchInput& input)
    {
        // Finger indices are small reusable slots. Identities distinguish
        // successive contacts that reuse the same slot.
        std::uint32_t index = 1U;
        while (std::any_of(active_contacts_.begin(), active_contacts_.end(),
            [index](const Contact& contact) { return contact.index == index; }))
            ++index;
        do {
            ++last_contact_identity_;
        } while (last_contact_identity_ == 0U ||
            std::any_of(active_contacts_.begin(), active_contacts_.end(),
                [this](const Contact& contact) {
                    return contact.identity == last_contact_identity_;
                }));
        return { input, last_contact_identity_, true, { input.x, input.y },
            index };
    }

    void snapshot_contacts_locked(Event& event, const TouchInput& input)
    {
        auto found = std::find_if(active_contacts_.begin(), active_contacts_.end(),
            [&input](const Contact& contact) {
                return contact.input.contact_id == input.contact_id;
            });
        // A receiver can open while a finger is already on the display.
        // Keep the identity from its first observed move through release.
        if (found == active_contacts_.end()) {
            active_contacts_.push_back(new_contact_locked(input));
            found = active_contacts_.end() - 1;
        }
        found->input = input;
        found->changed = true;
        if (input.phase == TouchPhase::Down)
            found->origin = { input.x, input.y };
        event.contacts = active_contacts_;
        if (input.phase == TouchPhase::Up || input.phase == TouchPhase::Cancel) {
            active_contacts_.erase(found);
        } else {
            found->input.phase = TouchPhase::Move;
            found->changed = false;
        }
    }

    // Keep the initial report history until the primary native transport has
    // handed off Down and two following moves. Raw handoff does not establish
    // that a downstream gesture recognizer has transitioned state.
    static constexpr unsigned initial_native_move_count = 2;

    void reset_native_touch_handoff_locked()
    {
        last_native_touch_handoff_.reset();
        native_touch_moves_delivered_ = 0;
    }

    // Compare a sample with the straight path between its neighbours at
    // the original report time. All three events are from the same finger.
    struct MoveCost {
        bool turn;
        double error_squared;
        // Prefer removing a straight sample, then minimize position error.
        auto operator<=>(const MoveCost&) const = default;
    };

    static MoveCost move_cost(const Event& before, const Event& sample,
        const Event& after)
    {
        const auto& a = std::get<TouchInput>(before.input);
        const auto& b = std::get<TouchInput>(sample.input);
        const auto& c = std::get<TouchInput>(after.input);
        const auto dx = static_cast<double>(b.x) - a.x;
        const auto dy = static_cast<double>(b.y) - a.y;
        const auto sx = static_cast<double>(c.x) - b.x;
        const auto sy = static_cast<double>(c.y) - b.y;
        const auto dot = dx * sx + dy * sy;
        const auto cross = dx * sy - dy * sx;
        const bool timed = before.timestamp < sample.timestamp &&
            sample.timestamp < after.timestamp;
        const auto fraction = timed
            ? static_cast<double>(sample.timestamp - before.timestamp) /
                static_cast<double>(after.timestamp - before.timestamp)
            : 0.5;
        const auto x = dx - (dx + sx) * fraction;
        const auto y = dy - (dy + sy) * fraction;
        return { dot < 0 || cross * cross > dot * dot / 16.0, x * x + y * y };
    }

    void prefer_recent_native_move_locked()
    {
        if (native_touch_moves_delivered_ < initial_native_move_count)
            return;
        const auto& last = *last_native_touch_handoff_;
        if (events_.size() < 3)
            return;
        const auto stale_before = std::chrono::steady_clock::now() - std::chrono::milliseconds { 14 };
        double path_error = 0;
        while (events_.size() >= 3) {
            const auto& first_event = events_[0];
            if (first_event.contacts.size() != 1 ||
                first_event.contacts.front().identity != last.contacts.front().identity ||
                !compatible_moves(first_event, events_[1]) ||
                !compatible_moves(first_event, events_[2]))
                return;

            // Keep two recent moves so a pan can continue after crossing its
            // recognition threshold, even if Up is already queued. A
            // rounded timestamp cannot establish the original velocity.
            if (last.timestamp >= first_event.timestamp ||
                first_event.timestamp >= events_[1].timestamp)
                return;
            const auto cost = move_cost(last, first_event, events_[1]);
            // Each replacement moves the line from the last handoff by
            // at most this distance over the previously skipped samples.
            path_error += std::sqrt(cost.error_squared);
            // Under backlog permit acceleration along a straight segment.
            // Keep turns and the two newest original samples for velocity.
            if (cost.turn || (first_event.pending_since >= stale_before && path_error > 0.5))
                return;
            events_.pop_front();
        }
    }

    void refresh_pending_events_locked()
    {
        events_pending_.store(!events_.empty() ||
            std::any_of(observers_.begin(), observers_.end(),
                [](const ObserverState& state) { return !state.events.empty(); }),
            std::memory_order_release);
    }
    static void append(std::deque<Event>& queue, Event event)
    {
        constexpr std::ptrdiff_t pending_move_limit = 4;
        if (!queue.empty() && compatible_moves(queue.back(), event)) {
            const auto& previous = std::get<TouchInput>(queue.back().input);
            const auto& current = std::get<TouchInput>(event.input);
            // Combine different fingers from one hardware sample. Two moves
            // of the same finger can also share a rounded SDL timestamp.
            if (current.host_sample_time &&
                current.host_sample_time == previous.host_sample_time &&
                std::none_of(queue.back().contacts.begin(), queue.back().contacts.end(),
                    [&current](const Contact& contact) {
                        return contact.changed &&
                            contact.input.contact_id == current.contact_id;
                    })) {
                merge_move_changes(event, queue.back());
                queue.back() = std::move(event);
                return;
            }
        }
        queue.push_back(std::move(event));
        const auto& newest = queue.back();
        if (queue.size() <= static_cast<std::size_t>(pending_move_limit) ||
            newest.contacts.size() != 1 || !is_move(newest))
            return;

        const auto first = queue.end() - (pending_move_limit + 1);
        if (!std::all_of(first, queue.end() - 1, [&newest](const Event& queued) {
                return compatible_moves(queued, newest);
            }))
            return;

        // Prefer retaining the first two recognition moves and the newest
        // pair. Even a run of reversals must fit, so protect both endpoints
        // and discard the least costly interior sample if the middle turns.
        const auto middle = first + 2;
        auto remove = middle;
        auto best = move_cost(middle[-1], *middle, middle[1]);
        if (best.turn) {
            for (const auto& candidate : { middle - 1, middle + 1 }) {
                const auto cost = move_cost(candidate[-1], *candidate, candidate[1]);
                if (cost < best) {
                    remove = candidate;
                    best = cost;
                }
            }
        }
        queue.erase(remove);
    }

    [[nodiscard]] static bool is_move(const Event& event)
    {
        const auto* touch = std::get_if<TouchInput>(&event.input);
        return touch && touch->phase == TouchPhase::Move;
    }

    [[nodiscard]] static bool compatible_moves(const Event& first, const Event& second)
    {
        return is_move(first) && is_move(second) &&
            std::equal(first.contacts.begin(), first.contacts.end(),
                second.contacts.begin(), second.contacts.end(),
                [](const Contact& left, const Contact& right) {
                    return left.identity == right.identity;
                });
    }

    static void merge_move_changes(Event& destination, const Event& source)
    {
        for (std::size_t i = 0; i < destination.contacts.size(); ++i)
            destination.contacts[i].changed |= source.contacts[i].changed;
    }

    struct ObserverState {
        Observer observer;
        std::deque<Event> events;
    };
    const std::function<bool(std::uint32_t)> launch_query_;
    mutable std::mutex mutex_;
    mutable bool next_down_on_system_ui_ { };
    std::uint64_t system_ui_touch_sequence_ { };
    std::optional<Consumer> consumer_;
    std::deque<Event> events_;
    std::vector<ObserverState> observers_;
    std::vector<Contact> active_contacts_;
    std::uint32_t last_contact_identity_ { };
    std::optional<Event> last_native_touch_handoff_;
    unsigned native_touch_moves_delivered_ { };
    // Registration changes invalidate receiver identity. Queued reports and
    // callback completions only need to revisit the registered receivers.
    std::atomic_uint64_t receiver_generation_ { 1 };
    std::atomic_uint64_t delivery_generation_ { 0 };
    std::atomic_bool events_pending_ { false };
};

[[nodiscard]] constexpr HidEventQueue::KeyboardInput hid_button_input(
    const SystemButtonInput& input)
{
    // USB HID Consumer page applies to the built-in panel buttons.
    std::uint32_t usage = 0;
    switch (input.button) {
    case SystemButton::Home:
        usage = 0x40U;
        break;
    case SystemButton::Lock:
        usage = 0x30U;
        break;
    case SystemButton::VolumeUp:
        usage = 0xe9U;
        break;
    case SystemButton::VolumeDown:
        usage = 0xeaU;
        break;
    }
    return { 0x0cU, usage, input.phase == SystemButtonPhase::Down };
}

} // namespace ilemu
