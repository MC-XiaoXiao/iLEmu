// SPDX-License-Identifier: GPL-3.0-or-later
//
// Manage shared guest surfaces, pixel formats and host presentation
// leases.

#include "graphics/surface_store.hpp"
#include "foundation/camera_range.hpp"
#include "graphics/gles_work_completion.hpp"
#include "graphics/surface_cpu_readback.hpp"
#include "graphics/surface_twiddle.hpp"

#include <algorithm>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <list>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
#include <arm_neon.h>
#endif

#include "foundation/address_space.hpp"
#include "foundation/camera_input.hpp"
#include "graphics/core_surface_abi.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "graphics/host_graphics.hpp"

namespace ilemu {

// Offsets include any CoreVideo header. Short final rows may omit padding.
bool SurfaceStore::Backing::valid_nv12() const
{
    if (!surface_is_nv12(pixel_format) || planes.size() != 2 || !width ||
        !height || ((width | height) & 1U))
        return false;
    for (unsigned i = 0; i < 2; ++i) {
        const auto& plane = planes[i];
        if (!plane.fits(allocation_size) || plane.width < (width >> i) ||
            plane.height < (height >> i) ||
            plane.bytes_per_element != (1U << i) || plane.element_width != 1 ||
            plane.element_height != 1 || plane.bytes_per_row < width)
            return false;
    }
    return planes[0].offset + planes[0].size <= planes[1].offset ||
           planes[1].offset + planes[1].size <= planes[0].offset;
}

namespace {

    std::atomic<std::uint64_t> next_host_surface_sequence { 1 };

    std::uint64_t allocate_host_surface_sequence()
    {
        auto sequence =
            next_host_surface_sequence.fetch_add(1, std::memory_order_relaxed);
        if (sequence == 0) {
            sequence = next_host_surface_sequence.fetch_add(
                1, std::memory_order_relaxed);
        }
        return sequence;
    }

    constexpr std::uint8_t clamp_channel(std::int32_t value)
    {
        return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
    }

    std::uint32_t decode_yuv(
        std::uint8_t y, std::uint8_t u, std::uint8_t v, bool full_range = false)
    {
        const auto luminance = std::max(0, static_cast<std::int32_t>(y) - 16);
        const auto blue_difference = static_cast<std::int32_t>(u) - 128;
        const auto red_difference = static_cast<std::int32_t>(v) - 128;
        if (full_range) {
            // Full-range BT.601 (CoreVideo 420f and yuvf).
            const auto red =
                clamp_channel(y + ((91881 * red_difference + 32768) >> 16));
            const auto green = clamp_channel(
                y +
                ((-22554 * blue_difference - 46802 * red_difference + 32768) >>
                    16));
            const auto blue =
                clamp_channel(y + ((116130 * blue_difference + 32768) >> 16));
            return 0xff000000U | (std::uint32_t(red) << 16U) |
                   (std::uint32_t(green) << 8U) | blue;
        }
        const auto red =
            clamp_channel((298 * luminance + 409 * red_difference + 128) >> 8);
        const auto green =
            clamp_channel((298 * luminance - 100 * blue_difference -
                              208 * red_difference + 128) >>
                          8);
        const auto blue =
            clamp_channel((298 * luminance + 516 * blue_difference + 128) >> 8);
        return 0xff000000U | (static_cast<std::uint32_t>(red) << 16U) |
               (static_cast<std::uint32_t>(green) << 8U) | blue;
    }

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
    // Packed 4:2:2 and NV12 both supply one CbCr pair per two Y samples.
    uint8x8x4_t decode_yuv8(uint8x8_t samples, uint8x8_t uv, bool full_range)
    {
        if (full_range) {
            const auto y = vreinterpretq_s16_u16(vmovl_u8(samples));
            const auto chroma =
                vreinterpretq_s16_u16(vsubl_u8(uv, vdup_n_u8(128)));
            const auto pairs =
                vuzp_s16(vget_low_s16(chroma), vget_high_s16(chroma));
            const auto u = vmovl_s16(pairs.val[0]);
            const auto v = vmovl_s16(pairs.val[1]);
            const auto channel = [y](int32x4_t delta) {
                // Round the Q16 correction once per pair, then duplicate
                // each signed low halfword for its two luma samples.
                const auto d = vreinterpretq_s16_s32(vrshrq_n_s32(delta, 16));
                return vqmovun_s16(vaddq_s16(y, vtrn1q_s16(d, d)));
            };
            return { { channel(vmulq_n_s32(u, 116130)),
                channel(vmlaq_n_s32(vmulq_n_s32(u, -22554), v, -46802)),
                channel(vmulq_n_s32(v, 91881)), vdup_n_u8(255) } };
        }
        // Split each coefficient into a multiple of 256 and a remainder.
        // This keeps the residuals in signed 16-bit lanes and preserves
        // the single rounding step in decode_yuv.
        const auto y =
            vreinterpretq_s16_u16(vmovl_u8(vqsub_u8(samples, vdup_n_u8(16))));
        const auto u =
            vreinterpretq_s16_u16(vsubl_u8(vtrn1_u8(uv, uv), vdup_n_u8(128)));
        const auto v =
            vreinterpretq_s16_u16(vsubl_u8(vtrn2_u8(uv, uv), vdup_n_u8(128)));
        const auto luma = vmulq_n_s16(y, 42);
        const auto red =
            vrsraq_n_s16(vaddq_s16(y, v), vmlaq_n_s16(luma, v, 153), 8);
        const auto green = vrsraq_n_s16(
            vsubq_s16(y, v), vmlaq_n_s16(vmlsq_n_s16(luma, u, 100), v, 48), 8);
        const auto blue = vrsraq_n_s16(
            vaddq_s16(y, vaddq_s16(u, u)), vmlaq_n_s16(luma, u, 4), 8);
        return { { vqmovun_s16(blue), vqmovun_s16(green), vqmovun_s16(red),
            vdup_n_u8(255) } };
    }
#endif

} // namespace

void decode_nv12_row(const std::byte* row, const std::byte* uv,
    std::span<std::uint32_t> pixels, bool full_range)
{
    std::size_t x = 0;
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
    for (; x + 8 <= pixels.size(); x += 8) {
        const auto colors = decode_yuv8(
            vld1_u8(reinterpret_cast<const std::uint8_t*>(row + x)),
            vld1_u8(reinterpret_cast<const std::uint8_t*>(uv + x)), full_range);
        vst4_u8(reinterpret_cast<std::uint8_t*>(pixels.data() + x), colors);
    }
#endif
    for (; x < pixels.size(); x += 2) {
        const auto u = std::to_integer<std::uint8_t>(uv[x]);
        const auto v = std::to_integer<std::uint8_t>(uv[x + 1]);
        pixels[x] =
            decode_yuv(std::to_integer<std::uint8_t>(row[x]), u, v, full_range);
        pixels[x + 1] = decode_yuv(
            std::to_integer<std::uint8_t>(row[x + 1]), u, v, full_range);
    }
}

namespace {
    void decode_yuv_row(const std::byte* source,
        std::span<std::uint32_t> pixels, std::uint32_t format)
    {
        const bool uyvy = format == surface_pixel_format_2vuy;
        const bool full_range = format == surface_pixel_format_yuvf;
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
        while (pixels.size() >= 8) {
            const auto data =
                vld2_u8(reinterpret_cast<const std::uint8_t*>(source));
            const auto colors = decode_yuv8(
                data.val[uyvy ? 1 : 0], data.val[uyvy ? 0 : 1], full_range);
            vst4_u8(reinterpret_cast<std::uint8_t*>(pixels.data()), colors);
            source += 16;
            pixels = pixels.subspan(8);
        }
#endif
        for (std::size_t x = 0; x < pixels.size(); x += 2U) {
            const auto* pair = source + x * 2U;
            const auto y0 = std::to_integer<std::uint8_t>(pair[uyvy ? 1 : 0]);
            const auto y1 = std::to_integer<std::uint8_t>(pair[uyvy ? 3 : 2]);
            const auto u = std::to_integer<std::uint8_t>(pair[uyvy ? 0 : 1]);
            const auto v = std::to_integer<std::uint8_t>(pair[uyvy ? 2 : 3]);
            pixels[x] = decode_yuv(y0, u, v, full_range);
            pixels[x + 1U] = decode_yuv(y1, u, v, full_range);
        }
    }

    constexpr bool is_packed_color16(std::uint32_t format)
    {
        return surface_is_packed_555(format) || format == surface_pixel_format_la08;
    }

    constexpr std::uint32_t decode_color16(std::uint32_t format, std::uint16_t packed)
    {
        if (format == surface_pixel_format_la08)
            return ((std::uint32_t { packed } >> 8U) << 24U) | ((packed & 0xffU) * 0x010101U);
        return surface_decode_packed_555(format, packed);
    }

    constexpr std::uint16_t encode_color16(std::uint32_t format, std::uint32_t pixel)
    {
        if (format == surface_pixel_format_la08) {
            const auto luma = (77U * ((pixel >> 16U) & 0xffU) +
                150U * ((pixel >> 8U) & 0xffU) + 29U * (pixel & 0xffU) + 128U) >> 8U;
            return static_cast<std::uint16_t>(((pixel >> 16U) & 0xff00U) | luma);
        }
        return surface_encode_packed_555(format, pixel);
    }

    std::uint32_t decode_32bit_pixel(
        std::uint32_t pixel_format, const std::byte* source)
    {
        const auto rgba = pixel_format == surface_pixel_format_rgba;
        const auto red = std::to_integer<std::uint32_t>(source[rgba ? 0U : 2U]);
        const auto green = std::to_integer<std::uint32_t>(source[1U]);
        const auto blue =
            std::to_integer<std::uint32_t>(source[rgba ? 2U : 0U]);
        const auto alpha = std::to_integer<std::uint32_t>(source[3U]);
        return (alpha << 24U) | (red << 16U) | (green << 8U) | blue;
    }

    void encode_32bit_pixel(
        std::uint32_t pixel_format, std::uint32_t pixel, std::byte* destination)
    {
        const auto rgba = pixel_format == surface_pixel_format_rgba;
        destination[rgba ? 0U : 2U] =
            static_cast<std::byte>((pixel >> 16U) & 0xffU);
        destination[1U] = static_cast<std::byte>((pixel >> 8U) & 0xffU);
        destination[rgba ? 2U : 0U] = static_cast<std::byte>(pixel & 0xffU);
        destination[3U] = static_cast<std::byte>((pixel >> 24U) & 0xffU);
    }

    struct YuvSample {
        std::uint8_t y { };
        std::uint8_t u { };
        std::uint8_t v { };
    };

    YuvSample encode_yuv(std::uint32_t pixel, bool full_range)
    {
        const auto red = static_cast<std::int32_t>((pixel >> 16U) & 0xffU);
        const auto green = static_cast<std::int32_t>((pixel >> 8U) & 0xffU);
        const auto blue = static_cast<std::int32_t>(pixel & 0xffU);
        if (full_range) {
            return YuvSample {
                clamp_channel(
                    (19595 * red + 38470 * green + 7471 * blue + 32768) >> 16),
                clamp_channel(
                    ((-11059 * red - 21709 * green + 32768 * blue + 32768) >>
                        16) +
                    128),
                clamp_channel(
                    ((32768 * red - 27439 * green - 5329 * blue + 32768) >>
                        16) +
                    128),
            };
        }
        return YuvSample {
            clamp_channel(
                ((66 * red + 129 * green + 25 * blue + 128) >> 8) + 16),
            clamp_channel(
                ((-38 * red - 74 * green + 112 * blue + 128) >> 8) + 128),
            clamp_channel(
                ((112 * red - 94 * green - 18 * blue + 128) >> 8) + 128),
        };
    }

    template <class Sample>
    bool write_video_planes(AddressSpace& memory,
        const SurfaceStore::Backing& backing, Sample sample)
    {
        if (!backing.valid_nv12())
            return false;
        const auto& luma = backing.planes[0];
        const auto& chroma = backing.planes[1];
        const auto width = backing.width;
        std::vector<std::byte> top_y(width), bottom_y(width), uv_row(width);
        for (std::uint32_t y = 0; y < backing.height; y += 2) {
            for (std::uint32_t x = 0; x < width; x += 2) {
                const auto a = sample(x, y);
                const auto b = sample(x + 1, y);
                const auto c = sample(x, y + 1);
                const auto d = sample(x + 1, y + 1);
                top_y[x] = std::byte { a.y };
                top_y[x + 1] = std::byte { b.y };
                bottom_y[x] = std::byte { c.y };
                bottom_y[x + 1] = std::byte { d.y };
                uv_row[x] =
                    static_cast<std::byte>((a.u + b.u + c.u + d.u + 2) / 4);
                uv_row[x + 1] =
                    static_cast<std::byte>((a.v + b.v + c.v + d.v + 2) / 4);
            }
            const auto row =
                backing.base + luma.offset + y * luma.bytes_per_row;
            const auto uv =
                backing.base + chroma.offset + y / 2 * chroma.bytes_per_row;
            if (!memory.copy_to_user(row, top_y) ||
                !memory.copy_to_user(row + luma.bytes_per_row, bottom_y) ||
                !memory.copy_to_user(uv, uv_row))
                return false;
        }
        return true;
    }

    void encode_yuv_row(std::span<const std::uint32_t> source,
        std::span<std::byte> row, std::uint32_t format)
    {
        const bool uyvy = format == surface_pixel_format_2vuy;
        const bool full_range = format == surface_pixel_format_yuvf;
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
        // Limited-range BT.601. Bias chroma before subtracting so all lanes
        // stay unsigned. Round each U/V before averaging adjacent pixels.
        while (!full_range && source.size() >= 8) {
            const auto bgra =
                vld4_u8(reinterpret_cast<const std::uint8_t*>(source.data()));
            const auto blue = bgra.val[0];
            const auto green = bgra.val[1];
            const auto red = bgra.val[2];
            auto y = vmlal_u8(vdupq_n_u16(16 * 256 + 128), red, vdup_n_u8(66));
            y = vmlal_u8(y, green, vdup_n_u8(129));
            y = vmlal_u8(y, blue, vdup_n_u8(25));
            auto u =
                vmlal_u8(vdupq_n_u16(128 * 256 + 128), blue, vdup_n_u8(112));
            u = vmlsl_u8(u, red, vdup_n_u8(38));
            u = vmlsl_u8(u, green, vdup_n_u8(74));
            auto v =
                vmlal_u8(vdupq_n_u16(128 * 256 + 128), red, vdup_n_u8(112));
            v = vmlsl_u8(v, green, vdup_n_u8(94));
            v = vmlsl_u8(v, blue, vdup_n_u8(18));
            const auto chroma =
                vcombine_u8(vshrn_n_u16(u, 8), vshrn_n_u16(v, 8));
            const auto pairs = vrshrn_n_u16(vpaddlq_u8(chroma), 1);
            uint8x8x2_t packed;
            packed.val[uyvy ? 1 : 0] = vshrn_n_u16(y, 8);
            packed.val[uyvy ? 0 : 1] =
                vzip1_u8(pairs, vext_u8(pairs, pairs, 4));
            vst2_u8(reinterpret_cast<std::uint8_t*>(row.data()), packed);
            source = source.subspan(8);
            row = row.subspan(16);
        }
#endif
        for (std::size_t x = 0; x < source.size(); x += 2U) {
            const auto first = encode_yuv(source[x], full_range);
            const auto second = encode_yuv(source[x + 1U], full_range);
            const auto u = static_cast<std::uint8_t>(
                (static_cast<std::uint32_t>(first.u) + second.u + 1U) / 2U);
            const auto v = static_cast<std::uint8_t>(
                (static_cast<std::uint32_t>(first.v) + second.v + 1U) / 2U);
            auto* pair = row.data() + x * 2U;
            pair[uyvy ? 1 : 0] = static_cast<std::byte>(first.y);
            pair[uyvy ? 3 : 2] = static_cast<std::byte>(second.y);
            pair[uyvy ? 0 : 1] = static_cast<std::byte>(u);
            pair[uyvy ? 2 : 3] = static_cast<std::byte>(v);
        }
    }

    void normalize_written_ranges(
        std::vector<AddressSpace::WrittenRange>& ranges)
    {
        std::ranges::sort(
            ranges, { }, [](const AddressSpace::WrittenRange& range) {
                return range.address;
            });
        std::vector<AddressSpace::WrittenRange> normalized;
        normalized.reserve(ranges.size());
        for (const auto range : ranges) {
            if (range.size == 0)
                continue;
            if (normalized.empty()) {
                normalized.push_back(range);
                continue;
            }
            auto& previous = normalized.back();
            const auto previous_end =
                static_cast<std::uint64_t>(previous.address) + previous.size;
            const auto range_end =
                static_cast<std::uint64_t>(range.address) + range.size;
            if (range.address > previous_end) {
                normalized.push_back(range);
                continue;
            }
            previous.size = static_cast<std::uint32_t>(
                std::max(previous_end, range_end) - previous.address);
        }
        ranges = std::move(normalized);
    }

} // namespace

class SurfaceTransportLease {
public:
    ~SurfaceTransportLease()
    {
        {
            std::lock_guard lock { registry_->mutex };
            const auto object = registry_->objects.find(id_);
            if (object == registry_->objects.end() ||
                object->second.metadata.provenance.publication_sequence !=
                    publication_sequence_) {
                return;
            }
            if (object->second.store_references > 1U) {
                --object->second.store_references;
                return;
            }
            if (object->first == SurfaceStore::default_scanout_id) {
                registry_->default_scanout_producer_pid_ = 0;
                registry_->scanout_present = false;
            }
            registry_->objects.erase(object);
        }
    }

