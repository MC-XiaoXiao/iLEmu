// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
#include "deallocate.hpp"
#include "wire_format.hpp"
#include "kernel/kernel.hpp"
#include <algorithm>
#include <limits>

namespace ilemu {
namespace {
bool unmap_guest_memory(
    AddressSpace& memory, Cpu& cpu, std::uint32_t address, std::uint32_t size)
{
    if (!memory.unmap(address, size))
        return false;
    if (size == 0U)
        return true;

    constexpr auto page_mask =
        static_cast<std::uint64_t>(AddressSpace::page_size - 1U);
    const auto first = static_cast<std::uint64_t>(address) & ~page_mask;
    const auto requested_end = static_cast<std::uint64_t>(address) + size;
    const auto end = std::min<std::uint64_t>(
        (requested_end + page_mask) & ~page_mask, std::uint64_t { 1 } << 32U);
    if (end > first) {
        cpu.invalidate_cache_range(static_cast<std::uint32_t>(first),
            static_cast<std::size_t>(end - first));
    }
    return true;
}

} // namespace

bool CompatibilityKernel::unmap_memory(
    Cpu& cpu, std::uint32_t address, std::uint32_t size)
{
    return unmap_guest_memory(memory_, cpu, address, size);
}

namespace vm_mig {
using namespace mach_support;

std::uint32_t Deallocation::execute(AddressSpace& memory, Cpu& cpu,
    std::uint64_t address, std::uint64_t size, bool wide)
{
    // vm_user.c checks addition in the endpoint's type, then vm_map_remove
    // clamps the rounded range to the target map. Holes are not errors.
    const auto maximum = wide ? UINT64_MAX : std::uint64_t { UINT32_MAX };
    if (address > maximum || size > maximum - address)
        return darwin::mach::invalid_argument;
    if (size == 0U)
        return darwin::mach::success;
    constexpr auto page_mask = std::uint64_t { AddressSpace::page_size - 1U };
    constexpr auto limit = std::uint64_t { 1 } << 32U;
    const auto first = address & ~page_mask;
    const auto end = std::min((address + size + page_mask) & ~page_mask, limit);
    if (first >= end)
        return darwin::mach::success;
    // UINT32_MAX rounds to the entire ARM32 map when first is zero.
    const auto span = static_cast<std::uint32_t>(
        std::min(end - first, std::uint64_t { UINT32_MAX }));
    return unmap_guest_memory(memory, cpu, static_cast<std::uint32_t>(first), span)
        ? darwin::mach::success : darwin::mach::invalid_argument;
}

std::uint32_t Deallocation::evaluate_locked(AddressSpace& memory, Cpu& cpu,
    const KernelSharedState& state, std::uint32_t caller,
    std::uint32_t object, std::span<const std::byte> bytes)
{
    const auto width = mach_vm_support::MachVmWireFormat::for_interface(
        read_little_word(bytes, 20U) == 4801U, state.darwin_version)
                           .address_size();
    if (bytes.size() != 32U + 2U * width ||
        (read_little_word(bytes, 0U) & darwin::mig_wire::message_complex_bit))
        return darwin::mig::bad_arguments;
    const auto target = state.task_port_pids.find(object);
    if (target == state.task_port_pids.end() || target->second != caller)
        return darwin::mach::invalid_argument;
    const auto read_address = [&](std::size_t offset) -> std::uint64_t {
        return read_little_word(bytes, offset) | (width == 8U
            ? std::uint64_t { read_little_word(bytes, offset + 4U) } << 32U : 0U);
    };
    return execute(memory, cpu, read_address(32U),
        read_address(32U + width), width == 8U);
}

std::optional<std::uint32_t> Deallocation::dispatch_locked(AddressSpace& memory,
    Cpu& cpu, KernelSharedState& state, std::uint32_t caller,
    std::uint32_t object, MachMessage& request)
{
    const auto identifier = read_little_word(request.bytes, 20U);
    const auto result = evaluate_locked(memory, cpu, state, caller, object, request.bytes);
    return mach_ipc::enqueue_kernel_reply_locked(
        state, request, identifier, std::array { 0U, 1U, result });
}

} // namespace vm_mig
} // namespace ilemu
