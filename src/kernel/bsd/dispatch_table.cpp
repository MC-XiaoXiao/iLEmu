// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/bsd_dispatch_table.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"
#include "kernel/bsd_route_policy.hpp"
#include "process/io_policy.hpp"
#include "process/resource_monitor.hpp"
#include "support.hpp"

#include <stdexcept>

namespace ilemu {
BsdDispatchTable::Adapter BsdDispatchTable::adapter_for(
    syscall_routes::Handler handler)
{
    using syscall_routes::Handler;
    switch (handler) {
    case Handler::BsdProcess:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_process(cpu, number));
        };
    case Handler::BsdProcessSockets:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t) {
            static_cast<void>(kernel.dispatch_bsd_process_sockets(cpu));
        };
    case Handler::BsdPosixSemaphore:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_posix_semaphore(cpu, number));
        };
    case Handler::BsdSignal:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_signal(cpu, number));
        };
    case Handler::BsdPlatform:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_platform(cpu, number));
        };
    case Handler::BsdFilesystem:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_filesystem(cpu, number));
        };
    case Handler::BsdDescriptorMemory:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(
                kernel.dispatch_bsd_descriptor_memory(cpu, number));
        };
    case Handler::BsdSharedRegion:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_shared_region(cpu, number));
        };
    case Handler::BsdPsynch:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_psynch(cpu, number));
        };
    case Handler::BsdUlock:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            kernel.dispatch_bsd_ulock(cpu, number);
        };
    case Handler::BsdAio:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_aio(cpu, number));
        };
    case Handler::BsdDebug:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_debug(cpu, number));
        };
    case Handler::BsdSocket:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_socket(cpu, number));
        };
    case Handler::BsdEvents:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            if (!kernel.defer_host_readiness(cpu, number))
                static_cast<void>(kernel.dispatch_bsd_events(cpu, number));
        };
    case Handler::BsdKqueue:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            if (!kernel.defer_host_readiness(cpu, number))
                static_cast<void>(kernel.dispatch_bsd_kqueue(cpu, number));
        };
    case Handler::BsdSecurity:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_security(cpu, number));
        };
    case Handler::BsdEntropy:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t) {
            kernel.dispatch_bsd_getentropy(cpu);
        };
    case Handler::BsdAuditSession:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_audit_session(cpu, number));
        };
    case Handler::BsdFileport:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_fileport(cpu, number));
        };
    case Handler::BsdGuardedFile:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_guarded_file(cpu, number));
        };
    case Handler::BsdCoalition:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t) {
            static_cast<void>(kernel.dispatch_bsd_coalition(cpu));
        };
    case Handler::BsdNetworkPolicy:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            kernel.dispatch_bsd_network_policy(cpu, number);
        };
    case Handler::BsdDirectoryAttributes:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t) {
            static_cast<void>(kernel.dispatch_bsd_directory_attributes(cpu));
        };
    case Handler::BsdPthread:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            static_cast<void>(kernel.dispatch_bsd_pthread(cpu, number));
        };
    case Handler::BsdCodeSigning:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) {
            kernel.dispatch_bsd_code_signing(
                cpu, number == darwin::syscall::code_signing_audit_operations);
        };
    case Handler::BsdLedgerInline:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t) {
            const auto& registers = cpu.registers();
            kernel.bsd_error(
                cpu, kernel_bsd::resource_monitor::query_ledger(kernel.memory_,
                         *kernel.shared_state_, registers[0], registers[1],
                         registers[2], registers[3]));
        };
    case Handler::BsdIoPolicyInline:
        return io_policy;
    case Handler::BsdStackSnapshotInline:
        return [](CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t) {
            // Retain the privileged diagnostic failure contract.
            kernel.bsd_error(cpu, darwin::error::permission_denied);
        };
    default:
        throw std::logic_error("missing BSD handler adapter");
    }
}

void BsdDispatchTable::io_policy(
    CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t)
{
    namespace policy = bsd::disk_io_policy;
    const auto address = cpu.registers()[1];
    const auto request = policy::copy_in(kernel.memory_, address);
    if (!request) {
        kernel.bsd_error(cpu, bsd_support::bad_address);
        return;
    }

    const auto command = cpu.registers()[0];
    const auto thread_object = request->scope == policy::thread_scope
                                   ? kernel.thread_object_for_processor(
                                         cpu.processor_id())
                                   : std::nullopt;
    const auto value = policy::apply(kernel.process_, command, *request,
        thread_object, policy::Abi::Legacy);
    if (!value) {
        kernel.bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    if (command == policy::get &&
        !kernel.memory_.write32(address + policy::policy_offset, *value)) {
        kernel.bsd_error(cpu, bsd_support::bad_address);
        return;
    }
    kernel.bsd_success(cpu, 0);
}

BsdDispatchTable::BsdDispatchTable(
    DarwinVersion version, std::string_view darwin_release)
    : default_sigsys_ { version.known() }
{
    const auto table = syscall_routes::build(version);
    const syscall_routes::BsdRoutePolicy policy { version, darwin_release };
    for (std::uint32_t number = 0; number < bindings_.size(); ++number) {
        const auto* entry =
            table.find(syscall_routes::Domain::BsdSyscall, number);
        const auto resolved = policy.resolve(entry, number);
        auto& binding = bindings_[number];
        binding.canonical = static_cast<std::uint16_t>(resolved.canonical);
        binding.send_sigsys = resolved.send_sigsys;
        binding.trace_unknown = resolved.trace_unknown;
        if (resolved.invokes_handler())
            binding.adapter = adapter_for(entry->handler);
    }
}

bool BsdDispatchTable::sends_sigsys(std::uint32_t number) const
{
    return number < bindings_.size() ? bindings_[number].send_sigsys
                                     : default_sigsys_;
}

void BsdDispatchTable::dispatch(
    CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t number) const
{
    if (number < bindings_.size()) {
        const auto& binding = bindings_[number];
        if (binding.adapter) {
            binding.adapter(kernel, cpu, binding.canonical);
            return;
        }
        if (!binding.trace_unknown) {
            kernel.dispatch_bsd_nosys(cpu, binding.send_sigsys);
            return;
        }
    }
    kernel.output_.marker(
        "[process] unsupported-bsd pid=" + std::to_string(kernel.process_.pid) +
        " number=" + std::to_string(number));
    kernel.trace_unknown(cpu, "BSD syscall", number);
    kernel.dispatch_bsd_nosys(cpu, sends_sigsys(number));
}
} // namespace ilemu
