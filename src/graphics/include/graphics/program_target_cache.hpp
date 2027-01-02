// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "graphics/gles_program_target.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <utility>

namespace ilemu {
// A Vulkan command slot retains its allocation until its fence retires.
// Sampled inputs additionally require a completed EGL read fence. A live
// import or immutable sample reference always prevents reuse.
template<class Allocation, std::uint64_t PixelBudget = 6ULL * 1024U * 1024U>
class ProgramTargetPool {
    struct Entry {
        std::shared_ptr<Allocation> allocation;
        std::uint32_t width {}, height {};
        std::uint64_t stamp {};
    };
    static constexpr std::uint64_t max_pooled_pixels = PixelBudget;
    std::array<Entry, 16> entries_ {};
    std::uint64_t clock_ {};
    std::uint64_t total_pixels_ {};

    void clear_slot(Entry& entry)
    {
        if (entry.allocation) {
            const auto pixels = std::uint64_t(entry.width) * entry.height;
            total_pixels_ -= std::min(total_pixels_, pixels);
            entry = {};
        }
    }

public:
    void retain(const std::shared_ptr<Allocation>& allocation,
        std::uint32_t width, std::uint32_t height)
    {
        const auto pixels = std::uint64_t(width) * height;
        if (!allocation || !pixels || pixels > max_pooled_pixels)
            return;
        for (auto& item : entries_) {
            if (item.allocation == allocation) {
                item.stamp = ++clock_;
                return;
            }
        }
        Entry* victim = nullptr;
        for (auto& item : entries_) {
            if (!item.allocation) {
                victim = &item;
                break;
            }
            if (!victim || item.stamp < victim->stamp)
                victim = &item;
        }
        if (victim)
            clear_slot(*victim);
        while (total_pixels_ + pixels > max_pooled_pixels) {
            Entry* oldest = nullptr;
            for (auto& item : entries_) {
                if (!item.allocation)
                    continue;
                if (!oldest || item.stamp < oldest->stamp)
                    oldest = &item;
            }
            if (!oldest)
                break;
            clear_slot(*oldest);
        }
        if (!victim)
            return;
        *victim = { allocation, width, height, ++clock_ };
        total_pixels_ += pixels;
    }

    std::shared_ptr<Allocation> take(std::uint32_t width, std::uint32_t height)
    {
        return take(width, height, [](const auto&) { return true; });
    }

    template<class Retired>
    std::shared_ptr<Allocation> take(std::uint32_t width, std::uint32_t height, Retired retired)
    {
        for (auto& item : entries_) {
            if (item.allocation && item.width == width && item.height == height &&
                item.allocation.use_count() == 1 && retired(*item.allocation)) {
                auto result = std::move(item.allocation);
                const auto pixels = std::uint64_t(item.width) * item.height;
                total_pixels_ -= std::min(total_pixels_, pixels);
                item = {};
                return result;
            }
        }
        return {};
    }
};

// One immutable sampled input per EGL backend. The ready wait belongs to
// that context's command stream. Never share this cache between contexts.
struct ProgramSample {
    std::shared_ptr<class GlesProgramTarget> image;
    std::uint64_t cpu {}, gpu {};
    bool inverted_vertical { true };
    bool current(const class HostSurface* surface, std::uint64_t cpu_now,
        std::uint64_t gpu_now) const;
};

// Bounded LRU of immutable EGL-resident sampled inputs and recently published
// targets for one EGL backend context. Never share between contexts.
class ProgramSampleCache {
    struct Slot {
        ProgramSample sample;
        std::uint64_t stamp {};
    };
    std::array<Slot, 8> slots_ {};
    std::uint64_t clock_ {};

public:
    std::shared_ptr<class GlesProgramTarget> find(
        const class HostSurface* surface, std::uint64_t cpu_now,
        std::uint64_t gpu_now, bool* inverted = nullptr)
    {
        for (auto& slot : slots_) {
            if (slot.sample.current(surface, cpu_now, gpu_now)) {
                slot.stamp = ++clock_;
                if (inverted)
                    *inverted = slot.sample.inverted_vertical;
                return slot.sample.image;
            }
            // Drop obsolete ownership before the replacement capture tries
            // to take its allocation. Pending draws still hold their own refs.
            if (slot.sample.image && slot.sample.image->surface().get() == surface)
                slot = {};
        }
        return {};
    }

    void put(std::shared_ptr<class GlesProgramTarget> image,
        std::uint64_t cpu_now, std::uint64_t gpu_now, bool inverted = true);

    void erase(const class HostSurface* surface);

    void clear()
    {
        for (auto& slot : slots_)
            slot = {};
    }
};
}
