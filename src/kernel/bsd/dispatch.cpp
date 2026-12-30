// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// BSD routes are resolved once into the session dispatch table.
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"
#include "support.hpp"

namespace ilemu {
void CompatibilityKernel::dispatch_bsd_nosys(Cpu& cpu, bool send_sigsys)
{
    // Publish errno/carry before signal delivery can terminate the caller.
    bsd_error(cpu, bsd_support::not_implemented);
    if (!send_sigsys)
        return;
    static_cast<void>(deliver_signal(darwin::signal::bad_system_call));
    if (process_.exited)
        cpu.halt(Dynarmic::HaltReason::UserDefined1);
}

void CompatibilityKernel::dispatch_bsd(Cpu& cpu, std::uint32_t number)
{
    service_file_io();
    if ((number == 59U || number == 244U) &&
        shared_state_->shared_file_writer->pending()) {
        static_cast<void>(defer_filesystem_dispatch(cpu, number));
        return;
    }
    HostSocketEvents::instance().commit();
    // Socket state can change in place without installing a new fd.
    const bool local_shutdown = number == darwin::syscall::pid_shutdown_sockets &&
        cpu.registers()[0] == process_.pid;
    const auto defunct = local_shutdown ? defunct_socket_count() : 0;
    shared_state_->bsd_dispatch_table.dispatch(*this, cpu, number);
    const bool connect = number == darwin::syscall::connect ||
        number == 409U || number == 447U; // connect_nocancel, connectx
    if (((connect || number == darwin::syscall::shutdown) &&
            (!(cpu.cpsr() & bsd_support::carry_flag) ||
                (connect && cpu.registers()[0] == bsd_support::operation_in_progress))) ||
        (local_shutdown && defunct_socket_count() != defunct))
        note_descriptor_topology_changed();
}

std::size_t CompatibilityKernel::defunct_socket_count() const noexcept
{
    std::size_t count = 0;
    for (const auto& [fd, options] : socket_options_)
        count += options->defunct();
    return count;
}

void CompatibilityKernel::shutdown_peer_sockets(std::uint32_t level)
{
    const auto before = defunct_socket_count();
    shutdown_process_sockets(level);
    if (before != defunct_socket_count())
        note_descriptor_topology_changed();
}
} // namespace ilemu
