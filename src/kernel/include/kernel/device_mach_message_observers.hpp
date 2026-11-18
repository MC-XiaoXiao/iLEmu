// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "mach/mach_message.hpp"
#include <cassert>
#include <mutex>
#include <unordered_map>

namespace ilemu {
struct DeviceMachMessageMetadata {
    enum class GraphicsInputKind {
        None,
        Home,
        Lock,
        OtherSystem,
    };
    std::uint64_t graphics_input_sequence { };
    GraphicsInputKind graphics_input_kind { GraphicsInputKind::None };
    // Kernel-originated display notifications can share one Mach receive
    // port across successive or concurrent IOUserClient registrations. Keep
    // their host-only origin separate from the guest payload so coalescing
    // and cancellation affect only the registration that produced them.
    std::optional<std::uint32_t> display_vsync_connection_object;
    std::uint64_t display_vsync_registration_generation { };
    // Host-only identity of the exact notification instance. It never
    // enters the Mach payload and exists only to join a successful receive
    // to the firmware callback that follows it.
    std::uint64_t display_vsync_sequence { };
};

class DeviceMachMessageObservers {
    struct Entries {
        std::mutex mutex;
        std::uint64_t next_key { 1U };
        std::unordered_map<std::uint64_t, DeviceMachMessageMetadata> values;
    };
public:
    DeviceMachMessageMetadata& attach(MachMessage& message)
    {
        assert(!message.observer_key);
        const std::lock_guard lock { entries_->mutex };
        const auto key = entries_->next_key++;
        auto [entry, inserted] = entries_->values.try_emplace(key);
        assert(inserted);
        message.observer_key = std::shared_ptr<const std::uint64_t>(
            new std::uint64_t { key }, [entries = entries_](const auto* identity) {
                const std::lock_guard entry_lock { entries->mutex };
                entries->values.erase(*identity);
                delete identity;
            });
        return entry->second;
    }
    const DeviceMachMessageMetadata& metadata(const MachMessage& message) const
    {
        static const DeviceMachMessageMetadata empty;
        if (!message.observer_key)
            return empty;
        const std::lock_guard lock { entries_->mutex };
        return entries_->values.at(*message.observer_key);
    }
private:
    std::shared_ptr<Entries> entries_ { std::make_shared<Entries>() };
};
} // namespace ilemu
