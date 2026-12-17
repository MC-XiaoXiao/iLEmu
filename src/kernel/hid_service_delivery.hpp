// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <optional>

namespace ilemu {

class UserlandHleCall;
class UserlandHleRegistry;

// The firmware owns the service queue, its QoS and the downstream routing.
// A native CFArray retains the service and event until dispatch invokes us.
class HidServiceDelivery {
public:
    static constexpr auto legacy_callback = "___IOHIDServiceEventCallback";
    static constexpr auto service_dispatch = "__IOHIDServiceDispatchEvent";
    static constexpr auto system_dispatch = "__IOHIDEventSystemDispatchEvent";

    static void register_functions(UserlandHleRegistry& registry);
    // iOS 7 exposes a service queue but only a system-level dispatcher.
    // Its service callback must run synchronously on the HID consumer.
    // Older callback-only sessions still use their service queue.
    [[nodiscard]] static constexpr bool available(const auto& call)
    {
        return call.symbol_address("__IOHIDServiceCopyDispatchQueue") &&
               (call.symbol_address(service_dispatch) ||
                   (!call.symbol_address(system_dispatch) &&
                       call.symbol_address(legacy_callback))) &&
               call.symbol_address("_CFArrayCreate") &&
               call.symbol_address("_CFArrayGetValueAtIndex") &&
               call.symbol_address("_kCFTypeArrayCallBacks") &&
               call.symbol_address("_dispatch_async_f") &&
               call.symbol_address("_dispatch_release");
    }
    [[nodiscard]] static std::optional<std::uint32_t> callback(
        UserlandHleCall& call);
    static void prepare_legacy_callback(UserlandHleCall& call,
        std::uint32_t service, std::uint32_t event);
};

} // namespace ilemu
