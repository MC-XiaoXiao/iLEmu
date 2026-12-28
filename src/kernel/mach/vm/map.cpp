// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Map guest virtual-memory objects and requested address ranges.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/vm_map.defs
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/osfmk/mach/mach_vm.defs

#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/vm_map_mig_ids.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <span>
#include <string>

#include "../support.hpp"
#include "wire_reply.hpp"
#include "wire_format.hpp"

namespace ilemu {
namespace {

    using namespace mach_support;
    using namespace mach_vm_support;

    constexpr std::uint32_t vm_map_request_size = 84U;
    constexpr std::uint32_t vm_map_64_request_size = 88U;
    constexpr std::uint32_t reply_size = 40U;
    constexpr std::uint32_t kern_protection_failure = 2U;
    constexpr std::uint32_t kern_no_space = 3U;
    constexpr std::uint32_t kern_invalid_argument = 4U;
    constexpr std::uint32_t vm_protection_mask = 0x7U;
    constexpr std::uint32_t vm_protection_is_mask = 0x40U;
    constexpr std::uint32_t vm_flags_user_map =
        0x00000001U | 0x00000002U | 0x00000010U | 0x00070000U |
        0xff000000U;

    [[nodiscard]] MemoryPermission memory_permissions(std::uint32_t protection)
    {
        MemoryPermission result = MemoryPermission::None;
        if ((protection & 1U) != 0)
            result |= MemoryPermission::Read;
        if ((protection & 2U) != 0)
            result |= MemoryPermission::Write;
        if ((protection & 4U) != 0)
            result |= MemoryPermission::Execute;
        return result;
    }

    [[nodiscard]] std::optional<std::uint32_t> round_page_size(
        std::uint32_t size)
    {
        constexpr auto mask = AddressSpace::page_size - 1U;
        if (size == 0 ||
            size > std::numeric_limits<std::uint32_t>::max() - mask)
            return std::nullopt;
        return (size + mask) & ~mask;
    }

    constexpr std::uint32_t map_field_offset(bool is_64, std::uint32_t width_delta,
        std::size_t index)
    {
        const auto& arguments = is_64 ? xnu::mig::vm_map::vm_map_64_arguments
                                      : xnu::mig::vm_map::vm_map_arguments;
        // The object is a descriptor. Only inline address, size and mask widen.
        const auto expanded = index == 5U || index <= 1U ? 0U
            : index <= 3U ? static_cast<std::uint32_t>(index - 1U) : 3U;
        return arguments[index].request_offset + expanded * width_delta;
    }

    bool select_map_address(AddressSpace& memory, std::uint32_t& address,
        std::uint32_t size, std::uint32_t mask, std::uint32_t flags)
    {
        if (flags & darwin::mach::vm_flags_anywhere)
            address = find_free_guest_region(memory, default_dynamic_base, size, mask).value_or(0);
        const auto end = std::uint64_t { address } + size;
        if (!address || address % AddressSpace::page_size || (address & mask) ||
            end > (std::uint64_t { 1 } << 32U))
            return false;
        // One interval lookup also covers nonresident and PROT_NONE pages.
        const auto region = memory.mapping_region_at_or_after(address);
        return !region || region->address >= end;
    }