    SurfaceTransportLease(
        std::shared_ptr<SurfaceStore::SharedRegistry> registry,
        std::uint32_t id, std::uint64_t publication_sequence)
        : registry_ { std::move(registry) }
        , id_ { id }
        , publication_sequence_ { publication_sequence }
    {
    }

    [[nodiscard]] bool matches(std::uint32_t id, std::uint64_t publication) const noexcept
    {
        return id_ == id && publication_sequence_ == publication;
    }

private:
    std::shared_ptr<SurfaceStore::SharedRegistry> registry_;
    std::uint32_t id_ { };
    std::uint64_t publication_sequence_ { };
};

SurfaceStore::~SurfaceStore() { reset(); }

void SurfaceStore::reset()
{
    const auto registry = registry_;
    {
        std::scoped_lock lock { mutex_, registry->mutex };
        for (const auto& [id, backing] : backings_) {
            static_cast<void>(backing);
            const auto object = registry->objects.find(id);
            if (object == registry->objects.end())
                continue;
            if (object->second.store_references > 1) {
                --object->second.store_references;
            } else {
                if (object->first == SurfaceStore::default_scanout_id) {
                    registry->default_scanout_producer_pid_ = 0;
                    registry->scanout_present = false;
                }
                registry->objects.erase(object);
            }
        }
        recent_.fill(nullptr);
        backings_.clear();
    }
}

void SurfaceStore::inherit_state(const SurfaceStore& parent)
{
    if (this == &parent)
        return;
    reset();

    decltype(backings_) inherited;
    std::shared_ptr<SharedRegistry> inherited_registry;
    {
        std::lock_guard parent_lock { parent.mutex_ };
        inherited_registry = parent.registry_;
        std::lock_guard registry_lock { inherited_registry->mutex };
        inherited = parent.backings_;
        for (const auto& [id, backing] : inherited) {
            static_cast<void>(backing);
            const auto object = inherited_registry->objects.find(id);
            if (object != inherited_registry->objects.end()) {
                object->second.flush_shared = true;
                ++object->second.store_references;
            }
        }
    }
    {
        std::lock_guard lock { mutex_ };
        backings_ = std::move(inherited);
        recent_.fill(nullptr);
        registry_ = std::move(inherited_registry);
    }
}

void SurfaceStore::share_registry(const SurfaceStore& peer)
{
    if (this == &peer)
        return;

    std::shared_ptr<SharedRegistry> shared;
    {
        std::lock_guard peer_lock { peer.mutex_ };
        shared = peer.registry_;
    }
    reset();
    std::lock_guard lock { mutex_ };
    registry_ = std::move(shared);
}

void SurfaceStore::reserve_identifier(std::uint32_t id)
{
    if (id == 0)
        return;
    std::lock_guard lock { registry_->mutex };
    registry_->reserved_identifiers.insert(id);
}

std::uint32_t SurfaceStore::allocate_identifier()
{
    std::lock_guard lock { registry_->mutex };
    while (registry_->next_identifier == 0 ||
           registry_->reserved_identifiers.contains(registry_->next_identifier) ||
           registry_->objects.contains(registry_->next_identifier)) {
        ++registry_->next_identifier;
    }
    return registry_->next_identifier++;
}

std::uint64_t SurfaceStore::publication_watermark() const
{
    std::lock_guard lock { registry_->mutex };
    return registry_->publication_watermark;
}

bool SurfaceStore::publish(AddressSpace& memory, Backing backing)
{
    if (backing.id == 0 || backing.base == 0 || backing.allocation_size == 0) {
        return false;
    }
    constexpr auto page_mask = AddressSpace::page_size - 1U;
    const auto mapping_address = backing.base & ~page_mask;
    const auto page_offset = backing.base - mapping_address;
    if (backing.allocation_size >
        std::numeric_limits<std::uint32_t>::max() - page_offset - page_mask) {
        return false;
    }
    const auto mapping_size =
        (backing.allocation_size + page_offset + page_mask) & ~page_mask;
    auto pages = memory.share_pages(mapping_address, mapping_size);
    if (!pages)
        return false;

    const auto registry = registry_;
    const auto published_id = backing.id;
    const bool initialize_shadow =
        surface_bytes_per_pixel(backing.pixel_format) != 0U;
    {
        std::scoped_lock lock { mutex_, registry->mutex };
        if (registry->objects.contains(backing.id) ||
            backings_.contains(backing.id)) {
            return false;
        }
        backing.provenance.publication_sequence =
            allocate_host_surface_sequence();
        registry->publication_watermark =
            backing.provenance.publication_sequence;
        SharedObject object;
        object.metadata = backing;
        object.metadata.base = 0;
        object.page_offset = page_offset;
        object.mapping_size = mapping_size;
        object.pages = std::move(*pages);
        if (initialize_shadow) {
            const auto renderer = shared_gles_renderer();
            object.renderer_lifetime = std::make_shared<GlesRendererOwner>(
                renderer,
                HostSurfaceKey { 0, backing.provenance.publication_sequence });
            if (!object.renderer_lifetime->activate())
                return false;
            object.host_surface = renderer->create_surface(
                { 0, backing.provenance.publication_sequence },
                HostSurfaceDescriptor { backing.width, backing.height,
                    backing.bytes_per_row, backing.pixel_format,
                    PerfSurfaceKind::CoreSurface });
            if (!object.host_surface)
                return false;
        }
        object.sync_state = std::make_shared<SyncState>();
        object.store_references = 1;
        object.flush_shared = !backing.provenance.non_global ||
                              backing.provenance.client_memory;
        const auto entry = registry->objects.emplace(backing.id, std::move(object)).first;
        if (backing.id == default_scanout_id)
            registry->scanout_present = true;
        if (backing.id == default_scanout_id && !backing.provenance.non_global)
            registry->default_scanout_producer_pid_ = backing.provenance.producer_process_id;
        if (registry->next_identifier <= backing.id)
            registry->next_identifier = backing.id + 1U;
        backings_.emplace(published_id, LocalBacking { std::move(backing), &entry->second });
    }
    // Keep the page stamps captured by the initial read with its pixels.
    // Sampling again here could acknowledge a later alias write.
    if (initialize_shadow)
        static_cast<void>(read_argb(memory, published_id));
    return true;
}

std::shared_ptr<SurfaceTransportLease> SurfaceStore::publish_shared_pages(
    Backing backing, std::uint32_t data_offset,
    std::vector<std::shared_ptr<GuestPageBacking>> pages,
    SharedPageOwnership ownership)
{
    if (backing.id == 0 || backing.base != 0 || backing.allocation_size == 0 ||
        pages.size() >
            std::numeric_limits<std::uint32_t>::max() / guest_memory_page_size)
        return { };
    const auto mapping_size =
        static_cast<std::uint32_t>(pages.size() * guest_memory_page_size);
    if (data_offset >= mapping_size ||
        backing.allocation_size > mapping_size - data_offset ||
        std::ranges::any_of(pages, [](const auto& page) { return !page; }))
        return { };

    const auto registry = registry_;
    const auto sequence = allocate_host_surface_sequence();
    if (ownership == SharedPageOwnership::NewlyAllocated) {
        auto tracker = std::make_shared<GuestSurfaceWriteTracker>(sequence);
        for (const auto& page : pages) {
            if (!page->bind_surface_tracker(tracker)) {
                tracker->disable();
                break;
            }
        }
    }
    const auto id = backing.id;
    auto lease =
        std::make_shared<SurfaceTransportLease>(registry, id, sequence);
    std::lock_guard lock { registry->mutex };
    if (registry->objects.contains(id))
        return { };

    backing.provenance.publication_sequence = sequence;
    SharedObject object;
    object.metadata = std::move(backing);
    object.page_offset = data_offset;
    object.mapping_size = mapping_size;
    object.pages = std::move(pages);
    object.sync_state = std::make_shared<SyncState>();
    object.store_references = 1;
    object.flush_shared = true;
    if (id == default_scanout_id && !object.metadata.provenance.non_global)
        registry->default_scanout_producer_pid_ = object.metadata.provenance.producer_process_id;
    registry->objects.emplace(id, std::move(object));
    if (id == default_scanout_id)
        registry->scanout_present = true;
    registry->publication_watermark = std::max(registry->publication_watermark, sequence);
    return lease;
}

std::optional<SurfaceStore::SharedPages> SurfaceStore::shared_pages(
    std::uint32_t id, Lookup lookup) const
{
    auto lease = acquire_transport_lease(id, nullptr, lookup);
    if (!lease)
        return std::nullopt;
    const auto registry = registry_;
    std::lock_guard lock { registry->mutex };
    const auto& object = registry->objects.at(id);
    return SharedPages { { object.metadata, object.mapping_size },
        object.page_offset, object.pages, std::move(lease) };
}

GuestSurfaceWriteTracker* SurfaceStore::shared_page_tracker(const SharedPages& surface)
{
    if (surface.pages.empty() || !surface.pages.front() || !surface.lease)
        return nullptr;
    auto* tracker = surface.pages.front()->surface_tracker();
    // Several wrappers may cover all or part of the same physical backing.
    // Only the publication that installed this tracker can represent its
    // entire backing with this one counter.
    return tracker && tracker->publication() ==
            surface.mapping.metadata.provenance.publication_sequence
        ? tracker : nullptr;
}

SurfacePublicationGate* SurfaceStore::shared_page_publication_gate(const SharedPages& surface)
{
    auto* tracker = shared_page_tracker(surface);
    return tracker && tracker->usable() &&
            surface.lease->matches(surface.mapping.metadata.id, tracker->publication())
        ? &tracker->publication_gate() : nullptr;
}

bool SurfaceStore::pin_shared_argb_access(const SharedPages& surface, SurfaceCpuAccessSet& access)
{
    if (auto* owned = SurfaceStore::shared_page_publication_gate(surface))
        return access.acquire(owned);
    for (const auto& page : surface.pages) {
        if (page && !access.acquire(page->surface_publication_gate()))
            return false;
    }
    return true;
}

static bool valid_shared_raster(
    const SurfaceStore::SharedPages& surface, std::uint32_t pixel_bytes)
{
    const auto& metadata = surface.mapping.metadata;
    const auto row_bytes = std::uint64_t { metadata.width } * pixel_bytes;
    return pixel_bytes && metadata.width != 0 &&
        metadata.height != 0 && row_bytes <= metadata.bytes_per_row &&
        std::uint64_t { metadata.height - 1U } * metadata.bytes_per_row + row_bytes <=
            metadata.allocation_size &&
        surface.data_offset <= surface.mapping.mapping_size &&
        metadata.allocation_size <= surface.mapping.mapping_size - surface.data_offset &&
        surface.mapping.mapping_size % guest_memory_page_size == 0 &&
        surface.pages.size() == surface.mapping.mapping_size / guest_memory_page_size;
}

bool SurfaceStore::valid_shared_argb(const SharedPages& surface)
{
    return surface_is_32bit(surface.mapping.metadata.pixel_format) &&
           valid_shared_raster(surface, 4);
}

namespace {
    struct PublishedFrameCache {
        struct Entry {
            const GuestSurfaceWriteTracker* tracker;
            // Guard against allocator reuse without retaining physical pages.
            std::weak_ptr<GuestPageBacking> first;
            std::uint64_t publication, generation;
            std::uint32_t format, pitch, offset;
            std::shared_ptr<const DisplayFrame> frame;
            // Only a cache-owned payload is writable, and only until
            // the first lookup. Even a weak reader could reacquire it later.
            std::span<std::uint32_t> writable;
            FramebufferCoverage coverage;

            bool matches(const SurfaceStore::SharedPages& surface,
                const GuestSurfaceWriteTracker& owner, std::uint64_t version) const
            {
                const auto& m = surface.mapping.metadata;
                return tracker == &owner && first.lock() == surface.pages.front() &&
                    publication == owner.publication() && generation == version &&
                    frame->width == m.width && frame->height == m.height &&
                    format == m.pixel_format && pitch == m.bytes_per_row && offset == surface.data_offset;
            }
        };
        std::mutex mutex;
        std::list<Entry> entries;
        std::size_t bytes {};
#if defined(__ANDROID__)
        static constexpr std::size_t budget = 16 * 1024 * 1024;
        static constexpr std::size_t entry_limit = 128;
#else
        static constexpr std::size_t budget = 32 * 1024 * 1024;
        static constexpr std::size_t entry_limit = 256;
#endif
    };

