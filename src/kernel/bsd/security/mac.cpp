// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch guest mandatory-access-control policy queries and
// supported operations.

#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"

#include "../support.hpp"
#include "sandbox.hpp"
#include "extensions.hpp"

#include <cctype>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace ilemu {

namespace {

    // The launcher supplies the fixed user home in the guest exec environment.
    // Recognize only data containers. Ordinary daemon homes are not containers.
    std::string data_container(const KernelSharedState::ProcessRecord& process)
    {
        constexpr std::string_view key = "CFFIXED_USER_HOME=";
        for (const auto& variable : process.environment) {
            std::string_view value = variable;
            if (!value.starts_with(key))
                continue;
            value.remove_prefix(key.size());
            auto path = value;
            if (path.starts_with("/private/"))
                path.remove_prefix(8);
            constexpr std::string_view apps = "/var/mobile/Containers/Data/Application/";
            constexpr std::string_view plugins = "/var/mobile/Containers/Data/PluginKitPlugin/";
            if (path.starts_with(apps))
                path.remove_prefix(apps.size());
            else if (path.starts_with(plugins))
                path.remove_prefix(plugins.size());
            else
                return {};
            if (path.size() != 36U)
                return {};
            for (std::size_t i = 0; i < path.size(); ++i) {
                const bool separator = i == 8 || i == 13 || i == 18 || i == 23;
                if (separator ? path[i] != '-' : !std::isxdigit(static_cast<unsigned char>(path[i])))
                    return {};
            }
            return std::string { value };
        }
        return {};
    }

    // sandbox_container_path_for_pid uses three 64-bit slots on iOS 8 ARM.
    std::uint32_t container_path(AddressSpace& memory, KernelSharedState& state,
        std::uint32_t request)
    {
        if (!request || request > UINT32_MAX - 23U)
            return darwin::error::bad_address;
        const auto pid = memory.read64(request);
        const auto buffer = memory.read64(request + 8U);
        const auto capacity = memory.read64(request + 16U);
        if (!pid || !buffer || !capacity || !*buffer || *buffer > UINT32_MAX)
            return darwin::error::bad_address;
        if (!*pid || *pid > INT32_MAX)
            return darwin::error::no_such_process;

        std::string path;
        {
            const std::lock_guard lock { state.mach_mutex };
            const auto found = state.processes.find(static_cast<std::uint32_t>(*pid));
            if (found == state.processes.end() || found->second.exited)
                return darwin::error::no_such_process;
            path = data_container(found->second);
        }
        if (path.empty())
            return darwin::error::no_entry;
        if (*capacity <= path.size())
            return darwin::error::result_too_large;
        if (*buffer + path.size() > UINT32_MAX ||
            !memory.copy_in(static_cast<std::uint32_t>(*buffer),
                std::as_bytes(std::span { path.c_str(), path.size() + 1U })))
            return darwin::error::bad_address;
        return 0;
    }

} // namespace

bool CompatibilityKernel::dispatch_bsd_security(Cpu& cpu, std::uint32_t number)
{
    if (number == 483U) {
        dispatch_bsd_csr(cpu);
        return true;
    }
    if (number != darwin::syscall::mac_syscall)
        return false;

    const auto& registers = cpu.registers();
    const auto policy = memory_.read_c_string(registers[0], 128U);
    if (!policy) {
        bsd_error(cpu, darwin::error::bad_address);
        return true;
    }

    if (*policy == "Sandbox") {
        if (registers[1] == 4U && shared_state_->darwin_version >= DarwinGeneration::Ios8) {
            if (const auto error = container_path(memory_, *shared_state_, registers[2]))
                bsd_error(cpu, error);
            else
                bsd_success(cpu, 0);
            return true;
        }
        auto result = bsd::sandbox::dispatch(
            memory_, shared_state_->darwin_version, registers[1], registers[2]);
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
