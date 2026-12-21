// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <utility>

namespace ilemu {
// A Vulkan command slot retains its allocation until its fence retires.
// Sampled inputs additionally require a completed EGL read fence. A live
// import or immutable sample reference always prevents reuse.
template<class Allocation>
class ProgramTargetPool {
    struct Entry {
        std::shared_ptr<Allocation> allocation;
        std::uint32_t width {}, height {};
    };
    std::array<Entry, 6> entries_ {};
    unsigned next_ {};

public:
    void retain(const std::shared_ptr<Allocation>& allocation,
        std::uint32_t width, std::uint32_t height)
    {
        if (std::uint64_t(width) * height > 1024 * 1024)
            return;
        for (const auto& item : entries_)
            if (item.allocation == allocation)
                return;
        entries_[next_] = { allocation, width, height };
        next_ = (next_ + 1) % entries_.size();
    }

    std::shared_ptr<Allocation> take(std::uint32_t width, std::uint32_t height)
    {
        return take(width, height, [](const auto&) { return true; });
    }

    template<class Retired>
    std::shared_ptr<Allocation> take(std::uint32_t width, std::uint32_t height, Retired retired)
    {
        for (auto& item : entries_)
            if (item.width == width && item.height == height &&
                item.allocation.use_count() == 1 && retired(*item.allocation))
                return std::move(item.allocation);
        return {};
    }
};

// One immutable sampled input per EGL backend. The ready wait belongs to
// that context's command stream. Never share this cache between contexts.
struct ProgramSample {
    std::shared_ptr<class GlesProgramTarget> image;
    std::uint64_t cpu {}, gpu {};
    bool current(const class HostSurface* surface, std::uint64_t cpu_now,
        std::uint64_t gpu_now) const;
};
}
