// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage shared guest surfaces, pixel formats and host presentation
// leases.

#include "graphics/surface_store.hpp"
#include "graphics/surface_cpu_readback.hpp"
#include "graphics/gles_work_completion.hpp"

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
#include <utility>
#include <vector>

#include "foundation/address_space.hpp"
#include "graphics/core_surface_abi.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "graphics/host_graphics.hpp"

namespace ilemu {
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

    std::uint8_t clamp_channel(std::int32_t value)
    {
        return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
    }

    std::uint32_t decode_yuv(std::uint8_t y, std::uint8_t u, std::uint8_t v)
    {
        const auto luminance = std::max(0, static_cast<std::int32_t>(y) - 16);
        const auto blue_difference = static_cast<std::int32_t>(u) - 128;
        const auto red_difference = static_cast<std::int32_t>(v) - 128;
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

    YuvSample encode_yuv(std::uint32_t pixel)
    {
        const auto red = static_cast<std::int32_t>((pixel >> 16U) & 0xffU);
        const auto green = static_cast<std::int32_t>((pixel >> 8U) & 0xffU);
        const auto blue = static_cast<std::int32_t>(pixel & 0xffU);
        return YuvSample {
            clamp_channel(
                ((66 * red + 129 * green + 25 * blue + 128) >> 8) + 16),
            clamp_channel(
                ((-38 * red - 74 * green + 112 * blue + 128) >> 8) + 128),
            clamp_channel(
                ((112 * red - 94 * green - 18 * blue + 128) >> 8) + 128),
        };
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
                registry->objects.erase(object);
            }
        }
        backings_.clear();
        backing_references_.clear();
    }
}

void SurfaceStore::inherit_state(const SurfaceStore& parent)
{
    if (this == &parent)
        return;
    reset();

    std::map<std::uint32_t, Backing> inherited;
    std::map<std::uint32_t, std::size_t> inherited_references;
    std::shared_ptr<SharedRegistry> inherited_registry;
    {
        std::lock_guard parent_lock { parent.mutex_ };
        inherited_registry = parent.registry_;
        std::lock_guard registry_lock { inherited_registry->mutex };
        inherited = parent.backings_;
        inherited_references = parent.backing_references_;
        for (const auto& [id, backing] : inherited) {
            static_cast<void>(backing);
            const auto object = inherited_registry->objects.find(id);
            if (object != inherited_registry->objects.end())
                ++object->second.store_references;
        }
    }
    {
        std::lock_guard lock { mutex_ };
        backings_ = std::move(inherited);
        backing_references_ = std::move(inherited_references);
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
        if (surface_bytes_per_pixel(backing.pixel_format) != 0U) {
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
        registry->objects.emplace(backing.id, std::move(object));
        if (registry->next_identifier <= backing.id)
            registry->next_identifier = backing.id + 1U;
        backings_.insert_or_assign(backing.id, std::move(backing));
        backing_references_.insert_or_assign(published_id, 1U);
    }
    // The initial read populates both the host image and guest snapshot.
    static_cast<void>(read_argb(memory, published_id));
    if (const auto published = find(published_id))
        update_guest_sync_generation(memory, *published);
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
    registry->objects.emplace(id, std::move(object));
    registry->publication_watermark = sequence;
    return lease;
}

std::optional<SurfaceStore::SharedPages> SurfaceStore::shared_pages(
    std::uint32_t id) const
{
    auto lease = acquire_transport_lease(id);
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

bool SurfaceStore::valid_shared_argb(const SharedPages& surface)
{
    const auto& metadata = surface.mapping.metadata;
    const auto row_bytes = std::uint64_t { metadata.width } * 4U;
    return surface_is_32bit(metadata.pixel_format) && metadata.width != 0 &&
        metadata.height != 0 && row_bytes <= metadata.bytes_per_row &&
        std::uint64_t { metadata.height - 1U } * metadata.bytes_per_row + row_bytes <=
            metadata.allocation_size &&
        surface.data_offset <= surface.mapping.mapping_size &&
        metadata.allocation_size <= surface.mapping.mapping_size - surface.data_offset &&
        surface.mapping.mapping_size % guest_memory_page_size == 0 &&
        surface.pages.size() == surface.mapping.mapping_size / guest_memory_page_size;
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
        };
        std::mutex mutex;
        std::list<Entry> entries;
        std::size_t bytes {};
        static constexpr std::size_t budget = 32 * 1024 * 1024;
    };

    PublishedFrameCache& published_frames()
    {
        // Late drains during runtime teardown can outlive other statics.
        static auto* cache = new PublishedFrameCache;
        return *cache;
    }
} // namespace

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

