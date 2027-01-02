/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "graphics/display.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_resources.hpp"
#include <algorithm>
#include <array>
#include <mutex>

namespace ilemu {

// Host-space rectangles, with reflection applied before destination clipping.
struct ColorBlit {
    HostRectangle source, destination;
    bool flip_x {}, flip_y {}, opaque {};
    HostFilter filter { HostFilter::Nearest };
    std::optional<HostRectangle> clip {};
};

class FramebufferTransfer {
public:
    virtual ~FramebufferTransfer() = default;
    virtual bool copy_framebuffer_to_texture(HostSurface& source,
        HostSurface& destination, const ColorBlit& blit) = 0;
};

inline bool transfer_format(std::uint32_t format)
{
    return format == gles_abi::rgba || format == gles_abi::bgra_apple ||
           format == gles_abi::rgb || format == 0x8058U || format == 0x8051U;
}

class UserlandHleCall;
// Retain the exact selection across admission retries. Temporarily hiding
// selected nodes lets the same boundary predicate decide every dependency,
// including aliases, without committing or copying any resident target.
struct ProgramFlushRetry {
    std::function<void(UserlandHleCall&)> resume;
    std::vector<HostSurfaceKey> keys;
    void operator()(UserlandHleCall& call) const { resume(call); }

    template<class Map, class Select>
    void collect(Map& pending, HostSurfaceKey first, Select next)
    {
        struct Restore {
            Map& original;
            Map selected;
            ~Restore() { original.merge(selected); }
        } restore { pending, {} };
        std::optional key { first };
        while (key) {
            keys.push_back(*key);
            restore.selected.insert(pending.extract(*key));
            if (pending.empty())
                break;
            key = next();
        }
    }
};

class GlesProgramWorker;
struct GlesWorkResult;
struct ProgramPublication {
    HostSurfaceKey key;
    std::shared_ptr<HostSurface> surface;
    std::shared_ptr<void> lifetime;
    DisplayFrame frame;
    bool succeeded {};
};
using ProgramPublications = std::vector<ProgramPublication>;
std::shared_ptr<GlesWorkResult> enqueue_program_publications(
    GlesProgramWorker&, std::shared_ptr<GlesRenderer>,
    std::shared_ptr<ProgramPublications>, std::size_t bytes);

// Each renderer can lag independently, and immutable queued draws can observe
// intermediate revisions. Follow only an unbroken chain back to that GPU's
// actual baseline. Redefinition, eviction or a missing link means full upload.
class TextureUpdates {
    struct Update {
        std::uint64_t owner, before, after;
        HostRectangle rect;
    };
    std::array<Update, 4096> history_ {};
    std::mutex mutex_;
    Update& slot(std::uint64_t owner, std::uint64_t revision)
    {
        return history_[(revision + owner * 257) % history_.size()];
    }

public:
    void record(std::uint64_t owner, std::uint64_t before,
        std::uint64_t after, HostRectangle rect)
    {
        if (!before || before >= after || !rect.width || !rect.height)
            return;
        std::lock_guard lock { mutex_ };
        slot(owner, after) = { owner, before, after, rect };
    }

    HostRectangle region(std::uint64_t owner, std::uint64_t baseline,
        const GlesResourceStore::TextureLevel& level)
    {
        const HostRectangle full { 0, 0, level.width, level.height };
        auto revision = level.revision;
        if (!baseline || baseline >= revision || level.host_surface)
            return full;
        std::lock_guard lock { mutex_ };
        auto x = level.width, y = level.height, right = 0U, bottom = 0U;
        while (revision != baseline) {
            const auto& change = slot(owner, revision);
            if (change.owner != owner || change.after != revision || change.before < baseline)
                return full;
            const auto left = static_cast<std::uint32_t>(change.rect.x);
            const auto top = static_cast<std::uint32_t>(change.rect.y);
            x = std::min(x, left);
            y = std::min(y, top);
            right = std::max(right, left + change.rect.width);
            bottom = std::max(bottom, top + change.rect.height);
            revision = change.before;
        }
        if (right > level.width || bottom > level.height || x >= right || y >= bottom)
            return full;
        return { static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
            right - x, bottom - y };
    }
};
inline TextureUpdates texture_updates;

inline HostRectangle raster_damage(const GlesRasterState& state,
    std::uint32_t width, std::uint32_t height)
{
    if (!state.scissor_enabled)
        return { 0, 0, width, height };
    const auto [x, y, w, h] = state.scissor_box;
    const auto left = std::clamp<std::int64_t>(x, 0, width);
    const auto bottom = std::clamp<std::int64_t>(y, 0, height);
    const auto right = std::clamp<std::int64_t>(std::int64_t { x } + w, left, width);
    const auto top = std::clamp<std::int64_t>(std::int64_t { y } + h, bottom, height);
    return { static_cast<std::int32_t>(left),
        static_cast<std::int32_t>(state.render_target_inverted_vertical ? bottom : height - top),
        static_cast<std::uint32_t>(right - left), static_cast<std::uint32_t>(top - bottom) };
}
} // namespace ilemu

#ifdef VK_VERSION_1_0
namespace ilemu {
// Shared by platform allocation adapters; pixels stay on the GPU in both
// directions. Imported Android allocations begin in foreign ownership.
inline void encode_program_transfer(VkCommandBuffer command, VkImage canonical,
    VkImage shared, VkExtent2D extent, std::uint32_t queue_family,
    std::uint32_t external_family, bool imported_allocation,
    bool inverted_vertical, bool publishing)
{
    VkImageMemoryBarrier barrier {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout =
        publishing ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = publishing ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                   : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const bool acquiring = publishing || imported_allocation;
    barrier.srcQueueFamilyIndex =
        acquiring ? external_family : VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex =
        acquiring ? queue_family : VK_QUEUE_FAMILY_IGNORED;
    barrier.dstAccessMask =
        publishing ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.image = shared;
    barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    VkImageBlit blit { };
    blit.srcSubresource =
        blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.srcOffsets[1] = { static_cast<std::int32_t>(extent.width),
        static_cast<std::int32_t>(extent.height), 1 };
    blit.dstOffsets[0] = { 0,
        inverted_vertical ? 0 : static_cast<std::int32_t>(extent.height), 0 };
    blit.dstOffsets[1] = { static_cast<std::int32_t>(extent.width),
        inverted_vertical ? static_cast<std::int32_t>(extent.height) : 0, 1 };
    vkCmdBlitImage(command, publishing ? shared : canonical,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, publishing ? canonical : shared,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    barrier.oldLayout = barrier.newLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = queue_family;
    barrier.dstQueueFamilyIndex = external_family;
    barrier.srcAccessMask = barrier.dstAccessMask;
    barrier.dstAccessMask = 0;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
        &barrier);
}
}
#endif
