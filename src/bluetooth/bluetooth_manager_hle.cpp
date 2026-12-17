// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Expose the offline Bluetooth controller state at the guest session
// API boundary.

#include "bluetooth/bluetooth_manager_hle.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "foundation/userland_hle.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view mobile_bluetooth_image {
        "/MobileBluetooth.framework/MobileBluetooth"
    };
    constexpr std::string_view core_bluetooth_image {
        "/CoreBluetooth.framework/CoreBluetooth"
    };
    constexpr std::string_view connection_ivar {
        "_OBJC_IVAR_$_CBXpcConnection._xpcConnection"
    };
    constexpr std::string_view barrier_ivar {
        "_OBJC_IVAR_$_CBXpcConnection._xpcSendBarrier"
    };

    bool nil_transport_field(UserlandHleCall& call, std::string_view symbol)
    {
        const auto self = call.argument(0);
        const auto address = call.symbol_address(symbol);
        if (!self || !address)
            return false;
        const auto offset = call.memory().read32(*address);
        if (!offset || *offset < sizeof(std::uint32_t) ||
            *offset > std::numeric_limits<std::uint32_t>::max() - self)
            return false;
        return call.memory().read32(self + *offset) == 0U;
    }

} // namespace

void register_bluetooth_manager_hle(
    UserlandHleRegistry& registry, DarwinVersion version)
{
    registry.register_function(std::string { mobile_bluetooth_image },
        "_BTSessionAttachWithRunLoop", [](UserlandHleCall& call) {
            // There is no emulated Bluetooth controller. Report attachment
            // failure at the public MobileBluetooth backend boundary so every
            // daemon and framework takes its native no-Bluetooth fallback.
            call.set_return(1);
        });

    if (version != DarwinGeneration::Ios7)
        return;

    // With no Bluetooth capability, iOS 7 initializes both transport fields
    // to nil and reports Unsupported to the delegate. stopScan still sends
    // unconditionally, even on that path. Leave the manager's state changes
    // and the guest's normal XPC setup and send queue intact.
    for (const auto symbol : { connection_ivar, barrier_ivar })
        registry.register_guest_data_symbol(
            std::string { core_bluetooth_image }, std::string { symbol });
    registry.register_objc_instance_method(std::string { core_bluetooth_image },
        "CBXpcConnection",
        "sendAsyncMsg:args:", "-[CBXpcConnection sendAsyncMsg:args:]",
        [](UserlandHleCall& call) {
            if (nil_transport_field(call, connection_ivar) &&
                nil_transport_field(call, barrier_ivar)) {
                call.set_return(0);
                return;
            }
            call.resume_original_persistently();
        });
}

} // namespace ilemu