void SurfaceStore::cache_published_argb_frame(const SharedPages& surface,
    std::uint64_t generation, std::shared_ptr<const DisplayFrame> frame)
try {
    const auto& m = surface.mapping.metadata;
    auto* tracker = shared_page_tracker(surface);
    if (!tracker || !shared_page_publication_gate(surface) || !valid_shared_argb(surface) ||
        !frame || frame->width != m.width || frame->height != m.height ||
        frame->pixels.size() != std::size_t { m.width } * m.height ||
        frame->pixels.capacity() > PublishedFrameCache::budget / sizeof(std::uint32_t))
        return;
    const auto bytes = frame->pixels.capacity() * sizeof(std::uint32_t);
    auto& cache = published_frames();
    const std::lock_guard guard(cache.mutex);
    if (tracker->generation() != generation)
        return;
    const auto erase = [&](auto it) {
        cache.bytes -= it->frame->pixels.capacity() * sizeof(std::uint32_t);
        return cache.entries.erase(it);
    };
    for (auto it = cache.entries.begin(); it != cache.entries.end();) {
        if (it->tracker == tracker || it->first.expired())
            it = erase(it);
        else
            ++it;
    }
    // Bound metadata even for tiny surfaces.
    while (cache.bytes + bytes > cache.budget || cache.entries.size() >= 256)
        erase(cache.entries.begin());
    cache.entries.push_back({ tracker, surface.pages.front(), tracker->publication(),
        generation, m.pixel_format, m.bytes_per_row, surface.data_offset, std::move(frame) });
    cache.bytes += bytes;
} catch (const std::bad_alloc&) {
    // Publication already succeeded. A later gather can reconstruct the frame.
}

std::shared_ptr<const DisplayFrame> SurfaceStore::find_published_argb_frame(
    const SharedPages& surface, std::uint64_t generation)
{
    auto* tracker = shared_page_tracker(surface);
    if (!tracker || !shared_page_publication_gate(surface) || !valid_shared_argb(surface))
        return {};
    const auto& m = surface.mapping.metadata;
    auto& cache = published_frames();
    const std::lock_guard guard(cache.mutex);
    for (const auto& entry : cache.entries) {
        if (entry.tracker == tracker && entry.first.lock() == surface.pages.front() &&
            entry.publication == tracker->publication() && entry.generation == generation &&
            entry.frame->width == m.width && entry.frame->height == m.height &&
            entry.format == m.pixel_format && entry.pitch == m.bytes_per_row &&
            entry.offset == surface.data_offset && tracker->generation() == generation)
            return entry.frame;
    }
    return {};
}

