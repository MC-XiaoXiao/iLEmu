/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "foundation/address_space.hpp"
#include <bit>
#include <cstring>

namespace ilemu {
std::optional<execution::ExclusiveReservation>
AddressSpace::load_exclusive(std::uint32_t address, unsigned size)
{
    if ((size != 1 && size != 2 && size != 4 && size != 8) ||
        (address & (size - 1U)) != 0)
        return std::nullopt;
    // Only an enclosing execution lease (never this callback's own lock)
    // proves sole ownership when the VM admits concurrent lanes.
    const bool serial = !parallel_access_ || owns_exclusive_access();
    ExclusiveAccess access { *this };
    if (!prepare_scalar_access_locked(address, size, MemoryPermission::Read, TaskVmEvents::current()))
        return std::nullopt;
    auto* initialized = ensure_page_locked(address);
    if (!initialized)
        return std::nullopt;
    auto& page = *initialized;
    // Resolve lazy/zero/COW storage before publishing the stamp, just as the
    // existing shared synchronization-identity path does. No guest write.
    if (page.file_cached)
        immutable_change_locked(address & ~(page_size - 1U), std::uint64_t{address} + size, true);
    bool changed = false;
    auto& backing = writable_backing_locked(address, page, &changed);
    if (changed) {
        refresh_jit_page_locked(address);
        note_native_page_change_locked(address & ~(page_size - 1U));
        bump_executable_content_generation_locked();
        if (vm_map_.accessible(address, std::uint64_t { address } + 1U,
                MemoryPermission::Execute))
            bump_executable_code_generation_locked();
    }
    if (page.shared_writable && !backing.shared_write_tracking_enabled()) {
        const auto epoch = GuestPageBacking::shared_write_tracking_epoch();
        const auto enabled = backing.enable_shared_write_tracking();
        finish_shared_write_tracking_locked(epoch, enabled ? 1U : 0U, true);
    }
    const bool local = serial && !page.shared_writable &&
        !backing.shared_write_tracking_enabled() && !parallel_scope() &&
        !exclusive_write_tracking_active_.load(std::memory_order_relaxed);
    const bool guarded = !local && !backing.shared_write_tracking_enabled();
    if (guarded)
        track_exclusive_access(address, size);
    const auto physical = backing.lock_instruction_read();
    execution::ExclusiveReservation result;
    result.size = size;
    result.offset = address & (guest_exclusive_granule_size - 1U);
    const auto offset = address & (page_size - 1U);
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(&result.value, backing.bytes().data() + offset, size);
    } else {
        for (unsigned i = 0; i < size; ++i)
            result.value |= std::uint64_t { std::to_integer<std::uint8_t>(
                                backing.bytes()[offset + i]) } << (i * 8U);
    }
    // Sample the identity of the very same locked backing as the value.
    result.key = resolved_reservation_key_locked(backing, address);
    // Never accept the legacy virtual fallback as a physical reservation.
    if ((result.key & (std::uint64_t { 1 } << 63U)) == 0)
        result.key = 0;
    if (local && result.key) {
        const auto token = (std::uint64_t { 1 } << 63U) |
            (++private_sequence_ << 1U) | 1U;
        private_reservation_ = { token, result.key, address };
        result.key = token;
    }
    if (guarded && jit_write_page_table_enabled_)
        exclusive_guard_stamps_[address & ~(guest_exclusive_granule_size - 1U)] =
            result.key;
    return result;
}
void AddressSpace::retire_exclusive(std::uint32_t address,
    const execution::ExclusiveReservation& reservation)
{
    ExclusiveAccess access { *this };
    if (reservation.key & 1U) {
        if (private_reservation_.token == reservation.key)
            private_reservation_ = {};
        return;
    }
    const auto granule = address & ~(guest_exclusive_granule_size - 1U);
    const auto stamp = exclusive_guard_stamps_.find(granule);
    if (stamp == exclusive_guard_stamps_.end() || stamp->second != reservation.key)
        return;
    // A same-stamp monitor can exist on another lane. Revoke the physical
    // stamp before restoring direct writes (permitted spurious STREX failure).
    // Even if a kernel copy revoked it already, a newer unstamped legacy
    // monitor must not retain a valid reservation behind an unguarded page.
    if (auto* page = find_page_locked(address); page && page->backing) {
        auto physical = page->backing->lock_instruction_write(page->shared_writable);
        page->backing->invalidate_reservation_identity(
            address & (page_size - 1U), reservation.size);
    }
    exclusive_guard_stamps_.erase(stamp);
    release_exclusive_write_tracking_locked(address, reservation.size);
}
}
