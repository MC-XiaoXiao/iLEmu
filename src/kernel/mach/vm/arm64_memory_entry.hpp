// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "arm64_transfer.hpp"
#include "foundation/vm_purgable.hpp"
#include <limits>

namespace ilemu::vm_mig::arm64_memory_entry {

inline constexpr std::uint32_t make_entry = 4817;
inline constexpr std::uint32_t map_entry = 4811;
inline constexpr auto page_size = AddressSpace64::user_page_size;
inline constexpr auto page_mask = page_size - 1U;
inline constexpr std::uint32_t protection_mask = 7;
inline constexpr std::uint32_t protection_is_mask = 0x40U;
inline constexpr std::uint32_t protection_failure = 2;

inline bool handles(std::uint32_t identifier)
{
    return identifier == make_entry || identifier == map_entry;
}

inline std::optional<std::uint32_t> dispatch_locked(KernelSharedState& state,
    KernelSharedState::MachMessage& request, std::uint32_t identifier)
{
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    using arm64_transfer::wide_argument;
    namespace mach = darwin::mach;
    namespace ipc = xnu::ipc;
    using Message = KernelSharedState::MachMessage;
    const auto error = [&](std::uint32_t result) {
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, std::array { 0U, 1U, result });
    };
    const auto bytes = std::span<const std::byte>(request.bytes);
    const bool creating = identifier == make_entry;
    if (bytes.size() != (creating ? 68U : 100U) ||
        (read_little_word(bytes, 0U) & message_complex_bit) == 0 ||
        read_little_word(bytes, 24U) != 1U ||
        (read_little_word(bytes, 36U) >> descriptor_type_shift) !=
            port_descriptor_type)
        return error(darwin::mig::bad_arguments);
    auto* memory = arm64_transfer::target_memory_locked(state, request);
    if (!memory)
        return error(mach::invalid_argument);

    const KernelSharedState::MachMemoryEntry* parent = nullptr;
    if (read_little_word(bytes, complex_descriptor_base) != ipc::null_name) {
        const auto handle = std::ranges::find(request.port_transfers,
            complex_descriptor_base, &Message::PortTransfer::descriptor_offset);
        if (handle == request.port_transfers.end() ||
            handle->right != ipc::Right::Send)
            return error(mach::invalid_argument);
        const auto entry = state.mach_memory_entries.find(handle->object);
        if (entry == state.mach_memory_entries.end())
            return error(mach::invalid_argument);
        parent = &entry->second;
    }

