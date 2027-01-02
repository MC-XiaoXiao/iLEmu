/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "foundation/address_space.hpp"
#include "executable_identity_cache.hpp"
#include <bit>
#include <cstring>
#include <stdexcept>

namespace ilemu {
std::optional<std::uint32_t> AddressSpace::ImmutableExecutablePage::read32(
    const AddressSpace& memory, std::uint32_t address) const noexcept
{
    if (address < base || address - base > page_size - sizeof(std::uint32_t) ||
        memory.executable_content_generation() != generation ||
        backing->shared_write_tracking_enabled())
        return std::nullopt;
    const auto offset = address - base;
    std::uint32_t value = 0;
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
    } else {
        for (unsigned byte = 0; byte < sizeof(value); ++byte)
            value |= std::to_integer<std::uint32_t>(bytes[offset + byte]) << (byte * 8U);
    }
    if (memory.executable_content_generation() != generation)
        return std::nullopt;
    return value;
}

std::optional<ExecutableBackingIdentity>
AddressSpace::ImmutableExecutablePage::backing_identity(
    const AddressSpace& memory, std::uint32_t address, std::size_t size) const noexcept
{
    // This identity covers the whole resident page. The same mapping/content
    // stamp that protects instruction reads also revokes its RX/COW eligibility.
    if (!covers_identity(memory, address, size))
        return std::nullopt;
    if (!identity) {
        try {
            // Instruction-only users pay no identity-query cost when pinning.
            // Collect the complete checked identity only on the first artifact
            // query, while the pinned snapshot's generation still matches.
            const auto current = memory.executable_backing_identity(
                base, page_size, ExecutableBackingResidency::Resident);
            if (!current || memory.executable_content_generation() != generation ||
                backing->shared_write_tracking_enabled())
                return std::nullopt;
            identity = current;
        } catch (...) {
            return std::nullopt;
        }
    }
    return identity;
}

std::optional<AddressSpace::ImmutableExecutablePage>
AddressSpace::pin_immutable_executable_page(std::uint32_t address, bool with_identity,
    const ExecutionMemoryContext* context) const
{
    const auto base = address & ~(page_size - 1U);
    auto lock = metadata_lock(context);
    const auto flags = page_permission_locked(base / page_size);
    if (!has_read_only_execute_permission(flags) ||
        !(flags & static_cast<unsigned>(MemoryPermission::Read)))
        return std::nullopt;
    const auto* page = find_page_locked(base);
    if (!page || !page->backing || page->shared_writable ||
        page->backing->shared_write_tracking_enabled())
        return std::nullopt;
    if (page->instructions) {
        // Instruction overlays are immutable snapshots, separate from the
        // data backing. Keep the snapshot alive until this view is revoked.
        return ImmutableExecutablePage { page->backing, page->instructions,
            std::span<const std::byte> { *page->instructions }, base,
            executable_content_generation(), {} };
    }
    if (!page->file_cached || !page->backing->has_immutable_bytes())
        return std::nullopt;
    const auto entry = file_mapping_at_or_after_locked(base);
    if (entry == file_mappings_.end() || entry->first > base ||
        entry->second.mode != PageMappingMode::CopyOnWrite)
        return std::nullopt;
    const auto& mapping = entry->second;
    std::optional<ExecutableBackingIdentity> identity;
    // The RX, resident and COW checks above are also the single-page
    // identity checks. Resolve the optional digest in the same transaction.
    if (with_identity && mapping.backing && !mapping.transform && !atlas_pages_.contains(base)) {
        identity = ExecutableIdentityCache::current().get(mapping.backing->content_identity,
            base, mapping.end, mapping.file_offset + (base - entry->first));
    }
    // Borrowed snapshot bytes have no writable storage. Shared imports reject
    // them and private writes detach; ordinary vnode pages remain checked.
    return ImmutableExecutablePage { page->backing, {}, page->backing->bytes(),
        base, executable_content_generation(), std::move(identity) };
}

std::optional<AddressSpace::InstructionPageView>
AddressSpace::instruction_page_view(std::uint32_t address)
{
    if (!owns_exclusive_access())
        throw std::logic_error(
            "instruction backing requires an address-space lease");
    const auto base = address & ~(page_size - 1U);
    constexpr auto execute = static_cast<unsigned>(MemoryPermission::Execute);
    constexpr auto required = mapped_page_flag | execute;
    const auto index = base / page_size;
    if ((page_permission_locked(index) & required) != required ||
        !(vm_translation_locked(index) & execute))
        return std::nullopt;
    auto* page = find_page_locked(base);
    if (!page || !page->backing)
        return InstructionPageView { };
    if (page->shared_writable) {
        const auto epoch = GuestPageBacking::shared_write_tracking_epoch();
        const auto changed = page->backing->enable_shared_write_tracking();
        finish_shared_write_tracking_locked(epoch, changed ? 1U : 0U, true);
    }
    return InstructionPageView { page->backing,
        page->instructions ? std::span<const std::byte> { *page->instructions }
                           : std::span<const std::byte> { page->backing->bytes() },
        page->write_generation };
}
}
