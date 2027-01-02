// SPDX-License-Identifier: GPL-3.0-or-later
#include "foundation/userland_hle.hpp"

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "frontend_patches.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace ilemu {

std::optional<std::uint32_t> UserlandHleCall::install_arm_frontend(
    std::span<const std::string_view> symbols,
    std::span<const std::uint8_t> image, std::span<const std::byte> initial,
    std::string_view* failed_symbol, bool allow_sparse, std::size_t* installed_count,
    std::vector<ArmFrontendPatch>* saved_patches, std::uint32_t data_pages)
{
    if (defer_parallel_call())
        return {};
    if (installed_count)
        *installed_count = 0;
    if (failed_symbol)
        *failed_symbol = {};
    constexpr auto page = AddressSpace::page_size;
    constexpr auto reach = 1U << 25U;
    constexpr auto svc = 0xef000000U;
    if (std::endian::native != std::endian::little || symbols.empty() ||
        !data_pages || data_pages >= UINT32_MAX / page ||
        image.size() > page || image.size() % 4 || initial.size() > page * data_pages ||
        symbols.size() > image.size() / 8 ||
        registry_.routine_policy() != UserlandHleRegistry::RoutinePolicy::PreferFirmware)
        return {};

    const AddressSpace::ExclusiveAccess access { memory_ };
    if (!memory_.supports_native_anywhere_search())
        return {};
    std::vector<std::uint32_t> code(image.size() / 4);
    std::memcpy(code.data(), image.data(), image.size());
    struct Entry {
        std::uint32_t address, offset;
        std::size_t index;
        bool thumb;
        std::array<std::uint32_t, 2> patch {};
    };
    std::vector<Entry> entries;
    std::uint32_t highest = 0;
    // A literal jump consumes the following word as well as the SVC.
    // Check the image extent and the live bindings, including data symbols.
    const auto can_extend = [&](std::uint32_t address) {
        const auto found = registry_.installed_call(address);
        if (!found || !found->thumb_patchable_8 ||
            !memory_.accessible(address, 8, MemoryPermission::Read | MemoryPermission::Execute))
            return false;
        for (unsigned delta = 1; delta < 8; ++delta)
            if (registry_.has_call(address + delta))
                return false;
        return !registry_.installed_symbols_ ||
            std::ranges::none_of(*registry_.installed_symbols_, [&](const auto& item) {
                const auto other = item->binding.address;
                return other > address && other - address < 8;
            });
    };
    const auto prepare = [&](std::size_t index) {
        const auto symbol = symbols[index];
        const auto* binding = registry_.binding(symbol);
        if (!binding)
            return false;
        const auto address = binding->address;
        const auto found = registry_.installed_call(address);
        if (!found ||
            found->symbol != symbol || found->prefix_arguments ||
            found->original_entry || (address & 3U))
            return false;
        const auto* rule = registry_.find_registration(found->id);
        if (!rule || rule->prefix || rule->symbol != symbol ||
            rule->patch != UserlandHleRegistry::EntryPatch::Memory ||
            rule->kind != UserlandHleRegistry::RoutineKind::Bridge)
            return false;
        const auto instruction = svc | userland_hle_svc_namespace | rule->id;
        const bool thumb = found->thumb;
        if (thumb) {
            constexpr auto execute = MemoryPermission::Execute;
            if (!can_extend(address) ||
                cpu_.architecture() < ArmArchitectureVersion::Armv7 ||
                memory_.read16(address, execute) != (0xdf00U | userland_hle_thumb_svc) ||
                (found->original.size() == 4 &&
                    memory_.read16(address + 2, execute) != 0xbf00U))
                return false;
        } else if (memory_.read32(address, MemoryPermission::Execute) != instruction) {
            return false;
        }
        // Sparse directories retain the original opcode even after a hole.
        const auto offset = code[index * 2];
        const auto fallback = code[index * 2 + 1];
        for (const auto target : { offset, fallback }) {
            if ((target & 3U) || target < symbols.size() * 8 || target >= image.size())
                return false;
        }
        if (code[fallback / 4] != svc)
            return false;
        code[fallback / 4] = instruction;
        entries.push_back({ address, offset, index, thumb });
        if (!thumb)
            highest = std::max(highest, address);
        return true;
    };
    for (std::size_t index = 0; index < symbols.size(); ++index) {
        if (!prepare(index)) {
            if (failed_symbol)
                *failed_symbol = symbols[index];
            if (!allow_sparse)
                return {};
        }
    }
    if (entries.empty())
        return {};

    if (failed_symbol)
        *failed_symbol = {};

    // The highest SVC sets the lower bound for backward ARM branches.
    // Leave room for page rounding and the ARM PC bias regardless of symbol order.
    const auto highest_page = highest & ~(page - 1U);
    const auto start =
        highest_page >= reach ? highest_page - reach + 2 * page : 2 * page;
    const auto bytes = (1 + data_pages) * page;
    const auto base = memory_.map_native_anonymous_anywhere(start, bytes,
        MemoryPermission::Read | MemoryPermission::Write);
    if (!base)
        return {};
    const auto rollback = [&]() -> std::optional<std::uint32_t> {
        memory_.unmap(*base, bytes);
        return {};
    };
    std::vector<AddressSpace::CopyInOperation> patches;
    for (auto& entry : entries) {
        unsigned size = 8;
        if (entry.thumb) {
            // Thumb-2 LDR.W pc, [pc, #0] interworks to the even ARM literal.
            entry.patch = { 0xf000f8dfU, *base + entry.offset };
        } else {
            const auto delta = std::int64_t { *base } + entry.offset - entry.address - 8;
            if (delta >= -std::int64_t { reach } && delta < reach) {
                entry.patch[0] = 0xea000000U | (static_cast<std::uint32_t>(delta / 4) & 0xffffffU);
                size = 4;
            } else if (can_extend(entry.address)) {
                // ARM LDR pc, [pc, #-4]. The shared cache may occupy the
                // entire +/-32 MiB branch window around this wrapper.
                entry.patch = { 0xe51ff004U, *base + entry.offset };
            } else {
                if (allow_sparse)
                    continue;
                if (failed_symbol)
                    *failed_symbol = symbols[entry.index];
                return rollback();
            }
        }
        patches.push_back({ entry.address,
            std::as_bytes(std::span { entry.patch }).first(size) });
    }
    if (patches.empty())
        return rollback();
    std::vector<ArmFrontendPatch> saved;
    if (saved_patches) {
        saved.reserve(patches.size());
        for (const auto& patch : patches) {
            auto& item = saved.emplace_back();
            item.address = patch.address;
            item.registration = registry_.installed_call(patch.address)->id;
            item.size = static_cast<std::uint8_t>(patch.data.size());
            std::ranges::copy(patch.data, item.replacement.begin());
            if (!memory_.copy_out(item.address, std::span { item.original }.first(item.size)))
                return rollback();
        }
    }
    if (!memory_.copy_in(*base, std::as_bytes(std::span { code })) ||
        !memory_.copy_in(*base + page, initial) ||
        !memory_.protect(*base, page, MemoryPermission::Read | MemoryPermission::Execute) ||
        !apply_frontend_patches(memory_, cpu_, patches,
            [&](auto writes) { return memory_.copy_in_batch(writes); }))
        return rollback();
    cpu_.invalidate_cache_range(*base, page);
    for (const auto& patch : patches)
        cpu_.invalidate_cache_range(patch.address, patch.data.size());
    if (installed_count)
        *installed_count = patches.size();
    if (saved_patches)
        *saved_patches = std::move(saved);
    return *base + page;
}

