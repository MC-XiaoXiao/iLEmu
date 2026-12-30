// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "device_state/graphics_services_capabilities.hpp"
#include "security/sandbox.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <limits>

namespace ilemu::bsd {

struct PosixSharedMemoryObject {
    std::uint32_t owner;
    std::uint32_t group;
    std::uint32_t mode;
    std::shared_ptr<SharedAnonymousPages> pages {
        std::make_shared<SharedAnonymousPages>()
    };
    // XNU permits only one allocation. A zero-sized allocation still
    // prevents later ftruncate or shm_open(O_TRUNC).
    std::optional<std::uint64_t> extent;
    std::string name;

    [[nodiscard]] bool permits(const ProcessContext& process,
        std::uint32_t requested) const
    {
        if (process.effective_uid == 0)
            return true;
        if (process.effective_uid == owner)
            return ((mode >> 6U) & requested) == requested;
        for (std::uint32_t index = 0; index < process.groups.count(); ++index) {
            if (process.groups.at(index, process.effective_gid) == group)
                return ((mode >> 3U) & requested) == requested;
        }
        return (mode & requested) == requested;
    }
};

namespace posix_shm {
    namespace error = darwin::error;
    namespace flags = darwin::open_flag;

    inline std::uint32_t name_error(std::string_view& name)
    {
        if (name.starts_with('/'))
            name.remove_prefix(1);
        if (name.empty() || name.find('/') != std::string::npos)
            return error::invalid_argument;
        return name.size() > 31 ? error::name_too_long : 0U;
    }

    struct OpenResult {
        std::shared_ptr<PosixSharedMemoryObject> object;
        std::uint32_t error;
    };

    inline OpenResult open(KernelSharedState& state, const ProcessContext& process,
        std::string name, std::uint32_t options, std::uint32_t mode,
        const std::shared_ptr<const sandbox::SeatbeltProfile>& label = { })
    {
        std::string_view normalized = name;
        if (const auto code = name_error(normalized))
            return { nullptr, code };
        auto key = std::string(normalized);
        const auto access = options & flags::access_mode;
        if (access == flags::access_mode)
            return { nullptr, error::invalid_argument };

        std::lock_guard lock { state.filesystem_mutex };
        auto& objects = state.shared_memory_objects;
        const auto found = objects.find(key);
        const auto seed = normalized == graphics_services_capability_object_name &&
                (options & flags::create) == 0
            ? std::span<const std::byte>(state.graphics_services_capability_memory)
            : std::span<const std::byte> { };
        if (label) {
            // Darwin MAC receives the original IPC object name. Preserve the
            // existing lookup alias only where it cannot change an evaluation.
            if ((found != objects.end() && found->second->name != name) ||
                (!seed.empty() && normalized != name))
                return { nullptr, error::no_entry };
            if (found == objects.end() && seed.empty()) {
                if ((options & flags::create) == 0)
                    return { nullptr, error::no_entry };
                if (const auto denied = sandbox::evaluate(
                        label, { .operation = "ipc-posix-shm-write-create",
                                   .posix_ipc_name = name }))
                    return { nullptr, denied };
            } else {
                if (access != flags::write_only) {
                    if (const auto denied = sandbox::evaluate(
                            label, { .operation = "ipc-posix-shm-read-data",
                                       .posix_ipc_name = name }))
                        return { nullptr, denied };
                }
                if (access != flags::read_only || (options & flags::truncate) != 0) {
                    if (const auto denied = sandbox::evaluate(
                            label, { .operation = "ipc-posix-shm-write-data",
                                       .posix_ipc_name = name }))
                        return { nullptr, denied };
                }
            }
        }
        if (found != objects.end()) {
            const auto& object = found->second;
            if ((options & (flags::create | flags::exclusive)) ==
                (flags::create | flags::exclusive))
                return { nullptr, error::file_exists };
            if ((options & flags::truncate) != 0 && object->extent)
                return { nullptr, error::invalid_argument };
            const auto requested = (access != flags::write_only ? 4U : 0U) |
                                   (access != flags::read_only ? 2U : 0U);
            return object->permits(process, requested)
                       ? OpenResult { object, 0U }
                       : OpenResult { nullptr, error::permission_denied };
        }
        if ((options & flags::create) == 0 && seed.empty())
            return { nullptr, error::no_entry };

        const auto seed_mask = guest_memory_page_size - 1U;
        auto object = std::make_shared<PosixSharedMemoryObject>(
            PosixSharedMemoryObject { seed.empty() ? process.effective_uid : 0U,
                seed.empty() ? process.effective_gid : 0U,
                seed.empty() ? (mode & 0777U & ~process.file_creation_mask)
                             : 0444U, std::make_shared<SharedAnonymousPages>(),
                std::nullopt, seed.empty() ? std::move(name) : key });
        if (!seed.empty()) {
            object->extent = (seed.size() + seed_mask) & ~seed_mask;
            for (std::size_t offset = 0; offset < seed.size();) {
                const auto count = std::min<std::size_t>(
                    guest_memory_page_size, seed.size() - offset);
                const auto backing = object->pages->at(offset);
                std::copy_n(seed.data() + offset, count, backing->bytes.data());
                offset += count;
            }
        }
        objects.emplace(std::move(key), object);
        return { std::move(object), 0U };
    }

