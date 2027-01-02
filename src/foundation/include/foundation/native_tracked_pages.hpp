/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace ilemu {

// Task-local membership of pages mirrored by native execution. Allocate a
// bitmap chunk only when the runner first touches its part of the address space.
template <std::uint32_t PageSize>
class NativeTrackedPages {
    using Word = std::uint64_t;
    static constexpr std::size_t word_bits = 64;
    static constexpr std::size_t chunk_words = 64;
    static constexpr std::size_t chunk_pages = word_bits * chunk_words;
    static constexpr auto address_space_end = std::uint64_t { 1 } << 32U;
    static_assert(std::has_single_bit(PageSize) && address_space_end / PageSize >= chunk_pages);
    using Chunk = std::array<Word, chunk_words>;
    using Chunks = std::array<std::unique_ptr<Chunk>, address_space_end / PageSize / chunk_pages>;

public:
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

    [[nodiscard]] bool contains(std::uint32_t base) const noexcept
    {
        const auto page = base / PageSize;
        if (!chunks_)
            return false;
        const auto& chunk = (*chunks_)[page / chunk_pages];
        return chunk && ((*chunk)[page / word_bits % chunk_words] & bit(page)) != 0;
    }

    bool insert(std::uint32_t base)
    {
        const auto page = base / PageSize;
        if (!chunks_)
            chunks_ = std::make_unique<Chunks>();
        auto& chunk = (*chunks_)[page / chunk_pages];
        if (!chunk)
            chunk = std::make_unique<Chunk>();
        auto& word = (*chunk)[page / word_bits % chunk_words];
        if (word & bit(page))
            return false;
        word |= bit(page);
        ++count_;
        return true;
    }

    // Mark page bases in [first, end), counting only newly set bits.
    void insert_range(std::uint32_t first, std::uint64_t end)
    {
        auto page = (std::uint64_t { first } + PageSize - 1U) / PageSize;
        const auto limit = (std::min(end, address_space_end) + PageSize - 1U) / PageSize;
        if (page >= limit)
            return;
        if (!chunks_)
            chunks_ = std::make_unique<Chunks>();
        while (page < limit) {
            auto& chunk = (*chunks_)[page / chunk_pages];
            if (!chunk)
                chunk = std::make_unique<Chunk>();
            const auto chunk_end = std::min(limit, (page / chunk_pages + 1U) * chunk_pages);
            do {
                const auto next_word = (page / word_bits + 1U) * word_bits;
                const auto stop = std::min(chunk_end, next_word);
                const auto mask = (~Word { 0 } << (page % word_bits)) &
                    (~Word { 0 } >> (next_word - stop));
                auto& word = (*chunk)[page / word_bits % chunk_words];
                count_ += static_cast<std::size_t>(std::popcount(mask & ~word));
                word |= mask;
                page = stop;
            } while (page < chunk_end);
        }
    }

    // Return the first marked page base in [first, end), or end. A 64-bit
    // exclusive end also represents the limit of the AArch32 address space.
    [[nodiscard]] std::uint64_t next(std::uint64_t first, std::uint64_t end) const noexcept
    {
        if (!chunks_ || first >= end || first >= address_space_end)
            return end;
        auto page = (first + PageSize - 1U) / PageSize;
        const auto limit = std::min(end, address_space_end);
        while (page * PageSize < limit) {
            const auto& chunk = (*chunks_)[page / chunk_pages];
            if (!chunk) {
                page = (page / chunk_pages + 1U) * chunk_pages;
                continue;
            }
            const auto word = (*chunk)[page / word_bits % chunk_words];
            const auto rest = word & (~Word { 0 } << (page % word_bits));
            if (rest) {
                const auto found = (page / word_bits * word_bits +
                    static_cast<unsigned>(std::countr_zero(rest))) * PageSize;
                return found < end ? found : end;
            }
            page = (page / word_bits + 1U) * word_bits;
        }
        return end;
    }

    void erase_range(std::uint32_t first, std::uint64_t end) noexcept
    {
        for (auto base = next(first, end); base < end; base = next(base + PageSize, end)) {
            const auto page = static_cast<std::uint32_t>(base / PageSize);
            auto& chunk = *(*chunks_)[page / chunk_pages];
            chunk[page / word_bits % chunk_words] &= ~bit(page);
            --count_;
        }
        if (empty())
            clear();
    }

    void clear() noexcept
    {
        chunks_.reset();
        count_ = 0;
    }

private:
    static constexpr Word bit(std::uint32_t page) noexcept
    {
        return Word { 1 } << (page % word_bits);
    }

    std::unique_ptr<Chunks> chunks_;
    std::size_t count_ = 0;
};

} // namespace ilemu