    PublishedFrameCache& published_frames()
    {
        // Late drains during runtime teardown can outlive other statics.
        static auto* cache = new PublishedFrameCache;
        return *cache;
    }
} // namespace

#if defined(__ANDROID__)
void reclaim_published_surface_frames()
{
    // A frame destructor may release a lease or return a buffer to a pool.
    // Drop the cache references outside the lock. Readers keep their own pins.
    std::list<PublishedFrameCache::Entry> retired;
    auto& cache = published_frames();
    const std::lock_guard guard(cache.mutex);
    retired.swap(cache.entries);
    cache.bytes = 0;
}
#endif

bool SurfaceStore::same_argb_backing(const SharedPages& a, const SharedPages& b)
{
    const auto& x = a.mapping.metadata;
    const auto& y = b.mapping.metadata;
    auto* gate = shared_page_publication_gate(a);
    return gate && gate == shared_page_publication_gate(b) &&
        valid_shared_argb(a) && valid_shared_argb(b) && x.width == y.width &&
        x.height == y.height && x.pixel_format == y.pixel_format &&
        x.bytes_per_row == y.bytes_per_row && a.data_offset == b.data_offset &&
        (&a == &b || a.pages == b.pages);
}

static void cache_frame(const SurfaceStore::SharedPages& surface, std::uint64_t generation,
    std::shared_ptr<const DisplayFrame> frame, std::span<std::uint32_t> writable,
    std::optional<FramebufferCoverage> coverage = {})
try {
    const auto& m = surface.mapping.metadata;
    auto* tracker = SurfaceStore::shared_page_tracker(surface);
    if (!tracker || !SurfaceStore::shared_page_publication_gate(surface) || !SurfaceStore::valid_shared_argb(surface) ||
        !frame || frame->width != m.width || frame->height != m.height ||
        frame->pixels.size() != std::size_t { m.width } * m.height ||
        frame->pixels.capacity() > PublishedFrameCache::budget / sizeof(std::uint32_t))
        return;
    if (!coverage)
        coverage = framebuffer_coverage(frame->pixels, { m.width, m.height });
    // Retired frames can return buffers to the pool or release a lease.
    std::list<PublishedFrameCache::Entry> retired;
    const auto bytes = frame->pixels.capacity() * sizeof(std::uint32_t);
    auto& cache = published_frames();
    const std::lock_guard guard(cache.mutex);
    if (tracker->generation() != generation)
        return;
    const auto erase = [&](auto it) {
        cache.bytes -= it->frame->pixels.capacity() * sizeof(std::uint32_t);
        auto next = std::next(it);
        retired.splice(retired.end(), cache.entries, it);
        return next;
    };
    for (auto it = cache.entries.begin(); it != cache.entries.end();) {
        if (it->tracker == tracker || it->first.expired())
            it = erase(it);
        else
            ++it;
    }
    // Bound metadata even for tiny surfaces.
    while (cache.bytes + bytes > cache.budget || cache.entries.size() >= cache.entry_limit)
        erase(cache.entries.begin());
    cache.entries.push_back({ tracker, surface.pages.front(), tracker->publication(),
        generation, m.pixel_format, m.bytes_per_row, surface.data_offset, frame, writable, *coverage });
    cache.bytes += bytes;
} catch (const std::bad_alloc&) {
    // Publication already succeeded. A later gather can reconstruct the frame.
}

void SurfaceStore::cache_published_argb_frame(const SharedPages& surface,
    std::uint64_t generation, std::shared_ptr<const DisplayFrame> frame)
{
    cache_frame(surface, generation, std::move(frame), {});
}

SurfaceStore::PublishedFrameInfo SurfaceStore::find_published_argb_frame_info(
    const SharedPages& surface, std::uint64_t generation)
{
    auto* tracker = shared_page_tracker(surface);
    if (!tracker || !shared_page_publication_gate(surface) || !valid_shared_argb(surface))
        return {};
    auto& cache = published_frames();
    PublishedFrameInfo info;
    {
        const std::lock_guard guard(cache.mutex);
        for (auto& entry : cache.entries) {
            if (entry.matches(surface, *tracker, generation) && tracker->generation() == generation) {
                entry.writable = {};
                info = { entry.frame, entry.coverage };
                break;
            }
        }
    }
    if (info.frame && !info.coverage.all_opaque) {
        info.coverage.all_opaque = framebuffer_opaque(info.frame->pixels);
        const std::lock_guard guard(cache.mutex);
        for (auto& entry : cache.entries)
            if (entry.frame == info.frame)
                entry.coverage.all_opaque = info.coverage.all_opaque;
    }
    return info;
}

std::shared_ptr<const DisplayFrame> SurfaceStore::find_published_argb_frame(
    const SharedPages& surface, std::uint64_t generation)
{
    return find_published_argb_frame_info(surface, generation).frame;
}

SurfaceStore::PublishedFrameInfo SurfaceStore::read_frame_pinned(
    const SharedPages& surface, const SurfacePublicationGate::CpuAccess& pin)
{
    auto* gate = shared_page_publication_gate(surface);
    if (!gate || !pin.belongs_to(gate) || !valid_shared_argb(surface))
        return {};
    // The pin orders this gather after GPU publication, but CPU writers
    // can still modify individual locked pages. Only a stable generation
    // across the entire gather qualifies for reuse. A racing read is a
    // one-off snapshot, with the same per-page guarantees as read_shared_argb.
    const auto* tracker = shared_page_tracker(surface);
    const auto generation = tracker->generation();
    if (generation) {
        auto info = find_published_argb_frame_info(surface, *generation);
        if (info.frame)
            return info;
    }
    auto pixels = gather_argb(surface);
    if (!pixels)
        return {};
    const auto& m = surface.mapping.metadata;
    auto frame = std::make_shared<DisplayFrame>(m.width, m.height, 0, std::move(*pixels));
    const auto coverage = framebuffer_coverage(frame->pixels, { m.width, m.height });
    if (generation && tracker->generation() == generation)
        cache_frame(surface, *generation, frame, {}, coverage);
    return { std::move(frame), coverage };
}

std::optional<std::vector<std::uint32_t>> SurfaceStore::read_shared_argb(
    const SharedPages& surface)
{
    const auto mask = surface_mask_bytes(surface.mapping.metadata.pixel_format);
    if (mask ? !valid_shared_raster(surface, mask)
             : !valid_shared_argb(surface))
        return std::nullopt;
    SurfaceCpuAccessSet access;
    if (!pin_shared_argb_access(surface, access))
        return std::nullopt;
    return gather_argb(surface);
}

std::optional<std::vector<std::uint32_t>> SurfaceStore::gather_argb(const SharedPages& surface)
{

    const auto& metadata = surface.mapping.metadata;
    // A native ARGB word already has the guest BGRA byte layout on
    // little-endian hosts. Copy tight rows together so consecutive rows
    // on the same physical page share one lock.
    const bool native_bgra = std::endian::native == std::endian::little &&
        metadata.pixel_format == surface_pixel_format_bgra;
    const auto mask = surface_mask_bytes(metadata.pixel_format);
    const auto pixel_bytes = mask ? mask : 4U;
    const auto rows_per_copy = native_bgra &&
        std::uint64_t { metadata.width } * 4U == metadata.bytes_per_row
        ? metadata.height : 1U;
    auto pixels = acquire_pixel_buffer(
        std::size_t { metadata.width } * metadata.height);
    std::vector<std::byte> buffer(
        native_bgra ? 0 : std::size_t { metadata.width } * pixel_bytes);
    std::shared_lock<std::shared_mutex> page_lock;
    auto locked_page = surface.pages.size();
    for (std::uint32_t row = 0; row < metadata.height; row += rows_per_copy) {
        auto offset = std::uint64_t { surface.data_offset } +
                      std::uint64_t { row } * metadata.bytes_per_row;
        auto output = std::span { pixels }.subspan(
            std::size_t { row } * metadata.width,
            std::size_t { rows_per_copy } * metadata.width);
        auto destination = native_bgra ? std::as_writable_bytes(output)
                                       : std::span { buffer };
        while (!destination.empty()) {
            const auto page_index = offset / guest_memory_page_size;
            const auto& page = surface.pages[page_index];
            if (page_index != locked_page) {
                if (!page)
                    return std::nullopt;
                page_lock = {};
                page_lock = page->lock_instruction_read();
                page->materialize();
                locked_page = page_index;
            }
            const auto in_page = offset % guest_memory_page_size;
            const auto bytes = std::min<std::size_t>(
                destination.size(), guest_memory_page_size - in_page);
            std::memcpy(
                destination.data(), page->bytes.data() + in_page, bytes);
            destination = destination.subspan(bytes);
            offset += bytes;
        }
        if (!native_bgra) {
            for (std::uint32_t column = 0; column < metadata.width; ++column) {
                const auto* pixel =
                    buffer.data() + std::size_t { column } * pixel_bytes;
                if (!mask) {
                    output[column] =
                        decode_32bit_pixel(metadata.pixel_format, pixel);
                } else {
                    const auto alpha =
                        std::to_integer<std::uint32_t>(pixel[mask - 1U]);
                    const auto luminance =
                        mask == 2 ? std::to_integer<std::uint32_t>(pixel[0])
                                  : 0U;
                    output[column] = (alpha << 24U) | (luminance * 0x010101U);
                }
            }
        }
    }
    return pixels;
}

bool SurfaceStore::write_shared_argb(const SharedPages& surface,
    std::span<const std::uint32_t> pixels, const HostRectangle& area)
{
    return write_shared_argb(surface, pixels, area, {});
}

bool SurfaceStore::write_shared_argb(const SharedPages& surface,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    std::span<std::uint64_t> expected_generations)
{
    return write_shared_argb(surface, pixels, area, expected_generations,
        ArgbSource::FullSurface);
}

bool SurfaceStore::write_shared_argb(const SharedPages& surface,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    std::span<std::uint64_t> expected_generations, ArgbSource source_layout)
{
    SurfaceCpuAccessSet access;
    return pin_shared_argb_access(surface, access) &&
        write_shared_argb_impl(surface, pixels, area, expected_generations, source_layout);
}

bool SurfaceStore::publish_deferred_shared_argb(const SharedPages& surface,
    std::vector<std::uint32_t>&& pixels, const HostRectangle& area,
    const SurfacePublicationGate::Publication& authority,
    std::optional<FramebufferCoverage> coverage)
{
    return publish_deferred_argb_impl(surface, pixels, area, authority, &pixels, coverage);
}

bool SurfaceStore::publish_deferred_shared_argb(const SharedPages& surface,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    const SurfacePublicationGate::Publication& authority)
{
    return publish_deferred_argb_impl(surface, pixels, area, authority, nullptr);
}

bool SurfaceStore::publish_deferred_argb_impl(const SharedPages& surface,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    const SurfacePublicationGate::Publication& authority, std::vector<std::uint32_t>* owned,
    std::optional<FramebufferCoverage> full_coverage)
{
    auto* tracker = shared_page_tracker(surface);
    if (!tracker || !authority.belongs_to(&tracker->publication_gate()) ||
        !surface.lease->matches(surface.mapping.metadata.id, tracker->publication()) ||
        !std::ranges::all_of(surface.pages, [tracker](const auto& page) {
            return page && page->surface_tracker() == tracker;
        }))
        return false;
    const auto prior = tracker->generation();
    if (!write_shared_argb_impl(surface, pixels, area, {}, ArgbSource::Rectangle))
        return false;

    try {
        if (!prior || tracker->generation() != *prior + 1)
            return true;
        const auto& m = surface.mapping.metadata;
        if (area == HostRectangle { 0, 0, m.width, m.height }) {
            if (owned) {
                auto frame = std::make_shared<DisplayFrame>(m.width, m.height, 0, std::move(*owned));
                cache_frame(surface, *prior + 1, frame, frame->pixels, full_coverage);
            }
            return true;
        }
        // Bound the work performed under the global cache lock.
        if (pixels.size() > 16 * 1024 || area.height > 256)
            return true;
        const auto patch = [&](std::span<std::uint32_t> target) {
            const auto start = std::size_t(area.y) * m.width + std::size_t(area.x);
            for (std::size_t y = 0; y < area.height; ++y)
                std::copy_n(pixels.data() + y * area.width, area.width,
                    target.data() + start + y * m.width);
        };
        FramebufferCoverage coverage;
        std::shared_ptr<const DisplayFrame> baseline;
        {
            auto& cache = published_frames();
            const std::lock_guard guard(cache.mutex);
            for (auto& entry : cache.entries) {
                if (!entry.matches(surface, *tracker, *prior))
                    continue;
                coverage = entry.coverage;
                if (coverage.all_opaque == true)
                    coverage.all_opaque = framebuffer_opaque(pixels);
                else
                    coverage.all_opaque.reset();
                const auto top = static_cast<std::uint32_t>(area.y);
                coverage.first_nonzero_row = std::min(coverage.first_nonzero_row, top);
                coverage.last_nonzero_row_exclusive =
                    std::max(coverage.last_nonzero_row_exclusive, top + area.height);
                if (!entry.writable.empty()) {
                    entry.coverage = coverage;
                    patch(entry.writable);
                    ++entry.generation;
                    return true;
                }
                baseline = entry.frame;
                break;
            }
        }
        if (baseline) {
            // Copy exposed pixels outside the lock. Reinsertion rechecks the
            // generation and accounts for the new vector's actual capacity.
            auto copy = std::make_shared<DisplayFrame>(m.width, m.height, 0, baseline->pixels);
            patch(copy->pixels);
            cache_frame(surface, *prior + 1, copy, copy->pixels, coverage);
        }
    } catch (const std::bad_alloc&) {
        // The guest write has committed. Cache maintenance is optional.
    }
    return true;
}

bool SurfaceStore::fill_shared_argb(const SharedPages& surface,
    std::uint32_t argb, const HostRectangle& area)
{
    SurfaceCpuAccessSet access;
    return pin_shared_argb_access(surface, access) &&
        write_shared_argb_impl(surface, {}, area, {}, ArgbSource::Rectangle, argb);
}

bool SurfaceStore::write_shared_argb_impl(const SharedPages& surface,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    std::span<std::uint64_t> expected_generations, ArgbSource source_layout,
    std::optional<std::uint32_t> solid)
{
    const auto& metadata = surface.mapping.metadata;
    const auto compact = source_layout == ArgbSource::Rectangle;
    const auto source_width = compact ? area.width : metadata.width;
    const auto source_height = compact ? area.height : metadata.height;
    if ((!expected_generations.empty() && expected_generations.size() != surface.pages.size()) ||
        !valid_shared_argb(surface) ||
        (!solid && pixels.size() != std::size_t { source_width } * source_height) ||
        area.x < 0 || area.y < 0 || area.width == 0 || area.height == 0 ||
        std::uint64_t { static_cast<std::uint32_t>(area.x) } + area.width >
            metadata.width ||
        std::uint64_t { static_cast<std::uint32_t>(area.y) } + area.height >
            metadata.height ||
        std::ranges::any_of(
            surface.pages, [](const auto& page) { return !page; }))
        return false;

    const auto left = static_cast<std::uint32_t>(area.x);
    const auto top = static_cast<std::uint32_t>(area.y);
    const bool native_bgra = std::endian::native == std::endian::little &&
        metadata.pixel_format == surface_pixel_format_bgra;
    const auto rows_per_copy = (solid || native_bgra) && left == 0 && area.width == metadata.width &&
        std::uint64_t { metadata.width } * 4U == metadata.bytes_per_row
        ? area.height : 1U;
    // Repeat twice so a page boundary can split a pixel at any byte.
    std::array<std::byte, 8> pattern;
    if (solid) {
        encode_32bit_pixel(metadata.pixel_format, *solid, pattern.data());
        std::memcpy(pattern.data() + 4, pattern.data(), 4);
    }
    std::vector<std::byte> buffer(solid || native_bgra ? 0 : std::size_t { area.width } * 4U);
    // Only generation-tracked callers need to account for physical aliases.
    // Check before taking any page lock or committing any part of the write.
    bool aliased = false;
    if (!expected_generations.empty() && surface.pages.size() > 1) {
        std::unordered_set<const GuestPageBacking*> seen;
        seen.reserve(surface.pages.size());
        aliased = std::ranges::any_of(surface.pages, [&](const auto& page) {
            return !seen.insert(page.get()).second;
        });
    }
    auto* tracker = shared_page_tracker(surface);
    if (tracker && !tracker->usable())
        tracker = nullptr;
    const GuestSurfaceWriteTracker::Write surface_write { tracker };
    std::unique_lock<std::shared_mutex> page_lock;
    auto locked_page = surface.pages.size();
    std::optional<GuestSurfaceWriteTracker::Write> alias_write;
    const auto flush_locked_page = [&] {
        if (locked_page == surface.pages.size())
            return;
        const auto& page = surface.pages[locked_page];
        page->invalidate_verified_code();
        // Tracking can be disabled on wrapped pages. Count only our own
        // publication under this lock, preserving any pre-existing mismatch.
        const auto before = expected_generations.empty() ? 0 : page->shared_write_generation();
        page->mark_shared_write();
        if (!expected_generations.empty() && page->shared_write_generation() != before) {
            if (!aliased) {
                ++expected_generations[locked_page];
            } else {
                for (std::size_t i = 0; i < surface.pages.size(); ++i)
                    if (surface.pages[i].get() == page.get())
                        ++expected_generations[i];
            }
        }
        alias_write.reset();
    };
    for (auto y = top; y < top + area.height; y += rows_per_copy) {
        const auto start = compact ? std::size_t { y - top } * area.width
                                   : std::size_t { y } * metadata.width + left;
        const auto row_pixels = std::size_t { rows_per_copy } * area.width;
        const auto source_rows = solid ? pixels : pixels.subspan(start, row_pixels);
        auto source = std::as_bytes(source_rows);
        if (!solid && !native_bgra) {
            for (std::uint32_t x = 0; x < area.width; ++x) {
                encode_32bit_pixel(metadata.pixel_format, source_rows[x],
                    buffer.data() + std::size_t { x } * 4U);
            }
            source = buffer;
        }
        auto offset = std::uint64_t { surface.data_offset } +
                      std::uint64_t { y } * metadata.bytes_per_row +
                      std::uint64_t { left } * 4U;
        for (std::size_t done = 0; done < row_pixels * 4;) {
            const auto page_index = offset / guest_memory_page_size;
            const auto& page = surface.pages[page_index];
            if (page_index != locked_page) {
                // Rows in a cropped or padded surface can reuse the current
                // page. Release it before acquiring a potentially aliased page.
                flush_locked_page();
                page_lock = {};
                page_lock = page->lock_instruction_write();
                page->materialize();
                locked_page = page_index;
                if (!tracker)
                    alias_write.emplace(page->surface_tracker());
            }
            const auto in_page = static_cast<std::uint32_t>(offset % guest_memory_page_size);
            const auto bytes = std::min<std::size_t>(row_pixels * 4 - done, guest_memory_page_size - in_page);
            auto* out = page->bytes.data() + in_page;
            if (solid) {
                const auto* pixel = pattern.data() + (done & 3);
                std::size_t i = 0;
                for (; i + 4 <= bytes; i += 4)
                    std::memcpy(out + i, pixel, 4);
                std::memcpy(out + i, pixel, bytes - i);
            } else {
                std::memcpy(out, source.data() + done, bytes);
            }
            page->invalidate_reservation_identity(in_page, bytes);
            done += bytes;
            offset += bytes;
        }
    }
    flush_locked_page();
    return true;
}

// A local mapping is proof of creation, inheritance or authorized import.
// GPU flush policy is independent of this numeric-ID access check.
static bool can_lookup_surface(const SurfaceStore::Backing& metadata,
    const auto& local,
    SurfaceStore::Lookup lookup = SurfaceStore::Lookup::NumericId)
{
    return !metadata.provenance.non_global || local.contains(metadata.id) ||
           lookup == SurfaceStore::Lookup::ResolvedMachPort;
}

bool SurfaceStore::process_private(std::uint32_t id) const
{
    std::scoped_lock lock { mutex_, registry_->mutex };
    const auto it = registry_->objects.find(id);
    return it != registry_->objects.end() && !it->second.flush_shared &&
           backings_.contains(id);
}

void SurfaceStore::mark_externally_shared(std::uint32_t id)
{
    std::scoped_lock lock { mutex_, registry_->mutex };
    const auto it = registry_->objects.find(id);
    if (it != registry_->objects.end() && backings_.contains(id))
        it->second.flush_shared = true;
}

const SurfaceStore::LocalBacking* SurfaceStore::local_locked(std::uint32_t id) const
{
    auto& slot = recent_[id % recent_.size()];
    if (slot && slot->metadata.id == id)
        return slot;
    const auto it = backings_.find(id);
    if (it == backings_.end())
        return nullptr;
    slot = &it->second;
    return slot;
}

const SurfaceStore::SharedObject* SurfaceStore::lookup_locked(std::uint32_t id,
    Lookup lookup, std::unique_lock<std::mutex>& remote_lock) const
{
    if (const auto* local = local_locked(id))
        return local->publication;
    // An unmapped ID has no local hold. Keep the registry locked until
    // the caller has finished reading this node. As in inherit_state(),
    // the store lock precedes the registry lock.
    remote_lock = std::unique_lock { registry_->mutex };
    const auto found = registry_->objects.find(id);
    if (found == registry_->objects.end() ||
        (found->second.metadata.provenance.non_global && lookup != Lookup::ResolvedMachPort))
        return nullptr;
    return &found->second;
}

std::optional<SurfaceStore::SharedMapping> SurfaceStore::shared_mapping(
    std::uint32_t id, Lookup lookup) const
{
    std::lock_guard lock { mutex_ };
    // The display owner poll also runs before a scanout has been published.
    // A zero producer PID alone cannot distinguish that from a private image.
    if (id == default_scanout_id && !registry_->scanout_present.load(std::memory_order_acquire))
        return std::nullopt;
    std::unique_lock<std::mutex> remote;
    const auto* object = lookup_locked(id, lookup, remote);
    if (!object)
        return std::nullopt;
    return SharedMapping { object->metadata, object->mapping_size };
}

std::shared_ptr<SurfaceTransportLease> SurfaceStore::acquire_transport_lease(
    std::uint32_t id, const HostSurface* expected, Lookup lookup) const
{
    std::lock_guard lock { mutex_ };
    const auto* local = local_locked(id);
    if (local) {
        if (expected && local->publication->host_surface.get() != expected)
            return {};
        if (auto retained = local->transport.lock())
            return retained;
    }
    // The local reference pins the node, but the registry still serializes
    // creating or sharing a transport hold across address spaces.
    const auto& registry = registry_;
    std::lock_guard remote { registry->mutex };
    const auto found = registry->objects.find(id);
    if (found == registry->objects.end() ||
        (!local && !can_lookup_surface(found->second.metadata, backings_, lookup)))
        return {};
    auto& object = found->second;
    if (expected && object.host_surface.get() != expected)
        return {};
    if (auto retained = object.transport.lock()) {
        if (local)
            local->transport = retained;
        return retained;
    }
    if (object.store_references == std::numeric_limits<std::size_t>::max())
        return { };
    // Allocate before publishing the hold so allocation failure cannot
    // leak a reference or run a lease destructor under the registry lock.
    auto lease = std::make_shared<SurfaceTransportLease>(
        registry, id, object.metadata.provenance.publication_sequence);
    ++object.store_references;
    object.transport = lease;
    if (local)
        local->transport = lease;
    return lease;
}

bool SurfaceStore::matches_publication(std::uint32_t id, std::uint64_t sequence) const
{
    std::lock_guard lock { mutex_ };
    const auto* local = local_locked(id);
    return local && local->metadata.provenance.publication_sequence == sequence;
}

std::optional<SurfaceStore::Backing> SurfaceStore::import(
    AddressSpace& memory, std::uint32_t id, std::uint32_t mapping_address)
{
    const auto expected = shared_mapping(id);
    if (!expected)
        return std::nullopt;
    return import(memory, *expected, mapping_address, nullptr);
}

std::optional<SurfaceStore::Backing> SurfaceStore::import(AddressSpace& memory,
    const SharedMapping& expected, std::uint32_t mapping_address,
    std::uint64_t* mapping_lease_token, Lookup lookup)
{
    if (mapping_lease_token)
        *mapping_lease_token = 0;
    const auto id = expected.metadata.id;
    {
        const std::lock_guard lock { mutex_ };
        if (const auto local = backings_.find(id); local != backings_.end()) {
            if (mapping_lease_token)
                return std::nullopt;
            return local->second.metadata;
        }
    }
    // An earlier FIFO command can retire a transport lease before the
    // readback runs. Keep the pins across the later mapping without waiting
    // under either SurfaceStore mutex.
    const auto retained = shared_pages(id, lookup);
    SurfaceCpuAccessSet surface_access;
    if (!retained || retained->mapping.metadata.provenance.publication_sequence !=
            expected.metadata.provenance.publication_sequence ||
        retained->mapping.mapping_size != expected.mapping_size ||
        !pin_shared_argb_access(*retained, surface_access)) {
        return std::nullopt;
    }
    const auto registry = registry_;
    std::scoped_lock lock { mutex_, registry->mutex };
    if (const auto local = backings_.find(id); local != backings_.end()) {
        if (mapping_lease_token)
            return std::nullopt;
        return local->second.metadata;
    }
    const auto found = registry->objects.find(id);
    if (found == registry->objects.end() ||
        !can_lookup_surface(found->second.metadata, backings_, lookup))
        return std::nullopt;
    const auto& object = found->second;
    if (object.metadata.provenance.publication_sequence !=
            expected.metadata.provenance.publication_sequence ||
        object.mapping_size != expected.mapping_size || mapping_address == 0 ||
        mapping_address % AddressSpace::page_size != 0 ||
        !memory.map_page_backings(mapping_address, object.mapping_size,
            MemoryPermission::Read | MemoryPermission::Write, object.pages,
            AddressSpace::PageMappingMode::Shared, mapping_lease_token)) {
        return std::nullopt;
    }
    auto local = object.metadata;
    local.base = mapping_address + object.page_offset;
    backings_.emplace(id, LocalBacking { local, &object });
    ++found->second.store_references;
    return local;
}

bool SurfaceStore::retain(std::uint32_t id)
{
    std::lock_guard lock { mutex_ };
    const auto* local = local_locked(id);
    if (!local || local->references == std::numeric_limits<std::size_t>::max())
        return false;
    ++local->references;
    return true;
}

std::optional<SurfaceStore::Backing> SurfaceStore::retain_backing(std::uint32_t id)
{
    std::lock_guard lock { mutex_ };
    const auto* local = local_locked(id);
    if (!local || local->references == std::numeric_limits<std::size_t>::max())
        return {};
    // A plane-vector allocation can throw. Charge the reference only after it succeeds.
    auto result = local->metadata;
    ++local->references;
    return result;
}

std::optional<SurfaceStore::Provenance> SurfaceStore::provenance(std::uint32_t id) const
{
    std::lock_guard lock { mutex_ };
    const auto* local = local_locked(id);
    return local ? std::optional { local->metadata.provenance } : std::nullopt;
}

void SurfaceStore::release(std::uint32_t id)
{
    {
        std::lock_guard lock { mutex_ };
        const auto* backing = local_locked(id);
        if (!backing || --backing->references)
            return;
        const auto& registry = registry_;
        std::lock_guard remote { registry->mutex };
        recent_[id % recent_.size()] = nullptr;
        backings_.erase(id);
        const auto object = registry->objects.find(id);
        if (object == registry->objects.end())
            return;
        if (object->second.store_references > 1) {
            --object->second.store_references;
        } else {
            if (object->first == SurfaceStore::default_scanout_id) {
                registry->default_scanout_producer_pid_ = 0;
                registry->scanout_present = false;
            }
            registry->objects.erase(object);
        }
    }
}

std::optional<SurfaceStore::Backing> SurfaceStore::find(std::uint32_t id) const
{
    std::lock_guard lock { mutex_ };
    const auto* local = local_locked(id);
    return local ? std::optional { local->metadata } : std::nullopt;
}

std::optional<SurfaceStore::LayerSource> SurfaceStore::layer_source(std::uint32_t id) const
{
    std::lock_guard lock { mutex_ };
    const auto* local = local_locked(id);
    if (!local)
        return std::nullopt;
    const auto& b = local->metadata;
    return LayerSource { b.provenance, b.width, b.height, b.bytes_per_row,
        b.pixel_format, local->publication->host_surface };
}

std::shared_ptr<HostSurface> SurfaceStore::host_surface(std::uint32_t id) const
{
    std::lock_guard lock { mutex_ };
    std::unique_lock<std::mutex> remote;
    const auto* object = lookup_locked(id, Lookup::NumericId, remote);
    return object ? object->host_surface : nullptr;
}

SurfaceStore::TextureSource SurfaceStore::texture_source(std::uint32_t id) const
{
    std::lock_guard lock { mutex_ };
    std::unique_lock<std::mutex> remote;
    const auto* found = lookup_locked(id, Lookup::NumericId, remote);
    if (!found)
        return {};
    const auto& object = *found;
    if (!object.metadata.provenance.client_memory)
        return { object.host_surface };

    // A retained, read-locked client image may have changed in another
    // task. Inspect its physical page stamps without copying the pixels or
    // forcing direct stores through the individual write tracking path.
    // Imports can hold the sync lock while looking up a registry object.
    // Never wait here in the opposite order. A busy image needs revalidation.
    auto& sync = *object.sync_state;
    std::unique_lock sync_lock { sync.mutex, std::try_to_lock };
    if (!sync_lock || sync.shared_page_generations.size() != object.pages.size())
        return { object.host_surface, true };
    for (std::size_t i = 0; i < object.pages.size(); ++i) {
        if (object.pages[i]->shared_write_generation() !=
            sync.shared_page_generations[i])
            return { object.host_surface, true };
    }
    return { object.host_surface };
}

std::shared_ptr<SurfaceStore::SyncState> SurfaceStore::shared_sync_state(
    std::uint32_t id) const
{
    std::lock_guard lock { mutex_ };
    std::unique_lock<std::mutex> remote;
    const auto* object = lookup_locked(id, Lookup::NumericId, remote);
    return object ? object->sync_state : nullptr;
}

void SurfaceStore::set_camera_preview(
    std::uint32_t id, std::optional<CameraPreview> preview) const
{
    if (const auto sync = shared_sync_state(id)) {
        std::lock_guard lock { sync->mutex };
        sync->preview = std::move(preview);
    }
}

std::optional<CameraPreview> SurfaceStore::camera_preview(
    std::uint32_t id) const
{
    if (const auto sync = shared_sync_state(id)) {
        std::lock_guard lock { sync->mutex };
        if (sync->preview && !sync->preview->lease.expired())
            return sync->preview;
    }
    return std::nullopt;
}

std::optional<CameraPreview> SurfaceStore::camera_source_at(
    std::uint32_t luma, unsigned width, unsigned height) const
{
    std::uint32_t surface = 0;
    {
        std::lock_guard lock { mutex_ };
        for (const auto& [id, local] : backings_) {
            const auto& b = local.metadata;
            if (b.width == width && b.height == height && b.valid_nv12() &&
                b.base + b.planes[0].offset == luma) {
                surface = id;
                break;
            }
        }
    }
    return surface ? camera_preview(surface) : std::nullopt;
}

std::shared_ptr<HostSurface> SurfaceStore::video_scanout(
    AddressSpace& memory, std::uint32_t id) const
{
    const auto backing = find(id);
    const auto sync = shared_sync_state(id);
    constexpr std::size_t maximum_pixels = 64U * 1024U * 1024U / 4U;
    if (!backing || !backing->valid_nv12() || !sync ||
        std::uint64_t(backing->width) * backing->height > maximum_pixels)
        return { };

    // The video producer and compositor can map the same IOSurface at
    // different addresses. Sample shared page generations before decoding,
    // so a concurrent producer write remains visible on the following swap.
    std::unique_lock lock { sync->mutex };
    if (!sync->video_surface && !memory.track_write_generation(
            backing->base, backing->allocation_size))
        return { };
    auto changes = memory.shared_write_generation_changes(backing->base,
        backing->allocation_size, sync->shared_page_generations);
    if (!changes)
        return { };
    if (sync->video_surface && changes->ranges.empty())
        return sync->video_surface;

    auto pixels = read_guest_argb(memory, *backing);
    if (!pixels)
        return { };
    if (!sync->video_surface) {
        const auto renderer = shared_gles_renderer();
        const HostSurfaceKey key { 0, backing->provenance.publication_sequence };
        auto owner = std::make_shared<GlesRendererOwner>(renderer, key);
        if (!owner->activate())
            return { };
        sync->video_surface = renderer->create_surface(key,
            { backing->width, backing->height, backing->width * 4,
                surface_pixel_format_bgra, PerfSurfaceKind::CoreSurface });
        if (!sync->video_surface)
            return { };
        sync->video_owner = std::move(owner);
    }
    auto mapping = sync->video_surface->try_map_current_cpu(
        true, PerfCpuMapReason::CoreSurface);
    if (!mapping)
        return { };
    mapping->frame().pixels = std::move(*pixels);
    sync->shared_page_generations = std::move(changes->page_generations);
    return sync->video_surface;
}

std::optional<std::vector<std::uint32_t>> SurfaceStore::read_argb(
    AddressSpace& memory, std::uint32_t id) const
{
    auto result = try_read_argb(memory, id);
    if (result.state == CpuReadResult::State::Completed)
        return std::move(result.pixels);
    if (result.state != CpuReadResult::State::PendingGpu)
        return std::nullopt;
    const auto surface = host_surface(id);
    if (!surface || !shared_gles_renderer()->map_cpu(
                        *surface, true, PerfCpuMapReason::CoreSurface))
        return std::nullopt;
    const auto mapping = surface->map_cpu(false, PerfCpuMapReason::CoreSurface);
    return mapping.frame().pixels;
}

void SurfaceStore::SyncState::compact_snapshot()
{
    if (guest_pixel_snapshot.size() < 4096)
        return;
    const auto pixel = guest_pixel_snapshot.front();
    if (guest_pixel_snapshot.back() != pixel ||
        guest_pixel_snapshot[guest_pixel_snapshot.size() / 2] != pixel ||
        !std::ranges::all_of(guest_pixel_snapshot, [pixel](auto value) { return value == pixel; }))
        return;
    uniform_count = guest_pixel_snapshot.size();
    uniform_pixel = pixel;
    std::vector<std::uint32_t>().swap(guest_pixel_snapshot);
}

std::vector<std::uint32_t>& SurfaceStore::SyncState::snapshot()
{
    if (uniform_count) {
        guest_pixel_snapshot.assign(uniform_count, uniform_pixel);
        uniform_count = 0;
    }
    return guest_pixel_snapshot;
}

SurfaceStore::CpuReadResult SurfaceStore::try_read_argb(
    AddressSpace& memory, std::uint32_t id) const
{
    const auto backing = find(id);
    if (!backing || (!is_packed_color16(backing->pixel_format) &&
                        !surface_is_32bit(backing->pixel_format) &&
                        !surface_is_yuv422(backing->pixel_format) &&
                        !surface_is_nv12(backing->pixel_format)))
        return { };
    if (surface_is_nv12(backing->pixel_format)) {
        auto pixels = read_guest_argb(memory, *backing);
        if (!pixels)
            return { };
        return { CpuReadResult::State::Completed, std::move(*pixels), 0 };
    }
    const auto sync = shared_sync_state(id);
    if (!sync)
        return { };
    std::unique_lock sync_lock { sync->mutex };
    const auto surface = host_surface(id);
    if (const auto writer = surface ? surface->writer() : nullptr;
        writer && !writer->succeeded())
        return { writer->ready() ? CpuReadResult::State::Failed
                                 : CpuReadResult::State::PendingGpu, { }, 0 };
    if (surface && surface->generations().gpu_newer())
        return { CpuReadResult::State::PendingGpu, { }, 0 };
    // Sample before reading. A concurrent write through a shared alias must
    // remain visible to the next texture lookup even if this read missed it.
    auto generations = memory.shared_write_generation_changes(
        backing->base, backing->allocation_size);
    auto pixels = read_guest_argb(memory, *backing);
    if (!pixels)
        return { };
    std::uint64_t gpu_generation = 0;
    if (surface) {
        auto& baseline = sync->snapshot();
        const auto guest_changed =
            baseline.size() != pixels->size() || baseline != *pixels;
        // Reading an unchanged guest allocation must not issue a new CPU-write
        // generation: GPU synchronization would otherwise trigger another
        // scanout read, CPU dirtying and redundant upload indefinitely.
        auto mapping = surface->try_map_current_cpu(
            guest_changed, PerfCpuMapReason::CoreSurface);
        if (!mapping)
            return { CpuReadResult::State::PendingGpu, { }, 0 };
        if (mapping->frame().pixels.size() != pixels->size())
            return { };
        if (!guest_changed) {
            std::copy(mapping->frame().pixels.begin(),
                mapping->frame().pixels.end(), pixels->begin());
        } else if (incremental_imports_ && sync->matching_cpu_generation &&
            mapping->generation() == sync->matching_cpu_generation) {
            std::copy(pixels->begin(), pixels->end(), mapping->frame().pixels.begin());
            baseline = *pixels;
            sync->matching_cpu_generation = mapping->commit_write();
        } else if (baseline.size() == pixels->size()) {
            // A different host reader may already have materialized GPU data.
            // Preserve those pixels unless the guest changed them since its
            // last import; the guest baseline records guest bytes, not the
            // merged host image.
            if (incremental_imports_)
                sync->matching_cpu_generation = 0;
            auto& current = mapping->frame().pixels;
            for (std::size_t index = 0; index < pixels->size(); ++index) {
                const auto guest = (*pixels)[index];
                const auto merged =
                    guest == baseline[index] ? current[index] : guest;
                baseline[index] = guest;
                current[index] = merged;
                (*pixels)[index] = merged;
            }
        } else {
            std::copy(pixels->begin(), pixels->end(),
                mapping->frame().pixels.begin());
            baseline = *pixels;
            if (incremental_imports_)
                sync->matching_cpu_generation = mapping->commit_write();
        }
        // GPU writes are excluded by this mapping's lock until it is released.
        // Committing a CPU write does not advance the GPU generation.
        gpu_generation = mapping->gpu_generation();
    } else {
        sync->snapshot() = *pixels;
        sync->compact_snapshot();
    }
    if (generations)
        sync->shared_page_generations = std::move(generations->page_generations);
    return { CpuReadResult::State::Completed, std::move(*pixels),
        gpu_generation };
}

namespace {

