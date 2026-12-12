// SPDX-License-Identifier: MPL-2.0
#include "foundation/userland_hle.hpp"

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"

#include <bit>
#include <cstring>

namespace ilemu {

std::optional<std::uint32_t> UserlandHleCall::install_arm_frontend(
    std::span<const std::string_view> symbols,
    std::span<const std::uint8_t> image, std::span<const std::byte> initial)
{
    constexpr auto page = AddressSpace::page_size;
    constexpr auto reach = 1U << 25U;
    constexpr auto svc = 0xef000000U;
    if (std::endian::native != std::endian::little || symbols.empty() ||
        image.size() > page || image.size() % 4 || initial.size() > page ||
        symbols.size() > image.size() / 8 ||
        registry_.routine_policy() != UserlandHleRegistry::RoutinePolicy::PreferFirmware)
        return {};

    const AddressSpace::ExclusiveAccess access { memory_ };
    if (!memory_.supports_native_anywhere_search())
        return {};
    std::vector<std::uint32_t> code(image.size() / 4);
    std::memcpy(code.data(), image.data(), image.size());
    struct Entry { std::uint32_t address, offset, branch; };
    std::vector<Entry> entries;
    for (const auto symbol : symbols) {
        const auto binding = registry_.installed_symbols_.find(symbol);
        if (binding == registry_.installed_symbols_.end())
            return {};
        const auto address = binding->second;
        const auto found = registry_.installed_calls_.find(address);
        if (found == registry_.installed_calls_.end() || found->second.thumb ||
            found->second.symbol != symbol || found->second.prefix_arguments ||
            found->second.original_entry || (address & 3U))
            return {};
        const auto* rule = registry_.find_registration(found->second.id);
        if (!rule || rule->prefix || rule->symbol != symbol ||
            rule->patch != UserlandHleRegistry::EntryPatch::Memory ||
            rule->kind != UserlandHleRegistry::RoutineKind::Bridge)
            return {};
        const auto instruction = svc | userland_hle_svc_namespace | rule->id;
        if (memory_.read32(address, MemoryPermission::Execute) != instruction)
            return {};
        const auto offset = code[entries.size() * 2];
        const auto fallback = code[entries.size() * 2 + 1];
        for (const auto target : { offset, fallback }) {
            if ((target & 3U) || target < symbols.size() * 8 || target >= image.size())
                return {};
        }
        if (code[fallback / 4] != svc)
            return {};
        code[fallback / 4] = instruction;
        entries.push_back({ address, offset, 0 });
    }

    // One ARM B replaces exactly the existing four-byte SVC. Start near
    // the lower edge of its range and let the VM and helper agree on a gap.
    const auto anchor = entries.front().address & ~(page - 1U);
    const auto start = anchor > reach ? anchor - reach + 2 * page : 2 * page;
    const auto base = memory_.map_native_anonymous_anywhere(start, 2 * page,
        MemoryPermission::Read | MemoryPermission::Write);
    if (!base)
        return {};
    const auto rollback = [&]() -> std::optional<std::uint32_t> {
        memory_.unmap(*base, 2 * page);
        return {};
    };
    std::vector<AddressSpace::CopyInOperation> patches;
    for (auto& entry : entries) {
        const auto delta = std::int64_t { *base } + entry.offset - entry.address - 8;
        if (delta < -std::int64_t { reach } || delta >= reach)
            return rollback();
        entry.branch = 0xea000000U | (static_cast<std::uint32_t>(delta / 4) & 0xffffffU);
        patches.push_back({ entry.address, std::as_bytes(std::span { &entry.branch, 1 }) });
    }
    if (!memory_.copy_in(*base, std::as_bytes(std::span { code })) ||
        !memory_.copy_in(*base + page, initial) ||
        !memory_.protect(*base, page, MemoryPermission::Read | MemoryPermission::Execute) ||
        !memory_.copy_in_batch(patches))
        return rollback();
    cpu_.invalidate_cache_range(*base, page);
    for (const auto& entry : entries)
        cpu_.invalidate_cache_range(entry.address, 4);
    return *base + page;
}

} // namespace ilemu
