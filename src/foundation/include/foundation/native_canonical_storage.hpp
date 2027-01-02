/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/file_page_cache.hpp"

#include <bitset>
#include <memory>
#include <mutex>
#include <span>

namespace ilemu {

class NativeCanonicalSlot;

// Slot ownership is independent of GuestPageBacking reference counts used
// for guest COW decisions.
class NativeCanonicalArena final :
    public std::enable_shared_from_this<NativeCanonicalArena> {
public:
    static constexpr std::size_t slot_count = 512;
    static std::shared_ptr<NativeCanonicalArena> create();
    static void sweep_released();
    inline static std::atomic_size_t released_slots {}, punched_bytes {};
    ~NativeCanonicalArena();
    NativeCanonicalArena(const NativeCanonicalArena&) = delete;
    NativeCanonicalArena& operator=(const NativeCanonicalArena&) = delete;

    std::size_t allocate_contiguous(std::span<std::shared_ptr<NativeCanonicalSlot>> slots,
        std::size_t min_count = 1);
    void reclaim(std::size_t min_run = 16);

private:
    friend class NativeCanonicalSlot;
    NativeCanonicalArena() = default;

    int descriptor_ = -1;
    std::byte* data_ = nullptr;
    std::mutex mutex_;
    std::bitset<slot_count> occupied_;
    std::bitset<slot_count> released_;
    bool discard_supported_ = true;
};

class NativeCanonicalSlot final {
public:
    ~NativeCanonicalSlot();
    NativeCanonicalSlot(const NativeCanonicalSlot&) = delete;
    NativeCanonicalSlot& operator=(const NativeCanonicalSlot&) = delete;

    [[nodiscard]] int descriptor() const noexcept { return arena_->descriptor_; }
    [[nodiscard]] std::size_t offset() const noexcept
    { return index_ * guest_memory_page_size; }
    [[nodiscard]] GuestPageBytes& bytes() const noexcept;

private:
    friend class NativeCanonicalArena;
    NativeCanonicalSlot(std::shared_ptr<NativeCanonicalArena> arena,
        std::size_t index) noexcept : arena_(std::move(arena)), index_(index) {}

    std::shared_ptr<NativeCanonicalArena> arena_;
    std::size_t index_;
};

}