    // MBX puts Y in the even bits and X in the odd bits. A valid square
    // fits in a 32-bit byte allocation, so each coordinate fits in 16 bits.
    constexpr std::uint32_t spread_bits(std::uint32_t value)
    {
        value = (value | (value << 8U)) & 0x00ff00ffU;
        value = (value | (value << 4U)) & 0x0f0f0f0fU;
        value = (value | (value << 2U)) & 0x33333333U;
        return (value | (value << 1U)) & 0x55555555U;
    }

    bool valid_twiddled_region(
        const SurfaceStore::Backing& backing, HostRectangle region)
    {
        const auto size =
            std::uint64_t { backing.bytes_per_row } * backing.height;
        return surface_is_twiddled_1555(backing) &&
               size <= backing.allocation_size &&
               size - 1U <= UINT32_MAX - backing.base && region.x >= 0 &&
               region.y >= 0 && region.width && region.height &&
               region.width <= backing.width &&
               region.height <= backing.height &&
               static_cast<std::uint32_t>(region.x) <=
                   backing.width - region.width &&
               static_cast<std::uint32_t>(region.y) <=
                   backing.height - region.height;
    }

} // namespace

std::optional<std::vector<std::uint32_t>> read_twiddled_1555(
    AddressSpace& memory, const SurfaceStore::Backing& backing,
    HostRectangle region)
{
    if (!valid_twiddled_region(backing, region))
        return std::nullopt;
    // Full uploads are contiguous in guest memory. For a clipped CPU draw
    // only touch the requested texels, including at page boundaries.
    std::optional<std::vector<std::byte>> source;
    if (region.width == backing.width && region.height == backing.height) {
        source = memory.read_bytes(
            backing.base, backing.bytes_per_row * backing.height);
        if (!source)
            return std::nullopt;
    }
    std::vector<std::uint32_t> pixels(
        std::size_t { region.width } * region.height);
    for (std::uint32_t y = 0; y < region.height; ++y) {
        const auto row = spread_bits(static_cast<std::uint32_t>(region.y) + y);
        for (std::uint32_t x = 0; x < region.width; ++x) {
            const auto column =
                spread_bits(static_cast<std::uint32_t>(region.x) + x);
            const auto offset = (row | (column << 1U)) * 2U;
            std::uint16_t packed;
            if (source) {
                packed = static_cast<std::uint16_t>(
                    std::to_integer<unsigned>((*source)[offset]) |
                    (std::to_integer<unsigned>((*source)[offset + 1U]) << 8U));
            } else {
                const auto value = memory.read16(backing.base + offset);
                if (!value)
                    return std::nullopt;
                packed = *value;
            }
            pixels[y * region.width + x] =
                surface_decode_packed_555(backing.pixel_format, packed);
        }
    }
    return pixels;
}

bool write_twiddled_1555(AddressSpace& memory,
    const SurfaceStore::Backing& backing, HostRectangle region,
    std::span<const std::uint32_t> pixels, std::size_t stride)
{
    if (!valid_twiddled_region(backing, region) || stride < region.width ||
        pixels.size() < region.width ||
        region.height - 1U > (pixels.size() - region.width) / stride)
        return false;
    // A clipped GPU writeback must leave unrelated guest stores untouched.
    // Only a complete replacement can be copied as one contiguous allocation.
    std::vector<std::byte> encoded;
    if (region.width == backing.width && region.height == backing.height)
        encoded.resize(backing.bytes_per_row * backing.height);
    for (std::uint32_t y = 0; y < region.height; ++y) {
        const auto row = spread_bits(static_cast<std::uint32_t>(region.y) + y);
        for (std::uint32_t x = 0; x < region.width; ++x) {
            const auto column =
                spread_bits(static_cast<std::uint32_t>(region.x) + x);
            const auto offset = (row | (column << 1U)) * 2U;
            const auto packed = surface_encode_packed_555(
                backing.pixel_format, pixels[y * stride + x]);
            if (encoded.empty()) {
                if (!memory.write16(backing.base + offset, packed))
                    return false;
            } else {
                encoded[offset] = static_cast<std::byte>(packed & 0xffU);
                encoded[offset + 1U] = static_cast<std::byte>(packed >> 8U);
            }
        }
    }
    return encoded.empty() || memory.copy_in(backing.base, encoded);
}

std::optional<std::vector<std::uint32_t>> SurfaceStore::read_guest_argb(
    AddressSpace& memory, const Backing& backing) const
{
    if (surface_is_twiddled_1555(backing))
        return read_twiddled_1555(
            memory, backing, { 0, 0, backing.width, backing.height });
    if (surface_is_nv12(backing.pixel_format)) {
        if (!backing.valid_nv12())
            return std::nullopt;
        const auto& luma = backing.planes[0];
        const auto& chroma = backing.planes[1];
        // Read only the visible rows. A still image may have large auxiliary
        // areas in the same allocation and the ARGB output is already 4 B/px.
        std::vector<std::byte> row(backing.width), uv(backing.width);
        std::vector<std::uint32_t> result(
            std::size_t(backing.width) * backing.height);
        for (std::uint32_t y = 0; y < backing.height; ++y) {
            if (!memory.copy_out(
                    backing.base + luma.offset + y * luma.bytes_per_row, row) ||
                ((y & 1U) == 0 &&
                    !memory.copy_out(backing.base + chroma.offset +
                                         y / 2 * chroma.bytes_per_row,
                        uv)))
                return std::nullopt;
            decode_nv12_row(row.data(), uv.data(),
                std::span { result }.subspan(
                    std::size_t(y) * backing.width, backing.width),
                backing.pixel_format == surface_pixel_format_420f);
        }
        return result;
    }
    const auto yuv = surface_is_yuv422(backing.pixel_format);
    const auto packed_color = is_packed_color16(backing.pixel_format);
    if (!surface_is_32bit(backing.pixel_format) && !packed_color && !yuv)
        return std::nullopt;
    if (yuv && (backing.width & 1U) != 0U)
        return std::nullopt;
    const auto pixel_size = surface_bytes_per_pixel(backing.pixel_format);
    const auto row_bytes =
        static_cast<std::uint64_t>(backing.width) * pixel_size;
    if (row_bytes > backing.bytes_per_row)
        return std::nullopt;
    const auto required =
        backing.height == 0 ? 0
                            : static_cast<std::uint64_t>(backing.height - 1U) *
                                      backing.bytes_per_row +
                                  row_bytes;
    if (required > backing.allocation_size ||
        required > std::numeric_limits<std::size_t>::max()) {
        return std::nullopt;
    }
    const auto source =
        memory.read_bytes(backing.base, static_cast<std::size_t>(required));
    if (!source)
        return std::nullopt;
    std::vector<std::uint32_t> pixels(
        static_cast<std::size_t>(backing.width) * backing.height);
    for (std::uint32_t y = 0; y < backing.height; ++y) {
        if (surface_is_yuv422(backing.pixel_format)) {
            const auto row_offset =
                static_cast<std::size_t>(y) * backing.bytes_per_row;
            auto destination = std::span { pixels }.subspan(
                static_cast<std::size_t>(y) * backing.width, backing.width);
            decode_yuv_row(
                source->data() + row_offset, destination, backing.pixel_format);
            continue;
        }
        if (packed_color) {
            for (std::uint32_t x = 0; x < backing.width; ++x) {
                const auto offset =
                    static_cast<std::size_t>(y) * backing.bytes_per_row +
                    static_cast<std::size_t>(x) * pixel_size;
                const auto packed = static_cast<std::uint16_t>(
                    std::to_integer<std::uint16_t>((*source)[offset]) |
                    static_cast<std::uint16_t>(
                        std::to_integer<std::uint16_t>((*source)[offset + 1U])
                        << 8U));
                pixels[static_cast<std::size_t>(y) * backing.width + x] =
                    decode_color16(backing.pixel_format, packed);
            }
            continue;
        }
        if (backing.pixel_format == surface_pixel_format_bgra) {
            if constexpr (std::endian::native == std::endian::little) {
                std::memcpy(
                    pixels.data() + static_cast<std::size_t>(y) * backing.width,
                    source->data() +
                        static_cast<std::size_t>(y) * backing.bytes_per_row,
                    static_cast<std::size_t>(row_bytes));
                continue;
            }
        }
        for (std::uint32_t x = 0; x < backing.width; ++x) {
            const auto offset = static_cast<std::size_t>(
                static_cast<std::uint64_t>(y) * backing.bytes_per_row +
                static_cast<std::uint64_t>(x) * pixel_size);
            pixels[static_cast<std::size_t>(y) * backing.width + x] =
                decode_32bit_pixel(
                    backing.pixel_format, source->data() + offset);
        }
    }
    return pixels;
}

std::optional<std::vector<std::uint32_t>> SurfaceStore::read_guest_argb_region(
    AddressSpace& memory, const Backing& backing, HostRectangle rectangle) const
{
    if (surface_is_twiddled_1555(backing))
        return read_twiddled_1555(memory, backing, rectangle);
    const auto packed_color = is_packed_color16(backing.pixel_format);
    if (!surface_is_32bit(backing.pixel_format) && !packed_color)
        return std::nullopt;
    const auto pixel_size = surface_bytes_per_pixel(backing.pixel_format);
    if (rectangle.x < 0 || rectangle.y < 0 || rectangle.width == 0 ||
        rectangle.height == 0 || rectangle.width > backing.width ||
        rectangle.height > backing.height ||
        static_cast<std::uint32_t>(rectangle.x) >
            backing.width - rectangle.width ||
        static_cast<std::uint32_t>(rectangle.y) >
            backing.height - rectangle.height) {
        return std::nullopt;
    }
    const auto row_bytes =
        static_cast<std::uint64_t>(rectangle.width) * pixel_size;
    const auto visible_row_bytes =
        static_cast<std::uint64_t>(backing.width) * pixel_size;
    if (visible_row_bytes > backing.bytes_per_row ||
        row_bytes > std::numeric_limits<std::size_t>::max()) {
        return std::nullopt;
    }
    std::vector<std::uint32_t> pixels(
        static_cast<std::size_t>(rectangle.width) * rectangle.height);
    if constexpr (std::endian::native == std::endian::little) {
        // A packed BGRA strip has the host pixel layout. Read it as a
        // single checked range, retaining per-row bounds for padded views.
        if (backing.pixel_format == surface_pixel_format_bgra &&
            row_bytes == backing.bytes_per_row) {
            const auto offset = static_cast<std::uint64_t>(rectangle.y) * row_bytes;
            const auto end = offset + row_bytes * rectangle.height;
            if (end > backing.allocation_size ||
                end > std::numeric_limits<std::uint32_t>::max() - backing.base ||
                !memory.copy_out(backing.base + static_cast<std::uint32_t>(offset),
                    std::as_writable_bytes(std::span { pixels }))) {
                return std::nullopt;
            }
            return pixels;
        }
    }
    for (std::uint32_t row = 0; row < rectangle.height; ++row) {
        const auto source_y = static_cast<std::uint32_t>(rectangle.y) + row;
        const auto offset =
            static_cast<std::uint64_t>(source_y) * backing.bytes_per_row +
            static_cast<std::uint64_t>(
                static_cast<std::uint32_t>(rectangle.x)) *
                pixel_size;
        if (offset > backing.allocation_size ||
            row_bytes > backing.allocation_size - offset ||
            offset + row_bytes > std::numeric_limits<std::uint32_t>::max() ||
            backing.base > std::numeric_limits<std::uint32_t>::max() -
                               (offset + row_bytes)) {
            return std::nullopt;
        }
        if constexpr (std::endian::native == std::endian::little) {
            if (backing.pixel_format == surface_pixel_format_bgra) {
                auto destination = std::span { pixels }.subspan(
                    static_cast<std::size_t>(row) * rectangle.width,
                    rectangle.width);
                if (!memory.copy_out(
                        backing.base + static_cast<std::uint32_t>(offset),
                        std::as_writable_bytes(destination))) {
                    return std::nullopt;
                }
                continue;
            }
        }
        const auto bytes =
            memory.read_bytes(backing.base + static_cast<std::uint32_t>(offset),
                static_cast<std::size_t>(row_bytes));
        if (!bytes)
            return std::nullopt;
        if (packed_color) {
            for (std::uint32_t x = 0; x < rectangle.width; ++x) {
                const auto byte = static_cast<std::size_t>(x) * pixel_size;
                const auto packed = static_cast<std::uint16_t>(
                    std::to_integer<std::uint16_t>((*bytes)[byte]) |
                    static_cast<std::uint16_t>(
                        std::to_integer<std::uint16_t>((*bytes)[byte + 1U])
                        << 8U));
                pixels[static_cast<std::size_t>(row) * rectangle.width + x] =
                    decode_color16(backing.pixel_format, packed);
            }
            continue;
        }
        for (std::uint32_t x = 0; x < rectangle.width; ++x) {
            const auto byte = static_cast<std::size_t>(x) * pixel_size;
            pixels[static_cast<std::size_t>(row) * rectangle.width + x] =
                decode_32bit_pixel(backing.pixel_format, bytes->data() + byte);
        }
    }
    return pixels;
}

std::optional<bool> SurfaceStore::cpu_sync_required(
    std::uint32_t id, CpuSynchronizationOptions options) const
{
    std::shared_ptr<HostSurface> surface;
    std::shared_ptr<SyncState> sync_state;
    {
        // Pin both halves of the same authorized publication. Do not copy
        // plane metadata or hold either store lock while waiting on sync.
        std::lock_guard lock { mutex_ };
        const auto* local = local_locked(id);
        if (!local)
            return std::nullopt;
        const auto format = local->metadata.pixel_format;
        if ((!surface_is_32bit(format) && !is_packed_color16(format)) ||
            (options.avoid_sync && !options.read_only))
            return false;
        surface = local->publication->host_surface;
        sync_state = local->publication->sync_state;
    }
    if (!surface)
        return false;
    if (const auto writer = surface->writer(); writer && !writer->succeeded())
        return writer->ready() ? std::nullopt : std::optional { true };
    if (!sync_state)
        return std::nullopt;
    // No GPU generation can be newer than the guest until the first
    // GPU write. The pending/failed writer check must precede this test.
    if (!surface->gpu_generation())
        return false;
    std::lock_guard lock { sync_state->mutex };
    // A host CPU cache can be populated by another reader without copying
    // pixels to the shared guest allocation. Track guest publication
    // separately.
    return surface->gpu_generation() > sync_state->guest_gpu_generation;
}

bool SurfaceStore::synchronize_for_cpu(AddressSpace& memory, std::uint32_t id,
    CpuSynchronizationOptions options) const
{
    const auto required = cpu_sync_required(id, options);
    if (!required || !*required)
        return required.has_value();
    const auto backing = find(id);
    if (!backing)
        return false;
    SurfaceCpuReadback readback;
    readback.renderer = shared_gles_renderer();
    readback.surface = host_surface(id);
    // Legacy callers remain synchronous; async HLE callers capture on their
    // worker and invoke only complete_cpu_readback at the serial core boundary.
    return readback.capture() &&
           complete_cpu_readback(memory, *backing, readback);
}

bool SurfaceStore::complete_cpu_readback(AddressSpace& memory,
    const Backing& expected, const SurfaceCpuReadback& readback) const
{
    const auto backing = find(expected.id);
    const auto surface = host_surface(expected.id);
    if (!backing || !surface || surface != readback.surface ||
        backing->provenance.publication_sequence !=
            expected.provenance.publication_sequence ||
        backing->base != expected.base ||
        backing->allocation_size != expected.allocation_size ||
        backing->width != expected.width ||
        backing->height != expected.height ||
        backing->pixel_format != expected.pixel_format ||
        backing->bytes_per_row != expected.bytes_per_row)
        return false;
    const auto& captured = readback.snapshot;
    const auto pixel_count =
        static_cast<std::size_t>(backing->width) * backing->height;
    if (captured.frame.width != backing->width ||
        captured.frame.height != backing->height ||
        captured.frame.pixels.size() != pixel_count)
        return false;
    const auto sync_state = shared_sync_state(expected.id);
    if (!sync_state)
        return false;
    std::unique_lock sync_lock { sync_state->mutex };
    if (sync_state->guest_gpu_generation >= captured.gpu_generation)
        return true;
    auto& baseline = sync_state->snapshot();
    if (baseline.size() != pixel_count)
        return false;
    auto pixels = read_guest_argb(memory, *backing);
    if (!pixels || pixels->size() != pixel_count)
        return false;
    const auto cpu_changed = *pixels != baseline;
    auto damage = readback.damage;
    // Native dirty may already have been acknowledged by a host-only reader.
    // A CPU baseline newer than the last guest publication needs a full copy.
    if (!damage || captured.cpu_generation > sync_state->guest_gpu_generation)
        damage = HostRectangle { 0, 0, backing->width, backing->height };
    if (damage->x < 0 || damage->y < 0 || damage->width > backing->width ||
        damage->height > backing->height ||
        static_cast<std::uint32_t>(damage->x) >
            backing->width - damage->width ||
        static_cast<std::uint32_t>(damage->y) >
            backing->height - damage->height)
        return false;
    for (std::uint32_t row = 0; row < damage->height; ++row) {
        const auto begin =
            (static_cast<std::size_t>(damage->y) + row) * backing->width +
            static_cast<std::uint32_t>(damage->x);
        for (std::size_t index = begin; index < begin + damage->width;
            ++index) {
            if ((*pixels)[index] == baseline[index])
                (*pixels)[index] = captured.frame.pixels[index];
        }
    }
    if (!write_argb_region_to_guest(memory, *backing, *damage, *pixels))
        return false;
    // Advance the baseline only for GPU-owned pixels. Keep original values at
    // CPU-written pixels so a later Unlock still imports those writes. Do not
    // clear page write tracking while any such CPU difference remains.
    for (std::uint32_t row = 0; row < damage->height; ++row) {
        const auto begin =
            (static_cast<std::size_t>(damage->y) + row) * backing->width +
            static_cast<std::uint32_t>(damage->x);
        for (std::size_t index = begin; index < begin + damage->width;
            ++index) {
            if ((*pixels)[index] != captured.frame.pixels[index])
                continue;
            baseline[index] =
                is_packed_color16(backing->pixel_format)
                    ? decode_color16(backing->pixel_format,
                          encode_color16(
                              backing->pixel_format, (*pixels)[index]))
                    : (*pixels)[index];
        }
    }
    if (!cpu_changed) {
        const auto generation = memory.shared_write_generation_changes(
            backing->base, backing->allocation_size);
        if (generation)
            sync_state->shared_page_generations = generation->page_generations;
    }
    sync_state->compact_snapshot();
    sync_state->guest_gpu_generation = captured.gpu_generation;
    if (incremental_imports_)
        sync_state->matching_cpu_generation = 0;
    // Never replace newer host CPU/GPU contents; a failed cache commit leaves
    // native damage intact for the next reader. Guest pixels still describe
    // this call's captured boundary.
    if (surface->commit_cpu_readback(captured))
        readback.renderer->acknowledge_readback(surface->key(), readback.stamp);
    return true;
}

bool SurfaceStore::synchronize_from_guest(
    AddressSpace& memory, std::uint32_t id) const
{
    const auto result = try_synchronize_from_guest(memory, id);
    if (result != CpuImportResult::PendingGpu)
        return result == CpuImportResult::Completed;
    // Legacy host consumers retain their explicit blocking path. Migrated
    // core HLE callers use only try_synchronize_from_guest and an owned job.
    const auto surface = host_surface(id);
    return surface && shared_gles_renderer()->map_cpu(
                          *surface, true, PerfCpuMapReason::CoreSurface) &&
           try_synchronize_from_guest(memory, id) == CpuImportResult::Completed;
}

SurfaceStore::CpuImportResult SurfaceStore::try_synchronize_from_guest(
    AddressSpace& memory, std::uint32_t id) const
{
    std::optional<Backing> backing;
    std::shared_ptr<HostSurface> surface;
    std::shared_ptr<SyncState> sync_state;
    {
        std::lock_guard lock { mutex_ };
        const auto* local = local_locked(id);
        if (!local)
            return CpuImportResult::Failed;
        backing = local->metadata;
        surface = local->publication->host_surface;
        sync_state = local->publication->sync_state;
    }
    if (!backing || (!surface_is_32bit(backing->pixel_format) &&
                        !is_packed_color16(backing->pixel_format)))
        return backing ? CpuImportResult::Completed : CpuImportResult::Failed;
    if (surface) {
        const auto reader = surface->reader();
        if (reader && !reader->ready())
            return CpuImportResult::PendingGpu;
        const auto writer = surface->writer();
        if (writer && !writer->succeeded())
            return writer->ready() ? CpuImportResult::Failed
                                   : CpuImportResult::PendingGpu;
    }
    if (!sync_state)
        return CpuImportResult::Failed;
    std::unique_lock sync_lock { sync_state->mutex };
    // CoreSurface/IOSurface consumers call this at the firmware's CPU-to-GPU
    // synchronization boundary. Publish the completed Guest writes once per
    // page here so untracked shared pixels can retain direct JIT stores.
    if (!memory.publish_write_generation(
            backing->base, backing->allocation_size)) {
        return CpuImportResult::Failed;
    }
    auto shared_changes =
        memory.shared_write_generation_changes(backing->base,
            backing->allocation_size, sync_state->shared_page_generations);
    if (!shared_changes)
        return CpuImportResult::Failed;
    auto& written_ranges = shared_changes->ranges;
    normalize_written_ranges(written_ranges);
    if (written_ranges.empty()) {
        sync_state->shared_page_generations = std::move(shared_changes->page_generations);
        return CpuImportResult::Completed;
    }

    const auto pixel_size = surface_bytes_per_pixel(backing->pixel_format);
    const auto visible_row_bytes =
        static_cast<std::uint64_t>(backing->width) * pixel_size;
    if (backing->bytes_per_row == 0 ||
        visible_row_bytes > backing->bytes_per_row) {
        return CpuImportResult::Failed;
    }
    if constexpr (std::endian::native == std::endian::little) {
        // A firmware publish can cover an unchanged surface. Compare its
        // actual packed pixels against the last guest image in place. The
        // GPU may have newer contents which must remain untouched.
        const auto snapshot = std::as_bytes(std::span { sync_state->snapshot() });
        // Raw JIT publication marks every page, even on an unchanged unlock.
        // Keep the packed no-op shortcut for guest-owned frames so these
        // unlocks do not cause full uploads or advance the CPU generation.
        if ((!incremental_imports_ || sync_state->matching_cpu_generation) &&
            backing->pixel_format == surface_pixel_format_bgra &&
            backing->bytes_per_row == visible_row_bytes &&
            visible_row_bytes * backing->height == snapshot.size() &&
            written_ranges.size() == 1 && written_ranges.front().address == backing->base &&
            written_ranges.front().size >= snapshot.size() &&
            snapshot.size() <= std::numeric_limits<std::uint32_t>::max() - backing->base &&
            memory.matches_resident_bytes(backing->base, snapshot)) {
            sync_state->shared_page_generations = std::move(shared_changes->page_generations);
            return CpuImportResult::Completed;
        }
    }
    std::vector<HostRectangle> rectangles;
    for (const auto& range : written_ranges) {
        if (surface_is_twiddled_1555(*backing)) {
            // Physical byte runs cross logical rows. Compare the whole
            // image once, then merge only changed pixels as usual.
            rectangles.push_back({ 0, 0, backing->width, backing->height });
            break;
        }
        const auto range_begin =
            static_cast<std::uint64_t>(range.address) - backing->base;
        const auto range_end = range_begin + range.size;
        const auto first_row = range_begin / backing->bytes_per_row;
        const auto end_row =
            (range_end + backing->bytes_per_row - 1U) / backing->bytes_per_row;
        for (auto row = first_row; row < end_row && row < backing->height;
            ++row) {
            const auto row_begin = row * backing->bytes_per_row;
            const auto visible_end = row_begin + visible_row_bytes;
            const auto dirty_begin = std::max(range_begin, row_begin);
            const auto dirty_end = std::min(range_end, visible_end);
            if (dirty_end <= dirty_begin)
                continue;
            const auto x = (dirty_begin - row_begin) / pixel_size;
            const auto x_end =
                (dirty_end - row_begin + pixel_size - 1U) / pixel_size;
            if (x_end <= x || x >= backing->width)
                continue;
            const auto rectangle = HostRectangle { static_cast<std::int32_t>(x),
                static_cast<std::int32_t>(row),
                static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(x_end, backing->width) - x),
                1 };
            if (!rectangles.empty() && rectangles.back().x == rectangle.x &&
                rectangles.back().width == rectangle.width &&
                static_cast<std::uint32_t>(rectangles.back().y) +
                        rectangles.back().height ==
                    static_cast<std::uint32_t>(rectangle.y)) {
                ++rectangles.back().height;
            } else {
                rectangles.push_back(rectangle);
            }
        }
    }
    struct GuestRegion {
        HostRectangle rectangle;
        std::vector<std::uint32_t> pixels;
    };
    std::vector<GuestRegion> guest_regions;
    guest_regions.reserve(rectangles.size());
    for (const auto rectangle : rectangles) {
        auto pixels = read_guest_argb_region(memory, *backing, rectangle);
        if (!pixels)
            return CpuImportResult::Failed;
        guest_regions.push_back(GuestRegion { rectangle, std::move(*pixels) });
    }

