/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "foundation/native_canonical_storage.hpp"

#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__)
#include <linux/memfd.h>
#include <sys/syscall.h>
#endif

namespace ilemu {
namespace {
// No VM references or gate needed for the post-reap sweep.
std::mutex registry_mutex;
std::vector<std::weak_ptr<NativeCanonicalArena>> arenas;
constexpr auto arena_size = NativeCanonicalArena::slot_count * guest_memory_page_size;
}

std::shared_ptr<NativeCanonicalArena> NativeCanonicalArena::create()
{
#if defined(__linux__)
    if (sysconf(_SC_PAGESIZE) != guest_memory_page_size)
        return {};
    std::shared_ptr<NativeCanonicalArena> arena(new NativeCanonicalArena);
    arena->descriptor_ = static_cast<int>(syscall(SYS_memfd_create,
        "ilemu-native-private", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (arena->descriptor_ < 0 ||
        ftruncate(arena->descriptor_, arena_size) != 0 ||
        fcntl(arena->descriptor_, F_ADD_SEALS,
            F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0)
        return {};
    void* const mapping = mmap(nullptr, arena_size, PROT_READ | PROT_WRITE,
        MAP_SHARED, arena->descriptor_, 0);
    if (mapping == MAP_FAILED)
        return {};
    arena->data_ = static_cast<std::byte*>(mapping);
    {
        std::lock_guard lock(registry_mutex);
        if (arenas.size() == arenas.capacity())
            std::erase_if(arenas, [](const auto& entry) { return entry.expired(); });
        arenas.emplace_back(arena);
    }
    return arena;
#else
    return {};
#endif
}

void NativeCanonicalArena::sweep_released()
{
    std::vector<std::weak_ptr<NativeCanonicalArena>> snapshot;
    {
        std::lock_guard lock(registry_mutex);
        std::erase_if(arenas, [](const auto& arena) { return arena.expired(); });
        try {
            snapshot = arenas;
        } catch (const std::bad_alloc&) {
            return; // A subsequent purge or per-VM trim will retry.
        }
    }
    for (const auto& weak : snapshot)
        if (const auto arena = weak.lock())
            arena->reclaim(1);
}

NativeCanonicalArena::~NativeCanonicalArena()
{
    if (data_)
        munmap(data_, arena_size);
    if (descriptor_ != -1)
        close(descriptor_);
}

std::size_t NativeCanonicalArena::allocate_contiguous(
    std::span<std::shared_ptr<NativeCanonicalSlot>> slots,
    std::size_t min_count)
{
    std::size_t first = 0, count = 0;
    std::bitset<slot_count> recycled;
    {
        std::lock_guard lock(mutex_);
        if (!min_count || slots.size() < min_count || occupied_.all())
            return 0;
        for (std::size_t i = 0; i < slot_count && count < slots.size();) {
            if (occupied_[i]) {
                ++i;
                continue;
            }
            const auto start = i;
            while (i < slot_count && !occupied_[i] && i - start < slots.size())
                ++i;
            if (i - start > count) {
                first = start;
                count = i - start;
            }
        }
        if (count < min_count)
            return 0;
        for (std::size_t i = first; i < first + count; ++i) {
            recycled[i] = released_[i];
            occupied_.set(i);
            released_.reset(i);
        }
    }
    // Create independent pins outside the lock. A failed shared_ptr allocation
    // destroys its object, which takes this same lock to release the slot.
    std::size_t claimed = 0;
    try {
        while (claimed < count) {
            auto* slot = new NativeCanonicalSlot(shared_from_this(), first + claimed);
            GuestPageBacking::canonical_slot_pages.fetch_add(1, std::memory_order_relaxed);
            ++claimed;
            slots[claimed - 1].reset(slot);
            // ftruncate and successful MADV_REMOVE supply zero-filled holes.
            // Start the array lifetime without writing to those sparse pages.
            auto* bytes = new (data_ + slot->offset()) GuestPageBytes;
            if (recycled[first + claimed - 1])
                bytes->fill(std::byte {});
        }
    } catch (...) {
        std::lock_guard lock(mutex_);
        for (auto i = first + claimed; i < first + count; ++i) {
            occupied_.reset(i);
            released_[i] = recycled[i];
        }
        throw;
    }
    return count;
}

void NativeCanonicalArena::reclaim([[maybe_unused]] std::size_t min_run)
{
#if defined(__linux__)
    std::lock_guard lock(mutex_);
    if (!discard_supported_ || released_.none())
        return;
    // Keep short-lived holes available for reuse in a live arena. Count
    // only released ranges, even when the final slot was just dropped.
    const bool empty = occupied_.none();
    for (std::size_t i = 0; i < slot_count;) {
        if (!released_[i]) {
            ++i;
            continue;
        }
        const auto first = i;
        while (i < slot_count && released_[i])
            ++i;
        if (!empty && i - first < min_run)
            continue;
        int result;
        do {
            result = madvise(data_ + first * guest_memory_page_size,
                (i - first) * guest_memory_page_size, MADV_REMOVE);
        } while (result != 0 && errno == EINTR);
        if (result != 0) {
            if (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP)
                discard_supported_ = false;
            return;
        }
        punched_bytes.fetch_add((i - first) * guest_memory_page_size, std::memory_order_relaxed);
        for (auto j = first; j < i; ++j)
            released_.reset(j);
    }
#endif
}

GuestPageBytes& NativeCanonicalSlot::bytes() const noexcept
{
    return *std::launder(reinterpret_cast<GuestPageBytes*>(arena_->data_ + offset()));
}

NativeCanonicalSlot::~NativeCanonicalSlot()
{
    std::lock_guard lock(arena_->mutex_);
    GuestPageBacking::canonical_slot_pages.fetch_sub(1, std::memory_order_relaxed);
    NativeCanonicalArena::released_slots.fetch_add(1, std::memory_order_relaxed);
    arena_->occupied_.reset(index_);
    arena_->released_.set(index_);
}
}
