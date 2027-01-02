/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "../bsd/security/sandbox.hpp"

#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_iokit_baseband.hpp"
#include "kernel/kernel_iokit_keybag.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/device_mig_ids.hpp"

namespace ilemu::kernel_iokit::seatbelt {

[[nodiscard]] inline bool allows_locked(const KernelSharedState& state,
    std::uint32_t pid, const bsd::sandbox::Request& request)
{
    const auto process = state.processes.find(pid);
    return process == state.processes.end() ||
           !process->second.seatbelt_profile ||
           bsd::sandbox::enforce_locked(state, pid, request) == 0;
}

// Callers hold mach_mutex. An open authorizes the client class supplied by
// the service backend, independent of the registry name used to find it.
[[nodiscard]] inline bool can_open_locked(const KernelSharedState& state,
    std::uint32_t pid, KernelSharedState::IOKitUserClientKind kind)
{
    using Client = KernelSharedState::IOKitUserClientKind;
    std::optional<std::string_view> client_class;
    switch (kind) {
    case Client::PowerRoot:
        client_class = "RootDomainUserClient";
        break;
    case Client::AesAccelerator:
        client_class = "IOAESAcceleratorUserClient";
        break;
    case Client::AppleKeyStore:
        client_class = keybag::user_client_class;
        break;
    case Client::MobileFileIntegrity:
        client_class = "AppleMobileFileIntegrityUserClient";
        break;
    case Client::Display:
        client_class = "IOMobileFramebufferUserClient";
        break;
    case Client::CoreSurface:
        client_class = "IOSurfaceRootUserClient";
        break;
    case Client::HidEventService:
    case Client::AmbientLightHid:
        client_class = "IOHIDEventServiceUserClient";
        break;
    case Client::Baseband:
        client_class = baseband::user_client_class;
        break;
    case Client::IpAppender:
        client_class = "AppleIPAppenderUserClient";
        break;
    case Client::NetworkStack:
        client_class = "IONetworkStackUserClient";
        break;
    default:
        break;
    }
    return allows_locked(state, pid,
        { .operation = "iokit-open", .user_client_class = client_class });
}

[[nodiscard]] inline bool can_read_locked(
    const KernelSharedState& state, std::uint32_t pid)
{
    return allows_locked(state, pid, { .operation = "iokit-get-properties" });
}

[[nodiscard]] inline bool can_write_locked(
    const KernelSharedState& state, std::uint32_t pid)
{
    return allows_locked(state, pid, { .operation = "iokit-set-properties" });
}

[[nodiscard]] inline bool reads_properties(std::uint32_t identifier)
{
    using Routine = xnu::mig::device::Routine;
    switch (static_cast<Routine>(identifier)) {
    case Routine::io_registry_entry_get_property:
    case Routine::io_registry_entry_get_property_recursively:
    case Routine::io_registry_entry_get_properties:
    case Routine::io_registry_entry_get_property_bytes:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] inline bool can_use_locked(
    const KernelSharedState& state, std::uint32_t pid, std::uint32_t object)
{
    // Transfer ports are capabilities to IOSurface objects, not ordinary
    // entries in iokit_connections.
    using Client = KernelSharedState::IOKitUserClientKind;
    if (state.surface_transport_port_surfaces.contains(object))
        return can_open_locked(state, pid, Client::CoreSurface);
    const auto connection = state.iokit_connections.find(object);
    if (connection == state.iokit_connections.end())
        return can_open_locked(state, pid, Client::None);
    const auto service =
        state.iokit_services.find(connection->second.service_port);
    const auto kind = service == state.iokit_services.end()
                          ? Client::None
                          : service->second.user_client_kind;
    // The ARM32 power backend predates a distinct PowerRoot client kind.
    return can_open_locked(state, pid,
        kind == Client::None && service != state.iokit_services.end() &&
                service->second.class_name == "IOPMrootDomain"
            ? Client::PowerRoot
            : kind);
}

[[nodiscard]] inline bool uses_connection(std::uint32_t identifier)
{
    using Routine = xnu::mig::device::Routine;
    switch (static_cast<Routine>(identifier)) {
    case Routine::io_connect_set_notification_port:
    case Routine::io_connect_map_memory:
    case Routine::io_connect_add_client:
    case Routine::io_connect_set_properties:
    case Routine::io_connect_method_scalarI_scalarO:
    case Routine::io_connect_method_scalarI_structureO:
    case Routine::io_connect_method_scalarI_structureI:
    case Routine::io_connect_method_structureI_structureO:
    case Routine::io_async_method_scalarI_scalarO:
    case Routine::io_async_method_scalarI_structureO:
    case Routine::io_async_method_scalarI_structureI:
    case Routine::io_async_method_structureI_structureO:
    case Routine::io_connect_get_notification_semaphore:
        return true;
    default:
        // LP64 mapping, generic method, async method and notification port.
        return identifier == 2863 || identifier == 2865 || identifier == 2866 ||
               identifier == 2867;
    }
}

} // namespace ilemu::kernel_iokit::seatbelt