std::optional<std::vector<std::uint32_t>> SurfaceStore::read_shared_argb(
    const SharedPages& surface)
{
    if (!valid_shared_argb(surface))
        return std::nullopt;
    SurfaceCpuAccessSet access;
    if (!pin_shared_argb_access(surface, access))
        return std::nullopt;

    const auto& metadata = surface.mapping.metadata;
    // A native ARGB word already has the guest BGRA byte layout on
    // little-endian hosts. Copy tight rows together so consecutive rows
    // on the same physical page share one lock.
    const bool native_bgra = std::endian::native == std::endian::little &&
        metadata.pixel_format == surface_pixel_format_bgra;
    const auto rows_per_copy = native_bgra &&
        std::uint64_t { metadata.width } * 4U == metadata.bytes_per_row
        ? metadata.height : 1U;
    std::vector<std::uint32_t> pixels(
        std::size_t { metadata.width } * metadata.height);
    std::vector<std::byte> buffer(native_bgra ? 0 : std::size_t { metadata.width } * 4U);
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
                output[column] = decode_32bit_pixel(
                    metadata.pixel_format, buffer.data() + std::size_t { column } * 4U);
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
    const SurfacePublicationGate::Publication& authority)
{
    if (!publish_deferred_shared_argb(surface, std::span { pixels }, area, authority))
        return false;
    const auto& m = surface.mapping.metadata;
    if (area == HostRectangle { 0, 0, m.width, m.height }) {
        // Move only the CPU payload. The worker ticket owns result credits.
        try {
            if (const auto generation = shared_page_tracker(surface)->generation())
                cache_published_argb_frame(surface, *generation,
                    std::make_shared<DisplayFrame>(m.width, m.height, 0, std::move(pixels)));
        } catch (const std::bad_alloc&) {
            // A cache allocation failure must not fail the drain.
        }
    }
    return true;
}

bool SurfaceStore::publish_deferred_shared_argb(const SharedPages& surface,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    const SurfacePublicationGate::Publication& authority)
{
    auto* tracker = shared_page_tracker(surface);
    return tracker && authority.belongs_to(&tracker->publication_gate()) &&
        surface.lease->matches(surface.mapping.metadata.id, tracker->publication()) &&
        std::ranges::all_of(surface.pages, [tracker](const auto& page) {
            return page && page->surface_tracker() == tracker;
        }) &&
        write_shared_argb_impl(surface, pixels, area, {}, ArgbSource::Rectangle);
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
    auto* tracker = shared_page_tracker(surface);
    if (tracker && !tracker->usable())
        tracker = nullptr;
    const GuestSurfaceWriteTracker::Write surface_write { tracker };
    std::unique_lock<std::shared_mutex> page_lock;
    auto locked_page = surface.pages.size();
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
                page_lock = {};
                page_lock = page->lock_instruction_write();
                page->materialize();
                locked_page = page_index;
            }
            const auto in_page = static_cast<std::uint32_t>(offset % guest_memory_page_size);
            const auto bytes = std::min<std::size_t>(row_pixels * 4 - done, guest_memory_page_size - in_page);
            const GuestSurfaceWriteTracker::Write alias_write {
                tracker ? nullptr : page->surface_tracker() };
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
            page->invalidate_verified_code();
            page->invalidate_reservation_identity(in_page, bytes);
            page->mark_shared_write();
            if (!expected_generations.empty())
                ++expected_generations[page_index];
            done += bytes;
            offset += bytes;
        }
    }
    return true;
}

std::optional<SurfaceStore::SharedMapping> SurfaceStore::shared_mapping(
    std::uint32_t id) const
{
    const auto registry = registry_;
    std::lock_guard lock { registry->mutex };
    const auto found = registry->objects.find(id);
    if (found == registry->objects.end())
        return std::nullopt;
    return SharedMapping { found->second.metadata, found->second.mapping_size };
}