    struct ChangedRun {
        HostRectangle rectangle;
        std::span<const std::uint32_t> pixels;
    };
    std::vector<ChangedRun> changed_runs;
    const auto expected_pixels =
        static_cast<std::size_t>(backing->width) * backing->height;
    if (sync_state->snapshot().size() != expected_pixels) {
        const auto pixels = read_guest_argb(memory, *backing);
        if (!pixels)
            return CpuImportResult::Failed;
        if (surface) {
            auto mapping = surface->try_map_current_cpu(
                true, PerfCpuMapReason::CoreSurface);
            if (!mapping)
                return CpuImportResult::PendingGpu;
            std::copy(pixels->begin(), pixels->end(),
                mapping->frame().pixels.begin());
            if (incremental_imports_)
                sync_state->matching_cpu_generation = mapping->commit_write();
        }
        sync_state->guest_pixel_snapshot = *pixels;
        sync_state->compact_snapshot();
        sync_state->shared_page_generations = std::move(shared_changes->page_generations);
        return CpuImportResult::Completed;
    }
    if (incremental_imports_) {
        if (!surface)
            return CpuImportResult::Failed;
        auto mapping = surface->try_map_current_cpu(true, PerfCpuMapReason::CoreSurface);
        // Matching generations alone do not imply ownership: a host-only
        // readback also equalizes CPU/GPU generations. Require the exact
        // generation of a known guest image under the surface lock. Uploads
        // leave that generation intact, software draws and readbacks do not.
        const bool direct = mapping && sync_state->matching_cpu_generation != 0 &&
            mapping->generation() == sync_state->matching_cpu_generation;
        auto& baseline = sync_state->guest_pixel_snapshot;
        auto left = backing->width, top = backing->height;
        std::uint32_t right = 0, bottom = 0;
        for (const auto& region : guest_regions) {
            const auto x = static_cast<std::uint32_t>(region.rectangle.x);
            const auto width = region.rectangle.width;
            for (std::uint32_t row = 0; row < region.rectangle.height; ++row) {
                const auto y = static_cast<std::uint32_t>(region.rectangle.y) + row;
                const auto offset = static_cast<std::size_t>(y) * backing->width + x;
                const auto* source = region.pixels.data() + static_cast<std::size_t>(row) * width;
                auto* previous = baseline.data() + offset;
                if (direct) {
                    if (std::memcmp(source, previous, width * sizeof(*source)) == 0)
                        continue;
                    std::copy_n(source, width, mapping->frame().pixels.data() + offset);
                    std::copy_n(source, width, previous);
                    left = std::min(left, x);
                    right = std::max(right, x + width);
                } else {
                    // Apply differences in place, with no run list even for a
                    // checkerboard. A pending GPU map can acknowledge unchanged
                    // bytes, but must leave both baselines intact on a retry.
                    std::uint32_t first = width, end = 0;
                    for (std::uint32_t i = 0; i < width; ++i) {
                        if (source[i] == previous[i])
                            continue;
                        if (!mapping)
                            return CpuImportResult::PendingGpu;
                        previous[i] = mapping->frame().pixels[offset + i] = source[i];
                        first = std::min(first, i);
                        end = i + 1;
                    }
                    if (!end)
                        continue;
                    left = std::min(left, x + first);
                    right = std::max(right, x + end);
                }
                top = std::min(top, y);
                bottom = std::max(bottom, y + 1);
            }
        }
        if (right > left) {
            mapping->set_damage({ static_cast<std::int32_t>(left),
                static_cast<std::int32_t>(top), right - left, bottom - top });
            const auto generation = mapping->commit_write();
            sync_state->matching_cpu_generation = direct ? generation : 0;
        } else if (mapping) {
            mapping->cancel_unmodified_write();
        }
        sync_state->shared_page_generations = std::move(shared_changes->page_generations);
        return CpuImportResult::Completed;
    }
    for (const auto& region : guest_regions) {
        for (std::uint32_t row = 0; row < region.rectangle.height; ++row) {
            const auto source_row =
                static_cast<std::size_t>(row) * region.rectangle.width;
            const auto snapshot_row =
                (static_cast<std::size_t>(
                     static_cast<std::uint32_t>(region.rectangle.y) + row) *
                    backing->width) +
                static_cast<std::uint32_t>(region.rectangle.x);
            // Publication includes unchanged rows. Only changed rows need
            // exact pixel runs to preserve unrelated GPU-owned pixels.
            if (std::memcmp(region.pixels.data() + source_row,
                    sync_state->guest_pixel_snapshot.data() + snapshot_row,
                    region.rectangle.width * sizeof(std::uint32_t)) == 0) {
                continue;
            }
            std::uint32_t x = 0;
            while (x < region.rectangle.width) {
                while (x < region.rectangle.width &&
                       region.pixels[source_row + x] ==
                           sync_state->guest_pixel_snapshot[snapshot_row + x]) {
                    ++x;
                }
                const auto begin = x;
                while (x < region.rectangle.width &&
                       region.pixels[source_row + x] !=
                           sync_state->guest_pixel_snapshot[snapshot_row + x]) {
                    ++x;
                }
                if (x == begin)
                    continue;
                ChangedRun run;
                run.rectangle = HostRectangle {
                    region.rectangle.x + static_cast<std::int32_t>(begin),
                    region.rectangle.y + static_cast<std::int32_t>(row),
                    x - begin, 1
                };
                // Regions remain alive and unchanged through both copies.
                run.pixels = std::span { region.pixels }.subspan(
                    source_row + begin, x - begin);
                changed_runs.push_back(std::move(run));
            }
        }
    }

