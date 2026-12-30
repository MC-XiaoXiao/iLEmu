// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Return guest virtual-memory region information and object metadata.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/vm_map.defs
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/osfmk/mach/mach_vm.defs

#include "kernel/kernel.hpp"

#include "mach/mig_wire_abi.hpp"
#include "mach/vm_map_mig_ids.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>

#include "../support.hpp"
#include "region.hpp"
#include "wire_format.hpp"
#include "wire_reply.hpp"

namespace ilemu {
namespace {

    using namespace mach_support;
    using namespace mach_vm_support;

    constexpr std::uint32_t basic_info_64_flavor = 9U;
    constexpr std::uint32_t basic_info_flavor = 10U;
    constexpr std::uint32_t basic_info_64_word_count = 9U;
    constexpr std::uint32_t basic_info_word_count = 8U;
    constexpr std::uint32_t kern_invalid_argument = 4U;

    [[nodiscard]] std::uint32_t darwin_permissions(MemoryPermission permissions)
    {
        std::uint32_t result = 0;
        if (has_permission(permissions, MemoryPermission::Read))
            result |= 1U;
        if (has_permission(permissions, MemoryPermission::Write))
            result |= 2U;
        if (has_permission(permissions, MemoryPermission::Execute))
            result |= 4U;
        return result;
    }

    constexpr std::uint32_t region_word_count(std::uint32_t flavor)
    {
        return flavor == basic_info_64_flavor ? basic_info_64_word_count
            : flavor == basic_info_flavor ? basic_info_word_count : 0U;
    }

    constexpr std::uint32_t region_reply_size(std::uint32_t width, std::uint32_t count)
    {
        return darwin::mig_wire::complex_reply_word(1, 0) + 2U * width + 4U + count * 4U;
    }

