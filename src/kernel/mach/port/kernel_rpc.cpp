// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch direct kernel RPC traps for Mach port operations.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/mach_port.defs
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/osfmk/kern/ipc_mig.c

#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"

#include "../support.hpp"
#include "guarded.hpp"
#include "lifecycle.hpp"

#include <mutex>

namespace ilemu {

using namespace mach_support;

bool CompatibilityKernel::dispatch_mach_port_kernel_rpc_trap(
    Cpu& cpu, std::uint32_t trap, bool lane)
{
    auto& registers = cpu.registers();
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    const auto target = target_task_for_port(
        *shared_state_, process_.pid, registers[0]);
    if (lane) {
        if (!target || *target != process_.pid) {
            if (trap != 18U)
                return false;
            registers[0] = darwin::mach_message::send_invalid_destination;
            return true;
        }
        using xnu::ipc::Right;
        const auto name = registers[1];
        auto& state = *shared_state_;
        if (trap == 16U) {
            if (!memory_.private_anonymous_range(registers[2], 4) ||
                !memory_.accessible(registers[2], 4, MemoryPermission::Write))
                return false;
        } else if (trap == 24U) {
            if (!memory_.private_anonymous_range(name, GuardedPorts::options_size) ||
                !memory_.private_anonymous_range(registers[4], 4))
                return false;
        } else if (trap == 21U) {
            const auto disposition = registers[3];
            const auto source = state.mach_namespaces.lookup(*target, registers[2]);
            if (disposition < 19U || disposition > 21U ||
                (source && state.task_resume_port_pids.contains(source->object)))
                return false;
            // Failed MAKE_SEND_ONCE copyout would enqueue a notification.
            if (disposition == 21U) {
                if (!name || name == xnu::ipc::dead_name || state.mach_namespaces.contains(*target, name) ||
                    !source || !(source->type & type_mask(Right::Receive)) ||
                    !state.mach_port_objects.contains(source->object))
                    return false;
            } else if (disposition == 20U && registers[2] != name) {
                if (source && state.mach_notifications.contains({ source->object, mach_notify_no_senders }))
                    return false;
            }
        } else if (const auto entry = state.mach_namespaces.lookup(*target, name)) {
            // Extra send urefs are entirely local, including on composite names.
            const auto refs = entry->user_references[static_cast<std::size_t>(Right::Send)];
            const bool local_refs = (trap == 18U && refs > 1) ||
                (trap == 19U && registers[2] == static_cast<unsigned>(Right::Send) &&
                    static_cast<std::int64_t>(refs) + static_cast<std::int32_t>(registers[3]) > 0);
            if (!local_refs && state.task_resume_port_pids.contains(entry->object))
                return false;
            const bool dead_name = (trap == 18U && entry->type == type_mask(Right::DeadName)) ||
                (trap == 19U && registers[2] == static_cast<unsigned>(Right::DeadName));
            const bool dropping_send = (trap == 18U && (entry->type & type_mask(Right::Send))) ||
                (trap == 19U && registers[2] == static_cast<unsigned>(Right::Send));
            if (!local_refs && state.mach_dead_name_notifications.contains({ *target, name }))
                return false;
            const auto object = entry->object;
            if (!local_refs && dropping_send) {
                // SEND deallocation leaves the receive right and its wait
                // queue intact. Only last-sender notifications and object
                // lifetime callbacks need the serial path.
                if (refs && state.mach_namespaces.right_reference_count(object, Right::Send) <= refs &&
                    (state.mach_notifications.contains({ object, mach_notify_no_senders }) ||
                        state.mach_fileports.contains(object) || state.mach_vouchers.contains(object) ||
                        state.mach_memory_entries.contains(object) ||
                        state.surface_transport_port_leases.contains(object) ||
                        state.surface_transport_port_surfaces.contains(object) ||
                        state.iokit_connections.contains(object) || state.iokit_iterators.contains(object) ||
                        state.iokit_interest_notifications.contains(object)))
                    return false;
            } else if (trap == 18U && !local_refs) {
                // An abandoned send-once token posts MACH_NOTIFY_SEND_ONCE.
                // Only a simple queue post can run without a scheduler handoff.
                if ((entry->type & type_mask(Right::SendOnce)) &&
                    (state.preferred_mach_receive_waiter_locked(object) ||
                        state.mach_send_waiters.contains(object) ||
                        state.mach_send_possible_armed_destinations.contains(object)))
                    return false;
            } else if (!local_refs && !dead_name) {
                const auto port = state.mach_port_objects.find(object);
                const auto inflight = state.mach_inflight_send_rights.find(object);
                if (!(entry->type & type_mask(Right::Receive)) ||
                    (entry->type & type_mask(Right::SendOnce)) || !port || port->send_once_rights ||
                    port->kernel_owned || port->receive_owner != *target || port->importance_receiver ||
                    state.mach_receive_waiters.first(object) || state.mach_send_waiters.contains(object) ||
                    !receive_queue_empty_locked(state, object) ||
                    state.mach_port_set_links_by_member.contains(object) ||
                    state.mach_notifications.contains({ object, mach_notify_port_destroyed }) ||
                    state.mach_notifications.contains({ object, mach_notify_no_senders }) ||
                    state.notifications_by_target.contains(object) ||
                    state.host_calendar_notifications.contains(object) ||
                    state.mach_kernel_send_rights.contains(object) ||
                    (inflight != state.mach_inflight_send_rights.end() && inflight->second) ||
                    state.mach_namespaces.right_reference_count(object, Right::Send) != refs ||
                    state.mach_send_possible_armed_destinations.contains(object) ||
                    state.iokit_connections.contains(object) || state.iokit_display_vsync.contains(object) ||
                    state.surface_transport_port_leases.contains(object) ||
                    state.mach_fileports.contains(object) || state.mach_vouchers.contains(object) ||
                    state.task_port_pids.contains(object) || state.mach_semaphores.contains(object) ||
                    state.mach_timers.contains(object) || state.mach_memory_entries.contains(object))
                    return false;
            }
        }
    }
    if (trap >= 24U) {
        registers[0] = dispatch_guarded_port_trap(*shared_state_, memory_,
            target && *target == process_.pid ? *target : 0U, registers, trap);
        return true;
    }
    if (!target || *target != process_.pid) {
        registers[0] = darwin::mach_message::send_invalid_destination;
        return true;
    }

    if (trap == 16U) { // _kernelrpc_mach_port_allocate_trap
        const auto right = registers[1];
        const auto output_address = registers[2];
        const auto allocated = port_mig::Lifecycle::allocate_locked(
            *shared_state_, *target, right);
        if (allocated.error != 0U) {
            registers[0] = allocated.error;
            return true;
        }
        if (!memory_.write32(output_address, allocated.name)) {
            static_cast<void>(
                destroy_port_name_locked(*shared_state_, *target, allocated.name));
            registers[0] = darwin::mach::invalid_address;
            return true;
        }
        registers[0] = darwin::mach::success;
        return true;
    }

    if (trap == 17U) { // _kernelrpc_mach_port_destroy_trap
        const auto name = registers[1];
        registers[0] =
            name == xnu::ipc::null_name || name == xnu::ipc::dead_name
                ? darwin::mach::success
            : destroy_port_name_locked(*shared_state_, *target, name)
                ? darwin::mach::success
                : darwin::mach::invalid_name;
        return true;
    }

    if (trap == 19U) { // _kernelrpc_mach_port_mod_refs_trap
        const auto right = registers[2];
        registers[0] =
            right > static_cast<std::uint32_t>(xnu::ipc::Right::DeadName)
                ? darwin::mach::invalid_value
                : modify_port_references_locked(*shared_state_, *target,
                      registers[1], static_cast<xnu::ipc::Right>(right),
                      static_cast<std::int32_t>(registers[3]));
        return true;
    }

    if (trap == 21U) { // _kernelrpc_mach_port_insert_right_trap
        registers[0] = insert_port_right_locked(*shared_state_, process_.pid,
            *target, registers[1], registers[2], registers[3]);
        return true;
    }

    if (trap == 20U || trap == 22U || trap == 23U) {
        // _kernelrpc_mach_port_{move,insert,extract}_member_trap share the
        // task/member/port-set register contract.
        const auto operation =
            trap == 20U ? PortMembershipOperation::Move
            : trap == 22U ? PortMembershipOperation::Insert
                          : PortMembershipOperation::Extract;
        const auto membership = modify_port_membership_locked(*shared_state_, *target,
            registers[1], registers[2], operation);
        registers[0] = membership.result;
        return true;
    }

    registers[0] = port_mig::Lifecycle::deallocate_locked(
        *shared_state_, *target, registers[1]);
    return true;
}

} // namespace ilemu
