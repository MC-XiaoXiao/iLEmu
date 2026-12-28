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

#include "foundation/address_space64.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/macho.hpp"
#include "foundation/userland_hle.hpp"
#include "foundation/userland_hle64.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view mobile_bluetooth_image {
        "/MobileBluetooth.framework/MobileBluetooth"
    };
    constexpr std::string_view core_bluetooth_image {
        "/CoreBluetooth.framework/CoreBluetooth"
    };
    constexpr auto connection_class = "CBXpcConnection";
    constexpr auto send_selector = "sendAsyncMsg:args:";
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
        connection_class, send_selector,
        "-[CBXpcConnection sendAsyncMsg:args:]", [](UserlandHleCall& call) {
            if (nil_transport_field(call, connection_ivar) &&
                nil_transport_field(call, barrier_ivar)) {
                call.set_return(0);
                return;
            }
            call.resume_original_persistently();
        });
}

std::optional<CoreBluetoothTransport64> resolve_core_bluetooth64(
    const DyldSharedCache& cache, DarwinVersion version)
{
    if (version != DarwinGeneration::Ios7)
        return std::nullopt;
    const auto library = cache.find_image(
        "/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth");
    if (!library)
        return std::nullopt;
    const auto image = cache.parse_arm64_image(library->index);
    if (!image)
        return std::nullopt;
    const auto send =
        image->find_objc_instance_method(connection_class, send_selector,
            [&cache](auto address) { return cache.read_vm_c_string(address); });
    const auto* connection = image->find_symbol(connection_ivar);
    const auto* barrier = image->find_symbol(barrier_ivar);
    if (!send || !connection || !connection->section || !barrier ||
        !barrier->section)
        return std::nullopt;
    return CoreBluetoothTransport64 { *send, connection->value,
        barrier->value };
}

void register_bluetooth_manager_hle64(UserlandHleRegistry64& registry,
    CoreBluetoothTransport64 transport, std::uint32_t slide)
{
    const auto limit = AddressSpace64::user_address_end - slide;
    if (transport.send_async >= limit || transport.connection_ivar >= limit ||
        transport.barrier_ivar >= limit)
        return;
    static_cast<void>(registry.register_function(transport.send_async + slide,
        [transport, slide](UserlandHleCall64& call) {
            const auto self = call.argument(0);
            const auto& memory = call.memory();
            // Non-fragile ivar offsets are 32-bit even on LP64. Read them
            // after Objective-C has realized the class in this process.
            const auto connection =
                memory.read32(transport.connection_ivar + slide);
            const auto barrier = memory.read32(transport.barrier_ivar + slide);
            const auto nil = [&](std::uint32_t offset) {
                return offset >= sizeof(std::uint64_t) &&
                       offset % sizeof(std::uint64_t) == 0 &&
                       offset <= std::numeric_limits<std::int32_t>::max() &&
                       memory.read64(self + offset) == 0;
            };
            if (self && self < AddressSpace64::user_address_end &&
                self % sizeof(std::uint64_t) == 0 && connection && barrier &&
                connection != barrier && nil(*connection) && nil(*barrier)) {
                call.set_return(0);
                return;
            }
            call.resume_original();
        }));
}

} // namespace ilemu