std::shared_ptr<SurfaceTransportLease> SurfaceStore::acquire_transport_lease(
    std::uint32_t id) const
{
    const auto registry = registry_;
    std::lock_guard lock { registry->mutex };
    const auto object = registry->objects.find(id);
    if (object == registry->objects.end() ||
        object->second.store_references ==
            std::numeric_limits<std::size_t>::max()) {
        return { };
    }
    auto lease = std::make_shared<SurfaceTransportLease>(
        registry, id, object->second.metadata.provenance.publication_sequence);
    ++object->second.store_references;
    return lease;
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
    std::uint64_t* mapping_lease_token)
{
    if (mapping_lease_token)
        *mapping_lease_token = 0;
    const auto id = expected.metadata.id;
    {
        const std::lock_guard lock { mutex_ };
        if (const auto local = backings_.find(id); local != backings_.end()) {
            if (mapping_lease_token)
                return std::nullopt;
            return local->second;
        }
    }
    // An earlier FIFO command can retire a transport lease before the
    // readback runs. Keep the pins across the later mapping without waiting
    // under either SurfaceStore mutex.
    const auto retained = shared_pages(id);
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
        return local->second;
    }
    const auto found = registry->objects.find(id);
    if (found == registry->objects.end())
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
    backings_.insert_or_assign(id, local);
    backing_references_.insert_or_assign(id, 1U);
    ++found->second.store_references;
    return local;
}

bool SurfaceStore::retain(std::uint32_t id)
{
    std::lock_guard lock { mutex_ };
    if (!backings_.contains(id))
        return false;
    auto reference = backing_references_.find(id);
    if (reference == backing_references_.end())
        reference = backing_references_.emplace(id, 1U).first;
    if (reference->second == std::numeric_limits<std::size_t>::max())
        return false;
    ++reference->second;
    return true;
}

void SurfaceStore::release(std::uint32_t id)
{
    const auto registry = registry_;
    {
        std::scoped_lock lock { mutex_, registry->mutex };
        const auto backing = backings_.find(id);
        if (backing == backings_.end())
            return;
        const auto reference = backing_references_.find(id);
        if (reference != backing_references_.end() && reference->second > 1U) {
            --reference->second;
            return;
        }
        backing_references_.erase(id);
        backings_.erase(backing);
        const auto object = registry->objects.find(id);
        if (object == registry->objects.end())
            return;
        if (object->second.store_references > 1) {
            --object->second.store_references;
        } else {
            registry->objects.erase(object);
        }
    }
}

std::optional<SurfaceStore::Backing> SurfaceStore::find(std::uint32_t id) const
{
    std::lock_guard lock { mutex_ };
    const auto found = backings_.find(id);
    return found == backings_.end() ? std::nullopt
                                    : std::optional<Backing> { found->second };
}

std::shared_ptr<HostSurface> SurfaceStore::host_surface(std::uint32_t id) const
{
    const auto registry = registry_;
    std::lock_guard lock { registry->mutex };
    const auto found = registry->objects.find(id);
    return found == registry->objects.end() ? nullptr
                                            : found->second.host_surface;
}

std::shared_ptr<SurfaceStore::SyncState> SurfaceStore::shared_sync_state(
    std::uint32_t id) const
{
    const auto registry = registry_;
    std::lock_guard lock { registry->mutex };
    const auto found = registry->objects.find(id);
    return found == registry->objects.end() ? nullptr
                                            : found->second.sync_state;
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

SurfaceStore::CpuReadResult SurfaceStore::try_read_argb(
    AddressSpace& memory, std::uint32_t id) const
{
    const auto backing = find(id);
    if (!backing || (!surface_is_packed_555(backing->pixel_format) &&
                        !surface_is_32bit(backing->pixel_format) &&
                        !surface_is_yuv422(backing->pixel_format)))
        return { };
    const auto sync = shared_sync_state(id);
    if (!sync)
        return { };
    std::unique_lock sync_lock { sync->mutex };
    const auto surface = host_surface(id);
    if (const auto writer = surface ? surface->writer() : nullptr;
        writer && !writer->succeeded())
        return { writer->ready() ? CpuReadResult::State::Failed
                                 : CpuReadResult::State::PendingGpu, { }, 0 };
    if (surface && surface->gpu_generation() > surface->cpu_generation())
        return { CpuReadResult::State::PendingGpu, { }, 0 };
    auto pixels = read_guest_argb(memory, *backing);
    if (!pixels)
        return { };
    const auto generations = memory.shared_write_generation_changes(
        backing->base, backing->allocation_size);
    std::uint64_t gpu_generation = 0;
    if (surface) {
        auto& baseline = sync->guest_pixel_snapshot;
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
        } else if (baseline.size() == pixels->size()) {
            // A different host reader may already have materialized GPU data.
            // Preserve those pixels unless the guest changed them since its
            // last import; the guest baseline records guest bytes, not the
            // merged host image.
            for (std::size_t index = 0; index < pixels->size(); ++index) {
                const auto guest = (*pixels)[index];
                if (guest == baseline[index])
                    (*pixels)[index] = mapping->frame().pixels[index];
                baseline[index] = guest;
                mapping->frame().pixels[index] = (*pixels)[index];
            }
        } else {
            std::copy(pixels->begin(), pixels->end(),
                mapping->frame().pixels.begin());
            baseline = *pixels;
        }
        // GPU writes are excluded by this mapping's lock until it is released.
        // The CPU-write generation changes on destruction, the GPU one does not.
        gpu_generation = mapping->gpu_generation();
    } else {
        sync->guest_pixel_snapshot = *pixels;
    }
    if (generations)
        sync->shared_page_generations = generations->page_generations;
    return { CpuReadResult::State::Completed, std::move(*pixels),
        gpu_generation };
}

