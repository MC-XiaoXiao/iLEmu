/* SPDX-License-Identifier: MPL-2.0 */
#include "foundation/native_canonical_storage.hpp"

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

std::shared_ptr<NativeCanonicalSlot> NativeCanonicalArena::allocate()
{
    std::size_t index = 0;
    {
        std::lock_guard lock(mutex_);
        while (index < slot_count && occupied_.test(index))
            ++index;
        if (index == slot_count)
            return {};
        occupied_.set(index);
    }
    std::unique_ptr<NativeCanonicalSlot> slot;
    try {
        slot.reset(new NativeCanonicalSlot(shared_from_this(), index));
    } catch (...) {
        std::lock_guard lock(mutex_);
        occupied_.reset(index);
        throw;
    }
    // Reuse an offset only after the backing and every runner mapping pin
    // released it. Start its C++ byte array lifetime with fresh zero data.
    new (data_ + slot->offset()) GuestPageBytes {};
    return std::shared_ptr<NativeCanonicalSlot>(std::move(slot));
}

GuestPageBytes& NativeCanonicalSlot::bytes() const noexcept
{
    return *std::launder(reinterpret_cast<GuestPageBytes*>(arena_->data_ + offset()));
}

NativeCanonicalSlot::~NativeCanonicalSlot()
{
    std::lock_guard lock(arena_->mutex_);
    arena_->occupied_.reset(index_);
}
}
