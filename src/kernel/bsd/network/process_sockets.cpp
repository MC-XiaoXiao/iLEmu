// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Apply process-wide socket shutdown requests to owned endpoints.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/vm/vm_unix.c

#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"

#include "../support.hpp"

namespace ilemu {

void CompatibilityKernel::dispatch_bsd_process_sockets(Cpu& cpu)
{
    const auto target_pid = cpu.registers()[0];
    const auto level = cpu.registers()[1];
    // xnu bsd/vm/vm_unix.c accepts service (1) or all (2).
    // Per-socket defunct errors do not fail the process-level operation.
    if (level != 1U && level != 2U) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(target_pid);
        if (target == shared_state_->processes.end() || target->second.exited ||
            (process_.effective_uid != 0U && target_pid != process_.pid &&
                (target->second.uid != process_.effective_uid ||
                    target->second.effective_uid != process_.effective_uid ||
                    target->second.gid != process_.gid))) {
            bsd_error(cpu, darwin::error::operation_not_permitted);
            return;
        }
    }
    if (target_pid == process_.pid)
        shutdown_process_sockets(level);
    else if (process_sockets_shutdown_handler_)
        process_sockets_shutdown_handler_(target_pid, level);
    else {
        bsd_error(cpu, bsd_support::not_implemented);
        return;
    }
    output_.write("[network] pid-shutdown-sockets caller=" +
                  std::to_string(process_.pid) +
                  " target=" + std::to_string(target_pid) +
                  " level=" + std::to_string(level) + "\n");
    bsd_success(cpu, 0U);
}

void CompatibilityKernel::shutdown_process_sockets(std::uint32_t level)
{
    for (const auto& [fd, descriptor] : files_.entries<&FileGlob::kind>()) {
        const auto local =
            descriptor.starts_with("unix-") || descriptor == "socketpair";
        if (level == 1U && !local)
            continue;
        // AF_UNIX defaults to SOF_NODEFUNCT. Native IPC clients opt in through
        // SO_DEFUNCTOK; do not tear down launchd or other protected IPC pairs.
        const auto options = files_.get<&FileGlob::socket_options>(fd);
        if (options == nullptr ||
            !(*options)->begin_defunct(!local, [&] {
                // Preserve a pending transport error before host shutdown can
                // change it. Ineligible/already-defunct sockets never query it.
                if (const auto host = files_.get<&SocketBackend::host>(fd);
                    host != nullptr) {
                    const auto pending = (*host)->socket_error();
                    // Preserve completed peers before publishing terminal state,
                    // so every alias observes a ready-to-consume accept queue.
                    static_cast<void>((*host)->shutdown(
                        darwin::socket::shutdown_read_write));
                    if (pending.status == HostSocketStatus::Success)
                        return pending.darwin_error;
                }
                return 0U;
            }))
            continue;
        if (const auto listener = files_.get<&SocketBackend::listener>(fd);
            listener != nullptr) {
            // Listener queues are shared by descriptor aliases and forked
            // processes. Serialize queue draining with connect/accept paths.
            std::lock_guard socket_lock { shared_state_->socket_mutex };
            service_unix_accept_waits(*(*listener));
        } else {
            const WaitEvent event { WaitKind::UnixAccept,
                reinterpret_cast<std::uintptr_t>((*options).get()) };
            while (auto* node = shared_state_->waitq.first(event)) {
                const auto error = (*options)->defunct_accept_error(false, false);
                assert(error);
                shared_state_->waitq.clear_wait(*node, WaitResult::Awakened, *error);
            }
        }
        if (const auto udp = files_.get<&SocketBackend::udp>(fd);
            udp != nullptr) {
            (*udp)->make_defunct();
        } else if (const auto stream = files_.get<&SocketBackend::isolated>(fd);
            stream != nullptr) {
            (*stream)->make_defunct();
        } else if (const auto endpoint = files_.get<&SocketBackend::endpoint>(fd);
            endpoint != nullptr) {
            std::lock_guard lock { shared_state_->socket_mutex };
            (*endpoint).shutdown_read();
            (*endpoint).shutdown_write();
        }
    }
}

} // namespace ilemu
