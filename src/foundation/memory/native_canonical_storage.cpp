/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "foundation/native_canonical_storage.hpp"

#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/memfd.h>
#include <sys/syscall.h>
#endif

namespace ilemu {
namespace {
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
    return arena;
#else
    return {};
#endif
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
            ++claimed;
            slots[claimed - 1].reset(slot);
            new (data_ + slot->offset()) GuestPageBytes {};
        }
    } catch (...) {
        std::lock_guard lock(mutex_);
        for (auto i = first + claimed; i < first + count; ++i)
            occupied_.reset(i);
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
    // Keep short-lived holes available for reuse. An empty arena can discard
    // its entire high-water mark with one syscall, including scattered holes.
    if (occupied_.none())
        released_.set();
    for (std::size_t i = 0; i < slot_count;) {
        if (!released_[i]) {
            ++i;
            continue;
        }
        const auto first = i;
        while (i < slot_count && released_[i])
            ++i;
        if (i - first < min_run)
            continue;
        if (madvise(data_ + first * guest_memory_page_size,
                (i - first) * guest_memory_page_size, MADV_REMOVE) != 0) {
            if (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP)
                discard_supported_ = false;
            return;
        }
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
    arena_->occupied_.reset(index_);
    arena_->released_.set(index_);
}
}
