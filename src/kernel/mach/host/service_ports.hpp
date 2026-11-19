// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../transport/kernel_reply.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "mach/mach_host_mig_ids.hpp"

namespace ilemu::host_mig {
class ServicePorts {
public:
    static bool handles(std::uint32_t identifier)
    {
        using namespace xnu::mig::mach_host;
        return identifier == id(Routine::host_get_io_master) ||
               identifier == id(Routine::host_get_clock_service);
    }

    static std::optional<std::uint32_t> dispatch_locked(
        KernelSharedState& state, std::uint32_t host,
        MachMessage& request)
    {
        const auto result = evaluate(host, request.bytes);
        const auto identifier =
            mach_support::read_little_word(request.bytes, 20U);
        if (result.error != 0U) {
            const std::array<std::uint32_t, 3> payload { 0U, 1U, result.error };
            return mach_ipc::enqueue_kernel_reply_locked(
                state, request, identifier, payload);
        }
        const auto payload = port_payload(result.object);
        const std::array<MachMessage::PortTransfer, 1>
            ports { MachMessage::PortTransfer { 28U,
                result.object, std::nullopt, result.object,
                xnu::ipc::Right::Send, 17U } };
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, payload, ports);
    }

private:
    struct Result {
        std::uint32_t object { };
        std::uint32_t error { };
    };

    static Result evaluate(std::uint32_t host, std::span<const std::byte> bytes)
    {
        using namespace mach_support;
        using namespace mach_task_identity;
        using namespace xnu::mig::mach_host;
        const auto io =
            read_little_word(bytes, 20U) == id(Routine::host_get_io_master);
        if (bytes.size() != (io ? 24U : 36U) ||
            (read_little_word(bytes, 0U) &
                darwin::mig_wire::message_complex_bit))
            return { 0U, darwin::mig::bad_arguments };
        // Native MIG selects the routine before convert_port_to_host; a valid
        // non-host kernel object therefore produces KERN_INVALID_ARGUMENT.
        if (host != initial_host_self_name)
            return { 0U, darwin::mach::invalid_argument };
        if (io)
            return { initial_io_master_name, 0U };
        switch (read_little_word(bytes, 32U)) {
        case 0U:
            return { initial_clock_name, 0U };
        case 1U:
            return { initial_calendar_clock_name, 0U };
        default:
            return { 0U, darwin::mach::invalid_argument };
        }
    }

    static std::array<std::uint32_t, 4> port_payload(std::uint32_t name)
    {
        return { 1U, name, 0U, 17U << 16U };
    }
};
} // namespace ilemu::host_mig
