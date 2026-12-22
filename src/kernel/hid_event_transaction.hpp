// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage one native HID object's construction, delivery and release.

#pragma once

#include "foundation/darwin_version.hpp"
#include "foundation/display_geometry.hpp"
#include "kernel/hid_event_queue.hpp"

#include <array>
#include <functional>
#include <optional>
#include <span>

namespace ilemu {

class UserlandHleRegistry;
class UserlandHleCall;

class HidEventTransaction {
public:
    // Legacy GraphicsServices uses reusable path slots. On iOS 6,
    // lifetime IDs 128..255 break gestures. Keep the lifetime in the
    // queue and expose the stable, unique active slot through iOS 6.
    static constexpr std::uint32_t finger_identity(
        DarwinVersion version, const HidEventQueue::Contact& finger)
    {
        return version <= DarwinGeneration::Ios6 ? finger.index : finger.identity;
    }

    struct HandMotion {
        struct Polar {
            std::array<float, 2> position;
            std::array<float, 2> delta;
        };
        std::array<float, 2> translation { };
        std::optional<Polar> polar;
    };

    using Completion = std::function<void(bool, HidEventQueue::Event&)>;
    using ReportDelivery =
        std::function<void(UserlandHleCall&, std::span<const std::byte>)>;
    // Transfer the event only if queued. Completion may move its contacts
    // into the consumer's history once firmware delivery is finished.
    [[nodiscard]] static bool enqueue(UserlandHleRegistry& registry,
        const HidEventQueue::Consumer& consumer, HidEventQueue::Event& event,
        DisplayGeometry geometry, DarwinVersion version,
        std::uint64_t sender_id, HandMotion motion,
        Completion completion, ReportDelivery report_delivery);
    [[nodiscard]] static bool enqueue(UserlandHleRegistry& registry,
        const HidEventQueue::Observer& observer, HidEventQueue::Event event,
        DisplayGeometry geometry, DarwinVersion version,
        std::uint64_t sender_id, Completion completion);
};

} // namespace ilemu
