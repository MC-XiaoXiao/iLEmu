// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "security/sandbox.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu::bsd {

struct PosixSemaphoreObject {
    SemaphoreState semaphore;
    std::uint32_t owner;
    std::uint32_t group;
    std::uint32_t mode;

    [[nodiscard]] bool permits(const ProcessContext& process,
        std::uint32_t access) const
    {
        if (process.effective_uid == 0)
            return true;
        const auto requested = ((access & 1U) != 0 ? 4U : 0U) |
                               ((access & 2U) != 0 ? 2U : 0U);
        if (process.effective_uid == owner)
            return ((mode >> 6U) & requested) == requested;
        for (std::uint32_t index = 0; index < process.groups.count(); ++index) {
            if (process.groups.at(index, process.effective_gid) == group)
                return ((mode >> 3U) & requested) == requested;
        }
        return (mode & requested) == requested;
    }
};

namespace named_semaphore {
namespace error = darwin::error;
inline constexpr std::uint32_t maximum_value = 32767;

inline std::uint32_t authorize_locked(
    const KernelSharedState& state, std::uint32_t pid)
{
    return sandbox::enforce_locked(state, pid, { .operation = "ipc-posix-sem" });
}

inline std::uint32_t validate_name(std::string_view name)
{
    if (name.empty())
        return error::invalid_argument;
    if (name.size() >= 31)
        return error::name_too_long;
    return 0;
}

struct OpenResult {
    std::shared_ptr<SemaphoreState> semaphore;
    std::uint32_t error;
};

inline OpenResult open_locked(KernelSharedState& state,
    const ProcessContext& process, const std::string& name, std::uint32_t flags,
    std::uint32_t mode, std::uint32_t initial_value)
{
    if (const auto result = validate_name(name))
        return { nullptr, result };
    const bool create = (flags & darwin::open_flag::create) != 0;
    if (create && initial_value > maximum_value)
        return { nullptr, error::invalid_argument };
    auto& objects = state.posix_named_semaphore_objects;
    const auto found = objects.find(name);
    if (found != objects.end()) {
        if (create && (flags & darwin::open_flag::exclusive) != 0)
            return { nullptr, error::file_exists };
        if (const auto denied = authorize_locked(state, process.pid))
            return { nullptr, denied };
        if (!found->second->permits(process, (flags + 1U) & 3U))
            return { nullptr, error::permission_denied };
        return { { found->second, &found->second->semaphore }, 0 };
    }
    if (!create)
        return { nullptr, error::no_entry };
    if (const auto denied = authorize_locked(state, process.pid))
        return { nullptr, denied };

    auto created = std::make_shared<PosixSemaphoreObject>(
        PosixSemaphoreObject { { initial_value, 0, { } }, process.effective_uid,
            process.effective_gid, mode & 07777U & ~process.file_creation_mask });
    objects.emplace(name, created);
    return { { created, &created->semaphore }, 0 };
}

inline std::uint32_t unlink_locked(KernelSharedState& state,
    const ProcessContext& process, const std::string& name)
{
    if (const auto result = validate_name(name))
        return result;
    auto& objects = state.posix_named_semaphore_objects;
    const auto found = objects.find(name);
    if (found == objects.end())
        return error::no_entry;
    if (const auto denied = authorize_locked(state, process.pid))
        return denied;
    // XNU's unlink applies psem_access to the stored mode.
    if (!found->second->permits(process, found->second->mode))
        return error::permission_denied;
    objects.erase(found);
    return 0;
}

} // namespace named_semaphore
} // namespace ilemu::bsd