    bool write_map_reply(AddressSpace& memory, std::uint32_t buffer,
        std::uint32_t port, std::uint32_t identifier, MachVmWireFormat wire,
        std::uint32_t result, std::uint32_t address)
    {
        const auto size = reply_size + wire.address_size() - 4U;
        const std::array words {
            darwin::mig_wire::message_bits(darwin::mig_wire::disposition_move_send_once),
            size, port, 0U, 0U, identifier + 100U, 0U, 1U, result, address, 0U
        };
        return write_words(memory, buffer, std::span { words }.first(size / 4U));
    }

} // namespace

bool CompatibilityKernel::try_anonymous_vm_map_locked(
    Cpu& cpu, std::span<const std::byte> bytes)
{
    // Wide ARM32 mach_vm_map has one port descriptor, NDR, then three
    // four-byte-aligned 64-bit fields. Only the null COPY_SEND is inert.
    const auto wire = MachVmWireFormat::for_interface(true, shared_state_->darwin_version);
    constexpr auto request_size = vm_map_64_request_size + 3U * 4U;
    constexpr auto capacity = reply_size + 4U + darwin::mig_wire::trailer_minimum_size;
    auto& r = cpu.registers();
    if (wire.address_size() != 8U || bytes.size() != request_size || r[3] < capacity ||
        !message_range_fits(r[0], bytes.size()) || !message_range_fits(r[0], r[3]) ||
        read_little_word(bytes, 24U) != 1U || read_little_word(bytes, 28U) ||
        read_little_word(bytes, 36U) != (darwin::mig_wire::disposition_copy_send << 16U) ||
        target_task_for_port(*shared_state_, process_.pid, read_little_word(bytes, 8U)) != process_.pid)
        return false;

    const auto word = [&](std::size_t index, std::uint32_t extra = 0U) {
        return read_little_word(bytes, map_field_offset(true, 4U, index) + extra);
    };
    auto address = word(1);
    const auto size = round_page_size(word(2));
    const auto mask = word(3);
    const auto flags = word(4);
    const auto protection = word(8);
    const auto maximum = word(9);
    const auto inheritance = word(10);
    if (word(1, 4U) || word(2, 4U) || word(3, 4U) || !size ||
        (flags & ~(0xff00'0000U | darwin::mach::vm_flags_anywhere)) ||
        word(6) || word(6, 4U) || word(7) ||
        (protection & ~3U) || (maximum & ~vm_protection_mask) ||
        inheritance > static_cast<std::uint32_t>(VmInheritance::None) ||
        !select_map_address(memory_, address, *size, mask, flags))
        return false;

    // Exclusive insertion rechecks overlap under the VM write lock. Keep
    // AddressSpace's normal generation and native mirror publication.
    const auto mapped = memory_.map_anonymous(address, *size, memory_permissions(protection),
        AddressSpace::AnonymousMappingMode::Exclusive,
        { memory_permissions(maximum), static_cast<VmInheritance>(inheritance) });
    // From here even a copyout error is final. Never retry a committed map.
    r[0] = write_map_reply(memory_, r[0], read_little_word(bytes, 12U),
        mach_vm_map_identifier, wire, mapped ? kern_success : kern_no_space, address)
        ? kern_success : mach_receive_invalid_data;
    return true;
}

bool CompatibilityKernel::dispatch_mach_vm_map_message(
    Cpu& cpu, const MachMessageRequest& request)
{
    using xnu::mig::vm_map::Routine;
    const auto is_mach_vm = request.identifier == mach_vm_map_identifier;
    const auto is_64 =
        request.identifier == mig_message_id(Routine::vm_map_64) || is_mach_vm;
    if (!is_64 && request.identifier != mig_message_id(Routine::vm_map))
        return false;

    auto& registers = cpu.registers();
    const auto wire = MachVmWireFormat::for_interface(
        is_mach_vm, shared_state_->darwin_version);
    const auto width_delta = wire.address_size() - 4U;
    const auto address_reply_size = reply_size + width_delta;
    const auto required_request_size =
        (is_64 ? vm_map_64_request_size : vm_map_request_size) + 3U * width_delta;
    if (registers[2] < required_request_size || registers[3] < address_reply_size ||
        !message_range_fits(request.address, registers[2]) ||
        !message_range_fits(request.address, registers[3])) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }

    const auto request_offset = [&](std::size_t index) {
        return request.address + map_field_offset(is_64, width_delta, index);
    };
    const auto wide_address = wire.read_address(memory_, request_offset(1));
    const auto wide_size = wire.read_address(memory_, request_offset(2));
    const auto wide_mask = wire.read_address(memory_, request_offset(3));
    if (!wide_address || !wide_size || !wide_mask) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }
    std::optional<std::uint32_t> address { static_cast<std::uint32_t>(*wide_address) };
    const auto requested_size = static_cast<std::uint32_t>(*wide_size);
    const auto alignment_mask = static_cast<std::uint32_t>(*wide_mask);
    const auto flags = memory_.read32(request_offset(4));
    const auto object_name =
        memory_.read32(request_offset(5));
    std::optional<std::uint64_t> object_offset;
    if (is_64) {
        object_offset =
            memory_.read64(request_offset(6));
    } else if (const auto value = memory_.read32(
                   request_offset(6))) {
        object_offset = *value;
    }
    const auto copy =
        memory_.read32(request_offset(7));
    const auto protection =
        memory_.read32(request_offset(8));
    const auto maximum_protection =
        memory_.read32(request_offset(9));
    const auto inheritance =
        memory_.read32(request_offset(10));
    if (!flags || !object_name ||
        !object_offset || !copy || !protection || !maximum_protection ||
        !inheritance) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }

    const auto requested_address = *address;
    auto effective_protection = *protection & ~vm_protection_is_mask;
    auto effective_maximum_protection =
        *maximum_protection & ~vm_protection_is_mask;
    const auto size = round_page_size(requested_size);
    std::uint32_t result = kern_success;
    if (*wide_address > UINT32_MAX || *wide_size > UINT32_MAX ||
        *wide_mask > UINT32_MAX || !size ||
        ((*flags & ~vm_flags_user_map) != 0) ||
        ((effective_protection | effective_maximum_protection) &
            ~vm_protection_mask) != 0 ||
        *inheritance > static_cast<std::uint32_t>(VmInheritance::None)) {
        result = kern_invalid_argument;
    }

    bool targets_current_task = false;
    std::optional<KernelSharedState::MachMemoryEntry> entry;
    if (result == kern_success) {
        std::lock_guard lock { shared_state_->mach_mutex };
        targets_current_task =
            target_task_for_port(*shared_state_, process_.pid,
                request.remote_port) == process_.pid;
        if (*object_name != 0) {
            const auto object = resolve_name_with_right(*shared_state_,
                process_.pid, *object_name, xnu::ipc::Right::Send);
            const auto found =
                object ? shared_state_->mach_memory_entries.find(*object)
                       : shared_state_->mach_memory_entries.end();
            if (found != shared_state_->mach_memory_entries.end())
                entry = found->second;
        }
    }
    if (result == kern_success && !targets_current_task)
        result = kern_invalid_argument;
    if (result == kern_success && *object_name != 0 && !entry)
        result = kern_invalid_argument;

    if (result == kern_success &&
        !select_map_address(memory_, *address, *size, alignment_mask, *flags))
        result = kern_no_space;

    bool map_ok = false;
    if (result == kern_success && entry) {
        // VM_PROT_IS_MASK requests the intersection with a named entry's
        // permissions. Without it, exceeding those permissions remains an
        // error. The flag is a mapping operation, never a page permission.
        if ((*protection & vm_protection_is_mask) != 0U)
            effective_protection &= entry->protection;
        if ((*maximum_protection & vm_protection_is_mask) != 0U)
            effective_maximum_protection &= entry->protection;
        if (*object_offset % AddressSpace::page_size != 0 ||
            *object_offset > entry->size ||
            *size > entry->size - *object_offset) {
            result = kern_invalid_argument;
        } else if ((effective_protection & entry->protection) !=
                       effective_protection ||
                   (effective_maximum_protection & entry->protection) !=
                       effective_maximum_protection) {
            result = kern_protection_failure;
        } else {
            const auto first_page =
                entry->first_page + *object_offset / AddressSpace::page_size;
            const auto page_count = *size / AddressSpace::page_size;
            if (!entry->object || first_page > entry->object->pages.size() ||
                page_count > entry->object->pages.size() - first_page) {
                result = kern_invalid_argument;
            } else {
                const std::span<const std::shared_ptr<GuestPageBacking>> pages {
                    entry->object->pages.data() + first_page, page_count
                };
                const auto mode =
                    *copy != 0 ? AddressSpace::PageMappingMode::CopyOnWrite
                               : AddressSpace::PageMappingMode::Shared;
                map_ok = memory_.map_page_backings(*address, *size,
                    memory_permissions(effective_protection), pages, mode,
                    nullptr,
                    { memory_permissions(effective_maximum_protection),
                        static_cast<VmInheritance>(*inheritance) });
            }
        }
    } else if (result == kern_success) {
        map_ok = memory_.map_anonymous(*address, *size,
            memory_permissions(effective_protection),
            AddressSpace::AnonymousMappingMode::Exclusive,
            { memory_permissions(effective_maximum_protection),
                static_cast<VmInheritance>(*inheritance) });
    }
    if (result == kern_success && !map_ok)
        result = kern_no_space;

    if (!write_map_reply(memory_, request.address, request.local_port,
            request.identifier, wire, result, *address)) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }

    if (output_.enabled("[vm]")) {
        output_.write(
            "[vm] map pid=" + std::to_string(process_.pid) + " interface=" +
            (is_mach_vm ? std::string { "mach_vm" } : std::string { "vm_map" }) +
            " requested=" + std::to_string(requested_address) + " address=" +
            std::to_string(*address) + " size=" + std::to_string(size.value_or(0)) +
            " mask=" + std::to_string(alignment_mask) +
            " flags=" + std::to_string(*flags) +
            " object=" + std::to_string(*object_name) + " offset=" +
            std::to_string(*object_offset) + " copy=" + std::to_string(*copy != 0) +
            " protection=" + std::to_string(*protection) +
            " effective-protection=" + std::to_string(effective_protection) +
            " inheritance=" + std::to_string(*inheritance) +
            " result=" + std::to_string(result) + "\n");
    }
    registers[0] = kern_success;
    return true;
}

} // namespace ilemu