    if (!changed_runs.empty()) {
        if (!surface)
            return CpuImportResult::Failed;
        auto mapping = surface->try_map_current_cpu(
            true, PerfCpuMapReason::CoreSurface);
        if (!mapping)
            return CpuImportResult::PendingGpu;
        std::optional<HostRectangle> damage;
        for (const auto& run : changed_runs) {
            const auto destination =
                static_cast<std::size_t>(
                    static_cast<std::uint32_t>(run.rectangle.y)) *
                    backing->width +
                static_cast<std::uint32_t>(run.rectangle.x);
            std::copy(run.pixels.begin(), run.pixels.end(),
                mapping->frame().pixels.begin() +
                    static_cast<std::ptrdiff_t>(destination));
            if (!damage) {
                damage = run.rectangle;
                continue;
            }
            const auto left = std::min(damage->x, run.rectangle.x);
            const auto top = std::min(damage->y, run.rectangle.y);
            const auto right =
                std::max(static_cast<std::int64_t>(damage->x) + damage->width,
                    static_cast<std::int64_t>(run.rectangle.x) +
                        run.rectangle.width);
            const auto bottom =
                std::max(static_cast<std::int64_t>(damage->y) + damage->height,
                    static_cast<std::int64_t>(run.rectangle.y) +
                        run.rectangle.height);
            damage = HostRectangle { left, top,
                static_cast<std::uint32_t>(right - left),
                static_cast<std::uint32_t>(bottom - top) };
        }
        if (damage)
            mapping->set_damage(*damage);
    }
    for (const auto& run : changed_runs) {
        const auto destination =
            static_cast<std::size_t>(
                static_cast<std::uint32_t>(run.rectangle.y)) *
                backing->width +
            static_cast<std::uint32_t>(run.rectangle.x);
        std::copy(run.pixels.begin(), run.pixels.end(),
            sync_state->guest_pixel_snapshot.begin() +
                static_cast<std::ptrdiff_t>(destination));
    }
    sync_state->shared_page_generations = std::move(shared_changes->page_generations);
    return CpuImportResult::Completed;
}

namespace {
    template <class Sample>
    bool pack_yuv422(AddressSpace& memory, const SurfaceStore::Backing* backing,
        std::vector<std::uint32_t>& pixels, Sample sample,
        std::span<const std::uint32_t> argb = {})
    {
        const auto row_bytes = std::uint64_t(backing->width) * 2U;
        if ((backing->width & 1U) != 0U || row_bytes > backing->bytes_per_row ||
            (backing->height &&
                std::uint64_t(backing->height - 1U) * backing->bytes_per_row +
                        row_bytes >
                    backing->allocation_size)) {
            return false;
        }
        thread_local std::vector<std::byte> row;
        row.resize(static_cast<std::size_t>(backing->width) * 2U);
        for (std::uint32_t y = 0; y < backing->height; ++y) {
            const auto base = static_cast<std::size_t>(y) * backing->width;
            if (!argb.empty()) {
                encode_yuv_row(argb.subspan(base, backing->width), row,
                    backing->pixel_format);
                decode_yuv_row(row.data(),
                    std::span { pixels }.subspan(base, backing->width),
                    backing->pixel_format);
            } else {
                for (std::uint32_t x = 0; x < backing->width; x += 2U) {
                    const auto first = sample(x, y);
                    const auto second = sample(x + 1U, y);
                    const auto u = static_cast<std::uint8_t>(
                        (static_cast<std::uint32_t>(first.u) + second.u + 1U) / 2U);
                    const auto v = static_cast<std::uint8_t>(
                        (static_cast<std::uint32_t>(first.v) + second.v + 1U) / 2U);
                    // Mirror exactly what guest readback and JPEG see after chroma
                    // sharing.
                    const bool full_range =
                        backing->pixel_format == surface_pixel_format_yuvf;
                    pixels[base + x] = decode_yuv(first.y, u, v, full_range);
                    pixels[base + x + 1] =
                        decode_yuv(second.y, u, v, full_range);
                    const auto offset = static_cast<std::size_t>(x) * 2U;
                    if (backing->pixel_format == surface_pixel_format_2vuy) {
                        row[offset] = static_cast<std::byte>(u);
                        row[offset + 1U] = static_cast<std::byte>(first.y);
                        row[offset + 2U] = static_cast<std::byte>(v);
                        row[offset + 3U] = static_cast<std::byte>(second.y);
                    } else {
                        row[offset] = static_cast<std::byte>(first.y);
                        row[offset + 1U] = static_cast<std::byte>(u);
                        row[offset + 2U] = static_cast<std::byte>(second.y);
                        row[offset + 3U] = static_cast<std::byte>(v);
                    }
                }
            }
            const auto destination = backing->base + y * backing->bytes_per_row;
            if (!memory.copy_in(destination, row))
                return false;
        }
        return true;
    }

