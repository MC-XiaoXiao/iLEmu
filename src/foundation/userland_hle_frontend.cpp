// SPDX-License-Identifier: MPL-2.0
#include "foundation/userland_hle.hpp"

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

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
    std::uint32_t highest = 0;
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
        highest = std::max(highest, address);
    }

    // The highest SVC sets the lower bound for backward ARM branches.
    // Leave room for page rounding and the ARM PC bias regardless of symbol order.
    const auto highest_page = highest & ~(page - 1U);
    const auto start =
        highest_page >= reach ? highest_page - reach + 2 * page : 2 * page;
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

std::optional<std::uint32_t> UserlandHleCall::guest_function_pointer(
    std::string_view symbol) const
{
    const auto address = registry_.symbol_address(symbol);
    const auto mode = registry_.installed_symbol_thumb_.find(symbol);
    if (!address || !*address || mode == registry_.installed_symbol_thumb_.end() ||
        registry_.installed_calls_.contains(*address))
        return {};
    const auto width = mode->second ? 2U : 4U;
    if (*address % width ||
        !memory_.accessible(*address, width, MemoryPermission::Execute))
        return {};
    return *address | (mode->second ? 1U : 0U);
}

bool UserlandHleCall::setup_deferred_arm_frontend(
    std::span<const std::uint8_t> image, std::span<const std::byte> arguments,
    std::uint32_t frame_bytes)
{
    if (symbol_ != "__deferred_guest_setup")
        return false;
    const auto frame = prepare_arm_frame(image, arguments, frame_bytes);
    if (!frame)
        return false;
    cpu_.registers()[13] = frame->stack;
    deferred_arm_entry_ = frame->entry;
    return true;
}

bool UserlandHleCall::call_arm_frontend(std::span<const std::uint8_t> image,
    std::span<const std::byte> arguments, std::uint32_t frame_bytes,
    std::function<void(UserlandHleCall&, std::uint32_t)> completion)
{
    if (!completion)
        return false;
    const auto frame = prepare_arm_frame(image, arguments, frame_bytes);
    if (!frame)
        return false;
    auto& sp = cpu_.registers()[13];
    if (!call_guest_callback(frame->entry,
            [saved = sp, stack = frame->stack, done = std::move(completion)](
                UserlandHleCall& call) {
                call.cpu().registers()[13] = saved;
                done(call, stack);
            }))
        return false;
    sp = frame->stack;
    return true;
}

std::optional<UserlandHleCall::ArmFrame> UserlandHleCall::prepare_arm_frame(
    std::span<const std::uint8_t> image, std::span<const std::byte> arguments,
    std::uint32_t frame_bytes)
{
    constexpr auto page = AddressSpace::page_size;
    if (registry_.routine_policy() != UserlandHleRegistry::RoutinePolicy::PreferFirmware ||
        std::endian::native != std::endian::little || image.empty() ||
        image.size() > page || image.size() % 4 || arguments.size() > page ||
        !memory_.supports_native_anywhere_search())
        return {};
    // An existing continuation could otherwise run between the individual
    // calls. Leave its ordering relative to this transaction unchanged.
    for (const auto& pending : registry_.deferred_guest_calls_) {
        if (pending.processor_id == cpu_.processor_id())
            return {};
    }

    const auto sp = cpu_.registers()[13];
    if (sp < arguments.size() || (sp & 3U))
        return {};
    const auto stack = (sp - static_cast<std::uint32_t>(arguments.size())) & ~7U;
    const AddressSpace::ExclusiveAccess access { memory_ };
    if (stack < frame_bytes || !memory_.accessible(stack - frame_bytes,
            sp - stack + frame_bytes, MemoryPermission::Read | MemoryPermission::Write))
        return {};

    // Cache by exact image bytes per address space. On replacement or a
    // protection change never enter (or overwrite) a guest-owned mapping.
    const std::string_view key {
        reinterpret_cast<const char*>(image.data()), image.size() };
    auto& images = registry_.arm_call_images_;
    const auto found = images.find(key);
    std::uint32_t entry;
    if (found != images.end()) {
        entry = found->second;
        std::array<std::byte, page> bytes;
        if (!memory_.accessible(entry, image.size(), MemoryPermission::Execute) ||
            memory_.accessible(entry, image.size(), MemoryPermission::Write) ||
            !memory_.copy_out(entry, std::span { bytes }.first(image.size())) ||
            std::memcmp(bytes.data(), image.data(), image.size()) != 0)
            return {};
    } else {
        // Start beyond the registry's return-gate pools. The native VM
        // chooses a free page in both the guest and the execution helper.
        const auto base = memory_.map_native_anonymous_anywhere(0x63000000U, page,
            MemoryPermission::Read | MemoryPermission::Write);
        if (!base)
            return {};
        entry = *base;
        if (!memory_.copy_in(entry, std::as_bytes(image)) ||
            !memory_.protect(entry, page, MemoryPermission::Read | MemoryPermission::Execute)) {
            memory_.unmap(entry, page);
            return {};
        }
        cpu_.invalidate_cache_range(entry, page);
        images.emplace(key, entry);
    }
    const AddressSpace::CopyInOperation store { stack, arguments };
    if (!memory_.try_copy_to_private_data(std::span { &store, 1 }))
        return {};
    return ArmFrame { entry, stack };
}

} // namespace ilemu
