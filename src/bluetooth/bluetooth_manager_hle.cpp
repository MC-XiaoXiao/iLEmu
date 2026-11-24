// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Expose the offline Bluetooth controller state at the guest session
// API boundary.

#include "bluetooth/bluetooth_manager_hle.hpp"

#include <string>
#include <string_view>

#include "foundation/userland_hle.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view mobile_bluetooth_image {
        "/MobileBluetooth.framework/MobileBluetooth"
    };

} // namespace

void register_bluetooth_manager_hle(UserlandHleRegistry& registry)
{
    registry.register_function(std::string { mobile_bluetooth_image },
        "_BTSessionAttachWithRunLoop", [](UserlandHleCall& call) {
            // Keep the legacy entry point available for firmware revisions
            // that export the synchronous MobileBluetooth ABI.
            call.set_return(1);
        });
    registry.register_function(std::string { mobile_bluetooth_image },
        "_BTSessionAttachWithRunLoopAsync", [](UserlandHleCall& call) {
            // iOS 7's CoreBluetooth path uses the asynchronous entry point.
            // A missing BTServer is reported as error 9 by MobileBluetooth.
            // Returning that result here prevents CoreBluetooth from treating
            // a failed attach as a live session and retaining a null dispatch
            // object in wirelessproxd.
            call.set_return(9);
        });
}

} // namespace ilemu