    // Scratch storage is private to the servicing thread. No surface retains
    // it.
    thread_local std::vector<std::uint32_t> packed_pixels;

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
    uint8x16_t expand_chroma(uint8x16_t data)
    {
        const auto neutral = vdupq_n_u8(128);
        const auto diff = vabdq_u8(data, neutral);
        // The correction to video range is round(abs(c - 128) * 31 / 224).
        // Q12 is exact up to 112, where the expanded result saturates.
        const auto correction = [](uint8x8_t d) {
            const auto magnitude = vmovl_u8(vmin_u8(d, vdup_n_u8(112)));
            return vmovn_u16(vrshrq_n_u16(vmulq_n_u16(magnitude, 567), 12));
        };
        const auto delta = vcombine_u8(
            correction(vget_low_u8(diff)), correction(vget_high_u8(diff)));
        return vbslq_u8(vcgeq_u8(data, neutral), vqaddq_u8(data, delta),
            vqsubq_u8(data, delta));
    }

    uint8x8_t blend_luma(
        uint16x8_t a, uint16x8_t b, std::uint16_t weight, bool full)
    {
        const auto blend = [weight](uint16x4_t u, uint16x4_t v) {
            auto total = vmull_n_u16(u, std::uint16_t(256 - weight));
            total = vmlal_n_u16(total, v, weight);
            return vrshrn_n_u32(total, 16);
        };
        auto value = vcombine_u16(blend(vget_low_u16(a), vget_low_u16(b)),
            blend(vget_high_u16(a), vget_high_u16(b)));
        if (full) {
            // 9539/8192 = 1 + 5388/32768. Apply the fractional part
            // to all eight lanes at once, rounding as in full_range_luma.
            value = vqsubq_u16(value, vdupq_n_u16(16));
            value = vaddq_u16(value, vreinterpretq_u16_s16(vqrdmulhq_n_s16(
                                         vreinterpretq_s16_u16(value), 5388)));
        }
        return vqmovn_u16(value);
    }
#endif

    // With a matching sensor layout there is no crop or resampling.
    // Keep any guest row padding and auxiliary data intact.
    bool copy_nv12(AddressSpace& memory, const SurfaceStore::Backing& backing,
        const CameraFrameView& frame)
    {
        if (!backing.valid_nv12())
            return false;
        const auto width = frame.width;
        const bool full = backing.pixel_format == surface_pixel_format_420f;
        std::vector<std::uint8_t> converted(full ? width : 0);
        auto input = std::span { frame.bytes };
        for (unsigned i = 0; i < 2; ++i) {
            const auto& plane = backing.planes[i];
            const auto base = backing.base + plane.offset;
            const auto rows = frame.height >> i;
            if (!full && plane.bytes_per_row == width) {
                const auto size = std::size_t(width) * rows;
                if (!memory.copy_to_user(
                        base, std::as_bytes(input.first(size))))
                    return false;
                input = input.subspan(size);
                continue;
            }
            for (unsigned y = 0; y < rows; ++y) {
                auto row = input.first(width);
                if (full) {
                    if (i == 0)
                        std::ranges::transform(
                            row, converted.begin(), full_range_luma);
                    else
                        std::ranges::transform(
                            row, converted.begin(), [](std::uint8_t c) {
                                return full_range_chroma[c];
                            });
                    row = converted;
                }
                if (!memory.copy_to_user(
                        base + y * plane.bytes_per_row, std::as_bytes(row)))
                    return false;
                input = input.subspan(width);
            }
        }
        return true;
    }

    // The ISP can request an entire 8 MP sensor image for each preview frame.
    // Cache the horizontal filter for just two source rows, with eight
    // fractional bits so the vertical pass can round once per output sample.
    bool scale_nv12(AddressSpace& memory, const SurfaceStore::Backing& backing,
        const CameraFrameView& frame, double scale, double left, double top)
    {
        if (!backing.valid_nv12())
            return false;
        const auto width = backing.width;
        const auto stride = frame.width;
        const bool full = backing.pixel_format == surface_pixel_format_420f;
        const auto* src = frame.bytes.data();
        const auto* uv = src + stride * frame.height;
        struct Point {
            unsigned index, weight, chroma;
        };
        const auto point = [](double position, unsigned length) {
            position = std::clamp(position, 0.0, double(length - 1));
            const auto i = std::min(unsigned(position), length - 2);
            return Point { i, unsigned((position - i) * 256 + 0.5),
                unsigned(position + 0.5) & ~1U };
        };
        std::vector<Point> columns(width);
        for (unsigned x = 0; x < width; ++x)
            columns[x] = point(left + x * scale, stride);
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
        // During enlargement each block of eight output bytes samples a
        // window of at most sixteen contiguous source bytes. Precompute the
        // shuffle once per column block, including clamped edge samples.
        struct Filter {
            unsigned base;
            uint8x8_t index, chroma_left, chroma_right;
            uint16x8_t weight;
        };
        std::vector<Filter> filters;
        std::vector<std::uint8_t> expanded;
        if (stride >= 16 && scale <= 1.0) {
            if (full)
                expanded.resize(stride);
            filters.resize(width / 8);
            for (unsigned x = 0; x < filters.size() * 8; x += 8) {
                auto& f = filters[x / 8];
                f.base = std::min(columns[x].index & ~1U, stride - 16);
                for (unsigned k = 0; k < 8; ++k) {
                    const auto& col = columns[x + k];
                    f.index[k] = std::uint8_t(col.index - f.base);
                    f.weight[k] = std::uint16_t(col.weight);
                    const auto pair = x + (k & ~1U);
                    f.chroma_left[k] =
                        std::uint8_t(columns[pair].chroma + (k & 1U) - f.base);
                    f.chroma_right[k] = std::uint8_t(
                        columns[pair + 1].chroma + (k & 1U) - f.base);
                }
            }
        }
#endif
        std::vector<std::uint16_t> rows(std::size_t(width) * 2);
        std::vector<std::uint8_t> row(width);
        const auto bytes = std::as_bytes(std::span { row });
        const auto sample = [full](std::uint8_t c) {
            return full ? full_range_chroma[c] : c;
        };
        for (unsigned plane = 0; plane < 2; ++plane) {
            std::array<unsigned, 2> cached { UINT32_MAX, UINT32_MAX };
            const auto filter = [&](unsigned y, unsigned slot) {
                auto* out = rows.data() + slot * width;
                if (cached[slot] == y)
                    return out;
                cached[slot] = y;
                unsigned x = 0;
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
                auto* source = (plane ? uv : src) + y * stride;
                if (plane && !expanded.empty()) {
                    // Adjacent enlargement filters share most of their
                    // samples. Expand each source row once before gathering.
                    unsigned i = 0;
                    for (; i + 16 <= stride; i += 16)
                        vst1q_u8(expanded.data() + i,
                            expand_chroma(vld1q_u8(source + i)));
                    for (; i < stride; ++i)
                        expanded[i] = full_range_chroma[source[i]];
                    source = expanded.data();
                }
                for (const auto& f : filters) {
                    const auto data = vld1q_u8(source + f.base);
                    if (!plane) {
                        const auto a = vqtbl1_u8(data, f.index);
                        const auto b =
                            vqtbl1_u8(data, vadd_u8(f.index, vdup_n_u8(1)));
                        // Q8.8 interpolation. The unsigned difference may
                        // wrap, but the final weighted value fits 16 bits.
                        vst1q_u16(out + x, vmlaq_u16(vshll_n_u8(a, 8),
                                               vsubl_u8(b, a), f.weight));
                    } else {
                        vst1q_u16(
                            out + x, vaddl_u8(vqtbl1_u8(data, f.chroma_left),
                                         vqtbl1_u8(data, f.chroma_right)));
                    }
                    x += 8;
                }
#endif
                if (!plane) {
                    const auto* in = src + y * stride;
                    for (; x < width; ++x) {
                        const auto [i, weight, unused] = columns[x];
                        out[x] = static_cast<std::uint16_t>(
                            in[i] * (256 - weight) + in[i + 1] * weight);
                    }
                } else {
                    // Sum the two nearest CbCr pairs in this row. The second
                    // pass completes the 2x2 box filter with just one rounding.
                    const auto* in = uv + y * stride;
                    for (; x < width; x += 2) {
                        const auto l = columns[x].chroma;
                        const auto r = columns[x + 1].chroma;
                        out[x] = sample(in[l]) + sample(in[r]);
                        out[x + 1] = sample(in[l + 1]) + sample(in[r + 1]);
                    }
                }
                return out;
            };
            const auto& dst = backing.planes[plane];
            for (unsigned y = 0; y < (backing.height >> plane); ++y) {
                const auto line = y << plane;
                const auto [i, weight, c] =
                    point(top + line * scale, frame.height);
                const auto first = plane ? c / 2 : i;
                const auto last =
                    plane
                        ? point(top + (line + 1) * scale, frame.height).chroma /
                              2
                        : i + 1;
                const unsigned slot = cached[1] == first;
                const auto* a = filter(first, slot);
                const auto* b = first == last ? a : filter(last, 1 - slot);
                unsigned x = 0;
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
                for (; x + 8 <= width; x += 8) {
                    const auto u = vld1q_u16(a + x);
                    const auto v = vld1q_u16(b + x);
                    if (plane) {
                        vst1_u8(
                            row.data() + x, vrshrn_n_u16(vaddq_u16(u, v), 2));
                        continue;
                    }
                    vst1_u8(row.data() + x,
                        blend_luma(u, v, std::uint16_t(weight), full));
                }
#endif
                if (!plane) {
                    for (; x < width; ++x) {
                        const auto value =
                            (a[x] * (256 - weight) + b[x] * weight + 32768) >>
                            16;
                        row[x] = full ? full_range_luma(value)
                                      : static_cast<std::uint8_t>(value);
                    }
                } else {
                    for (; x < width; ++x)
                        row[x] =
                            static_cast<std::uint8_t>((a[x] + b[x] + 2) / 4);
                }
                const auto address =
                    backing.base + dst.offset + y * dst.bytes_per_row;
                if (!memory.copy_to_user(address, bytes))
                    return false;
            }
        }
        return true;
    }
}

bool SurfaceStore::write_camera_frame(AddressSpace& memory, std::uint32_t id,
    const CameraFrameView& frame, unsigned rotation) const
{
    const auto backing = find(id);
    const auto w = frame.width, h = frame.height;
    if (!backing || !backing->width || !backing->height || !w || !h ||
        ((w | h) & 1U) || std::uint64_t(w) * h > UINT32_MAX / 2U ||
        rotation >= 360 || rotation % 90 ||
        frame.pixel_format != CameraPixelFormat::Nv12 ||
        frame.bytes.size() != std::size_t(w) * h / 2 * 3)
        return false;
    const auto dw = backing->width, dh = backing->height;
    const auto pixel_size = surface_bytes_per_pixel(backing->pixel_format);
    if (surface_is_nv12(backing->pixel_format)) {
        if (!rotation && w == dw && h == dh)
            return copy_nv12(memory, *backing, frame);
    } else if (!pixel_size ||
               std::uint64_t(dw) * pixel_size > backing->bytes_per_row ||
               std::uint64_t(dh - 1U) * backing->bytes_per_row +
                       std::uint64_t(dw) * pixel_size >
                   backing->allocation_size) {
        return false;
    }
    const bool full_range =
        backing->pixel_format == surface_pixel_format_420f ||
        backing->pixel_format == surface_pixel_format_yuvf;
    const bool swap = rotation == 90 || rotation == 270;
    const auto rw = swap ? h : w, rh = swap ? w : h;
    const double scale = std::min(double(rw) / dw, double(rh) / dh);
    const double left = (rw - scale * dw + scale - 1) / 2,
                 top = (rh - scale * dh + scale - 1) / 2;
    if (!rotation && surface_is_nv12(backing->pixel_format))
        return scale_nv12(memory, *backing, frame, scale, left, top);
    const auto* data = frame.bytes.data();
    const auto sample = [&](unsigned x, unsigned y) {
        // Map destination pixel centers back through the crop and clockwise
        // turn.
        const double a = left + x * scale, b = top + y * scale;
        double sx = a, sy = b;
        switch (rotation) {
        case 90:
            sx = b;
            sy = h - 1 - a;
            break;
        case 180:
            sx = w - 1 - a;
            sy = h - 1 - b;
            break;
        case 270:
            sx = w - 1 - b;
            sy = a;
            break;
        }
        sx = std::clamp(sx, 0.0, double(w - 1));
        sy = std::clamp(sy, 0.0, double(h - 1));
        const auto ix = static_cast<unsigned>(sx),
                   iy = static_cast<unsigned>(sy);
        const auto right = std::min(ix + 1, w - 1),
                   bottom = std::min(iy + 1, h - 1);
        const double fx = sx - ix, fy = sy - iy;
        const auto luma = [&](unsigned row) {
            return data[row * w + ix] * (1 - fx) + data[row * w + right] * fx;
        };
        const auto uv = w * h + (static_cast<unsigned>(sy + 0.5) / 2) * w +
                        (static_cast<unsigned>(sx + 0.5) & ~1U);
        const auto y_value = static_cast<std::uint8_t>(
            luma(iy) * (1 - fy) + luma(bottom) * fy + 0.5);
        if (!full_range)
            return YuvSample { y_value, data[uv], data[uv + 1] };
        return YuvSample { full_range_luma(y_value),
            full_range_chroma[data[uv]], full_range_chroma[data[uv + 1]] };
    };
    if (surface_is_nv12(backing->pixel_format))
        return write_video_planes(memory, *backing, sample);
    packed_pixels.resize(std::size_t(dw) * dh);
    if (!surface_is_yuv422(backing->pixel_format)) {
        for (unsigned y = 0; y < dh; ++y)
            for (unsigned x = 0; x < dw; ++x) {
                const auto value = sample(x, y);
                packed_pixels[std::size_t(y) * dw + x] =
                    decode_yuv(value.y, value.u, value.v);
            }
        return write_argb(memory, id, packed_pixels);
    }
    if (!pack_yuv422(memory, &*backing, packed_pixels, sample))
        return false;
    if (const auto surface = host_surface(id))
        surface->replace_cpu(packed_pixels);
    update_guest_snapshot(
        *backing, HostRectangle { 0, 0, dw, dh }, packed_pixels, true);
    update_guest_sync_generation(memory, *backing);
    return true;
}

bool SurfaceStore::write_argb(AddressSpace& memory, std::uint32_t id,
    std::span<const std::uint32_t> pixels) const
{
    const auto backing = find(id);
    if (!backing || (!is_packed_color16(backing->pixel_format) &&
                        !surface_is_32bit(backing->pixel_format) &&
                        !surface_is_yuv422(backing->pixel_format) &&
                        !surface_is_nv12(backing->pixel_format))) {
        return false;
    }
    const auto pixel_count =
        static_cast<std::uint64_t>(backing->width) * backing->height;
    if (pixel_count != pixels.size()) {
        return false;
    }
    if (surface_is_nv12(backing->pixel_format)) {
        // Planar images do not have a writable host render target.
        return write_video_planes(
            memory, *backing, [&](unsigned x, unsigned y) {
                return encode_yuv(pixels[std::size_t(y) * backing->width + x],
                    backing->pixel_format == surface_pixel_format_420f);
            });
    }
    if (surface_is_yuv422(backing->pixel_format)) {
        packed_pixels.resize(pixels.size());
        if (!pack_yuv422(
                memory, &*backing, packed_pixels,
                [&](unsigned x, unsigned y) {
                    return encode_yuv(
                        pixels[std::size_t(y) * backing->width + x],
                        backing->pixel_format == surface_pixel_format_yuvf);
                },
                pixels))
            return false;
        pixels = packed_pixels;
    } else if (!write_argb_region_to_guest(memory, *backing,
                   HostRectangle { 0, 0, backing->width, backing->height },
                   pixels)) {
        return false;
    }

    if (const auto surface = host_surface(id)) {
        if (is_packed_color16(backing->pixel_format)) {
            auto mapping =
                surface->map_cpu(true, PerfCpuMapReason::CoreSurface);
            std::transform(pixels.begin(), pixels.end(),
                mapping.frame().pixels.begin(),
                [format = backing->pixel_format](std::uint32_t pixel) {
                    return decode_color16(
                        format, encode_color16(format, pixel));
                });
        } else {
            surface->replace_cpu(pixels);
        }
    }
    update_guest_snapshot(*backing,
        HostRectangle { 0, 0, backing->width, backing->height }, pixels, true);
    update_guest_sync_generation(memory, *backing);
    return true;
}

