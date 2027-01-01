// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest IOHIDEventSystem calls to emulator input services.

#pragma once

#include "kernel/hid_accelerometer.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ilemu {

class AddressSpace;
class Cpu;
class UserlandHleCall;
class UserlandHleRegistry;
struct KernelSharedState;

class HidEventSystemHle {
public:
    HidEventSystemHle(UserlandHleRegistry& registry,
        std::function<bool()> ringer_switch_active);
    void set_shared_state(std::shared_ptr<KernelSharedState> state);
    void reset(std::uint32_t process);
    void set_interactive_counter(const std::shared_ptr<std::atomic_size_t>& counter)
    {
        interactive_counter_ = counter;
    }
    [[nodiscard]] bool enqueue_touch(const TouchInput& input,
        std::optional<std::uint64_t> timestamp,
        std::uint64_t* input_sequence = nullptr);
    [[nodiscard]] bool enqueue_ringer_switch(bool active);
    [[nodiscard]] bool is_event_consumer(
        std::uint32_t process, std::size_t processor) const;
    [[nodiscard]] bool has_pending_or_consumer(std::uint32_t process, std::size_t processor) const;
    // Conservatively defer polls that could need the input queue or a
    // sensor deadline, without taking either device lock in a JIT lane.
    [[nodiscard]] bool may_receive_samples(std::uint32_t process, std::size_t processor) const
    {
        return consumer_process_ == process && consumer_processor_ == processor;
    }
    [[nodiscard]] bool pending_event_ready(
        std::uint32_t process, std::size_t processor, std::uint64_t now) const;
    void visit_interactive_processors(std::uint32_t process,
        const std::function<void(std::size_t)>& visitor) const;
    [[nodiscard]] std::optional<std::uint64_t> next_sample_deadline() const
    {
        if (!consumer_process_ || (!delivering_processors_.empty() &&
                delivering_processors_.contains(consumer_processor_)))
            return std::nullopt;
        return sensor_deadline();
    }
    [[nodiscard]] static bool can_retry_receive(const Cpu& cpu);
    [[nodiscard]] bool prepare_pending_event(
        AddressSpace& memory, Cpu& cpu, std::uint32_t process,
        std::uint32_t svc_immediate);

private:
    struct EventSystemClient {
        std::uint32_t process { };
        std::uint32_t client { };
        std::optional<std::size_t> processor;
        std::uint32_t callback { };
        std::uint32_t target { };
        std::uint32_t refcon { };
        bool digitizer_matching { };
    };

    void refresh_event_client(std::uint32_t client);

    UserlandHleRegistry& registry_;
    std::shared_ptr<KernelSharedState> state_;
    std::uint32_t consumer_process_ { };
    std::size_t consumer_processor_ { };
    std::unordered_map<std::uint32_t, EventSystemClient> event_clients_;
    std::unordered_set<std::size_t> delivering_processors_;
    void begin_interactive(std::size_t processor);
    void finish_interactive(std::size_t processor);
    std::shared_ptr<std::atomic_size_t> interactive_counter_;
    std::unordered_set<std::size_t> interactive_processors_;
    std::vector<HidEventQueue::Contact> previous_contacts_;
    [[nodiscard]] std::optional<std::uint64_t> sensor_deadline() const;
    // Task-locked, like the consumer and accelerometer. Other tasks can
    // reconfigure the shared ambient sensor through its atomic schedule.
    mutable std::optional<std::uint64_t> ambient_schedule_;
    mutable std::uint64_t ambient_events_ {};
    mutable std::optional<std::uint64_t> ambient_deadline_;
    HidAccelerometer accelerometer_;
    std::optional<std::uint32_t> verified_ambient_lux_;
};

} // namespace ilemu
