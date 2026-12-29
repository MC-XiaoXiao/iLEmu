// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch guest mandatory-access-control policy queries and
// supported operations.

#include "kernel/kernel.hpp"

#include "foundation/application_path.hpp"
#include "kernel/darwin_abi.hpp"

#include "../support.hpp"
#include "sandbox.hpp"
#include "extensions.hpp"

#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace ilemu {
namespace {

    constexpr std::uint32_t container_path_for_pid = 4U;

    // iOS 8's launch services supply the data container at exec. HOME can
    // occur more than once, including an inherited /var/mobile entry.
    std::string_view data_container(std::span<const std::string> environment)
    {
        constexpr std::string_view key = "CFFIXED_USER_HOME=";
        for (std::string_view entry : environment) {
            if (!entry.starts_with(key))
                continue;
            const auto path = entry.substr(key.size());
            return is_application_data_container(path) ? path : std::string_view {};
        }
        return {};
    }

    std::uint32_t copy_container_path(AddressSpace& memory, std::uint32_t argument,
        std::uint32_t pid, KernelSharedState& state, bool lane)
    {
        // libsandbox passes three 64-bit slots even for a 32-bit task.
        constexpr auto request_size = 3U * sizeof(std::uint64_t);
        if (!argument || argument > UINT32_MAX - (request_size - 1U))
            return darwin::error::bad_address;
        if (lane && (!memory.private_anonymous_range(argument, request_size) ||
                !memory.accessible(argument, request_size, MemoryPermission::Read)))
            return darwin::error::bad_address;
        const auto target = memory.read64(argument);
        const auto buffer = memory.read64(argument + 8U);
        const auto capacity = memory.read64(argument + 16U);
        if (!target || !buffer || !capacity || !*buffer || *buffer > UINT32_MAX)
            return darwin::error::bad_address;
        if (!*target || *target > INT32_MAX)
            return darwin::error::no_such_process;
        // A launch environment describes the calling image only. It cannot
        // establish another process's sandbox identity for a system service.
        if (*target != pid)
            return bsd_support::not_implemented;
        std::string path;
        {
            const std::lock_guard lock { state.mach_mutex };
            const auto process = state.processes.find(pid);
            if (process == state.processes.end() || process->second.exited)
                return darwin::error::no_such_process;
            path = data_container(process->second.environment);
        }
        if (path.empty())
            return bsd_support::not_implemented;
        if (*capacity <= path.size())
            return darwin::error::result_too_large;
        if (*buffer + path.size() > UINT32_MAX)
            return darwin::error::bad_address;
        const auto bytes = std::as_bytes(std::span { path.c_str(), path.size() + 1U });
        if (lane && (!memory.private_anonymous_range(static_cast<std::uint32_t>(*buffer),
                         static_cast<std::uint32_t>(bytes.size())) ||
                !memory.accessible(static_cast<std::uint32_t>(*buffer), bytes.size(), MemoryPermission::Write) ||
                memory.has_executable_pages(static_cast<std::uint32_t>(*buffer),
                    static_cast<std::uint32_t>(bytes.size()))))
            return darwin::error::bad_address;
        return memory.copy_in(static_cast<std::uint32_t>(*buffer), bytes)
            ? 0U : darwin::error::bad_address;
    }

} // namespace

bool CompatibilityKernel::dispatch_bsd_security(Cpu& cpu, std::uint32_t number, bool lane)
{
    if (number == 483U) {
        dispatch_bsd_csr(cpu);
        return true;
    }
    if (number != darwin::syscall::mac_syscall)
        return false;

    const auto& registers = cpu.registers();
    const auto policy = lane ? memory_.read_resident_c_string(registers[0], 128U)
                             : memory_.read_c_string(registers[0], 128U);
    if (lane && (!policy || *policy != "Sandbox" ||
            (registers[1] != 1 && registers[1] != 2 && registers[1] != container_path_for_pid)))
        return false;
    if (!policy) {
        bsd_error(cpu, darwin::error::bad_address);
        return true;
    }

    if (*policy == "Sandbox") {
        if (registers[1] == container_path_for_pid &&
            shared_state_->darwin_version >= DarwinGeneration::Ios8) {
            const auto error = copy_container_path(
                memory_, registers[2], process_.pid, *shared_state_, lane);
            if (lane && error == darwin::error::bad_address)
                return false;
            if (error)
                bsd_error(cpu, error);
            else
                bsd_success(cpu, 0);
            return true;
        }
        auto result = bsd::sandbox::dispatch(
            memory_, shared_state_->darwin_version, registers[1], registers[2], lane);
        if (lane && (result == bsd::sandbox::CallResult::BadAddress ||
                result == bsd::sandbox::CallResult::Unsupported))
            return false;
        if (result == bsd::sandbox::CallResult::Unsupported &&
            (shared_state_->darwin_version >= DarwinGeneration::Ios6) &&
            registers[1] >= 5U && registers[1] <= 7U) {
            const std::lock_guard lock { shared_state_->mach_mutex };
            if (!shared_state_->sandbox_extensions)
                shared_state_->sandbox_extensions =
                    std::make_shared<bsd::sandbox::Extensions>();
            result = shared_state_->sandbox_extensions->dispatch(
                memory_, process_.pid, registers[1], registers[2]);
            output_.write("[security] sandbox-extension pid=" +
                std::to_string(process_.pid) + " call=" + std::to_string(registers[1]) +
                " result=" + std::to_string(static_cast<int>(result)) + "\n");
        }
        switch (result) {
        case bsd::sandbox::CallResult::Success:
            bsd_success(cpu, 0);
            return true;
        case bsd::sandbox::CallResult::BadAddress:
            bsd_error(cpu, darwin::error::bad_address);
            return true;
        case bsd::sandbox::CallResult::InvalidArgument:
            bsd_error(cpu, darwin::error::invalid_argument);
            return true;
        case bsd::sandbox::CallResult::NoMemory:
            bsd_error(cpu, darwin::error::no_memory);
            return true;
        case bsd::sandbox::CallResult::Unsupported:
            break;
        }
    }

    // Preserve ENOSYS for policy operations whose ABI or state is not
    // represented by an emulated provider.
    output_.write("[security] unsupported mac_syscall pid=" +
                  std::to_string(process_.pid) + " policy=" + *policy +
                  " call=" + std::to_string(registers[1]) + "\n");
    bsd_error(cpu, bsd_support::not_implemented); // ENOSYS
    return true;
}

} // namespace ilemu