bool SurfaceStore::write_bytes(AddressSpace& memory, std::uint32_t id,
    std::span<const std::byte> bytes) const
{
    const auto backing = find(id);
    if (!backing || bytes.size() > backing->allocation_size ||
        !memory.copy_in(backing->base, bytes)) {
        return false;
    }
    // Video page stamps describe the last decoded scanout, not a raw write.
    if (!surface_is_nv12(backing->pixel_format))
        update_guest_sync_generation(memory, *backing);
    return true;
}

namespace {
    unsigned sample_center(unsigned pixel, unsigned input, unsigned output)
    {
        const auto center = (std::uint64_t(pixel) * 2 + 1) * input;
        return static_cast<unsigned>(center / (std::uint64_t(output) * 2));
    }

    bool can_scale_nv12(
        const SurfaceStore::Backing& src, const SurfaceStore::Backing& dst)
    {
        // Overlapping mappings require a snapshot before any writes.
        return src.pixel_format == dst.pixel_format && src.valid_nv12() &&
               dst.valid_nv12() &&
               (std::uint64_t(src.base) + src.allocation_size <= dst.base ||
                   std::uint64_t(dst.base) + dst.allocation_size <= src.base);
    }

    // Read one selected sensor row at a time. A quarter turn scatters that
    // row into a column of the smaller preview, so only the output plane
    // needs staging. CbCr is sampled as a pair on its own half-size grid.
    bool blit_nv12(AddressSpace& memory, const SurfaceStore::Backing& source,
        const SurfaceStore::Backing& destination, unsigned rotation,
        bool mirror)
    {
        const bool transpose = rotation == 90 || rotation == 270;
        const bool reverse_x = rotation == 180 || rotation == 270;
        const bool reverse_y = rotation == 90 || rotation == 180;
        const auto stride = destination.width;
        std::vector<std::byte> input(source.width);
        std::vector<std::byte> output(
            std::size_t(stride) * (transpose ? destination.height : 1));
        for (unsigned plane = 0; plane < 2; ++plane) {
            const auto& src = source.planes[plane];
            const auto& dst = destination.planes[plane];
            const auto sw = source.width >> plane;
            const auto sh = source.height >> plane;
            if (!rotation && !mirror && source.width == destination.width &&
                source.height == destination.height) {
                for (unsigned y = 0; y < sh; ++y) {
                    if (!memory.copy_out(
                            source.base + src.offset + y * src.bytes_per_row,
                            input) ||
                        !memory.copy_to_user(destination.base + dst.offset +
                                                 y * dst.bytes_per_row,
                            input))
                        return false;
                }
                continue;
            }
            const auto columns =
                (transpose ? destination.height : destination.width) >> plane;
            const auto rows =
                (transpose ? destination.width : destination.height) >> plane;
            const auto step = transpose ? stride : 1U << plane;
            std::vector<unsigned> offsets(columns);
            // Reverse output indices before sampling, so midpoint ties
            // select the same source pixels for all orientations.
            const bool flip_x = reverse_x != (!transpose && mirror);
            const bool flip_y = reverse_y != (transpose && mirror);
            for (unsigned x = 0; x < columns; ++x) {
                const auto index = flip_x ? columns - 1 - x : x;
                offsets[x] = sample_center(index, sw, columns) << plane;
            }
            unsigned cached = UINT32_MAX;
            for (unsigned y = 0; y < rows; ++y) {
                const auto index = flip_y ? rows - 1 - y : y;
                const auto row = sample_center(index, sh, rows);
                if (row != cached) {
                    if (!memory.copy_out(
                            source.base + src.offset + row * src.bytes_per_row,
                            input))
                        return false;
                    cached = row;
                }
                auto* out = output.data() + (transpose ? y << plane : 0U);
                for (unsigned x = 0; x < columns; ++x) {
                    out[x * step] = input[offsets[x]];
                    if (plane)
                        out[x * step + 1] = input[offsets[x] + 1];
                }
                if (!transpose &&
                    !memory.copy_to_user(
                        destination.base + dst.offset + y * dst.bytes_per_row,
                        output))
                    return false;
            }
            if (transpose) {
                auto data = std::span { output };
                for (unsigned y = 0; y < columns; ++y) {
                    if (!memory.copy_to_user(destination.base + dst.offset +
                                                 y * dst.bytes_per_row,
                            data.first(stride)))
                        return false;
                    data = data.subspan(stride);
                }
            }
        }
        return true;
    }
}

bool SurfaceStore::transfer_nv12_scaled(AddressSpace& memory,
    std::uint32_t source_id, std::uint32_t destination_id, unsigned rotation,
    bool mirror) const
{
    const auto source = find(source_id);
    const auto destination = find(destination_id);
    return source && destination && rotation < 360 && rotation % 90 == 0 &&
           can_scale_nv12(*source, *destination) &&
           blit_nv12(memory, *source, *destination, rotation, mirror);
}

bool SurfaceStore::transfer_scaled(AddressSpace& memory,
    std::uint32_t source_id, std::uint32_t destination_id, unsigned rotation,
    bool mirror, const HostRectangle* source_region,
    const HostRectangle* destination_region) const
{
    auto source = find(source_id);
    auto destination = find(destination_id);
    if (!source || !destination || rotation >= 360 || rotation % 90)
        return false;
    const auto full = [](const Backing& backing) {
        return HostRectangle { 0, 0, backing.width, backing.height };
    };
    const auto src = source_region ? *source_region : full(*source);
    const auto dst =
        destination_region ? *destination_region : full(*destination);
    const auto valid = [](const Backing& backing, HostRectangle r) {
        if (r.x < 0 || r.y < 0 || !r.width || !r.height ||
            r.width > backing.width || r.height > backing.height ||
            unsigned(r.x) > backing.width - r.width ||
            unsigned(r.y) > backing.height - r.height)
            return false;
        // Do not split shared chroma samples at either edge of a crop.
        if (surface_is_nv12(backing.pixel_format))
            return backing.valid_nv12() &&
                   !((unsigned(r.x) | unsigned(r.y) | r.width | r.height) & 1U);
        const auto bytes = surface_bytes_per_pixel(backing.pixel_format);
        const auto row = std::uint64_t(backing.width) * bytes;
        const auto end =
            std::uint64_t(backing.height - 1) * backing.bytes_per_row + row;
        return bytes && row <= backing.bytes_per_row &&
               end <= backing.allocation_size &&
               (!surface_is_yuv422(backing.pixel_format) ||
                   !((unsigned(r.x) | r.width) & 1U));
    };
    if (!valid(*source, src) || !valid(*destination, dst))
        return false;
    if (can_scale_nv12(*source, *destination)) {
        // Work on the local copies. The two planes have the same byte
        // displacement in X, but each CbCr row covers two luma rows.
        const auto crop = [](Backing& backing, HostRectangle r) {
            backing.width = r.width;
            backing.height = r.height;
            for (unsigned i = 0; i < 2; ++i) {
                auto& plane = backing.planes[i];
                plane.offset +=
                    (unsigned(r.y) >> i) * plane.bytes_per_row + unsigned(r.x);
            }
        };
        crop(*source, src);
        crop(*destination, dst);
        return blit_nv12(memory, *source, *destination, rotation, mirror);
    }

    // A partial read/modify/write through ARGB would re-quantize unrelated
    // packed or subsampled pixels. Only 32-bit destinations round-trip exactly.
    const bool partial = dst != full(*destination);
    if (partial && !surface_is_32bit(destination->pixel_format))
        return false;
    const auto source_pixels = read_argb(memory, source_id);
    if (!source_pixels)
        return false;
    if (!rotation && !mirror && !partial && src == full(*source) &&
        src.width == dst.width && src.height == dst.height)
        return write_argb(memory, destination_id, *source_pixels);
    std::vector<std::uint32_t> scaled;
    if (partial) {
        auto previous = read_argb(memory, destination_id);
        if (!previous)
            return false;
        scaled = std::move(*previous);
    } else {
        if (std::uint64_t(dst.width) * dst.height > scaled.max_size())
            return false;
        scaled.resize(std::size_t(dst.width) * dst.height);
    }
    const bool transpose = rotation == 90 || rotation == 270;
    const bool reverse_x = rotation == 180 || rotation == 270;
    const bool reverse_y = rotation == 90 || rotation == 180;
    const auto offset = [&](unsigned index, bool horizontal) -> std::size_t {
        const bool x = horizontal != transpose;
        const auto length = x ? src.width : src.height;
        const auto count = horizontal ? dst.width : dst.height;
        if ((x ? reverse_x : reverse_y) != (horizontal && mirror))
            index = count - 1 - index;
        const auto sample = sample_center(index, length, count);
        return x ? unsigned(src.x) + sample
                 : std::size_t(unsigned(src.y) + sample) * source->width;
    };
    std::vector<std::size_t> columns(dst.width);
    for (unsigned x = 0; x < dst.width; ++x)
        columns[x] = offset(x, true);
    for (unsigned y = 0; y < dst.height; ++y) {
        const auto* row = source_pixels->data() + offset(y, false);
        auto* target = scaled.data() +
                       std::size_t(unsigned(dst.y) + y) * destination->width +
                       unsigned(dst.x);
        for (unsigned x = 0; x < dst.width; ++x)
            target[x] = row[columns[x]];
    }
    return write_argb(memory, destination_id, scaled);
}

void SurfaceStore::update_guest_sync_generation(
    AddressSpace& memory, const Backing& backing) const
{
    const auto sync_state = shared_sync_state(backing.id);
    if (!sync_state)
        return;
    std::lock_guard sync_lock { sync_state->mutex };
    const auto shared_generation = memory.shared_write_generation_changes(
        backing.base, backing.allocation_size);
    if (!shared_generation)
        return;
    sync_state->shared_page_generations = shared_generation->page_generations;
}

bool SurfaceStore::record_cpu_write(const Backing& expected,
    HostRectangle rectangle, std::span<const std::uint32_t> pixels) const
{
    const auto current = find(expected.id);
    return current && current->provenance.publication_sequence ==
                          expected.provenance.publication_sequence &&
           update_guest_snapshot(*current, rectangle, pixels, true);
}

bool SurfaceStore::update_guest_snapshot(const Backing& backing,
    HostRectangle rectangle, std::span<const std::uint32_t> pixels,
    bool encode_pixels) const
{
    const auto pixel_count =
        static_cast<std::size_t>(backing.width) * backing.height;
    if (rectangle.x < 0 || rectangle.y < 0 || rectangle.width == 0 ||
        rectangle.height == 0 || rectangle.width > backing.width ||
        rectangle.height > backing.height ||
        static_cast<std::uint32_t>(rectangle.x) >
            backing.width - rectangle.width ||
        static_cast<std::uint32_t>(rectangle.y) >
            backing.height - rectangle.height ||
        pixels.size() !=
            static_cast<std::size_t>(rectangle.width) * rectangle.height) {
        return false;
    }
    const auto sync_state = shared_sync_state(backing.id);
    if (!sync_state)
        return false;
    std::lock_guard sync_lock { sync_state->mutex };
    if (incremental_imports_)
        sync_state->matching_cpu_generation = 0;
    auto& snapshot = sync_state->snapshot();
    const bool packed =
        encode_pixels && is_packed_color16(backing.pixel_format);
    if (!packed && pixels.size() == pixel_count) {
        snapshot.assign(pixels.begin(), pixels.end());
        sync_state->compact_snapshot();
        return true;
    }
    if (snapshot.size() != pixel_count) {
        if (pixels.size() != pixel_count)
            return false;
        snapshot.resize(pixel_count);
    }
    for (std::uint32_t row = 0; row < rectangle.height; ++row) {
        const auto offset =
            (static_cast<std::size_t>(
                 static_cast<std::uint32_t>(rectangle.y) + row) *
                backing.width) +
            static_cast<std::uint32_t>(rectangle.x);
        const auto source = static_cast<std::size_t>(row) * rectangle.width;
        if (packed) {
            for (std::size_t x = 0; x < rectangle.width; ++x)
                snapshot[offset + x] = decode_color16(
                    backing.pixel_format, encode_color16(
                        backing.pixel_format, pixels[source + x]));
        } else {
            std::copy_n(pixels.begin() + static_cast<std::ptrdiff_t>(source),
                rectangle.width,
                snapshot.begin() + static_cast<std::ptrdiff_t>(offset));
        }
    }
    return true;
}

bool SurfaceStore::write_argb_region_to_guest(AddressSpace& memory,
    const Backing& backing, HostRectangle rectangle,
    std::span<const std::uint32_t> pixels) const
{
    const auto packed_color = is_packed_color16(backing.pixel_format);
    if (!surface_is_32bit(backing.pixel_format) && !packed_color)
        return false;
    const auto pixel_size = surface_bytes_per_pixel(backing.pixel_format);
    const auto pixel_count =
        static_cast<std::uint64_t>(backing.width) * backing.height;
    if (rectangle.x < 0 || rectangle.y < 0 || rectangle.width == 0 ||
        rectangle.height == 0 || rectangle.width > backing.width ||
        rectangle.height > backing.height ||
        static_cast<std::uint32_t>(rectangle.x) >
            backing.width - rectangle.width ||
        static_cast<std::uint32_t>(rectangle.y) >
            backing.height - rectangle.height ||
        pixel_count != pixels.size()) {
        return false;
    }
    const auto row_bytes =
        static_cast<std::uint64_t>(rectangle.width) * pixel_size;
    const auto last_row =
        static_cast<std::uint64_t>(rectangle.y) + rectangle.height - 1U;
    if (surface_is_twiddled_1555(backing)) {
        const auto start =
            static_cast<std::size_t>(rectangle.y) * backing.width +
            static_cast<std::uint32_t>(rectangle.x);
        return write_twiddled_1555(
            memory, backing, rectangle, pixels.subspan(start), backing.width);
    }
    const auto required =
        last_row * backing.bytes_per_row +
        (static_cast<std::uint64_t>(rectangle.x) + rectangle.width) *
            pixel_size;
    if (required > backing.allocation_size ||
        required > std::numeric_limits<std::uint32_t>::max() ||
        backing.base > std::numeric_limits<std::uint32_t>::max() - required) {
        return false;
    }

    if constexpr (std::endian::native == std::endian::little) {
        if (backing.pixel_format == surface_pixel_format_bgra &&
            rectangle.x == 0 && rectangle.width == backing.width &&
            row_bytes == backing.bytes_per_row) {
            // Adjacent rows form one guest-memory write. Besides avoiding
            // per-row lookup/locking, this publishes one write generation for
            // the whole region through the normal AddressSpace copy path.
            const auto first_pixel =
                static_cast<std::size_t>(rectangle.y) * backing.width;
            const auto count =
                static_cast<std::size_t>(rectangle.height) * backing.width;
            const auto destination =
                backing.base +
                static_cast<std::uint32_t>(rectangle.y) * backing.bytes_per_row;
            return memory.copy_in(
                destination, std::as_bytes(pixels.subspan(first_pixel, count)));
        }
    }
    std::vector<std::byte> encoded_row;
    if (packed_color || backing.pixel_format == surface_pixel_format_rgba ||
        std::endian::native != std::endian::little)
        encoded_row.resize(static_cast<std::size_t>(row_bytes));
    for (std::uint32_t y = 0; y < rectangle.height; ++y) {
        const auto source_y = static_cast<std::uint32_t>(rectangle.y) + y;
        const auto row =
            pixels.subspan(static_cast<std::size_t>(source_y) * backing.width +
                               static_cast<std::uint32_t>(rectangle.x),
                rectangle.width);
        std::span<const std::byte> bytes;
        if (packed_color) {
            for (std::uint32_t x = 0; x < rectangle.width; ++x) {
                const auto packed =
                    encode_color16(backing.pixel_format, row[x]);
                const auto offset = static_cast<std::size_t>(x) * pixel_size;
                encoded_row[offset] = static_cast<std::byte>(packed & 0xffU);
                encoded_row[offset + 1U] =
                    static_cast<std::byte>((packed >> 8U) & 0xffU);
            }
            bytes = encoded_row;
        } else if (backing.pixel_format == surface_pixel_format_bgra &&
                   std::endian::native == std::endian::little) {
            bytes = { reinterpret_cast<const std::byte*>(row.data()),
                static_cast<std::size_t>(row_bytes) };
        } else {
            for (std::uint32_t x = 0; x < rectangle.width; ++x) {
                const auto offset = static_cast<std::size_t>(x) * pixel_size;
                encode_32bit_pixel(
                    backing.pixel_format, row[x], encoded_row.data() + offset);
            }
            bytes = encoded_row;
        }
        const auto destination =
            backing.base + source_y * backing.bytes_per_row +
            static_cast<std::uint32_t>(rectangle.x) * pixel_size;
        if (!memory.copy_in(destination, bytes))
            return false;
    }
    return true;
}

} // namespace ilemu