UserlandHleCall UserlandHleCall::frontend_command(std::string_view symbol,
    std::span<const std::uint32_t> arguments, std::uint32_t context) const
{
    UserlandHleCall command { registry_, cpu_, memory_, output_, process_id_, symbol };
    if (context) {
        command.prefix_argument_count_ = 1;
        command.prefix_arguments_[0] = context;
    }
    auto& saved = command.saved_arguments_.emplace();
    if (arguments.size() > saved.size())
        throw std::invalid_argument { "too many frontend arguments" };
    std::ranges::copy(arguments, saved.begin());
    return command;
}

UserlandHleCall::HostWait UserlandHleCall::take_host_wait()
{
    if (!pending_host_continuation_ || !pending_completion_)
        throw std::logic_error { "expected a frontend host continuation" };
    pending_host_continuation_ = false;
    return { std::exchange(pending_ready_, {}), std::exchange(pending_completion_, {}),
        std::exchange(pending_ticket_, {}) };
}

bool UserlandHleCall::restore_arm_frontend(std::span<const ArmFrontendPatch> patches)
{
    if (defer_parallel_call())
        return false;
    if (patches.empty())
        return true;
    const AddressSpace::ExclusiveAccess access { memory_ };
    std::vector<AddressSpace::CopyInOperation> writes;
    writes.reserve(patches.size());
    for (const auto& patch : patches) {
        const auto found = registry_.installed_call(patch.address);
        std::array<std::byte, 8> current {};
        if (!found ||
            found->id != patch.registration ||
            (patch.size != 4U && patch.size != 8U) ||
            (found->thumb && patch.size != 8U) ||
            (patch.size == 8U && !found->thumb_patchable_8) ||
            !memory_.copy_out(patch.address, std::span { current }.first(patch.size)) ||
            current != patch.replacement)
            return false;
        writes.push_back({ patch.address, std::span { patch.original }.first(patch.size) });
    }
    if (!apply_frontend_patches(memory_, cpu_, writes,
            [&](auto batch) { return memory_.copy_in_batch(batch); }))
        return false;
    for (const auto& write : writes)
        cpu_.invalidate_cache_range(write.address, write.data.size());
    return true;
}

std::optional<std::uint32_t> UserlandHleCall::guest_function_pointer(
    std::string_view symbol) const
{
    const auto* target = registry_.binding(symbol);
    if (!target || !target->address || !target->thumb ||
        registry_.has_call(target->address))
        return {};
    const auto width = *target->thumb ? 2U : 4U;
    if (target->address % width ||
        !memory_.accessible(target->address, width, MemoryPermission::Execute))
        return {};
    return target->address | (*target->thumb ? 1U : 0U);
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
    if (defer_parallel_call())
        return {};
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