std::optional<std::vector<std::uint32_t>> SurfaceStore::read_guest_argb(
    AddressSpace& memory, const Backing& backing) const
{
    const auto yuv = surface_is_yuv422(backing.pixel_format);
    const auto packed_555 = surface_is_packed_555(backing.pixel_format);
    if (!surface_is_32bit(backing.pixel_format) && !packed_555 && !yuv)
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
            for (std::uint32_t x = 0; x < backing.width; x += 2U) {
                const auto offset =
                    row_offset + static_cast<std::size_t>(x) * 2U;
                const auto first =
                    std::to_integer<std::uint8_t>((*source)[offset]);
                const auto second =
                    std::to_integer<std::uint8_t>((*source)[offset + 1U]);
                const auto third =
                    std::to_integer<std::uint8_t>((*source)[offset + 2U]);
                const auto fourth =
                    std::to_integer<std::uint8_t>((*source)[offset + 3U]);
                const auto packed_uyvy =
                    backing.pixel_format == surface_pixel_format_2vuy;
                const auto y0 = packed_uyvy ? second : first;
                const auto u = packed_uyvy ? first : second;
                const auto y1 = packed_uyvy ? fourth : third;
                const auto v = packed_uyvy ? third : fourth;
                const auto destination =
                    static_cast<std::size_t>(y) * backing.width + x;
                pixels[destination] = decode_yuv(y0, u, v);
                pixels[destination + 1U] = decode_yuv(y1, u, v);
            }
            continue;
        }
        if (packed_555) {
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
                    surface_decode_packed_555(backing.pixel_format, packed);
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
    const auto packed_555 = surface_is_packed_555(backing.pixel_format);
    if (!surface_is_32bit(backing.pixel_format) && !packed_555)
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
        if (packed_555) {
            for (std::uint32_t x = 0; x < rectangle.width; ++x) {
                const auto byte = static_cast<std::size_t>(x) * pixel_size;
                const auto packed = static_cast<std::uint16_t>(
                    std::to_integer<std::uint16_t>((*bytes)[byte]) |
                    static_cast<std::uint16_t>(
                        std::to_integer<std::uint16_t>((*bytes)[byte + 1U])
                        << 8U));
                pixels[static_cast<std::size_t>(row) * rectangle.width + x] =
                    surface_decode_packed_555(backing.pixel_format, packed);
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
    const auto backing = find(id);
    if (!backing)
        return std::nullopt;
    if ((!surface_is_32bit(backing->pixel_format) &&
            !surface_is_packed_555(backing->pixel_format)) ||
        (options.avoid_sync && !options.read_only))
        return false;
    const auto surface = host_surface(id);
    if (!surface)
        return false;
    if (const auto writer = surface->writer(); writer && !writer->succeeded())
        return writer->ready() ? std::nullopt : std::optional { true };
    const auto sync_state = shared_sync_state(id);
    if (!sync_state)
        return std::nullopt;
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
    auto& baseline = sync_state->guest_pixel_snapshot;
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
                surface_is_packed_555(backing->pixel_format)
                    ? surface_decode_packed_555(backing->pixel_format,
                          surface_encode_packed_555(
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
    sync_state->guest_gpu_generation = captured.gpu_generation;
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
    const auto backing = find(id);
    if (!backing || (!surface_is_32bit(backing->pixel_format) &&
                        !surface_is_packed_555(backing->pixel_format)))
        return backing ? CpuImportResult::Completed : CpuImportResult::Failed;
    if (const auto surface = host_surface(id)) {
        const auto reader = surface->reader();
        if (reader && !reader->ready())
            return CpuImportResult::PendingGpu;
        const auto writer = surface->writer();
        if (writer && !writer->succeeded())
            return writer->ready() ? CpuImportResult::Failed
                                   : CpuImportResult::PendingGpu;
    }
    const auto sync_state = shared_sync_state(id);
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
    const auto shared_changes =
        memory.shared_write_generation_changes(backing->base,
            backing->allocation_size, sync_state->shared_page_generations);
    if (!shared_changes)
        return CpuImportResult::Failed;
    auto written_ranges = shared_changes->ranges;
    normalize_written_ranges(written_ranges);
    if (written_ranges.empty()) {
        sync_state->shared_page_generations = shared_changes->page_generations;
        return CpuImportResult::Completed;
    }

    const auto pixel_size = surface_bytes_per_pixel(backing->pixel_format);
    const auto visible_row_bytes =
        static_cast<std::uint64_t>(backing->width) * pixel_size;
    if (backing->bytes_per_row == 0 ||
        visible_row_bytes > backing->bytes_per_row) {
        return CpuImportResult::Failed;
    }
    std::vector<HostRectangle> rectangles;
    for (const auto& range : written_ranges) {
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
    if (sync_state->guest_pixel_snapshot.size() != expected_pixels) {
        const auto surface = host_surface(id);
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
        }
        sync_state->guest_pixel_snapshot = *pixels;
        sync_state->shared_page_generations = shared_changes->page_generations;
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

    const auto surface = host_surface(id);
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
    sync_state->shared_page_generations = shared_changes->page_generations;
    return CpuImportResult::Completed;
}

bool SurfaceStore::write_argb(AddressSpace& memory, std::uint32_t id,
    std::span<const std::uint32_t> pixels) const
{
    const auto backing = find(id);
    if (!backing || (!surface_is_packed_555(backing->pixel_format) &&
                        !surface_is_32bit(backing->pixel_format) &&
                        !surface_is_yuv422(backing->pixel_format))) {
        return false;
    }
    const auto pixel_count =
        static_cast<std::uint64_t>(backing->width) * backing->height;
    if (pixel_count != pixels.size()) {
        return false;
    }
    if (surface_is_yuv422(backing->pixel_format)) {
        if ((backing->width & 1U) != 0U ||
            static_cast<std::uint64_t>(backing->width) * 2U >
                backing->bytes_per_row) {
            return false;
        }
        std::vector<std::byte> row(
            static_cast<std::size_t>(backing->width) * 2U);
        for (std::uint32_t y = 0; y < backing->height; ++y) {
            const auto source = pixels.subspan(
                static_cast<std::size_t>(y) * backing->width, backing->width);
            for (std::uint32_t x = 0; x < backing->width; x += 2U) {
                const auto first = encode_yuv(source[x]);
                const auto second = encode_yuv(source[x + 1U]);
                const auto u = static_cast<std::uint8_t>(
                    (static_cast<std::uint32_t>(first.u) + second.u + 1U) / 2U);
                const auto v = static_cast<std::uint8_t>(
                    (static_cast<std::uint32_t>(first.v) + second.v + 1U) / 2U);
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
            const auto destination = backing->base + y * backing->bytes_per_row;
            if (!memory.copy_in(destination, row))
                return false;
        }
    } else if (!write_argb_region_to_guest(memory, *backing,
                   HostRectangle { 0, 0, backing->width, backing->height },
                   pixels)) {
        return false;
    }

    if (const auto surface = host_surface(id)) {
        if (surface_is_packed_555(backing->pixel_format)) {
            auto mapping = surface->map_cpu(true, PerfCpuMapReason::CoreSurface);
            std::transform(pixels.begin(), pixels.end(),
                mapping.frame().pixels.begin(),
                [format = backing->pixel_format](std::uint32_t pixel) {
                    return surface_decode_packed_555(
                        format, surface_encode_packed_555(format, pixel));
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
    update_guest_sync_generation(memory, *backing);
    return true;
}

bool SurfaceStore::transfer_scaled(AddressSpace& memory,
    std::uint32_t source_id, std::uint32_t destination_id) const
{
    const auto source = find(source_id);
    const auto destination = find(destination_id);
    if (!source || !destination || source->width == 0 || source->height == 0 ||
        destination->width == 0 || destination->height == 0) {
        return false;
    }
    const auto source_pixels = read_argb(memory, source_id);
    if (!source_pixels)
        return false;
    const auto destination_count =
        static_cast<std::uint64_t>(destination->width) * destination->height;
    if (destination_count > std::numeric_limits<std::size_t>::max())
        return false;
    std::vector<std::uint32_t> scaled(
        static_cast<std::size_t>(destination_count));
    for (std::uint32_t y = 0; y < destination->height; ++y) {
        const auto source_y = std::min<std::uint64_t>(
            (static_cast<std::uint64_t>(y) * 2U + 1U) * source->height /
                (static_cast<std::uint64_t>(destination->height) * 2U),
            source->height - 1U);
        for (std::uint32_t x = 0; x < destination->width; ++x) {
            const auto source_x = std::min<std::uint64_t>(
                (static_cast<std::uint64_t>(x) * 2U + 1U) * source->width /
                    (static_cast<std::uint64_t>(destination->width) * 2U),
                source->width - 1U);
            scaled[static_cast<std::size_t>(y) * destination->width + x] =
                (*source_pixels)[static_cast<std::size_t>(source_y) *
                                     source->width +
                                 static_cast<std::size_t>(source_x)];
        }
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
    auto& snapshot = sync_state->guest_pixel_snapshot;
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
        if (encode_pixels && surface_is_packed_555(backing.pixel_format)) {
            for (std::size_t x = 0; x < rectangle.width; ++x)
                snapshot[offset + x] = surface_decode_packed_555(
                    backing.pixel_format, surface_encode_packed_555(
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
    const auto packed_555 = surface_is_packed_555(backing.pixel_format);
    if (!surface_is_32bit(backing.pixel_format) && !packed_555)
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
    if (packed_555 || backing.pixel_format == surface_pixel_format_rgba ||
        std::endian::native != std::endian::little)
        encoded_row.resize(static_cast<std::size_t>(row_bytes));
    for (std::uint32_t y = 0; y < rectangle.height; ++y) {
        const auto source_y = static_cast<std::uint32_t>(rectangle.y) + y;
        const auto row =
            pixels.subspan(static_cast<std::size_t>(source_y) * backing.width +
                               static_cast<std::uint32_t>(rectangle.x),
                rectangle.width);
        std::span<const std::byte> bytes;
        if (packed_555) {
            for (std::uint32_t x = 0; x < rectangle.width; ++x) {
                const auto packed =
                    surface_encode_packed_555(backing.pixel_format, row[x]);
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
