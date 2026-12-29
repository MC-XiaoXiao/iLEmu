// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include <cstddef>
#include <cstdint>

namespace ilemu {

// Demand-backed storage for Dynarmic page tables.
class JitPageTableStorage {
public:
    static constexpr std::size_t entry_count = std::size_t { 1 } << 20U;
    static constexpr std::size_t byte_size = entry_count * sizeof(std::uint8_t*);
    explicit JitPageTableStorage(std::size_t entries = entry_count);
    ~JitPageTableStorage();
    JitPageTableStorage(const JitPageTableStorage&) = delete;
    JitPageTableStorage& operator=(const JitPageTableStorage&) = delete;
    [[nodiscard]] std::uint8_t** entries() const
    {
        return static_cast<std::uint8_t**>(mapping_);
    }
    void set_entry(std::size_t index, std::uint8_t* pointer)
    {
        auto& entry = entries()[index];
        // Storing even nullptr to an untouched slot commits a host page.
        if (entry != pointer)
            entry = pointer;
    }
    void clear();
    // Clear [first, end) without committing untouched host pages.
    void clear_range(std::size_t first, std::size_t end) noexcept;
private:
    std::size_t size_;
    void* mapping_ { };
};

// Demand-backed 1-bit-per-4KiB-page bitmap (128 KiB virtual) identifying
// private direct-writable pages eligible for inline ARM64 LDREX/STREX.
class JitPageBitmapStorage {
public:
    static constexpr std::size_t bit_count = std::size_t { 1 } << 20U;
    static constexpr std::size_t byte_size = bit_count / 8U;
    JitPageBitmapStorage();
    ~JitPageBitmapStorage();
    JitPageBitmapStorage(const JitPageBitmapStorage&) = delete;
    JitPageBitmapStorage& operator=(const JitPageBitmapStorage&) = delete;
    [[nodiscard]] const std::uint8_t* bytes() const noexcept
    {
        return static_cast<const std::uint8_t*>(mapping_);
    }
    void set_bit(std::size_t index, bool value) noexcept
    {
        auto& slot = static_cast<std::uint8_t*>(mapping_)[index >> 3U];
        const auto mask = static_cast<std::uint8_t>(1U << (index & 7U));
        if (value) {
            if ((slot & mask) == 0U)
                slot = static_cast<std::uint8_t>(slot | mask);
        } else if ((slot & mask) != 0U) {
            slot = static_cast<std::uint8_t>(slot & ~mask);
        }
    }
    void clear();
private:
    void* mapping_ { };
};

} // namespace ilemu