    const auto requested_size = wide_argument(bytes, creating ? 48U : 56U);
    if (requested_size == 0 || requested_size >
            std::numeric_limits<std::uint64_t>::max() - page_mask)
        return error(mach::invalid_argument);
    const auto size = (requested_size + page_mask) & ~page_mask;
    if (creating) {
        const auto offset = wide_argument(bytes, 56U);
        const auto access = read_little_word(bytes, 64U);
        constexpr std::uint32_t named_create = 0x0002'0000U;
        constexpr std::uint32_t purgable = 0x0004'0000U;
        constexpr std::uint32_t vm_copy = 0x0020'0000U;
        constexpr std::uint32_t vm_share = 0x0040'0000U;
        if ((access & ~(protection_mask | protection_is_mask | named_create |
                 purgable | vm_copy | vm_share)) != 0)
            return error(mach::invalid_value);
        const bool mask_protection = (access & protection_is_mask) != 0;
        if (mask_protection) {
            // Publish an intersection for the caller's existing data mapping.
            constexpr std::uint32_t data_protection = 3U;
            if (parent || (access & ~(data_protection | protection_is_mask | vm_share)) != 0)
                return error(mach::invalid_value);
            if (state.task_port_pids.at(request.destination) != request.sender_pid)
                return error(mach::invalid_argument);
        }
        if (size > mach_support::maximum_ool_payload)
            return error(mach::resource_shortage);

        KernelSharedState::MachMemoryEntry result;
        result.size = size;
        result.protection = access & protection_mask;
        result.purgable = (access & purgable) != 0;
        if (result.purgable && ((access & named_create) == 0 ||
                !has_permission(static_cast<MemoryPermission>(result.protection),
                    MemoryPermission::Write)))
            return error(mach::invalid_argument);
        try {
            if ((access & named_create) != 0) {
                if (parent || offset != 0)
                    return error(mach::invalid_argument);
                result.object = std::make_shared<KernelSharedState::MachMemoryObject>();
                if (result.purgable)
                    result.object->purgable = std::make_shared<VmPurgableObject>();
                auto& pages = result.object->pages;
                pages.reserve(size / AddressSpace64::page_size);
                for (std::uint64_t base = 0; base < size; base += AddressSpace64::page_size) {
                    auto page = std::make_shared<GuestPageBacking>();
                    if (result.object->purgable)
                        result.object->purgable->track_page(page);
                    pages.push_back(std::move(page));
                }
            } else if (parent) {
                if ((offset & page_mask) != 0 || offset > parent->size ||
                    size > parent->size - offset)
                    return error(mach::invalid_argument);
                if ((result.protection & parent->protection) != result.protection)
                    return error(protection_failure);
                result.object = parent->object;
                result.first_page = parent->first_page + offset / AddressSpace64::page_size;
                result.purgable = parent->purgable;
            } else {
                const auto base = offset & ~page_mask;
                if (!memory->accessible(base, size, MemoryPermission::None))
                    return error(mach::invalid_address);
                if (mask_protection) {
                    constexpr std::array data_permissions {
                        MemoryPermission::Read, MemoryPermission::Write
                    };
                    for (const auto permission : data_permissions) {
                        const auto bit = static_cast<std::uint32_t>(permission);
                        if ((result.protection & bit) != 0 &&
                            !memory->accessible(base, size, permission))
                            result.protection &= ~bit;
                    }
                    if (result.protection == 0)
                        return error(protection_failure);
                }
                if (!memory->accessible(base, size,
                        static_cast<MemoryPermission>(result.protection)))
                    return error(protection_failure);
                result.object = std::make_shared<KernelSharedState::MachMemoryObject>();
                auto& pages = result.object->pages;
                if ((access & vm_copy) != 0) {
                    if (!memory->accessible(base, size, MemoryPermission::Read))
                        return error(protection_failure);
                    pages.reserve(size / AddressSpace64::page_size);
                    for (auto address = base; address < base + size;
                         address += AddressSpace64::page_size) {
                        auto page = std::make_shared<GuestPageBacking>();
                        if (!memory->copy_out(address, page->bytes))
                            return error(mach::invalid_address);
                        pages.push_back(std::move(page));
                    }
                } else {
                    auto exported = memory->share_pages(base, size);
                    if (!exported)
                        return error(mach::invalid_address);
                    pages = std::move(*exported);
                    result.object->purgable = memory->purgable_object_in_range(base, size);
                }
            }
        } catch (const std::bad_alloc&) {
            return error(mach::resource_shortage);
        }

        const auto object = state.allocate_mach_object();
        if (!state.mach_port_objects.create(object))
            return error(mach::resource_shortage);
        try {
            state.mach_memory_entries.emplace(object, std::move(result));
        } catch (const std::bad_alloc&) {
            mach_support::remove_port_object_locked(state, object);
            return error(mach::resource_shortage);
        }
        const std::array ports { Message::PortTransfer { complex_descriptor_base,
            object, std::nullopt, object, ipc::Right::Send, disposition_move_send } };
        const std::array payload { 1U, object, 0U,
            port_descriptor_metadata(disposition_move_send), 0U, 1U,
            static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size >> 32U) };
        const auto delivered = mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, payload, ports);
        if (!delivered)
            mach_support::remove_port_object_locked(state, object);
        return delivered;
    }

    const auto hint = wide_argument(bytes, 48U);
    const auto mask = wide_argument(bytes, 64U);
    const auto flags = read_little_word(bytes, 72U);
    const auto offset = wide_argument(bytes, 76U);
    const auto copy = read_little_word(bytes, 84U) != 0U;
    const auto current = read_little_word(bytes, 88U);
    const auto maximum = read_little_word(bytes, 92U);
    const auto inheritance = read_little_word(bytes, 96U);
    if (mask == std::numeric_limits<std::uint64_t>::max() ||
        (mask & (mask + 1U)) != 0 || inheritance > 2U ||
        ((current | maximum) & ~(protection_mask | protection_is_mask)) != 0)
        return error(mach::invalid_argument);
    const auto allowed = parent ? parent->protection : protection_mask;
    const auto effective = [&](std::uint32_t bits) {
        return bits & ((bits & protection_is_mask) != 0 ? allowed : protection_mask);
    };
    const auto permissions = effective(current);
    const auto ceiling = effective(maximum);
    if ((permissions & ceiling) != permissions || (ceiling & allowed) != ceiling)
        return error(protection_failure);
    const VmMappingAttributes attributes { static_cast<MemoryPermission>(ceiling),
        static_cast<VmInheritance>(inheritance) };
    const bool verified_execution =
        has_permission(static_cast<MemoryPermission>(permissions), MemoryPermission::Execute) &&
        arm64_transfer::requires_verified_execution_locked(state, request, *memory);
    const auto mode = (flags & mach::vm_flags_overwrite) != 0
        ? AddressSpace64::MappingMode::Replace : AddressSpace64::MappingMode::Exclusive;
    const bool anywhere = (flags & mach::vm_flags_anywhere) != 0;
    const auto alignment = std::max(page_size, mask + 1U);
    const auto address = anywhere ? hint : hint & ~page_mask;
    std::optional<std::uint64_t> mapped;
    try {
        if (parent) {
            if ((offset & page_mask) != 0 || offset > parent->size ||
                size > parent->size - offset || !parent->object)
                return error(mach::invalid_argument);
            const auto first = parent->first_page + offset / AddressSpace64::page_size;
            const auto count = size / AddressSpace64::page_size;
            const auto& pages = parent->object->pages;
            if (first > pages.size() || count > pages.size() - first)
                return error(mach::invalid_argument);
            const auto backing = std::span(pages).subspan(first, count);
            if (verified_execution && !std::ranges::all_of(backing, [](const auto& page) {
                    return page && page->verified_code(0, AddressSpace64::page_size);
                }))
                return error(protection_failure);
            mapped = memory->map_page_backings(address,
                backing,
                static_cast<MemoryPermission>(permissions), alignment, attributes,
                anywhere ? std::nullopt : std::optional { mode }, copy,
                copy ? nullptr : parent->object->purgable);
        } else if (offset == 0) {
            if (verified_execution)
                return error(protection_failure);
            std::shared_ptr<VmPurgableObject> purgable;
            if ((flags & mach::vm_flags_purgable) != 0) {
                if (size > std::numeric_limits<std::uint32_t>::max())
                    return error(mach::invalid_argument);
                purgable = std::make_shared<VmPurgableObject>();
            }
            const auto access = static_cast<MemoryPermission>(permissions);
            if (anywhere)
                mapped = memory->allocate(size, access, address, alignment, attributes, purgable);
            else if ((address & (alignment - 1U)) == 0 &&
                     memory->map(address, size, access, mode, attributes, purgable))
                mapped = address;
        }
    } catch (const std::bad_alloc&) {
        return error(mach::resource_shortage);
    }
    if (!mapped)
        return error(mach::no_space);
    return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
        std::array { 0U, 1U, mach::success, static_cast<std::uint32_t>(*mapped),
            static_cast<std::uint32_t>(*mapped >> 32U) });
}

} // namespace ilemu::vm_mig::arm64_memory_entry
