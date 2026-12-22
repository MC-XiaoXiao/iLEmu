// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "../support.hpp"

namespace ilemu::mach_transport {
// ipc_kmsg_send invokes ipc_kobject_server only for ipc_space_kernel.
// Message IDs and payload shapes cannot identify a destination service.
// Reference: xnu-2422.115.4/osfmk/ipc/ipc_kmsg.c, ipc_kmsg_send.
class KernelDestination {
public:
    // Caller holds mach_mutex. This is a read-only classification; ordinary
    // transport remains responsible for consuming rights and reporting errors.
    struct Resolution {
        std::optional<std::uint32_t> object;
        bool kernel_owned { };
    };

    static Resolution classify_locked(const KernelSharedState& state,
        std::uint32_t pid, std::uint32_t name, std::uint32_t bits)
    {
        using namespace mach_support;
        const auto entry = state.mach_namespaces.lookup(pid, name);
        if (!entry)
            return { };
        const auto right = right_for_disposition(bits & 0xffU);
        const auto source = source_right_for_disposition(bits & 0xffU);
        // Legacy received headers can use MAKE_SEND with a Send right.
        if (!right || !source ||
            (*right != xnu::ipc::Right::Send && *right != xnu::ipc::Right::SendOnce) ||
            !(entry->type & (xnu::ipc::type_mask(*source) | xnu::ipc::type_mask(*right))))
            return { entry->object, false };
        const auto port = state.mach_port_objects.lookup(entry->object);
        return { entry->object, port && port->kernel_owned };
    }
};
} // namespace ilemu::mach_transport