    inline std::uint32_t unlink(KernelSharedState& state,
        const ProcessContext& process, std::string name,
        const std::shared_ptr<const sandbox::SeatbeltProfile>& label = { })
    {
        std::string_view normalized = name;
        if (const auto code = name_error(normalized))
            return code;
        std::lock_guard lock { state.filesystem_mutex };
        auto& objects = state.shared_memory_objects;
        const auto found = objects.find(std::string(normalized));
        if (found == objects.end() || (label && found->second->name != name))
            return error::no_entry;
        if (const auto denied = sandbox::evaluate(label,
                { .operation = "ipc-posix-shm-write-unlink", .posix_ipc_name = name }))
            return denied;
        if (found->second->owner != process.effective_uid &&
            !found->second->permits(process, 2U))
            return error::permission_denied;
        objects.erase(found);
        return 0;
    }

    inline std::uint32_t truncate(KernelSharedState& state,
        PosixSharedMemoryObject& object, std::uint32_t options,
        std::uint64_t length, std::uint64_t page_size)
    {
        const auto mask = page_size - 1U;
        if ((options & flags::access_mode) == flags::read_only ||
            length > std::numeric_limits<std::int64_t>::max() - mask)
            return error::invalid_argument;
        std::lock_guard lock { state.filesystem_mutex };
        if (object.extent)
            return error::invalid_argument;
        object.extent = (length + mask) & ~mask;
        return 0;
    }

    inline std::shared_ptr<GuestFileBacking> mapping(KernelSharedState& state,
        const PosixSharedMemoryObject& object, std::uint64_t offset,
        std::uint64_t requested, std::uint64_t rounded)
    {
        std::shared_lock lock { state.filesystem_mutex };
        if (!object.extent || offset > *object.extent ||
            requested > *object.extent - offset ||
            rounded > std::numeric_limits<std::uint64_t>::max() - offset)
            return { };
        auto result = std::make_shared<GuestFileBacking>(
            std::filesystem::path { }, offset, offset + rounded);
        result->shared_anonymous_pages = object.pages;
        return result;
    }

    template <class Memory>
    bool stat32(Memory& memory, std::uint32_t address, bool layout64,
        KernelSharedState& state, const PosixSharedMemoryObject& object)
    {
        std::array<std::byte, 108> result { };
        const auto put = [&]<class Integer>(std::size_t offset, Integer value) {
            for (std::size_t index = 0; index < sizeof(value); ++index)
                result[offset + index] =
                    static_cast<std::byte>(value >> (index * 8U));
        };
        const std::shared_lock lock { state.filesystem_mutex };
        put(layout64 ? 4U : 8U, static_cast<std::uint16_t>(object.mode));
        put(layout64 ? 16U : 12U, object.owner);
        put(layout64 ? 20U : 16U, object.group);
        put(layout64 ? 60U : 48U, object.extent.value_or(0));
        return memory.copy_to_user(address,
            std::span(result).first(layout64 ? 108U : 96U));
    }
} // namespace posix_shm
} // namespace ilemu::bsd
