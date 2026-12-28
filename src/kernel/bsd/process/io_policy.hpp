// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/kernel_shared_state.hpp"

#include <cstdint>
#include <limits>
#include <optional>

namespace ilemu::bsd::disk_io_policy {

inline constexpr std::uint32_t get = 1;
inline constexpr std::uint32_t set = 2;
inline constexpr std::uint32_t disk = 0;
inline constexpr std::uint32_t process_scope = 0;
inline constexpr std::uint32_t thread_scope = 1;
inline constexpr std::uint32_t type_offset = sizeof(std::uint32_t);
inline constexpr std::uint32_t policy_offset = 2U * sizeof(std::uint32_t);

struct Request {
    std::uint32_t scope;
    std::uint32_t type;
    std::uint32_t policy;
};

enum class Abi {
    Legacy,
    Darwin13,
};

template <class Memory, class Address>
std::optional<Request> copy_in(const Memory& memory, Address address)
{
    if (address > std::numeric_limits<Address>::max() - policy_offset)
        return std::nullopt;
    const auto scope = memory.read32(address);
    const auto type = memory.read32(address + type_offset);
    const auto policy = memory.read32(address + policy_offset);
    if (!scope || !type || !policy)
        return std::nullopt;
    return Request { *scope, *type, *policy };
}

inline std::optional<std::uint32_t> apply(ProcessContext& process,
    std::uint32_t command, const Request& request,
    std::optional<std::uint32_t> thread_object, Abi abi)
{
    if (request.type != disk ||
        (request.scope != process_scope &&
            (request.scope != thread_scope || !thread_object)))
        return std::nullopt;

    const auto maximum_policy = abi == Abi::Legacy ? 3U : 5U;
    if (command != get && (command != set || request.policy > maximum_policy))
        return std::nullopt;
    auto& stored_policy = request.scope == process_scope
                            ? process.disk_io_policy
                            : process.thread_disk_io_policies[*thread_object];
    if (command == set) {
        // Darwin 13 normalizes an explicit DEFAULT to IMPORTANT (1).
        stored_policy = abi == Abi::Darwin13 && request.policy == 0
                            ? 1U
                            : request.policy;
    }
    return stored_policy;
}

} // namespace ilemu::bsd::disk_io_policy