    // The legacy provider writes an in-place complex reply with one null
    // object descriptor, followed by NDR and outputs without a RetCode.
    bool write_region_reply(AddressSpace& memory, std::uint32_t buffer,
        std::uint32_t port, std::uint32_t identifier, std::uint32_t width,
        std::uint32_t count, const AddressSpace::MappingRegion& region)
    {
        using namespace darwin::mig_wire;
        constexpr auto maximum_words = region_reply_size(8U, basic_info_64_word_count) / 4U;
        const auto size = region_reply_size(width, count);
        std::array<std::uint32_t, maximum_words> words {
            message_bits(disposition_move_send_once, 0, true), size, port, 0U, 0U,
            identifier + 100U, 1U, 0U, 0U, port_descriptor_metadata(disposition_move_send),
            0U, 1U
        };
        auto index = complex_reply_word(1, 0) / 4U;
        // Both the base and span fit in 32 bits. Wide fields have zero high words.
        words[index] = region.address;
        index += width / 4U;
        words[index] = static_cast<std::uint32_t>(region.end - region.address);
        index += width / 4U;
        words[index++] = count;
        words[index++] = darwin_permissions(region.permissions);
        words[index++] = darwin_permissions(region.maximum_permissions);
        words[index] = static_cast<std::uint32_t>(region.inheritance);
        return write_words(memory, buffer, std::span { words }.first(size / 4U));
    }

} // namespace

std::optional<std::uint32_t> vm_mig::Region::try_synchronous_locked(AddressSpace& memory,
    DarwinVersion version, std::span<const std::uint32_t> registers,
    std::span<const std::byte> request)
{
    const auto identifier = read_little_word(request, 20U);
    const auto width = MachVmWireFormat::for_interface(
        identifier == mach_vm_region_identifier, version).address_size();
    constexpr auto payload = darwin::mig_wire::simple_request_payload_base;
    if (request.size() != payload + width + 8U ||
        (width == 8U && read_little_word(request, payload + 4U)))
        return std::nullopt;
    const auto count = region_word_count(read_little_word(request, payload + width));
    if (!count || read_little_word(request, payload + width + 4U) < count ||
        registers[3] < region_reply_size(width, count) + darwin::mig_wire::trailer_minimum_size)
        return std::nullopt;
    const auto region = memory.mapping_region_at_or_after(read_little_word(request, payload));
    if (!region || region->end - region->address > UINT32_MAX)
        return std::nullopt;
    return write_region_reply(memory, registers[0], registers[4], identifier, width, count, *region)
        ? kern_success : mach_receive_invalid_data;
}

bool CompatibilityKernel::dispatch_mach_vm_region_message(
    Cpu& cpu, const MachMessageRequest& request)
{
    if (!vm_mig::Region::handles(request.identifier))
        return false;
    const auto is_vm_region = request.identifier == mig_message_id(xnu::mig::vm_map::Routine::vm_region);
    const auto is_mach_vm = request.identifier == vm_mig::Region::mach_vm_region_identifier;
    auto& registers = cpu.registers();
    const auto profile = MachVmWireFormat::for_interface(
        is_mach_vm, shared_state_->darwin_version);
    const auto width = profile.address_size();
    constexpr auto payload = darwin::mig_wire::simple_request_payload_base;
    const auto region_request_size = payload + width + 8U;
    if (registers[2] < region_request_size) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }
    const auto address =
        profile.read_address(memory_, request.address + payload);
    const auto flavor = memory_.read32(request.address + payload + width);
    const auto capacity =
        memory_.read32(request.address + payload + width + 4U);
    if (!address || !flavor || !capacity) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }

    const auto requested_count = region_word_count(*flavor);
    std::optional<std::uint32_t> target_pid;
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        target_pid = target_task_for_port(
            *shared_state_, process_.pid, request.remote_port);
    }
    const auto fail_kernel = [&](std::uint32_t result) {
        if (!write_simple_reply(memory_, request.address, request.local_port,
                request.identifier, result)) {
            registers[0] = mach_receive_invalid_data;
        } else {
            registers[0] = kern_success;
        }
        output_.write("[vm] region caller=" + std::to_string(process_.pid) +
                      " target=" + std::to_string(target_pid.value_or(0)) +
                      " interface=" +
                      (is_mach_vm        ? std::string { "mach_vm" }
                          : is_vm_region ? std::string { "vm_region" }
                                         : std::string { "vm_map" }) +
                      " address=" + std::to_string(*address) +
                      " flavor=" + std::to_string(*flavor) +
                      " capacity=" + std::to_string(*capacity) +
                      " result=" + std::to_string(result) + "\n");
        return true;
    };
    if (!target_pid || requested_count == 0U || *capacity < requested_count)
        return fail_kernel(kern_invalid_argument);
    if (*address > UINT32_MAX)
        return fail_kernel(kern_invalid_address);

    std::optional<AddressSpace::MappingRegion> region;
    if (*target_pid == process_.pid) {
        region = memory_.mapping_region_at_or_after(
            static_cast<std::uint32_t>(*address));
    } else if (task_memory_region_query_) {
        region = task_memory_region_query_(
            *target_pid, static_cast<std::uint32_t>(*address));
    }
    if (!region || region->end <= region->address ||
        region->end - region->address >
            std::numeric_limits<std::uint32_t>::max()) {
        return fail_kernel(kern_invalid_address);
    }

    if (registers[3] < region_reply_size(width, requested_count) ||
        !write_region_reply(memory_, request.address, request.local_port, request.identifier,
            width, requested_count, *region)) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }

    if (output_.enabled("[vm]")) {
        output_.write("[vm] region caller=" + std::to_string(process_.pid) +
                      " target=" + std::to_string(*target_pid) + " interface=" +
                      (is_mach_vm        ? std::string { "mach_vm" }
                          : is_vm_region ? std::string { "vm_region" }
                                         : std::string { "vm_map" }) +
                      " requested=" + std::to_string(*address) +
                      " address=" + std::to_string(region->address) +
                      " size=" + std::to_string(region->end - region->address) +
                      " protection=" + std::to_string(darwin_permissions(region->permissions)) +
                      " flavor=" + std::to_string(*flavor) + " result=0\n");
    }
    registers[0] = kern_success;
    return true;
}

} // namespace ilemu
