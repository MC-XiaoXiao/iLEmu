// SPDX-License-Identifier: MPL-2.0
#include "../../src/host/graphics/readback_pixels.hpp"
#include "../../src/runtime/arm64_host_gles.hpp"
#include "../../src/runtime/arm64_gles_bridge.hpp"
#include "../../src/runtime/lazy_shared_drain.hpp"
#include "../../src/runtime/lazy_shared_resident.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/file_page_cache.hpp"
#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/vm_purgable.hpp"
#include "graphics/framebuffer_composition.hpp"
#include "graphics/gles_clip_position.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/surface_store.hpp"
#include "graphics/surface_transport_abi.hpp"
#include <cstring>
#include "host/native_gles.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <future>
#include <latch>
#include <thread>
#include <utility>

namespace {
using namespace ilemu;
using namespace std::chrono_literals;

void require(bool value, std::string_view failure)
{
    if (!value) {
        std::cerr << failure << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void check_perf_window()
{
    using namespace runtime_detail;
    {
        Arm64PerfWindow window { "test" };
        arm64_perf_events->vsync_sent = 3;
        arm64_perf_events->cache_clears = 2;
        auto now = arm64_perf->since;
        window.frame(now += 1s);
        for (const auto dt : { 17500us, 34000us, 50000us, 100000us, 250000us, 251000us }) {
            arm64_perf->enter(Arm64Phase::Cpu, now);
            arm64_perf->enter(Arm64Phase::Draw, now + 1ms);
            ++arm64_perf->samples[static_cast<unsigned>(Arm64Phase::Draw)].calls;
            window.frame(now += dt);
        }
        const auto report = window.finish(now + 1s);
        require(report.find("frames=7 wall_ms=2702.500") != std::string::npos &&
                report.find("active_ms=451.500 active_fps=11.074") != std::string::npos &&
                report.find("intervals=all count=6 p50_ms=50.000") != std::string::npos &&
                report.find("intervals=active count=5 p50_ms=50.000 p90_ms=250.000") != std::string::npos,
            "frame statistics included a window edge or excluded the 250 ms boundary");
        require(report.find("le17_5ms=1 gt17_5_le34ms=1 gt34ms=4 gt50ms=3 gt100ms=2") != std::string::npos &&
                report.find("vsync_sent=3") != std::string::npos &&
                report.find("jit_cache_clears_or_faults=2") != std::string::npos &&
                report.find("cpu_exec_us=6000.000 window_ms=6.000 active_ms=5.000") != std::string::npos &&
                report.find("frame=7 dt_ms=251.000 cpu_ms=1.000 svc_ms=0.000 gles_ms=250.000") != std::string::npos &&
                report.find("frame=2 ") == std::string::npos,
            "frame budget, per-frame attribution or slowest-five selection changed");
    }
    require(!arm64_perf && !arm64_perf_events, "perf scope left a dangling stats pointer");
    Arm64PerfWindow empty { "empty" };
    const auto report = empty.finish(arm64_perf->since);
    require(report.find("frames=0 wall_ms=0.000 fps=0.000 active_ms=0.000 active_fps=0.000") != std::string::npos,
        "empty perf window reported a spurious frame rate");
}

void check_readback_pixels()
{
    for (unsigned height : { 0U, 1U, 4U, 5U }) {
        const DisplayGeometry size { 7, height };
        for (auto fill : { 0U, 0xffaabbccU, 0x00123456U, 0x80402010U }) {
            std::vector<std::uint32_t> source(size.pixel_count(), fill);
            for (unsigned pass = 0; pass < 2; ++pass) {
                if (pass && height) {
                    std::ranges::fill(source, 0U);
                    source[size.pixel_count() / 2] = fill;
                }
                std::vector<std::uint8_t> bytes;
                for (auto pixel : source)
                    for (auto shift : { 16, 8, 0, 24 })
                        bytes.push_back(static_cast<std::uint8_t>(pixel >> shift));
                for (bool inverted : { false, true }) {
                    auto expected = source;
                    if (!inverted)
                        for (unsigned y = 0; y < height; ++y)
                            std::copy_n(source.begin() + y * size.width, size.width,
                                expected.begin() + (height - 1 - y) * size.width);
                    const auto reference = framebuffer_coverage(expected, size);
                    const auto matches = [&](FramebufferCoverage got) {
                        return got.all_opaque == reference.all_opaque &&
                            got.first_nonzero_row == reference.first_nonzero_row &&
                            got.last_nonzero_row_exclusive == reference.last_nonzero_row_exclusive;
                    };
                    auto pixels = source;
                    require(matches(readback::native<true>(pixels, size, inverted)) &&
                        pixels == expected, "BGRA row flip and coverage");
                    std::ranges::fill(pixels, 0U);
                    require(matches(readback::rgba<true>(pixels, bytes, size, inverted)) &&
                        pixels == expected, "RGBA swizzle and coverage");
                }
            }
        }
    }
}

void check_chunked_layers()
{
    const auto over = [](std::uint32_t src, std::uint32_t dst) {
        std::uint32_t result = 0;
        for (unsigned shift = 0; shift < 32; shift += 8) {
            const auto channel = ((src >> shift) & 255U) +
                (((dst >> shift) & 255U) * (255U - (src >> 24)) + 127U) / 255U;
            result |= std::min(255U, channel) << shift;
        }
        return result;
    };
    for (unsigned width = 0; width <= 129; ++width) {
        const DisplayGeometry geometry { width, 5 };
        const FramebufferRectangle full { 0, 0, static_cast<float>(width), 5 };
        std::vector<std::uint32_t> image(geometry.pixel_count());
        for (unsigned y = 1; y < 4; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                const auto kind = (y + x / 32) % 3;
                image[y * width + x] = !kind ? 0 : kind == 1 ? 0xff335577U :
                    (x % 2 ? 0x80406070U : 0x000201ffU);
            }
        }
        const auto coverage = framebuffer_coverage(image, geometry);
        constexpr auto background = 0xff345678U;
        std::vector<std::uint32_t> expected(image.size(), background), actual;
        for (std::size_t i = 0; i < image.size(); ++i)
            expected[i] = over(image[i], background);
        for (int layer = 0; layer < 2; ++layer) {
            blend_framebuffer_layer(actual, geometry, std::span { image }, geometry,
                full, full, background, &coverage);
            require(actual == expected, "chunk or clipped row differs from scalar source-over");
            actual.assign(image.size(), background);
        }
        actual = image;
        blend_framebuffer_layer(actual, geometry, actual, geometry, full, full);
        for (std::size_t i = 0; i < image.size(); ++i)
            require(actual[i] == over(image[i], image[i]), "self-blend changed source sampling");
        if (width > 1) {
            actual = image;
            const FramebufferRectangle shifted { 1, 0, static_cast<float>(width), 5 };
            blend_framebuffer_layer(actual, geometry, actual, geometry, full, shifted);
            for (std::size_t i = 0; i < image.size(); ++i)
                require(actual[i] == (i % width ? over(image[i - 1], image[i]) : image[i]),
                    "translated self-blend read an overwritten pixel");
        }
        std::fill(image.begin(), image.end(), 0);
        const auto empty = framebuffer_coverage(image, geometry);
        actual.clear();
        blend_framebuffer_layer(actual, geometry, std::span { image }, geometry,
            full, full, background, &empty);
        require(actual == std::vector<std::uint32_t>(image.size(), background),
            "empty band skipped the background");
    }
}

void check_framebuffer_background()
{
    constexpr DisplayGeometry geometry { 2, 2 };
    constexpr FramebufferRectangle full { 0, 0, 2, 2 };
    const std::vector<std::uint32_t> image {
        0x00000000, 0x80302010, 0xff246810, 0x22010203
    };
    for (const auto background : { 0U, 0xff000000U, 0xff123456U }) {
        for (const auto destination : { full, FramebufferRectangle { 1, 0, 1, 2 },
                 FramebufferRectangle { 3, 0, 2, 2 } }) {
            auto source = image;
            auto reference_source = image;
            std::vector<std::uint32_t> actual;
            std::vector<std::uint32_t> expected(geometry.pixel_count(), background);
            blend_framebuffer_layer(expected, geometry, reference_source, geometry,
                full, destination);
            blend_framebuffer_layer(actual, geometry, source, geometry, full,
                destination, background);
            require(actual == expected, "first plane differs from source-over on the solid background");

            source = reference_source = image;
            blend_framebuffer_layer(expected, geometry, reference_source, geometry, full, full);
            blend_framebuffer_layer(actual, geometry, source, geometry, full, full, background);
            require(actual == expected, "second plane lost the pixels of the first plane");
        }
    }
}

void check_texture_unpack()
{
    using namespace gles_abi;
    constexpr unsigned width = 257, height = 259;
    constexpr std::uint64_t address = 0x100001000ULL;
    AddressSpace64 memory;
    require(memory.map(address, 0x50000, MemoryPermission::Read | MemoryPermission::Write),
        "map unpack source");
    AddressSpace legacy;
    GlesResourceStore store;
    store.ensure_texture(1);
    for (const auto format : { bgra_apple, rgba, rgb, alpha, luminance, luminance_alpha }) {
        const auto components = format == rgb ? 3U : format == alpha || format == luminance ? 1U :
            format == luminance_alpha ? 2U : 4U;
        for (unsigned padding : { 0U, 7U }) {
            const auto stride = width * components + padding;
            GlesPixelUnpack unpack { .alignment = 1, .row_bytes = stride };
            GlesResourceStore::Buffer buffer {};
            buffer.bytes.resize(stride * height, std::byte { 0xcd });
            std::vector<std::byte> raw;
            std::vector<std::uint32_t> expected;
            for (unsigned y = 0; y < height; ++y) {
                for (unsigned x = 0; x < width; ++x) {
                    const auto index = y * width + x;
                    const auto r = index & 255U, g = (index >> 8) & 255U;
                    const auto b = (index * 13) & 255U, a = (index * 7 + 9) & 255U;
                    const std::array channels { format == bgra_apple ? b : format == alpha ? a : r,
                        format == luminance_alpha ? a : g, format == bgra_apple ? r : b, a };
                    for (unsigned c = 0; c < components; ++c) {
                        const auto byte = static_cast<std::byte>(channels[c]);
                        buffer.bytes[y * stride + x * components + c] = byte;
                        raw.push_back(byte);
                    }
                    const auto opacity = format == rgb || format == luminance ? 255U : a;
                    const auto color = format == alpha ? 0U : components < 3 ? r * 0x10101U :
                        (r << 16) | (g << 8) | b;
                    expected.push_back((opacity << 24) | color);
                }
            }
            const auto internal = format == bgra_apple ? rgba : format;
            std::vector<std::uint32_t> actual;
            require(memory.write(address, buffer.bytes) &&
                    unpack_gles_texture_2d(memory, width, height, internal, format, unsigned_byte,
                        address, unpack, true, actual) == no_error && actual == expected,
                "ARM64 tightly packed or padded texture decode");
            // Sized sRGB storage keeps an exact copy of unpadded RGBA bytes.
            require(store.upload_texture_2d(legacy, 1, 0, format == rgba ? 0x8c43U : internal,
                        width, height, format, unsigned_byte, 0, unpack,
                        GlesClientBitmapProfile::Standard, &buffer) == no_error,
                "legacy texture upload");
            const auto& image = store.texture(1)->levels.at(0);
            if (format == alpha)
                for (auto& pixel : expected)
                    pixel |= 0xffffffU;
            require(std::ranges::equal(image.pixels(), expected), "legacy texture decode");
            if (format == rgba)
                require(image.texels && *image.texels == raw, "raw upload retained padding or lost bytes");
        }
    }
}

void check_shared_surface_rows()
{
    constexpr std::uint32_t page_size = guest_memory_page_size;
    constexpr std::uint32_t width = 7, height = 3, pitch = 36;
    constexpr HostRectangle rectangle { 1, 0, 4, height };
    constexpr auto untouched = std::byte { 0xcc };
    const std::vector<std::uint32_t> compact(rectangle.width * rectangle.height,
        0x11223344);
    for (const auto format : { surface_pixel_format_bgra, surface_pixel_format_rgba }) {
        SurfaceStore::SharedPages surface {
            { { .allocation_size = pitch * height, .width = width, .height = height,
                  .bytes_per_row = pitch, .pixel_format = format }, 2 * page_size },
            page_size - 14,
            { std::make_shared<GuestPageBacking>(), std::make_shared<GuestPageBacking>() },
            { }
        };
        for (const auto& page : surface.pages) {
            require(page->enable_shared_write_tracking(), "surface page was already tracked");
            page->bytes.fill(untouched);
        }
        auto malformed = surface;
        malformed.mapping.metadata.bytes_per_row = width * 4 - 1;
        require(!SurfaceStore::valid_shared_argb(malformed), "accepted a short IOSurface pitch");
        malformed = surface;
        malformed.mapping.metadata.allocation_size = (height - 1) * pitch + width * 4 - 1;
        require(!SurfaceStore::valid_shared_argb(malformed), "accepted a truncated IOSurface");
        malformed = surface;
        malformed.data_offset = 2 * page_size - 1;
        require(!SurfaceStore::valid_shared_argb(malformed), "accepted invalid IOSurface offset");
        malformed = surface;
        malformed.pages.pop_back();
        require(!SurfaceStore::valid_shared_argb(malformed), "accepted missing IOSurface pages");
        const auto& second_page = *surface.pages[1];
        const auto touched = second_page.reservation_identity(0);
        const auto untouched_reservation = second_page.reservation_identity(page_size - 1);
        std::array expected_generations { surface.pages[0]->shared_write_generation(),
            second_page.shared_write_generation() };
        {
            const auto lock = second_page.lock_instruction_write();
            surface.pages[1]->mark_shared_write();
        }
        require(SurfaceStore::write_shared_argb(surface, compact, rectangle,
                    expected_generations, SurfaceStore::ArgbSource::Rectangle),
            "padded compact shared-surface write was refused");
        const auto read = SurfaceStore::read_shared_argb(surface);
        std::vector<std::uint32_t> expected(width * height, 0xcccccccc);
        for (std::uint32_t row = 0; row < height; ++row)
            std::copy_n(compact.data() + row * rectangle.width, rectangle.width,
                expected.data() + row * width + rectangle.x);
        require(read == expected, "cropped shared-surface pixels differ across the page boundary");
        for (std::uint32_t row = 0; row < height; ++row) {
            const auto padding = surface.data_offset + row * pitch + width * 4;
            for (auto offset = padding; offset < padding + (pitch - width * 4); ++offset)
                require(surface.pages[offset / page_size]->bytes[offset % page_size] == untouched,
                    "shared-surface row padding was changed");
        }
        require(second_page.reservation_identity(0) != touched &&
                second_page.reservation_identity(page_size - 1) == untouched_reservation,
            "cropped write invalidated the wrong exclusive reservation");
        require(surface.pages[0]->shared_write_generation() == expected_generations[0] &&
                second_page.shared_write_generation() == expected_generations[1] + 1,
            "writeback lost or adopted another writer's generation");
        expected_generations[1] = second_page.shared_write_generation();
        const auto prior = expected_generations;
        require(SurfaceStore::write_shared_argb(surface, compact, rectangle,
                    expected_generations, SurfaceStore::ArgbSource::Rectangle),
            "repeat cropped write");
        for (unsigned i = 0; i < 2; ++i)
            require(expected_generations[i] == prior[i] + 1 &&
                    surface.pages[i]->shared_write_generation() == expected_generations[i],
                "cropped rows must publish once per locked page");
        const auto before = second_page.shared_write_generation();
        require(SurfaceStore::fill_shared_argb(surface, 0x10203040, { 0, 0, width, height }) &&
                second_page.shared_write_generation() > before &&
                SurfaceStore::read_shared_argb(surface) ==
                    std::vector<std::uint32_t>(width * height, 0x10203040),
            "full packed fill across split pixels");
        std::ranges::fill(expected, 0x10203040);
        for (unsigned row = 0; row < height; ++row) {
            std::fill_n(expected.begin() + row * width + rectangle.x, rectangle.width, 0x12345678);
        }
        require(SurfaceStore::fill_shared_argb(surface, 0x12345678, rectangle) &&
                !SurfaceStore::fill_shared_argb(surface, 0, { 1, 0, width, height }) &&
                SurfaceStore::read_shared_argb(surface) == expected,
            "partial packed fill or bounds check");
        for (unsigned row = 0; row < height; ++row) {
            const auto padding = surface.data_offset + row * pitch + width * 4;
            for (auto offset = padding; offset < padding + pitch - width * 4; ++offset)
                require(surface.pages[offset / page_size]->bytes[offset % page_size] == untouched,
                    "solid fill overwrote row padding");
        }
    }

    auto page = std::make_shared<GuestPageBacking>();
    SurfaceStore::SharedPages aliased {
        { { .allocation_size = page_size + 4, .width = 1, .height = 2,
              .bytes_per_row = page_size, .pixel_format = surface_pixel_format_bgra },
            2 * page_size },
        0, { page, page }, { }
    };
    const std::array rows { 0x12345678U, 0x90abcdefU };
    std::array<std::uint64_t, 2> untracked {};
    require(SurfaceStore::write_shared_argb(aliased, rows, { 0, 0, 1, 2 }, untracked) &&
            untracked[0] == page->shared_write_generation() && untracked[1] == untracked[0] &&
            SurfaceStore::read_shared_argb(aliased) == std::vector(2, rows.back()),
        "logical page transition failed when the next row shares its backing");

    require(page->enable_shared_write_tracking(), "enable aliased page tracking");
    {
        const auto lock = page->lock_instruction_write();
        page->mark_shared_write();
    }
    const auto initial = page->shared_write_generation();
    std::array tracked { initial, initial };
    require(initial != 0 && SurfaceStore::write_shared_argb(aliased, rows, { 0, 0, 1, 2 }, tracked) &&
            page->shared_write_generation() == initial + 2 &&
            tracked[0] == aliased.pages[0]->shared_write_generation() &&
            tracked[1] == aliased.pages[1]->shared_write_generation(),
        "each physical write must advance both logical aliases");
    --tracked[1];
    require(SurfaceStore::write_shared_argb(aliased, rows, { 0, 0, 1, 1 }, tracked) &&
            tracked[0] == initial + 3 && tracked[0] == page->shared_write_generation() &&
            tracked[1] + 1 == tracked[0],
        "cropped alias write lost or adopted a previous generation mismatch");
}

void check_published_frame_cache()
{
    SurfaceStore store;
    std::vector<SurfaceStore::SharedPages> retained;
    std::weak_ptr<const DisplayFrame> oldest;
    constexpr unsigned side = 1024;
    constexpr unsigned bytes = side * side * 4;
    for (unsigned i = 0; i < 9; ++i) {
        SurfaceStore::Backing backing {
            .id = store.allocate_identifier(), .allocation_size = bytes,
            .width = side, .height = side, .bytes_per_row = side * 4,
            .pixel_format = surface_pixel_format_bgra
        };
        std::vector<std::shared_ptr<GuestPageBacking>> pages(bytes / guest_memory_page_size);
        for (auto& page : pages)
            page = std::make_shared<GuestPageBacking>();
        const auto lease = store.publish_shared_pages(backing, 0, std::move(pages),
            SurfaceStore::SharedPageOwnership::NewlyAllocated);
        require(bool(lease), "publish cache fixture");
        auto& shared = retained.emplace_back(*store.shared_pages(backing.id));
        auto* gate = SurfaceStore::shared_page_publication_gate(shared);
        auto draw = gate->try_begin_draw({ 1, 2, 3 }, [] { return true; });
        require(bool(draw), "reserve frame cache fixture");
        bool released = false;
        auto ticket = std::make_shared<GlesWorkResult>();
        ticket->release_credit = [&] { released = true; };
        ticket->frame.pixels.assign(side * side, 0xff000000U + i);
        const auto* data = ticket->frame.pixels.data();
        draw.accept([&, ticket = std::move(ticket)](const auto& authority) {
            return SurfaceStore::publish_deferred_shared_argb(shared,
                std::move(ticket->frame.pixels), { 0, 0, side, side }, authority);
        });
        const auto access = gate->cpu_access();
        const auto frame = SurfaceStore::find_published_argb_frame(shared, 1);
        require(access && released && frame && frame->pixels.data() == data &&
                SurfaceStore::read_shared_argb(shared) == frame->pixels,
            "deferred publication copied pixels, retained result credit or cached incorrect data");
        if (!i)
            oldest = frame;
        require(oldest.expired() == (i == 8), "32 MiB FIFO budget mismatch");
    }
    auto& shared = retained.back();
    auto mismatch = shared;
    mismatch.mapping.metadata.pixel_format = surface_pixel_format_rgba;
    require(!SurfaceStore::find_published_argb_frame(mismatch, 1), "cache ignored format");
    mismatch = shared;
    ++mismatch.mapping.metadata.provenance.publication_sequence;
    require(!SurfaceStore::find_published_argb_frame(mismatch, 1) &&
            !SurfaceStore::find_published_argb_frame(retained.front(), 1),
        "cache ignored publication or eviction");
    const auto publish = [](const SurfaceStore::SharedPages& target,
                             std::vector<std::uint32_t> pixels, HostRectangle area,
                             std::optional<FramebufferCoverage> coverage = {}) {
        auto* gate = SurfaceStore::shared_page_publication_gate(target);
        auto draw = gate->try_begin_draw({ 1, 2, 3 }, [] { return true; });
        require(bool(draw), "reserve ROI publication");
        draw.accept([&, area](const auto& authority) {
            return SurfaceStore::publish_deferred_shared_argb(target, std::move(pixels), area, authority, coverage);
        });
        require(bool(gate->cpu_access()), "drain ROI publication");
    };
    std::vector<std::uint32_t> full(side * side, 7);
    const auto* original = full.data();
    publish(shared, std::move(full), { 0, 0, side, side });
    publish(shared, { 1, 2, 3, 4 }, { 5, 6, 2, 2 });
    const auto patched = SurfaceStore::find_published_argb_frame(shared, 3);
    require(patched && patched->pixels.data() == original &&
            SurfaceStore::read_shared_argb(shared) == patched->pixels,
        "ROI did not update the exclusive cache in place");
    const std::weak_ptr<const DisplayFrame> previous = patched;
    publish(shared, { 8 }, { 5, 6, 1, 1 });
    const auto updated = SurfaceStore::find_published_argb_frame(shared, 4);
    require(patched->pixels[6 * side + 5] == 1 && previous.lock() == patched &&
            previous.lock()->pixels[6 * side + 5] == 1 && updated && updated != patched &&
            updated->pixels[6 * side + 5] == 8 && SurfaceStore::read_shared_argb(shared) == updated->pixels,
        "ROI changed an exposed snapshot or lost the new generation");
    // A single non-probe pixel must disqualify both exclusive and exposed
    // publications from opaque scanout, even on an otherwise opaque panel.
    std::vector<std::uint32_t> opaque(side * side, 0xff123456U);
    const auto* exclusive = opaque.data();
    const auto coverage = framebuffer_coverage(opaque, { side, side });
    publish(shared, std::move(opaque), { 0, 0, side, side }, coverage);
    publish(shared, { 0x80123456U }, { 17, 11, 1, 1 });
    const auto translucent = SurfaceStore::find_published_argb_frame(shared, 6);
    require(SurfaceStore::find_published_argb_frame_info(shared, 6).coverage.all_opaque == false &&
        translucent && translucent->pixels.data() == exclusive &&
        !framebuffer_opaque(translucent->pixels), "exclusive ROI lost translucent alpha");
    publish(shared, { 0xff123456U }, { 17, 11, 1, 1 });
    const auto restored = SurfaceStore::find_published_argb_frame(shared, 7);
    require(SurfaceStore::find_published_argb_frame_info(shared, 7).coverage.all_opaque == true &&
        restored && framebuffer_opaque(restored->pixels), "ROI failed to restore opacity");
    publish(shared, { 0x40112233U }, { 31, 23, 1, 1 });
    const auto cow = SurfaceStore::find_published_argb_frame(shared, 8);
    require(SurfaceStore::find_published_argb_frame_info(shared, 8).coverage.all_opaque == false &&
        cow && cow != restored && !framebuffer_opaque(cow->pixels) &&
        framebuffer_opaque(restored->pixels), "COW ROI lost alpha or changed the retained frame");
    SurfaceStore::Backing padded {
        .id = store.allocate_identifier(), .allocation_size = 60,
        .width = 3, .height = 3, .bytes_per_row = 20, .pixel_format = surface_pixel_format_rgba
    };
    const auto lease = store.publish_shared_pages(padded, 13, { std::make_shared<GuestPageBacking>() },
        SurfaceStore::SharedPageOwnership::NewlyAllocated);
    require(bool(lease), "publish padded RGBA fixture");
    const auto rgba = *store.shared_pages(padded.id);
    publish(rgba, std::vector<std::uint32_t>(9, 0xff102030), { 0, 0, 3, 3 });
    const auto first = SurfaceStore::find_published_argb_frame(rgba, 1);
    const std::weak_ptr<const DisplayFrame> weak = first;
    publish(rgba, { 0xffaabbcc, 0xff112233, 0xff445566, 0xff778899 }, { 1, 1, 2, 2 });
    const auto second = SurfaceStore::find_published_argb_frame(rgba, 2);
    require(first && weak.lock() == first && first->pixels == std::vector<std::uint32_t>(9, 0xff102030) &&
            second && second->pixels[4] == 0xffaabbcc && second->pixels[8] == 0xff778899 &&
            SurfaceStore::read_shared_argb(rgba) == second->pixels,
        "padded RGBA ROI lost its offset, pitch, pixel order or immutable baseline");
    AddressSpace64 memory;
    require(memory.map_page_backings(0x20000, shared.pages,
                MemoryPermission::Read | MemoryPermission::Write) &&
            memory.write32(0x20000, 0x12345678) &&
            !SurfaceStore::find_published_argb_frame(shared, 8) &&
            !SurfaceStore::find_published_argb_frame(shared, 9),
        "CPU alias write left a stale frame available");
    const auto read = [&] {
        auto pin = SurfaceStore::shared_page_publication_gate(shared)->cpu_access();
        return SurfaceStore::read_frame_pinned(shared, pin);
    };
    const auto cpu = read();
    require(cpu.frame && cpu.frame->pixels.front() == 0x12345678 &&
            read().frame == cpu.frame && memory.write32(0x20000, 0xff123456) &&
            !SurfaceStore::find_published_argb_frame(shared, 9), "CPU frame reuse or invalidation");
    const auto refreshed = read();
    require(refreshed.frame && refreshed.frame != cpu.frame &&
            refreshed.frame->pixels.front() == 0xff123456 && cpu.frame->pixels.front() == 0x12345678,
        "guest write mutated the cached CPU snapshot");
    auto* tracker = SurfaceStore::shared_page_tracker(shared);
    {
        const GuestSurfaceWriteTracker::Write writer { tracker };
        const auto transient = read();
        require(transient.frame && transient.frame != refreshed.frame &&
                transient.frame != read().frame, "in-flight CPU write reused a frame");
    }
    require(!SurfaceStore::find_published_argb_frame(shared, *tracker->generation()),
        "in-flight CPU gather was cached for the completed write");
    publish(rgba, std::vector<std::uint32_t>(9), { 0, 0, 3, 3 });
    publish(rgba, { 1 }, { 1, 2, 1, 1 });
    const auto sparse = SurfaceStore::find_published_argb_frame_info(rgba, 4);
    require(sparse.frame && sparse.coverage.first_nonzero_row <= 2 &&
            sparse.coverage.last_nonzero_row_exclusive == 3, "exclusive patch outside zero band");
    publish(rgba, { 0xff111111 }, { 1, 0, 1, 1 });
    const auto wider = SurfaceStore::find_published_argb_frame_info(rgba, 5);
    require(wider.frame && wider.coverage.first_nonzero_row == 0 &&
            wider.coverage.last_nonzero_row_exclusive == 3, "copy patch clipped a nonzero row");
    // Conservative bounds are valid but distinguish pass-through from a rescan.
    std::vector<std::uint32_t> sparse_pixels(side * side);
    sparse_pixels[50 * side] = 0xff123456U;
    const auto generation = *SurfaceStore::shared_page_tracker(shared)->generation() + 1;
    publish(shared, std::move(sparse_pixels), { 0, 0, side, side }, FramebufferCoverage { false, 40, 60 });
    const auto info = SurfaceStore::find_published_argb_frame_info(shared, generation);
    require(info.frame && info.coverage.all_opaque == false &&
            info.coverage.first_nonzero_row == 40 && info.coverage.last_nonzero_row_exclusive == 60,
        "precomputed full-frame coverage was discarded");
    publish(shared, { 0xffffffffU }, { 0, 80, 1, 1 }, FramebufferCoverage { true, 0, 1 });
    const auto changed = SurfaceStore::find_published_argb_frame_info(shared, generation + 1);
    require(changed.frame && changed.coverage.all_opaque == false &&
            changed.coverage.first_nonzero_row == 40 && changed.coverage.last_nonzero_row_exclusive == 81,
        "rectangle coverage replaced or failed to update full-frame coverage");
}

void check_owned_surface_generation()
{
    constexpr auto bytes = guest_memory_page_size;
    constexpr auto permissions = MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto base = 0x20000U;
    SurfaceStore store;
    SurfaceStore::Backing backing {
        .id = store.allocate_identifier(), .allocation_size = 2 * bytes,
        .width = 1, .height = 2, .bytes_per_row = bytes, .pixel_format = surface_pixel_format_bgra
    };
    const std::vector pages { std::make_shared<GuestPageBacking>(),
        std::make_shared<GuestPageBacking>() };
    const auto lease = store.publish_shared_pages(backing, 0, pages,
        SurfaceStore::SharedPageOwnership::NewlyAllocated);
    require(lease != nullptr, "unable to publish an owned IOSurface");
    auto owned = store.shared_pages(backing.id);
    require(owned.has_value(), "owned IOSurface has no physical pages");
    auto* tracker = SurfaceStore::shared_page_tracker(*owned);
    require(tracker && tracker->generation() == 0, "owned IOSurface has no clean generation");

    AddressSpace64 owner, alias;
    require(owner.map_page_backings(base, pages, permissions) &&
            alias.map_page_backings(base + 2 * bytes, pages, permissions),
        "shared ARM64 aliases were not mapped");
    const std::array written { std::byte { 0x12 }, std::byte { 0x23 } };
    const std::array replacement { std::byte { 0x34 }, std::byte { 0x45 } };
    require(alias.write(base + 3 * bytes - 1, written) && tracker->generation() == 2 &&
            owner.compare_exchange(base + bytes - 1, written, replacement) &&
            tracker->generation() == 4 &&
            !owner.compare_exchange(base + bytes - 1, written, replacement) &&
            tracker->generation() == 4,
        "cross-page alias or exclusive write did not publish both physical pages");

    backing.id = store.allocate_identifier();
    const auto borrowed = store.publish_shared_pages(backing, 0, pages);
    require(borrowed != nullptr, "unable to publish an overlapping surface");
    auto wrapped = store.shared_pages(backing.id);
    require(wrapped && !SurfaceStore::shared_page_tracker(*wrapped),
        "overlapping wrapper inherited an unrelated aggregate proof");
    const std::array image { 0xff102030U, 0xff506070U };
    require(SurfaceStore::write_shared_argb(*wrapped, image, { 0, 0, 1, 2 }) &&
            tracker->generation() == 6,
        "a wrapped write missed its owned surface's invalidation");
    auto purgable = std::make_shared<VmPurgableObject>();
    for (const auto& page : pages)
        purgable->track_page(page);
    require(purgable->control(vm_purgable::set_state, vm_purgable::empty).has_value() &&
            tracker->generation() == 8 &&
            SurfaceStore::read_shared_argb(*owned) == std::vector<std::uint32_t>(2),
        "purging an aliased page left the owning snapshot current");
    require(SurfaceStore::write_shared_argb(*owned, image, { 0, 0, 1, 2 }) &&
            tracker->generation() == 9,
        "owned GLES publication did not coalesce generation changes");

    std::promise<void> entered, allow_finish;
    auto writer_entered = entered.get_future();
    auto released = allow_finish.get_future();
    auto parallel = std::async(std::launch::async, [&] {
        const GuestSurfaceWriteTracker::Write active { tracker };
        entered.set_value();
        released.wait();
    });
    writer_entered.wait();
    require(!tracker->generation(), "an active alias writer appeared idle");
    require(owner.write(base, written) && !tracker->generation(),
        "finishing a second writer made an active alias appear idle");
    allow_finish.set_value();
    parallel.get();
    require(tracker->generation() == 11,
        "overlapping writers lost their individual writes");

    AddressSpace arm32;
    require(arm32.map_page_backings(base, 2 * bytes, permissions, pages,
                AddressSpace::PageMappingMode::Shared) &&
            !tracker->usable() && !tracker->generation(),
        "an ARM32 alias left the aggregate proof usable");
}

void check_deferred_draw_seed()
{
    enum class Outcome { Failed, Rejected, Drawn, CpuDrawn };
    struct Completion {
        bool success;
        std::uint64_t ticket;
        [[nodiscard]] bool succeeded() const { return success; }
        [[nodiscard]] std::uint64_t sequence() const { return ticket; }
    };
    struct Result {
        std::shared_ptr<Completion> completion;
        Outcome value;
    };
    using Receipt = runtime_detail::LazySharedDrawReceipt<Outcome, Result>;
    auto seed = std::make_shared<std::atomic<std::uint32_t>>(3);
    const auto receipt = [&](Outcome outcome, std::uint64_t ticket, std::uint64_t prior) {
        auto observed = std::make_unique<Receipt>();
        observed->seed = seed;
        observed->prior_sequence = prior;
        observed->ticket = std::make_shared<Result>(
            Result { std::make_shared<Completion>(Completion { outcome != Outcome::Failed, ticket }),
                outcome });
        return observed;
    };
    const auto drawn = receipt(Outcome::Drawn, 22, 20);
    {
        constexpr int observer_count = 4;
        std::latch start(observer_count);
        std::array<std::jthread, observer_count> observers;
        for (auto& observer : observers) {
            observer = std::jthread([&] {
                start.arrive_and_wait();
                const auto outcome = drawn->settle();
                require(outcome == Outcome::Drawn && drawn->sequence(outcome) == 22 &&
                    seed->load() == 4, "the first draw was not visible exactly once");
            });
        }
    }
    const auto rejected = receipt(Outcome::Rejected, 23, 22);
    const auto status = rejected->settle();
    require(status == Outcome::Rejected && rejected->sequence(status) == 22,
        "preflight rejection removed the last successful draw");
    require(receipt(Outcome::Failed, 24, 22)->settle() == Outcome::Failed && seed->load() == 4,
        "a rejected or failed draw changed the shared seed");
}

void check_deferred_surface_publication()
{
    constexpr auto page_size = guest_memory_page_size;
    constexpr auto parent_base = 0x10000U, alias_base = 0x30000U;
    constexpr auto permissions = MemoryPermission::Read | MemoryPermission::Write;
    constexpr SurfacePublicationGate::Key key { 1, 2, 3 };
    SurfaceStore surfaces;
    SurfaceStore::Backing backing {
        .id = surfaces.allocate_identifier(), .allocation_size = 2 * page_size,
        .width = 1, .height = 2, .bytes_per_row = page_size, .pixel_format = surface_pixel_format_bgra
    };
    const std::vector pages { std::make_shared<GuestPageBacking>(), std::make_shared<GuestPageBacking>() };
    const auto lease = surfaces.publish_shared_pages(backing, 0, pages,
        SurfaceStore::SharedPageOwnership::NewlyAllocated);
    require(static_cast<bool>(lease), "owned pages failed to publish");
    const auto surface = surfaces.shared_pages(backing.id);
    require(static_cast<bool>(surface), "owned surface was unavailable");
    auto* gate = SurfaceStore::shared_page_publication_gate(*surface);
    require(gate, "owned surface has no deferred gate");
    AddressSpace64 parent, alias;
    require(parent.map_page_backings(parent_base, pages, permissions, page_size,
        { .inheritance = VmInheritance::Copy }, AddressSpace64::MappingMode::Exclusive, false).has_value(),
        "parent copy-inherited mapping failed");
    require(alias.map_page_backings(alias_base, pages, permissions), "shared alias failed to map");

    backing.id = surfaces.allocate_identifier();
    const auto borrowed = surfaces.publish_shared_pages(backing, 0, pages);
    require(static_cast<bool>(borrowed), "wrapped pages failed to publish");
    const auto wrapped = surfaces.shared_pages(backing.id);
    require(wrapped && !SurfaceStore::shared_page_publication_gate(*wrapped), "wrapped surface inherited the owner gate");

    const SurfacePublicationGate::Key peer_key { 4, 2, 5 };
    constexpr auto one_pixel = HostRectangle { 0, 0, 1, 1 };
    constexpr std::uint32_t red_mask = 0x00ff0000;
    constexpr std::uint32_t blue_mask = 0x000000ff;
    constexpr std::uint32_t initial = 0xff123456;
    require(alias.write32(alias_base, initial), "could not seed the shared pixel");
    {
        SurfaceCpuAccessSet ordinary;
        require(SurfaceStore::pin_shared_argb_access(*wrapped, ordinary),
            "ordinary producer could not pin the shared alias");
        require(!gate->try_begin_draw(peer_key, [] { return true; }),
            "a distinct context started a draw while the ordinary producer was pending");
        constexpr std::array red { (initial & ~red_mask) | 0x00780000U, 0U };
        require(SurfaceStore::write_shared_argb(*surface, red, one_pixel),
            "ordinary producer failed to publish its red channel");
    }
    const auto prior_pixel = parent.read32(parent_base);
    require(prior_pixel && *prior_pixel == 0xff783456,
        "other alias did not observe the completed ordinary draw");
    {
        auto draw = gate->try_begin_draw(peer_key, [] { return true; });
        require(draw && !draw.inherits_pending(), "second context failed to reserve after publication");
        const std::array blue { (*prior_pixel & ~blue_mask) | 0x90U };
        draw.accept([&, blue](const auto& authority) {
            return SurfaceStore::publish_deferred_shared_argb(*surface, blue, one_pixel, authority);
        });
        require(!gate->try_begin_draw(key, [] { return true; }),
            "wrong context replaced a pending draw");
        require(alias.read32(alias_base) == 0xff783490,
            "ordered alias draws lost one of the disjoint channel writes");
    }

    unsigned drains = 0;
    const auto defer = [&](std::uint32_t upper, std::uint32_t lower) {
        auto draw = gate->try_begin_draw(key, [] { return true; });
        require(static_cast<bool>(draw), "deferred draw could not reserve its owner gate");
        draw.accept([&, upper, lower](const auto& authority) {
            ++drains;
            auto pixels = std::array { upper, lower };
            // An overlapping wrapper cannot exercise the owned bypass.
            require(!SurfaceStore::publish_deferred_shared_argb(*wrapped, pixels,
                { 0, 0, 1, 2 }, authority), "wrapped surface accepted the owned ROI bypass");
            return SurfaceStore::publish_deferred_shared_argb(*surface, pixels,
                { 0, 0, 1, 2 }, authority);
        });
    };
    defer(0xff123456, 0xff654321);
    defer(0xffabcdef, 0xffabcdef);
    require(drains == 0, "GPU-only draw prepared an early readback");
    require(alias.read32(alias_base) == 0xffabcdef && drains == 1, "first ARM64 alias read did not drain the latest draw once");
    require(parent.read32(parent_base + page_size) == 0xffabcdef && drains == 1, "second alias re-read an already complete draw");

    defer(0xff000001, 0xff000002);
    require(alias.write8(alias_base, 0x33) && drains == 2, "alias store failed to drain before overwriting");
    require(parent.read32(parent_base) == 0xff000033, "post-draw alias CPU change was overwritten");

    defer(0xff000040, 0xff000041);
    const std::array expected { std::byte { 0 }, std::byte { 0x41 } };
    const std::array result { std::byte { 0xde }, std::byte { 0xad } };
    require(alias.compare_exchange(alias_base + page_size - 1, expected, result) && drains == 3, "cross-page compare observed stale aliased pixels");
    require(parent.read8(parent_base + page_size - 1) == 0xde, "CAS first page did not preserve its write");
    require(parent.read8(parent_base + page_size) == 0xad, "CAS second page did not preserve its write");

    defer(0xff000050, 0xff000051);
    const auto child = parent.clone();
    require(child && drains == 4 && child->read32(parent_base) == 0xff000050, "fork snapshot observed stale shared backing");

    defer(0xff000060, 0xff000061);
    const auto exported = parent.share_pages(parent_base, page_size * 2);
    require(exported && drains == 5, "page export did not publish before exposing backing");
    require(alias.read32(alias_base + page_size) == 0xff000061, "exported alias failed to observe published content");

    auto purgable = std::make_shared<VmPurgableObject>();
    for (const auto& page : pages)
        purgable->track_page(page);
    defer(0xff000070, 0xff000071);
    require(purgable->control(vm_purgable::set_state, vm_purgable::empty) && drains == 6, "purgable discard did not drain first");
    require(alias.read32(alias_base) == 0 && alias.read32(alias_base + page_size) == 0, "purgable discard left deferred pixels visible");

    defer(0xff000080, 0xff000081);
    require(purgable->control(vm_purgable::set_state, vm_purgable::volatile_memory) == vm_purgable::empty &&
        purgable->control(vm_purgable::get_state, 0) == vm_purgable::volatile_memory && drains == 7, "purgable refill state ignored a deferred write");

    defer(0xff000090, 0xff000091);
    const auto read = SurfaceStore::read_shared_argb(*wrapped);
    require(read && *read == std::vector<std::uint32_t>({ 0xff000090, 0xff000091 }) && drains == 8, "wrapped read observed stale owner bytes");

    backing.id = surfaces.allocate_identifier();
    const std::vector second_pages { std::make_shared<GuestPageBacking>(), std::make_shared<GuestPageBacking>() };
    const auto second_lease = surfaces.publish_shared_pages(backing, 0, second_pages,
        SurfaceStore::SharedPageOwnership::NewlyAllocated);
    require(static_cast<bool>(second_lease), "second owned surface publication failed");
    const auto second = surfaces.shared_pages(backing.id);
    require(static_cast<bool>(second), "second owned pages were not retained");
    auto* second_gate = SurfaceStore::shared_page_publication_gate(*second);
    require(second_gate && second_gate != gate, "distinct allocations shared a publication gate");

    backing.id = surfaces.allocate_identifier();
    const auto mixed_lease = surfaces.publish_shared_pages(backing, 0, { pages.front(), second_pages.back() });
    require(static_cast<bool>(mixed_lease), "mixed wrapped surface publish failed");
    const auto mixed = surfaces.shared_pages(backing.id);
    require(mixed && !SurfaceStore::shared_page_publication_gate(*mixed), "mixed wrapper incorrectly inherited the first owner gate");
    defer(0xff0000a0, 0xff0000a1);
    auto second_draw = second_gate->try_begin_draw(key, [] { return true; });
    require(static_cast<bool>(second_draw), "second draw failed to reserve its gate");
    second_draw.accept([&](const auto& authority) {
        const std::array pixels { 0xff0000b0U, 0xff0000b1U };
        auto malformed = *second;
        malformed.pages[1] = pages.back();
        return !SurfaceStore::publish_deferred_shared_argb(malformed, pixels, { 0, 0, 1, 2 }, authority) &&
            SurfaceStore::publish_deferred_shared_argb(*second, pixels, { 0, 0, 1, 2 }, authority);
    });
    require(SurfaceStore::read_shared_argb(*mixed) == std::vector<std::uint32_t>({ 0xff0000a0, 0xff0000b1 }) && drains == 9, "mixed wrapped observer did not drain all affected owners");

    auto failure = gate->try_begin_draw(key, [] { return true; });
    require(static_cast<bool>(failure), "failed draw fixture could not reserve a gate");
    failure.accept([](const auto&) { return false; });
    require(!alias.read32(alias_base), "failed drain exposed stale bytes to an alias");
    require(!parent.write32(parent_base, 0), "failed drain allowed subsequent CPU writes");
}

void check_deferred_arm32_import_order()
{
    constexpr auto page_size = guest_memory_page_size;
    constexpr std::uint32_t address = 0x10000U;
    SurfaceStore surfaces;
    const SurfaceStore::Backing backing {
        .id = surfaces.allocate_identifier(), .allocation_size = page_size,
        .width = 1, .height = 1, .bytes_per_row = 4, .pixel_format = surface_pixel_format_bgra
    };
    const auto owned = surfaces.publish_shared_pages(backing, 0,
        { std::make_shared<GuestPageBacking>() }, SurfaceStore::SharedPageOwnership::NewlyAllocated);
    const auto retained = surfaces.shared_pages(backing.id);
    require(owned && retained, "import fixture could not retain an owned surface");
    auto* gate = SurfaceStore::shared_page_publication_gate(*retained);
    require(gate, "import source missed its owned gate");
    auto queued_lease = surfaces.acquire_transport_lease(backing.id);
    require(static_cast<bool>(queued_lease), "FIFO lease fixture could not retain target");
    auto draw = gate->try_begin_draw({ 1, 2, 3 }, [] { return true; });
    require(static_cast<bool>(draw), "import fixture could not reserve draw");

    constexpr std::array pixels { 0xff123456U };
    draw.accept([&](const auto& authority) {
        // Earlier FIFO work can drop its final transport reference. That
        // destructor takes the registry lock before our readback can run.
        auto worker = std::async(std::launch::async, [lease = std::move(queued_lease)]() mutable {
            lease.reset();
        });
        require(worker.wait_for(2s) == std::future_status::ready,
            "ARM32 import held the registry lock while waiting for draw publication");
        worker.get();
        return SurfaceStore::publish_deferred_shared_argb(*retained, pixels,
            { 0, 0, 1, 1 }, authority);
    });

    AddressSpace arm32;
    const auto imported = surfaces.import(arm32, backing.id, address);
    require(imported && arm32.read32(address) == pixels.front(),
        "ARM32 import did not receive the deferred publication");
    require(!SurfaceStore::shared_page_publication_gate(*retained),
        "ARM32 import did not disable the ARM64-only publication gate");
}

void await(const std::shared_ptr<GlesWorkResult>& result)
{
    require(result != nullptr, "worker refused command");
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (!result->ready()) {
        const auto generation = gles_completion_generation();
        if (!result->ready())
            wait_gles_host_activity(generation, 2ms);
        require(std::chrono::steady_clock::now() < until, "worker completion timed out");
    }
    require(result->succeeded(), "worker command failed");
}

constexpr auto native_api = GlesProgramTarget::Api::ExternalMemoryFd;

class NativeTarget final : public GlesProgramTarget {
public:
    NativeTarget(std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface)
        : GlesProgramTarget { std::move(owner), std::move(surface) }
    {
    }
    Api api() const override { return native_api; }
};

class FixedRenderer final : public GlesRenderer {
public:
    explicit FixedRenderer(bool capture_available) : capture_available_ { capture_available } { }
    bool cpu_only {};
    GlesProgramTarget::Api program_target_api() const override
    {
        return cpu_only ? GlesProgramTarget::Api::None : native_api;
    }
    std::shared_ptr<GlesProgramTarget> capture_program_target(
        std::shared_ptr<HostSurface> surface, bool) override
    {
        if (!capture_available_)
            throw std::runtime_error { "target capture unsupported" };
        return std::make_shared<NativeTarget>(shared_from_this(), std::move(surface));
    }
    bool draw(DisplayFrame&, GlesRenderTargetKey, std::span<const GlesRasterVertex>,
        std::uint32_t, const GlesRasterState&) override { return false; }
    bool flush(GlesRenderTargetKey target) override
    {
        flushed = target;
        return !fail_flush;
    }
    std::optional<GlesRenderTargetKey> flushed;
    bool fail_flush {};
    bool finish(GlesRenderTargetKey) override { return true; }
    bool synchronize(DisplayFrame& frame, GlesRenderTargetKey,
        std::optional<HostRectangle>*, ReadbackStamp* stamp) override
    {
        ++readbacks;
        if (!native_pixels.empty()) {
            frame.pixels = std::exchange(native_pixels, {});
            if (stamp)
                *stamp = { 1, 1, readbacks };
        }
        if (after_capture)
            std::exchange(after_capture, {})();
        return true;
    }
    void invalidate(GlesRenderTargetKey) override { }
    bool release(std::span<const GlesRenderTargetKey>) override { return true; }
    bool release_owner(std::uint64_t) override { return true; }
    std::string_view name() const override { return "private target fixture"; }
    bool accelerated() const override { return true; }
    bool software_fallback_allowed() const override { return true; }
    PerfFallbackReason failure_reason() const override { return PerfFallbackReason::None; }
    std::uint64_t readbacks {};
    std::vector<std::uint32_t> native_pixels;
    std::function<void()> after_capture;
private:
    bool capture_available_;
};

class Renderer : public GlesProgramRenderer {
public:
    std::optional<Limits> limits() override { return Limits {}; }
    LinkResult link(std::uint32_t, std::string_view, std::string_view,
        const std::map<std::string, std::uint32_t, std::less<>>&) override
    {
        return { .linked = true };
    }
    bool erase(std::uint32_t) override { return true; }
    bool contains(std::uint32_t) const override { return true; }
    std::optional<std::array<std::int32_t, 3>> precision(
        std::uint32_t, std::uint32_t) override { return {}; }
    bool draw(const DisplayFrame& frame, GlesRenderTargetKey,
        const GlesProgramDraw&, std::uint32_t, const GlesRasterState&) override
    {
        frame_ = frame;
        return true;
    }
    GlesProgramTarget::Identity program_target_identity() const override
    {
        return { native_api, {} };
    }
    bool draw_shared_target(const DisplayFrame& frame, GlesRenderTargetKey,
        const GlesProgramDraw& draw, std::uint32_t, const GlesRasterState&,
        std::shared_ptr<GlesProgramTarget> input) override
    {
        const auto& surface = input->surface();
        auto pixels = surface->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels;
        if (!draw.feedback_samples.empty())
            pixels.front() ^= 0xff;
        else if (!draw.resident_samples.empty()) {
            const auto& sample = draw.resident_samples.front();
            if (!sample.lifetime || sample.surface->pixel_generation() != sample.generation)
                return false;
            pixels = sample.surface->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels;
        } else
            ++pixels.front();
        surface->replace_cpu(std::move(pixels));
        frame_ = frame;
        frame_.host_surface = surface;
        return true;
    }
    bool readback(DisplayFrame& frame, GlesRenderTargetKey) override
    {
        frame = frame_;
        return true;
    }
    bool readback_scissored(DisplayFrame& frame, GlesRenderTargetKey key,
        const std::array<std::int32_t, 4>& scissor,
        std::optional<HostRectangle>& region) override
    {
        if (frame_.width == 1 && frame_.height == 1 &&
            scissor == std::array<std::int32_t, 4>{0, 0, 1, 1})
            return GlesProgramRenderer::readback_scissored(frame, key, scissor, region);
        if (frame_.width != 2 || frame_.height != 1 ||
            scissor != std::array<std::int32_t, 4>{1, 0, 1, 1})
            return false;
        region = HostRectangle {1, 0, 1, 1};
        frame = DisplayFrame {1, 1, 0, {frame_.pixels[1]}};
        return true;
    }
    std::string_view name() const override { return "retained target fixture"; }
protected:
    DisplayFrame frame_;
};

// No native GL calls. Mirror the worker contract that only the last accepted
// sequence may extend or publish an attachment. A draw consumes the resident
// generation captured by the guest thread, just like the EGL importer.
class DeferredRenderer final : public Renderer, public GlesDeferredCpuRenderer {
public:
    bool supports_feedback_samples(bool) const noexcept override { return true; }
    static inline std::atomic_uint readbacks {}, flushes {}, discards {};
    static inline std::atomic_bool fail_flush {};
    bool flush_commands() override
    {
        ++flushes;
        return !fail_flush.exchange(false);
    }
    struct Lease final : GlesDeferredTexture {
        GlesRenderTargetKey key;
        std::uint64_t sequence;
    };
    std::shared_ptr<GlesDeferredTexture> lease_texture(const GlesDeferredCpuRenderer& consumer,
        GlesRenderTargetKey key, std::uint64_t sequence, std::uint32_t width,
        std::uint32_t height, bool, const GlesProgramDraw&) override
    {
        if (&consumer != this || width != 2 || height != 2 || !sequence)
            return {};
        auto lease = std::make_shared<Lease>();
        lease->key = key;
        lease->sequence = sequence;
        return lease;
    }
    struct DrawInput {
        std::uintptr_t snapshot;
        std::vector<float> color;
        std::vector<std::uint16_t> indices;
        GlesProgramDraw::Attribute attribute;
    };
    static inline std::vector<DrawInput> inputs;
    bool draw_shared_target(const DisplayFrame& frame, GlesRenderTargetKey key,
        const GlesProgramDraw& draw, std::uint32_t mode, const GlesRasterState& state,
        std::shared_ptr<GlesProgramTarget> input) override
    {
        if (draw.program == 98)
            throw std::runtime_error("mock private producer threw");
        if (draw.program == 99)
            return false;
        if (draw.program == 20) {
            inputs.push_back({ reinterpret_cast<std::uintptr_t>(draw.state),
                draw.state->uniforms.at(0).values, draw.indices, draw.attributes.at(0) });
        }
        if (!draw.deferred_samples.empty()) {
            const auto& sample = draw.deferred_samples.front();
            const auto lease = std::dynamic_pointer_cast<Lease>(sample.texture);
            if (!sample.producer || !lease || lease->sequence != sequence_ || lease->key != key_)
                return false;
            input->surface()->replace_cpu(pixels_.pixels);
            frame_ = frame;
            frame_.host_surface = input->surface();
            return true;
        }
        if (draw.program == 17 && draw.textures[0]) {
            const auto* texture = state.resources->texture(draw.textures[0]);
            if (!texture || !texture->levels.contains(0))
                return false;
            const auto pixels = texture->levels.at(0).pixels();
            input->surface()->replace_cpu(pixels);
            frame_ = frame;
            frame_.host_surface = input->surface();
            return true;
        }
        return Renderer::draw_shared_target(frame, key, draw, mode, state, std::move(input));
    }
    bool draw(const DisplayFrame& frame, GlesRenderTargetKey key, const GlesProgramDraw& draw,
        std::uint32_t mode, const GlesRasterState& raster) override
    {
        if (draw.program == 99 || !Renderer::draw(frame, key, draw, mode, raster))
            return false;
        if (draw.program == 17 && draw.textures[0]) {
            const auto* texture = raster.resources->texture(draw.textures[0]);
            if (!texture || !texture->levels.contains(0))
                return false;
            const auto pixels = texture->levels.at(0).pixels();
            frame_.pixels.assign(pixels.begin(), pixels.end());
        }
        if (!draw.feedback_samples.empty())
            frame_.pixels.front() ^= 0xff;
        if (draw.program == 18 && !frame_.pixels.empty())
            ++frame_.pixels.front();
        return true;
    }

    GlesDeferredDrawStatus draw_deferred_cpu(const DisplayFrame& input, GlesRenderTargetKey key,
        const GlesProgramDraw& draw, std::uint32_t, const GlesRasterState& raster,
        std::uint64_t previous, std::uint64_t sequence) override
    {
        if (draw.program == 98 || (poisoned_ && key == key_)) {
            key_ = key;
            sequence_ = sequence;
            poisoned_ = true;
            return GlesDeferredDrawStatus::Failed;
        }
        if (draw.clear_argb == 0xffdead01)
            return GlesDeferredDrawStatus::Failed;
        if (draw.clear_argb == 0xffdead02)
            throw std::runtime_error("mock replacement failed");
        if (draw.program == 18 || draw.program == 99 || draw.clear_argb == 0xffbadbad ||
            (sequence_ && (previous != sequence_ || key != key_)))
            return GlesDeferredDrawStatus::Rejected;
        if (!sequence_) {
            pixels_ = input;
            if (pixels_.pixels.empty())
                pixels_.pixels.resize(input.width * input.height);
        }
        if (draw.clear_argb) {
            clear_gles_frame(pixels_, *draw.clear_argb, raster.color_mask,
                raster.scissor_enabled ? std::optional(raster.scissor_box) : std::nullopt,
                raster.render_target_inverted_vertical);
        } else if (!draw.feedback_samples.empty()) {
            pixels_.pixels.front() ^= 0xff;
        } else {
            if (draw.resident_samples.size() != 1 || draw.indices.size() != 3)
                return GlesDeferredDrawStatus::Rejected;
            const auto& sample = draw.resident_samples.front();
            if (!sample.lifetime || sample.surface->pixel_generation() != sample.generation)
                return GlesDeferredDrawStatus::Failed;
            const auto* sampler = draw.state->uniform_at(0);
            if (sample.unit != static_cast<unsigned>(sampler ? sampler->integer.value_or(0) : 0))
                return GlesDeferredDrawStatus::Failed;
            if (sample.producer)
                pixels_.pixels = sample.surface->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels;
            else
                pixels_.pixels.front() = 0xff123456U + static_cast<unsigned>(sample.unit);
        }
        sequence_ = sequence;
        key_ = key;
        return GlesDeferredDrawStatus::Drawn;
    }

    bool readback_deferred_cpu(DisplayFrame& frame, GlesRenderTargetKey key,
        std::uint64_t sequence, HostRectangle& area) override
    {
        ++readbacks;
        if (!sequence_ || sequence != sequence_ || key != key_ || pixels_.pixels.front() == 0xffdead04)
            return false;
        frame = std::move(pixels_);
        area = { 0, 0, frame.width, frame.height };
        sequence_ = 0;
        return true;
    }

    bool discard_deferred_cpu(GlesRenderTargetKey key, std::uint64_t sequence) override
    {
        if (!sequence_ || sequence != sequence_ || key != key_)
            return false;
        sequence_ = 0;
        if (std::exchange(poisoned_, false)) {
            ++discards;
            return true;
        }
        return pixels_.pixels.front() != 0xffdead03;
    }

private:
    bool poisoned_ {};
    DisplayFrame pixels_;
    GlesRenderTargetKey key_ {};
    std::uint64_t sequence_ {};
};

void check_private_target(GlesProgramWorker& worker, const GlesProgramDraw& draw,
    const SurfaceStore& surfaces)
{
    auto renderer = std::make_shared<FixedRenderer>(true);
    auto surface = renderer->create_surface({}, { .width = 1, .height = 1 });
    auto storage = std::make_shared<int>();
    const std::weak_ptr<int> retained = storage;
    const auto prepare = [&] {
        std::size_t bytes {};
        auto prepared = worker.prepare_draw(DisplayFrame { 1, 1, 0, {} },
            surface->key(), draw, 0, {}, 3, bytes, true, true, surfaces);
        require(prepared && worker.can_capture_private_target(*prepared),
            "could not prepare a private target with frozen sampler inputs");
        return prepared;
    };
    auto first = prepare();
    auto second = prepare();
    std::promise<void> start;
    auto permit = start.get_future().share();
    auto earlier = enqueue_gles_host_work(0, [surface, permit](DisplayFrame&) {
        permit.wait();
        surface->replace_cpu({ 17 });
        return true;
    });
    require(earlier != nullptr, "worker did not admit the earlier write");
    auto one = worker.enqueue_private_draw(first, renderer, surface, storage);
    auto two = worker.enqueue_private_draw(second, renderer, surface, storage);
    require(one && two && worker.enqueue_private_draw(first, renderer, surface, storage) == one,
        "private draw admission was not idempotent");
    require(earlier->sequence() + 1 == one->sequence() && one->sequence() + 1 == two->sequence() &&
            worker.issuer_boundary(3) == two->sequence() && !worker.issuer_ready(3),
        "private draw capture and publication did not share their FIFO command");
    storage.reset();
    require(!retained.expired(), "queued private draw did not retain the fixed target storage");
    start.set_value();
    await(one);
    await(two);
    require(one->frame.host_surface == surface && two->frame.host_surface == surface &&
            one->frame.pixels.empty() && two->frame.pixels.empty() && worker.issuer_ready(3) &&
            surface->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels == std::vector { 19U },
        "fused draws did not publish the preceding write and both draws in order");
    await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
    require(retained.expired(), "finished private draw retained the fixed target storage");

    auto unavailable = std::make_shared<FixedRenderer>(false);
    auto failed = worker.enqueue_private_draw(prepare(), unavailable, surface, std::make_shared<int>());
    await(failed);
    require(!failed->frame.host_surface && failed->frame.pixels.empty() && worker.collect_errors().empty() &&
            surface->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels == std::vector { 19U },
        "failed native capture executed the draw or prevented CPU fallback");
    auto cpu = surface->snapshot_cpu(PerfCpuMapReason::Internal).frame;
    auto fallback = worker.prepare_cpu_draw(cpu, surface->key(), draw, 0, {}, 3, surfaces);
    require(fallback != nullptr, "could not prepare CPU fallback after failed capture");
    auto result = worker.enqueue_draw(fallback, GlesProgramWorker::DrawOutput::CpuFrame);
    await(result);
    require(result->frame.pixels == std::vector { 19U }, "CPU fallback lost the target pixels");
}

void check_clip_position()
{
    constexpr std::string_view source =
        "#version 100\r\nattribute highp vec4 vertex_position;"
        "uniform highp mat4 vertex_matrix; varying highp vec2 xy;"
        "void main(){gl_Position=vertex_matrix*vertex_position;xy=gl_Position.xy;}";
    const auto clip = gles_clip_position_attribute(source);
    require(clip && clip->matrix_position && clip->name == "vertex_position",
        "stock matrix shader has no certified clip position");
    for (const auto shader : {
            "attribute vec4 p;void main(){gl_Position=p;// hidden\rgl_Position=-p;\n}",
            "attribute vec4 p;void main(){gl_Position=p;gl_Position.y+=1.0;}",
            "attribute vec4 p;void main(){if(true)return;gl_Position=p;}",
            "attribute vec4 p;void main(){vec4 p=vec4(0.0);gl_Position=p;}",
            "#define p q\nattribute vec4 p;void main(){gl_Position=p;}" }) {
        require(!gles_clip_position_attribute(shader), "unsafe shader certified for partial readback");
    }
}

void check()
{
    check_clip_position();
    configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
        return std::make_unique<Renderer>();
    });
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    auto worker = GlesProgramWorker::begin_create(init);
    require(worker && init, "worker initialization was refused");
    await(init->completion);
    worker->complete_initialization(std::move(init->value));
    init.reset();
    GlesProgramState::Program program;
    GlesProgramDraw draw { .state = &program };
    SurfaceStore surfaces;
    check_private_target(*worker, draw, surfaces);
    const auto submit = [&](std::uint32_t pixel, std::size_t issuer) {
        std::size_t bytes {};
        const auto prepared = worker->prepare_draw(DisplayFrame { 1, 1, 0, {pixel} },
            {}, draw, 0, {}, issuer, bytes, false, false, surfaces);
        require(prepared != nullptr, "could not reserve draw");
        return worker->enqueue_draw(prepared, GlesProgramWorker::DrawOutput::CpuFrame);
    };

    auto first = submit(0x11223344, 1);
    auto second = submit(0xffaabbcc, 2);
    await(first);
    await(second);
    require(first->frame.pixels == std::vector<std::uint32_t> {0x11223344} &&
        second->frame.pixels == std::vector<std::uint32_t> {0xffaabbcc},
        "overlapping draws returned the wrong target contents");
    first.reset();
    second.reset();

    {
        DisplayFrame input {2, 1, 0, {0x11, 0x22}};
        GlesRasterState raster;
        raster.scissor_enabled = true;
        raster.scissor_box = {1, 0, 1, 1};
        std::size_t bytes {};
        const auto ordinary = worker->prepare_draw(input, {}, draw, 0, raster,
            1, bytes, false, false, surfaces);
        require(ordinary != nullptr, "could not prepare ordinary scissored draw");
        const auto full = worker->enqueue_draw(ordinary, GlesProgramWorker::DrawOutput::CpuFrame);
        await(full);
        require(full->frame.pixels == input.pixels &&
            !GlesProgramWorker::cpu_draw_readback_region(*ordinary),
            "ordinary draw lost pixels outside its scissor");

        const auto* allocation = input.pixels.data();
        const auto owned = worker->prepare_cpu_draw(input, {}, draw, 0, raster, 2, surfaces);
        require(owned && GlesProgramWorker::cpu_draw_baseline(*owned).data() == allocation,
            "worker did not take ownership of the CPU input");
        const auto compact = worker->enqueue_draw(owned, GlesProgramWorker::DrawOutput::CpuFrame);
        await(compact);
        const auto region = GlesProgramWorker::cpu_draw_readback_region(*owned);
        const auto baseline = GlesProgramWorker::take_cpu_draw_baseline(*owned);
        require(region && region->x == 1 && region->y == 0 &&
            region->width == 1 && region->height == 1 &&
            compact->frame.width == 1 && compact->frame.height == 1 &&
            compact->frame.pixels == std::vector<std::uint32_t> {0x22} &&
            baseline.data() == allocation && baseline == std::vector<std::uint32_t> {0x11, 0x22},
            "owned draw lost its compact output or original CPU baseline");
    }

    {
        HostSurface surface({}, { .width = 2, .height = 1 });
        std::vector<std::uint32_t> pixels { 0x11, 0x22 };
        const auto* allocation = pixels.data();
        auto baseline = surface.replace_cpu_retained(std::move(pixels));
        require(baseline && baseline->pixels.data() == allocation,
            "publishing an immutable CPU image copied its allocation");
        const std::weak_ptr<const DisplayFrame> previous = baseline;
        {
            const auto mapping = surface.map_cpu(false);
            require(mapping.frame().pixels.data() == allocation,
                "const mapping did not use the current retained pixels");
        }
        auto invalid = surface.replace_cpu_retained({0x99});
        require(!invalid && surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels == baseline->pixels,
            "an invalid new frame displaced the current pixels");

        GlesRasterState raster;
        raster.scissor_enabled = true;
        raster.scissor_box = {1, 0, 1, 1};
        auto prepared = worker->prepare_cpu_draw(baseline, {}, draw, 0, raster, 1, surfaces, 7);
        require(prepared && GlesProgramWorker::cpu_draw_baseline(*prepared).data() == allocation,
            "worker did not share the retained baseline allocation");
        baseline.reset();
        std::promise<void> start_draw;
        auto permit = start_draw.get_future().share();
        const auto blocker = enqueue_gles_host_work(0, [permit](DisplayFrame&) {
            permit.wait();
            return true;
        });
        require(blocker != nullptr, "worker did not admit the blocking command");
        auto compact = worker->enqueue_draw(prepared, GlesProgramWorker::DrawOutput::CpuFrame);
        {
            auto mapping = surface.map_cpu(true);
            mapping.frame().pixels[1] = 0x33;
        }
        start_draw.set_value();
        await(compact);
        require(!previous.expired() && compact->frame.pixels == std::vector<std::uint32_t> {0x22},
            "a later surface write changed a retained frame in flight");
        auto writable = GlesProgramWorker::take_cpu_draw_baseline(*prepared);
        writable[0] = 0xff;
        require(GlesProgramWorker::cpu_draw_baseline(*prepared)[0] == 0x11 &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                    std::vector<std::uint32_t> {0x11, 0x33},
            "a retained frame was mutable or lost the later surface write");
        compact.reset();
        prepared.reset();
        await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
        require(previous.expired(), "the superseded image survived its completed draw");
    }

    {
        // A native OpenGlesHle target can capture CPU pixels after preparation.
        // Two 2048² targets plus their readback scratch exceed the 64 MiB cap.
        const DisplayFrame empty { 2048, 2048, 0, {} };
        std::size_t bytes {};
        const auto prepare = [&] {
            return worker->prepare_draw(empty, {}, draw, 0, {}, 1, bytes, true, true, surfaces);
        };
        auto reserved = prepare();
        require(reserved && bytes >= 2 * 2048 * 2048 * sizeof(std::uint32_t) && !prepare(),
            "native target bypassed retained snapshot credit");
        auto fifo = worker->prepare_draw(empty, {}, draw, 0, {}, 2, bytes, true, true, surfaces,
            GlesProgramWorker::TargetCapture::PrivateFifo);
        require(fifo && bytes < 2048 * 2048 * sizeof(std::uint32_t),
            "in-place FIFO target reserved a retained snapshot");
        // An existing CPU image makes fused capture ineligible even if requested.
        auto split = empty;
        split.pixels.resize(std::size_t { split.width } * split.height);
        require(!worker->prepare_draw(split, {}, draw, 0, {}, 3, bytes, true, true, surfaces,
                    GlesProgramWorker::TargetCapture::PrivateFifo),
            "split capture kept the private FIFO discount");
        reserved.reset();
        require(bool(prepare()), "native target did not release preparation credit");
    }

    {
        constexpr std::uint32_t extent = 3000;
        HostSurface surface({}, { .width = extent, .height = extent });
        auto frame = surface.replace_cpu_retained(
            std::vector<std::uint32_t>(std::size_t {extent} * extent));
        auto reserved = worker->prepare_cpu_draw(frame, {}, draw, 0, {}, 1, surfaces);
        auto refused = worker->prepare_cpu_draw(frame, {}, draw, 0, {}, 2, surfaces);
        require(reserved && !refused, "the retained CPU input bypassed its 64 MiB preparation credit");
        reserved.reset();
        auto admitted = worker->prepare_cpu_draw(frame, {}, draw, 0, {}, 2, surfaces);
        require(admitted != nullptr, "retiring the retained input did not return its credit");
    }

    {
        HostSurface surface({}, { .width = 4, .height = 2 });
        auto initial_frame = surface.replace_cpu_retained({1, 2, 3, 4, 5, 6, 7, 8});
        const auto* storage = initial_frame->pixels.data();
        const std::weak_ptr<const DisplayFrame> retired = initial_frame;
        const auto accept = [] { return true; };
        const std::array compact { 102U, 103U, 106U, 107U };
        auto next = surface.replace_cpu_retained_region({1, 0, 2, 2}, compact, std::move(initial_frame), accept);
        require(next && next->pixels.data() == storage && retired.expired(),
            "a detached compact draw copied storage or kept its old weak publication alive");
        require(next->pixels == std::vector<std::uint32_t> {1, 102, 103, 4, 5, 106, 107, 8},
            "compact host pixels were placed in the wrong rows");
        const auto active_reader = next;
        const std::array next_compact { 215U, 216U };
        const auto generation = surface.cpu_generation();
        const auto rejected = surface.replace_cpu_retained_region(
            {2, 1, 2, 1}, next_compact, next, [] { return false; });
        require(!rejected && surface.cpu_generation() == generation &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels == active_reader->pixels,
            "a rejected guest write updated the host snapshot or damage");
        auto latest = surface.replace_cpu_retained_region(
            {2, 1, 2, 1}, next_compact, std::move(next), accept);
        require(latest && latest->pixels.data() != storage && active_reader->pixels[6] == 107 &&
                    latest->pixels == std::vector<std::uint32_t> {1, 102, 103, 4, 5, 106, 215, 216},
            "a retained reader observed a later partial write");
        surface.replace_cpu(std::vector<std::uint32_t>(8, 0));
        const auto displaced = surface.replace_cpu_retained_region(
            {2, 1, 2, 1}, next_compact, std::move(latest), accept);
        require(displaced && displaced->pixels[0] == 1 && displaced->pixels[7] == 216,
            "a displaced baseline did not reconstruct its original frame");
    }

    // Program linking reserves the full result budget. A completed draw's
    // issuer still exists, but its observed pixels must release their credit.
    const auto link = worker->enqueue_link(3, "", "", {});
    require(link != nullptr, "completed draw kept the program link budget");
    await(link->completion);
    require(link->value.result.linked, "new program did not link");
}
void check_resident_hint_cache()
{
    using namespace runtime_detail::lazy_shared_resident;
    Hints cache;
    SurfacePublicationGate gate;
    auto worker = std::make_shared<int>();
    int context = 0;
    const auto binding = [&](int identity) -> Binding {
        return { std::make_shared<int>(identity), worker, &context, &gate, 4, false };
    };
    const auto first = binding(2);
    const auto second = binding(3);
    const auto third = binding(4);
    cache.remember(first, 5, 12);
    cache.remember(second, 5, 13);
    require(cache.sequence(first, 5) == 12 && cache.sequence(second, 5) == 13 &&
            !cache.sequence(first, 6) && !cache.sequence(first, std::nullopt),
        "resident hint did not match both bindings and the stable generation");
    auto flipped = second;
    flipped.inverted = true;
    require(!cache.sequence(flipped, 5), "resident hint crossed attachment orientation");
    cache.remember(third, 5, 14);
    std::vector<Binding> extra;
    for (int i = 0; i < 13; ++i) {
        extra.push_back(binding(5 + i));
        cache.remember(extra.back(), 5, 15);
    }
    require(cache.sequence(first, 5) == 12, "resident cache evicted before sixteen bindings");
    cache.remember(binding(18), 5, 16);
    require(!cache.sequence(first, 5) && cache.sequence(second, 5) == 13,
        "resident cache failed to bound retention to sixteen bindings");
    cache.discard_context(&context);
    require(!cache.sequence(second, 5) && !cache.sequence(third, 5),
        "destroyed context retained resident hints");
}

void check_resident_egl_orientation(const std::shared_ptr<GlesProgramWorker>& worker,
    const GlesProgramWorker::LinkedProgram& link, bool inverted)
{
    using namespace runtime_detail::lazy_shared_resident;
    constexpr std::uint32_t width = 8, height = 8, pitch = 64;
    constexpr auto owner_base = 0x20000U, alias_base = 0x30000U;
    constexpr auto permissions = MemoryPermission::Read | MemoryPermission::Write;
    SurfaceStore surfaces;
    const SurfaceStore::Backing backing { .id = surfaces.allocate_identifier(),
        .allocation_size = height * pitch, .width = width, .height = height,
        .bytes_per_row = pitch, .pixel_format = surface_pixel_format_bgra };
    const std::vector pages { std::make_shared<GuestPageBacking>() };
    const auto lease = surfaces.publish_shared_pages(backing, 0, pages,
        SurfaceStore::SharedPageOwnership::NewlyAllocated);
    const auto shared = surfaces.shared_pages(backing.id);
    require(lease && shared, "could not allocate resident EGL test backing");
    auto* tracker = SurfaceStore::shared_page_tracker(*shared);
    auto* gate = SurfaceStore::shared_page_publication_gate(*shared);
    AddressSpace64 owner, alias;
    require(tracker && gate && owner.map_page_backings(owner_base, pages, permissions)
            && alias.map_page_backings(alias_base, pages, permissions),
        "could not map physical aliases for resident EGL test");
    const Binding binding { std::make_shared<int>(), worker, &link, gate,
        tracker->publication(), inverted };
    Hints cache;
    const HostSurfaceKey key { allocate_gles_renderer_owner(), 1 };
    const SurfacePublicationGate::Key gate_key { key.owner, key.surface, 1 };
    constexpr HostRectangle full { 0, 0, width, height };
    const auto full_input = std::make_shared<DisplayFrame>(
        DisplayFrame { width, height, 0, std::vector<std::uint32_t>(width * height, 0xff123456) });
    const auto resident = std::make_shared<DisplayFrame>(DisplayFrame { width, height, 0, {} });
    GlesProgramState::Program state;
    GlesProgramDraw draw;
    draw.program = 17;
    draw.state = &state;
    draw.dither_enabled = false;
    draw.vertex_count = 6;
    draw.indices = { 0, 1, 2, 2, 1, 3 };
    draw.attributes.resize(2);
    auto& position = draw.attributes[0];
    position.location = link.result.attributes.at("p");
    position.type = gles_abi::float_type;
    position.size = 2;
    position.stride = 2 * sizeof(float);
    constexpr std::array<float, 8> quad { -1, -1, 1, -1, -1, 1, 1, 1 };
    const auto vertices = std::as_bytes(std::span { quad });
    position.client.assign(vertices.begin(), vertices.end());
    auto& color = draw.attributes[1];
    color.location = link.result.attributes.at("c");
    color.value = { 1, 0, 0, 1 };
    GlesRasterState raster;
    raster.viewport_width = width;
    raster.viewport_height = height;
    raster.render_target_inverted_vertical = inverted;
    const auto enqueue = [&](const auto& frame, std::uint64_t previous) {
        const auto prepared = worker->prepare_cpu_draw(frame, key, draw,
            gles_abi::triangles, raster, 0, surfaces, previous);
        require(static_cast<bool>(prepared), "could not prepare resident EGL draw");
        auto issue = worker->enqueue_deferred_cpu_draw(prepared);
        require(static_cast<bool>(issue), "could not submit resident EGL draw");
        await(issue->completion);
        return issue;
    };
    std::shared_ptr<GlesProgramWorker::PreparedDraw> held;
    const auto publish = [&](const auto& frame, std::uint64_t predecessor, HostRectangle expected_roi) {
        const auto generation = tracker->generation();
        auto reservation = gate->try_begin_draw(gate_key,
            [&] { return tracker->generation() == generation; });
        require(reservation && !reservation.inherits_pending(), "could not reserve the resident EGL gate");
        const auto issued = enqueue(frame, predecessor);
        require(issued->value == GlesDeferredDrawStatus::Drawn, "live resident EGL input was rejected");
        const auto sequence = issued->completion->sequence();
        reservation.accept([&](const auto& authority) {
            const auto read = worker->enqueue_deferred_cpu_readback(key, sequence, width, height);
            require(static_cast<bool>(read), "resident EGL readback could not queue");
            await(read->completion);
            require(read->value == expected_roi, "resident EGL output has the wrong compact ROI");
            if (!SurfaceStore::publish_deferred_shared_argb(*shared, read->completion->frame.pixels,
                    read->value, authority))
                return false;
            const auto published_generation = tracker->generation();
            require(published_generation.has_value(), "published surface generation is unstable");
            cache.remember(binding, *published_generation, sequence);
            return true;
        });
        if (!predecessor) {
            auto sample = draw;
            sample.program = 16;
            sample.attributes.resize(1);
            sample.attributes.front().location = 0;
            GlesSamplerState sampler;
            sampler.min_filter = sampler.mag_filter = gles_abi::nearest;
            require(!worker->sample_deferred(sample, 0, sampler, *worker, key, sequence + 1,
                        width, height, inverted) &&
                    !worker->sample_deferred(sample, 0, sampler, *worker, key, sequence,
                        width, height, !inverted) &&
                    worker->sample_deferred(sample, 0, sampler, *worker, key, sequence,
                        width, height, inverted), "lease accepted stale sequence or orientation");
            auto output = raster;
            output.scissor_enabled = false;
            held = worker->prepare_cpu_draw(full_input, { allocate_gles_renderer_owner(), 1 },
                sample, gles_abi::triangles, output, 0, surfaces);
            require(bool(held), "prepare held IOSurface packet");
        }
        require(alias.read32(alias_base).has_value(), "guest alias did not publish the resident draw");
        await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
        return sequence;
    };
    const auto first = publish(full_input, 0, full);
    require(cache.sequence(binding, tracker->generation()) == first,
        "successful full readback did not supply an exact resident hint");
    raster.scissor_enabled = true;
    raster.scissor_box = { 0, 0, width, height / 2 };
    color.value = { 0, 1, 0, 1 };
    const auto band_y = inverted ? 0U : height / 2;
    const HostRectangle band { 0, static_cast<std::int32_t>(band_y), width, height / 2 };
    const auto second = publish(resident, first, band);
    // A prepared reader can enter the FIFO after a subsequent producer
    // submission. Its lease must still name the original full-red image.
    auto original = worker->enqueue_draw(held, GlesProgramWorker::DrawOutput::CpuFrame);
    await(original);
    require(original->frame.pixels == std::vector<std::uint32_t>(width * height, 0xffff0000U),
        "producer rewrite changed an outstanding texture lease");
    held.reset();
    original.reset();
    const auto outside = inverted ? height - 1 : 0;
    const auto verify = [&](std::uint32_t band_color, bool mutated) {
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                auto expected = y >= band_y && y < band_y + height / 2 ? band_color : 0xffff0000U;
                if (mutated && y == outside && x < 2)
                    expected = 0xff654321U;
                require(alias.read32(alias_base + y * pitch + x * 4) == expected,
                    "resident EGL readback changed a logical pixel outside the write");
            }
        }
    };
    verify(0xff00ff00U, false);
    require(owner.write32(owner_base + outside * pitch, 0xff654321U) &&
            alias.write32(alias_base + outside * pitch + 4, 0xff654321U) &&
            !cache.sequence(binding, tracker->generation()),
        "owner or alias write failed to invalidate the resident hint");
    const auto fresh_frame = [&] {
        auto pixels = SurfaceStore::read_shared_argb(*shared);
        require(pixels.has_value(), "could not capture fresh resident EGL CPU baseline");
        return std::make_shared<DisplayFrame>(DisplayFrame { width, height, 0, std::move(*pixels) });
    };
    const auto third = publish(fresh_frame(), 0, band);
    require(third != second && cache.sequence(binding, tracker->generation()) == third,
        "CPU baseline arrived with the wrong resident predecessor");
    verify(0xff00ff00U, true);

    for (unsigned i = 0; i < 9; ++i) {
        const HostSurfaceKey other { allocate_gles_renderer_owner(), 1 };
        auto prepared = worker->prepare_cpu_draw(full_input, other, draw,
            gles_abi::triangles, raster, 0, surfaces);
        require(static_cast<bool>(prepared), "could not prepare a resident eviction target");
        await(worker->enqueue_draw(prepared, GlesProgramWorker::DrawOutput::CpuFrame));
    }
    require(cache.sequence(binding, tracker->generation()) == third &&
            enqueue(resident, third)->value == GlesDeferredDrawStatus::Rejected,
        "an evicted EGL attachment did not reject its unchanged backing hint");
    verify(0xff00ff00U, true);
    auto retained = worker->enqueue_draw(held, GlesProgramWorker::DrawOutput::CpuFrame);
    await(retained);
    require(retained->frame.pixels == fresh_frame()->pixels,
        "eviction invalidated a queued texture lease or flipped its untouched rows");
    held.reset();
    color.value = { 0, 0, 1, 1 };
    const auto fallback = worker->prepare_cpu_draw(fresh_frame(), key, draw,
        gles_abi::triangles, raster, 0, surfaces);
    require(static_cast<bool>(fallback), "could not prepare fallback after EGL eviction");
    const auto work = worker->enqueue_draw(fallback, GlesProgramWorker::DrawOutput::CpuFrame);
    await(work);
    require(GlesProgramWorker::cpu_draw_readback_region(*fallback) == band &&
            SurfaceStore::write_shared_argb(*shared, work->frame.pixels, band, {},
                SurfaceStore::ArgbSource::Rectangle),
        "EGL eviction fallback lost its compact output geometry");
    verify(0xff0000ffU, true);

    // Invalid primitive mode fails inside the driver, after FBO mutation.
    // An unrelated ordinary target must remain usable before exact discard.
    auto invalid = worker->prepare_cpu_draw(full_input, key, draw, UINT32_MAX, raster, 0, surfaces);
    const auto failed = worker->enqueue_deferred_cpu_draw(invalid);
    await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
    require(failed && failed->value == GlesDeferredDrawStatus::Failed &&
            !failed->completion->succeeded(), "EGL failure fixture did not mutate");
    const HostSurfaceKey independent { allocate_gles_renderer_owner(), 1 };
    auto other_draw = worker->prepare_cpu_draw(full_input, independent, draw,
        gles_abi::triangles, raster, 0, surfaces);
    await(worker->enqueue_draw(other_draw, GlesProgramWorker::DrawOutput::CpuFrame));
    const auto failed_sequence = failed->completion->sequence();
    auto wrong = worker->enqueue_discard_deferred_cpu(key, failed_sequence + 1);
    await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
    require(wrong && !wrong->succeeded(), "EGL accepted stale discard");
    auto quarantined = worker->prepare_cpu_draw(full_input, key, draw,
        gles_abi::triangles, raster, 0, surfaces);
    auto blocked = worker->enqueue_draw(quarantined, GlesProgramWorker::DrawOutput::CpuFrame);
    await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
    require(blocked && !blocked->succeeded(), "EGL reused poisoned target");
    await(worker->enqueue_discard_deferred_cpu(key, failed_sequence));
    auto restored = worker->prepare_cpu_draw(full_input, key, draw,
        gles_abi::triangles, raster, 0, surfaces);
    await(worker->enqueue_draw(restored, GlesProgramWorker::DrawOutput::CpuFrame));
}

void check_gpu_triangle_fill(GlesRenderer& renderer)
{
    auto surface = renderer.create_surface({ allocate_gles_renderer_owner(), 1 },
        { .width = 2, .height = 2 });
    auto encoder = renderer.create_command_encoder();
    constexpr HostRectangle full { 0, 0, 2, 2 };
    constexpr HostRectangle left { 0, 0, 1, 2 };
    constexpr std::array triangle { HostPoint { 0, 0 }, HostPoint { 6, 0 }, HostPoint { 0, 6 } };
    constexpr auto blue = 0xff0000ffU, red = 0xffff0000U;
    require(surface && encoder && encoder->fill(surface, full, blue) &&
        surface->generations().gpu_newer(), "seed GPU-only triangle target");
    const auto before = surface->generations();
    auto& counters = performance_counters();
    const bool enabled = counters.enabled();
    counters.reset(true);
    require(encoder->fill_triangles(surface, triangle, left, red, HostCompositeMode::Copy, 255),
        "encode clipped GPU triangle");
    const auto reads = counters.snapshot().cpu_map_reads;
    counters.reset(enabled);
    const auto after = surface->generations();
    require(!reads && after.cpu == before.cpu && after.gpu > before.gpu,
        "GPU triangle fill mapped CPU pixels or failed to publish its generation");
    DisplayFrame output;
    require(encoder->finish() && renderer.read_surface(*surface, output) &&
        output.pixels == std::vector<std::uint32_t> { red, blue, red, blue },
        "triangle fill lost its scissor or the previous GPU contents");
}

void check_sampling_egl(const std::shared_ptr<GlesProgramWorker>& worker, bool vulkan);

void check_resident_egl(bool vulkan)
{
    configure_gles_program_renderer_factory(nullptr);
    register_native_gles_renderer();
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    std::shared_ptr<GlesProgramWorker> worker = GlesProgramWorker::begin_create(init);
    require(worker && init, "could not create the EGL resident fixture worker");
    await(init->completion);
    worker->complete_initialization(std::move(init->value));
    init.reset();
    require(worker->supports_deferred_cpu_draws(), "resident fixture requires the EGL deferred renderer");
    auto copy = worker->enqueue_link(16,
        "attribute vec2 p; varying highp vec2 uv; void main(){"
        "gl_Position=vec4(p,0.,1.);uv=p*.5+.5;}",
        "varying highp vec2 uv; uniform sampler2D t;"
        "void main(){gl_FragColor=texture2D(t,uv);}", {{"p", 0}});
    require(bool(copy), "queue eviction sampler");
    await(copy->completion);
    require(copy->value.result.linked, "link eviction sampler");
    worker->record_program(16, true);
    copy.reset();
    auto link = worker->enqueue_link(17,
        "attribute highp vec4 p; attribute lowp vec4 c; varying lowp vec4 v;"
        "void main(){gl_Position=p;v=c;}",
        "varying lowp vec4 v; void main(){gl_FragColor=v;}", {});
    require(static_cast<bool>(link), "could not queue the resident fixture shader");
    await(link->completion);
    require(link->value.result.linked, "could not link the resident fixture shader");
    // Keep the linked program metadata while returning the worker's result
    // credit before queuing ordinary readbacks in the eviction check.
    const auto program = std::move(link->value);
    link.reset();
    worker->record_program(17, true);
    check_resident_egl_orientation(worker, program, false);
    check_resident_egl_orientation(worker, program, true);
    check_sampling_egl(worker, false);
    if (vulkan)
        check_sampling_egl(worker, true);
    worker.reset();
    shutdown_gles_program_worker();
    std::cout << "EGL resident full/band, physical aliases, orientations and eviction passed\n";
}

} // namespace

namespace ilemu::runtime_detail {

struct Arm64HostGlesSamplingCheck {
    static void check_fifo(bool slice_local)
    {
        using namespace gles_abi;
        using Gl = Arm64HostGles::Gl;
        using Texture = Arm64HostGles::Texture;
        using Buffer = Arm64HostGles::Renderbuffer;
        configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
            return std::make_unique<DeferredRenderer>();
        });
        KernelSharedState kernel { DarwinGeneration::Ios7, "13.0.0", "11A470a" };
        kernel.arm64_display = std::make_shared<Arm64DisplayResources>(DisplayGeometry { 2, 2 });
        auto& display = *kernel.arm64_display;
        require(display.allocate_default_surface(), "allocate deferred CPU fixture");
        AddressSpace64 memory;
        constexpr auto base = 0x20000U;
        require(memory.map_page_backings(base, std::vector { std::make_shared<GuestPageBacking>() },
            MemoryPermission::Read | MemoryPermission::Write) && memory.write32(base, 0x00020100),
            "map indexed draw inputs");
        // First-use renderer initialization is a retry barrier. Compare
        // the parked instruction and the single wake with full dispatch.
        for (auto op : { Gl::DrawArrays, Gl::DrawElements }) {
            using Result = Arm64HostGles::SliceLocalResult;
            constexpr auto svc = Arm64HostGles::gateway_svc;
            Arm64HostGles host;
            host.renderer_ = std::make_shared<FixedRenderer>(true);
            host.programmable_slots_ = true;
            host.gateway_ = 0x40000;
            host.operations_[0] = op;
            auto& current = host.contexts_[1];
            auto& owner = host.sharegroups_[current.sharegroup];
            Arm64State state {};
            state.pc = host.gateway_ + 4;
            state.x[0] = 1;
            state.x[30] = base;
            if (slice_local) {
                require(host.dispatch_slice_local(memory, state, svc, 1, display, false) == Result::Blocked,
                    "first local draw bypassed renderer initialization");
            } else {
                require(host.dispatch(memory, state, svc, 1, 1, display), "dispatch first draw");
            }
            require(state.pc == host.gateway_ && state.x[0] == 1 && !current.error->load() &&
                    host.waiting_for_host(1) && host.host_call_->phase == Arm64Phase::Draw &&
                    host.host_call_->operation == static_cast<unsigned>(op),
                "initialization did not park the draw at its gateway");
            for (auto next : { Gl::Flush, Gl::Clear, Gl::DrawArrays, Gl::DrawElements }) {
                host.operations_[0] = next;
                state.pc = host.gateway_ + 4;
                require(host.dispatch_slice_local(memory, state, svc, 2, display, false) == Result::Declined &&
                        state.pc == host.gateway_ + 4 && host.host_waiters_.empty() &&
                        host.host_call_->operation == static_cast<unsigned>(op),
                    "local call mutated an outstanding draw");
            }
            const auto end = std::chrono::steady_clock::now() + 5s;
            std::vector<std::uint32_t> ready;
            while (ready.empty() && std::chrono::steady_clock::now() < end) {
                ready = host.complete_host_calls();
                std::this_thread::yield();
            }
            require(ready == std::vector<std::uint32_t> { 1 } && owner.probed_programs &&
                    !host.has_pending_host_call() && host.complete_host_calls().empty(),
                "initialization did not wake exactly once");
        }
        Arm64GlesBridge local_bridge;
        local_bridge.host_ = std::make_shared<Arm64HostGles>();
        auto& gles = *local_bridge.host_;
        gles.renderer_ = std::make_shared<FixedRenderer>(true);
        gles.gateway_ = 0x40000;
        auto& context = gles.contexts_[1];
        auto& group = gles.sharegroups_[context.sharegroup];
        std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
        group.worker = GlesProgramWorker::begin_create(init);
        require(group.worker && init, "create deferred CPU worker");
        await(init->completion);
        group.worker->complete_initialization(std::move(init->value));
        init.reset();
        group.probed_programs = true;
        group.limits.emplace();
        Arm64PerfWindow perf { "CPU FIFO" };
        require(group.worker->supports_deferred_cpu_draws(), "mock deferred renderer is unavailable");
        for (auto name : { 17U, 18U, 98U, 99U }) {
            require(group.programs.create_program(name) == name, "create FIFO program");
            auto& program = *group.programs.program(name);
            program.linked = program.deferred_cpu_compatible = true;
            if (name == 17)
                program.active_uniforms = { { "source", 0x8b5e, 1 } }; // GL_SAMPLER_2D
            group.worker->record_program(name, true);
        }
        context.viewport = { 0, 0, 2, 2 };
        context.framebuffer = 1;
        auto& fb = context.framebuffers[1];
        const auto make = [&](unsigned name, bool shared) {
            auto texture = std::make_shared<Texture>();
            group.textures[name] = texture;
            texture->name = name;
            texture->target = texture_2d;
            texture->sampler.min_filter = texture->sampler.mag_filter = nearest;
            texture->storage = gles.make_storage(2, 2, surface_pixel_format_bgra, {},
                shared ? display.surface_store().shared_pages(
                    iokit_abi::mobile_framebuffer_default_surface_id) : std::nullopt);
            require(bool(texture->storage), "allocate FIFO target");
            return texture;
        };
        const auto source = make(1, false), shared = make(2, true);
        auto& surface = *source->storage->target;
        fb.color_texture = source;
        fb.depth = std::make_shared<Buffer>();
        fb.depth->storage = std::make_shared<Arm64HostGles::Storage>();
        fb.stencil = fb.depth;
        auto& plane = *fb.depth->storage;
        plane.width = plane.height = 2;
        plane.depth = make_reference_depth24(2, 2);
        plane.stencil = make_reference_stencil8(2, 2);
        Arm64State cpu {};
        auto* active_display = &display;
        unsigned active_context = 1;
        if (slice_local) {
            bool check_time = false;
            gles.operations_[0] = Gl::ClearColor;
            cpu.pc = gles.gateway_ + 4;
            cpu.x[0] = active_context;
            cpu.x[30] = base;
            require(local_bridge.dispatch_slice_local(memory, cpu, Arm64HostGles::gateway_svc,
                        1, display, false, &check_time) == Arm64HostGles::SliceLocalResult::Completed &&
                    !check_time && cpu.pc == base, "cheap setter forced an extra clock sample");
        }
        const auto dispatch = [&](Gl op) {
            gles.operations_[0] = op;
            cpu.pc = gles.gateway_ + 4;
            cpu.x[30] = cpu.pc + 4;
            cpu.x[0] = active_context;
            if (slice_local && (op == Gl::Clear || op == Gl::Flush ||
                    op == Gl::DrawArrays || op == Gl::DrawElements)) {
                using Result = Arm64HostGles::SliceLocalResult;
                constexpr auto svc = Arm64HostGles::gateway_svc;
                const auto phase = Arm64HostGles::gl_phase(op);
                const auto& calls = arm64_perf->samples[static_cast<unsigned>(phase)].calls;
                const auto before = calls;
                bool check_time = false;
                const auto result = local_bridge.dispatch_slice_local(memory, cpu, svc, 1, *active_display,
                    false, &check_time);
                require(calls == before + 1 && result == (gles.host_call_ ? Result::Blocked : Result::Completed),
                    "local FIFO dispatch failed or counted twice");
                if (gles.host_call_) {
                    require(gles.host_call_->operation == static_cast<unsigned>(op) &&
                            gles.host_call_->phase == phase && gles.host_waiters_.empty() &&
                            cpu.pc == (gles.host_call_->retry_instruction ? gles.gateway_ : cpu.x[30]),
                        "parked FIFO command was redispatched or lost its resume PC");
                } else {
                    require(check_time && cpu.pc == cpu.x[30], "local FIFO command skipped the time check or return");
                }
                return;
            }
            require(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, *active_display),
                "dispatch CPU FIFO command");
        };
        const auto immediate = [&](Gl op) {
            dispatch(op);
            require(!gles.has_pending_host_call() && cpu.pc == cpu.x[30], "FIFO command parked");
        };
        const auto complete = [&](Gl op) {
            const auto until = std::chrono::steady_clock::now() + 5s;
            for (;;) {
                while (gles.has_pending_host_call()) {
                    static_cast<void>(gles.complete_host_calls());
                    require(std::chrono::steady_clock::now() < until, "FIFO continuation stalled");
                    std::this_thread::yield();
                }
                if (cpu.pc == cpu.x[30])
                    break;
                require(cpu.pc == gles.gateway_ && std::chrono::steady_clock::now() < until,
                    "FIFO instruction retry stalled");
                dispatch(op);
            }
        };
        const auto issue = [&](Gl op) { dispatch(op); complete(op); };
        const auto flush_and_wait = [&] {
            issue(Gl::Flush);
            issue(Gl::GetError);
            require(cpu.x[0] == no_error, "unexpected error after flush");
        };
        const auto block = [](std::promise<void>& release) {
            auto job = enqueue_gles_host_work(0, [permit = release.get_future().share()](DisplayFrame&) {
                return permit.wait_for(5s) == std::future_status::ready;
            });
            require(bool(job), "block CPU FIFO");
            return job;
        };
        const auto clear = [&](std::uint32_t argb, std::uint32_t mask = color_buffer_bit) {
            context.color = argb;
            cpu.x[1] = mask;
            immediate(Gl::Clear);
        };
        const auto fence = [&] {
            cpu.x[1] = 0x9117;
            cpu.x[2] = 0;
            immediate(Gl::FenceSync);
            require(cpu.x[0] && group.syncs.contains(cpu.x[0]), "create FIFO fence");
            return cpu.x[0];
        };
        const auto status = [&](std::uint64_t name, std::uint32_t expected) {
            cpu.x[1] = name;
            cpu.x[2] = 0x9114;
            cpu.x[3] = 1;
            cpu.x[4] = base + 16;
            cpu.x[5] = base + 20;
            immediate(Gl::GetSyncIv);
            require(memory.read32(base + 16) == 1 && memory.read32(base + 20) == expected,
                "incorrect sync status");
        };
        const auto draw = [&](unsigned program) {
            context.program = program;
            cpu.x[1] = triangles;
            cpu.x[2] = 3;
            cpu.x[3] = unsigned_byte;
            cpu.x[4] = base;
            immediate(Gl::DrawElements);
        };
        constexpr auto all_planes = color_buffer_bit | depth_buffer_bit | stencil_buffer_bit;
        std::promise<void> release;
        auto blocker = block(release);
        const auto initial_generation = surface.pixel_generation();
        context.clear_depth = 0.25F;
        context.clear_stencil = 0xa5;
        clear(0x11223344, all_planes);
        context.scissor = true;
        context.scissor_rectangle = { -1, 0, 2, 1 };
        context.color_mask = { true, false, true, false };
        context.clear_depth = 0.75F;
        context.clear_stencil = 0x3c;
        context.stencil_front_mask = 0x0f;
        clear(0xbbccddee, all_planes);
        context.depth_mask = false;
        context.stencil_front_mask = 0;
        context.clear_depth = 0;
        clear(0, depth_buffer_bit | stencil_buffer_bit);
        context.scissor_rectangle = { 7, 7, 1, 1 };
        clear(0);
        clear(0, UINT32_MAX);
        require(context.error->take() == invalid_value && group.pending_private_draws.size() == 2 &&
                surface.pixel_generation() == initial_generation, "clear mutated before FIFO execution");
        context.scissor = false;
        context.color_mask.fill(true);
        cpu.x[1] = cpu.x[2] = 0;
        cpu.x[3] = cpu.x[4] = 1;
        cpu.x[5] = rgba;
        cpu.x[6] = unsigned_byte;
        cpu.x[7] = base + 64;
        dispatch(Gl::ReadPixels);
        require(gles.has_pending_host_call() && cpu.pc == gles.gateway_, "read skipped private writer");
        require(!gles.host_call_may_progress() && gles.complete_host_calls().empty(),
            "an unrelated completion could wake a private read");
        release.set_value();
        await(blocker);
        complete(Gl::ReadPixels);
        require(memory.read32(base + 64) == 0x11ee33cc &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                    std::vector<std::uint32_t> { 0x11223344, 0x11223344, 0x11cc33ee, 0x11223344 } &&
                plane.stencil->read_stencil(0, 1) == 0xac && plane.stencil->read_stencil(1, 1) == 0xa5 &&
                plane.depth->read(0, 1).value_or(0) > 0.74F && plane.depth->read(0, 0).value_or(1) < 0.26F,
            "private FIFO lost clear state, scissor, masks or readback orientation");

        // A client image backed by guest memory cannot use the deferred
        // attachment. Its plane writes must follow depth-only FIFO work.
        constexpr auto address = base + 128;
        const std::array<std::uint32_t, 8> spec { address, 0, 2, 2, surface_pixel_format_bgra, 4, 8, 16 };
        constexpr auto abi = surface_transport::io_surface_client_extended_metadata;
        const auto client = display.surface_method(memory, 1, 1, 8, {}, std::as_bytes(std::span { spec }),
            0, abi.client_structure_size);
        require(!client.return_code && client.inband_output.size() >= abi.identifier_offset,
            "create wrapped CPU clear target");
        std::uint32_t identifier {};
        std::memcpy(&identifier, client.inband_output.data() + abi.identifier_offset - 8, sizeof(identifier));
        const auto wrapped = make(3, false);
        wrapped->storage->iosurface = display.retain_surface_pages(1, identifier);
        require(wrapped->storage->iosurface && !display.deferred_surface_seed(*wrapped->storage->iosurface),
            "fixture unexpectedly eligible for deferred drawing");
        fb.color_texture = wrapped;
        context.depth_mask = true;
        context.stencil_front_mask = 255;
        context.clear_depth = 0.25F;
        context.clear_stencil = 0x55;
        std::promise<void> depth_order;
        blocker = block(depth_order);
        clear(0, depth_buffer_bit);
        clear(0, stencil_buffer_bit);
        context.scissor = true;
        context.scissor_rectangle = { 0, 0, 1, 1 };
        context.clear_depth = 0.75F;
        context.clear_stencil = 0x77;
        clear(0xff997755, all_planes);
        require(!blocker->ready() && memory.read32(address + 8) == 0xff997755,
            "wrapped CPU color did not publish independently of queued planes");
        depth_order.set_value();
        await(blocker);
        flush_and_wait();
        require(plane.depth->read(0, 1).value_or(0) > 0.74F && plane.depth->read(0, 0).value_or(1) < 0.26F &&
                plane.stencil->read_stencil(0, 1) == 0x77 && plane.stencil->read_stencil(0, 0) == 0x55,
            "wrapped clear overtook an earlier depth or stencil writer");
        context.scissor = false;

        std::promise<void> server;
        blocker = block(server);
        const auto server_name = fence();
        cpu.x[1] = server_name;
        cpu.x[2] = 0;
        cpu.x[3] = UINT64_MAX;
        immediate(Gl::WaitSync);
        immediate(Gl::DeleteSync);
        fb.color_texture = source;
        draw(18); // Entirely native work stays on the FIFO behind the wait.
        fb.color_texture = wrapped;
        context.color = 0xffdecade;
        cpu.x[1] = color_buffer_bit;
        dispatch(Gl::Clear);
        require(gles.has_pending_host_call() && gles.complete_host_calls().empty() &&
                memory.read32(address + 8) == 0xff997755, "CPU clear passed an unsignaled server wait");
        server.set_value();
        await(blocker);
        complete(Gl::Clear);
        require(memory.read32(address + 8) == 0xffdecade && !context.server_wait && !context.error->load(),
            "server wait lost its fence after name deletion");

        // This target has no deferred gate. Exercise the ordinary CPU
        // continuation and the same failed-fence contract as draw(99) below.
        context.program = 99;
        cpu.x[1] = triangles;
        cpu.x[2] = 3;
        cpu.x[3] = unsigned_byte;
        cpu.x[4] = base;
        dispatch(Gl::DrawElements);
        require(gles.has_pending_host_call(), "ordinary draw did not use a continuation");
        complete(Gl::DrawElements);
        require(context.error->failed_work() && arm64_perf_detail->draw_untracked_waits == 1,
            "wrapped draw lost execution failure or wait attribution");
        const auto ordinary = fence();
        cpu.x[1] = ordinary;
        cpu.x[2] = 0;
        cpu.x[3] = UINT64_MAX;
        issue(Gl::ClientWaitSync);
        require(cpu.x[0] == 0x911d && context.error->take() == invalid_operation,
            "ordinary failing draw signaled its fence");
        immediate(Gl::WaitSync);
        require(context.error->failed_work() && context.error->take() == invalid_operation,
            "already failed server wait did not propagate failure");
        immediate(Gl::DeleteSync);
        fb.color_texture = source;

        // Isolate an asynchronously failed server wait from producer errors.
        // No other operation in this context may set the failure bit.
        std::promise<void> fail_wait;
        blocker = block(fail_wait);
        auto failed_marker = enqueue_gles_host_work(0, [](DisplayFrame&) { return false; });
        require(bool(failed_marker), "admit server failure fixture");
        group.syncs.emplace(0xa000, failed_marker->completion());
        failed_marker.reset();
        cpu.x[1] = 0xa000;
        cpu.x[2] = 0;
        cpu.x[3] = UINT64_MAX;
        immediate(Gl::WaitSync);
        immediate(Gl::DeleteSync);
        const auto dependent = fence();
        require(!context.error->failed_work(), "server wait failed before completion");
        immediate(Gl::Flush);
        fail_wait.set_value();
        await(blocker);
        await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
        gles.reap_completed_pipelined_work();
        require(context.error->failed_work(), "settled server failure missing before GetError");
        issue(Gl::Flush);
        issue(Gl::GetError);
        require(cpu.x[0] == invalid_operation,
            "late server failure did not propagate");
        cpu.x[1] = dependent;
        cpu.x[2] = 0;
        cpu.x[3] = UINT64_MAX;
        issue(Gl::ClientWaitSync);
        require(cpu.x[0] == 0x911d && context.error->take() == invalid_operation,
            "dependent fence ignored a failed server wait");
        immediate(Gl::DeleteSync);

        // A full private queue must retry only the unadmitted command.
        std::promise<void> capacity;
        blocker = block(capacity);
        for (unsigned n = 0; n < 64; ++n)
            clear(100 + n);
        context.color = 164;
        dispatch(Gl::Clear);
        require(gles.has_pending_host_call() && group.pending_private_draws.size() == 64 &&
                gles.complete_host_calls().empty(), "private clear exceeded its credit limit");
        capacity.set_value();
        await(blocker);
        complete(Gl::Clear);
        flush_and_wait();
        require(group.pending_private_draws.empty() && !context.error->load() &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels.front() == 164,
            "private admission retry lost the last clear or leaked a ticket");

        std::promise<void> first_draw;
        blocker = block(first_draw);
        clear(500);
        draw(18);
        context.scissor = true;
        context.scissor_rectangle = { 1, 1, 1, 1 };
        clear(700);
        context.scissor = false;
        require(group.pending_private_draws.size() == 3 && !blocker->ready(),
            "first native draw did not queue between its clears");
        first_draw.set_value();
        await(blocker);
        flush_and_wait();
        require(!context.error->load() &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                    std::vector<std::uint32_t> { 501, 700, 500, 500 },
            "first native draw and clears ran out of order");

        // Queue client data, mutate the guest arrays and uniforms, then let
        // the mock consume the old and new snapshots on the same FIFO.
        require(group.programs.create_program(20) == 20, "create snapshot program");
        auto& program = *group.programs.program(20);
        program.linked = true;
        program.attributes = { { "point", 1 } };
        program.active_uniforms = { { "long_color_uniform_name", 0x8b52, 1 } };
        group.worker->record_program(20, true);
        context.program = 20;
        constexpr char color_name[] = "long_color_uniform_name";
        require(memory.write(base + 128, std::as_bytes(std::span { color_name })) &&
                memory.write32(base + 192, 0x40302010), "write draw staging input");
        cpu.x[1] = 20;
        cpu.x[2] = base + 128;
        immediate(Gl::GetUniformLocation);
        require(cpu.x[0] == 0, "locate snapshot uniform");
        const auto color = [&](float component) {
            cpu.x[1] = 0;
            cpu.v[0][0] = std::bit_cast<std::uint32_t>(component);
            immediate(Gl::Uniform4f);
        };
        context.vertices[1] = { base + 192, 1, 1, unsigned_byte, true, true };
        std::promise<void> staged;
        blocker = block(staged);
        color(1.0F);
        draw(20);
        immediate(Gl::Flush);
        color(1.0F);
        cpu.x[1] = triangles;
        cpu.x[2] = 1;
        cpu.x[3] = 3;
        immediate(Gl::DrawArrays);
        color(-0.0F);
        context.vertices[1].enabled = false;
        draw(20);
        color(0.0F);
        context.vertices[1].enabled = true;
        require(memory.write32(base + 192, 0x08070605), "replace client array");
        for (unsigned n = 3; n < 64; ++n)
            draw(20);
        auto through_batch = enqueue_gles_host_work(0, [](DisplayFrame&) { return true; });
        std::promise<void> admitted;
        auto stall_admitted = block(admitted);
        const auto private_before_retry = arm64_perf_detail->draw_private;
        dispatch(Gl::DrawElements);
        require(gles.has_pending_host_call() && gles.host_call_may_progress() && gles.complete_host_calls().empty() &&
                memory.write32(base + 192, 0xffffffff), "private draw did not stop at its credit bound");
        staged.set_value();
        await(through_batch);
        complete(Gl::DrawElements);
        require(!stall_admitted->ready() && group.pending_private_draws.size() == 1 &&
                arm64_perf_detail->draw_private == private_before_retry + 1,
            "private retry waited for execution after admission");
        admitted.set_value();
        await(stall_admitted);
        through_batch.reset();
        stall_admitted.reset();
        flush_and_wait();
        const auto& inputs = DeferredRenderer::inputs;
        require(!context.error->load() && inputs.size() == 65 &&
                inputs[0].snapshot == inputs[1].snapshot && inputs[1].snapshot != inputs[2].snapshot &&
                inputs[0].color.at(0) == 1 && std::signbit(inputs[2].color.at(0)) &&
                !std::signbit(inputs[3].color.at(0)), "uniform snapshots were stale or aliased");
        require(inputs[0].indices == std::vector<std::uint16_t> { 0, 1, 2 } &&
                inputs[0].attribute.normalized && inputs[0].attribute.client.front() == std::byte { 0x10 } &&
                inputs[1].indices.empty() && inputs[1].attribute.client.back() == std::byte { 0x40 } &&
                inputs[2].attribute.client.empty() && !inputs[2].attribute.normalized &&
                inputs[2].attribute.size == 0 && inputs[2].attribute.value[3] == 1 &&
                inputs.back().attribute.client.front() == std::byte { 5 },
            "attribute or index staging leaked between draws or reread guest data");
        DeferredRenderer::inputs.clear();
        // Relinking with a different interface must retire both metadata
        // and snapshots even when the same guest program name survives.
        require(group.programs.create_shader(vertex_shader, 21) == 21 &&
                group.programs.create_shader(fragment_shader, 22) == 22, "create relink shaders");
        program.shaders = { 21, 22 };
        for (auto id : program.shaders) {
            group.programs.shader(id)->compiled = true;
            group.compiled_shader_sources[id] = "void main(){}";
        }
        cpu.x[1] = 20;
        issue(Gl::LinkProgram);
        require(program.linked && program.uniforms.empty() && group.draw_layout(20, program).attributes.empty() &&
                !context.error->load(), "relink retained the old attribute layout");

        const auto& backing = *shared->storage->iosurface;
        auto* gate = SurfaceStore::shared_page_publication_gate(backing);
        const auto seed = display.deferred_surface_seed(backing);
        const auto pending = [&] {
            const auto key = shared->storage->key;
            return gate && gate->pending_for({ key.owner, key.surface,
                reinterpret_cast<std::uintptr_t>(&context) });
        };
        require(seed && gate, "missing gate for deferred CPU fixture");
        // No external-memory sharing. The CPU read, draw and replacement must
        // be one transaction after the clear, with no publication on failure.
        {
            auto fixed = std::static_pointer_cast<FixedRenderer>(gles.renderer_);
            fixed->cpu_only = true;
            auto cpu_target = make(40, false);
            fb.color_texture = cpu_target;
            std::promise<void> allow;
            blocker = block(allow);
            clear(0xff112233);
            draw(18);
            draw(99);
            immediate(Gl::Flush);
            require(!blocker->ready() && group.pending_private_draws.size() == 3,
                "CPU private draw or flush waited for the worker");
            dispatch(Gl::GetError);
            require(gles.has_pending_host_call() && gles.complete_host_calls().empty(),
                "GetError passed pending private draws");
            allow.set_value();
            complete(Gl::GetError);
            require(cpu.x[0] == invalid_operation && group.pending_private_draws.empty() &&
                    cpu_target->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                        std::vector<std::uint32_t> { 0xff112234, 0xff112233, 0xff112233, 0xff112233 },
                "CPU draw lost error or rollback pixels");
            issue(Gl::GetError);
            require(cpu.x[0] == no_error, "CPU failure reported twice");
            // Replacement and deletion must wait for the exact storage writer.
            context.bindings()[0] = cpu_target;
            const auto saved_planes = fb.depth;
            fb.depth.reset();
            fb.stencil.reset();
            cpu.sp = base + 256;
            require(memory.write32(cpu.sp, unsigned_byte) && memory.write64(cpu.sp + 8, 0),
                "CPU resize parameters");
            for (const auto op : { Gl::TexImage2D, Gl::DeleteTextures }) {
                const auto old = cpu_target->storage;
                std::promise<void> release_writer;
                blocker = block(release_writer);
                draw(18);
                if (op == Gl::TexImage2D) {
                    cpu.x[1] = texture_2d;
                    cpu.x[2] = cpu.x[6] = 0;
                    cpu.x[3] = rgba;
                    cpu.x[4] = cpu.x[5] = 1;
                    cpu.x[7] = bgra_apple;
                } else {
                    require(memory.write32(base + 32, 40), "write deleted texture name");
                    cpu.x[1] = 1;
                    cpu.x[2] = base + 32;
                }
                dispatch(op);
                require(gles.has_pending_host_call() && cpu_target->storage == old &&
                        group.textures.contains(40), "CPU storage changed before writer completed");
                release_writer.set_value();
                complete(op);
                require(old->private_writer->succeeded() && (op == Gl::DeleteTextures ?
                        !group.textures.contains(40) : cpu_target->storage != old &&
                        cpu_target->storage->width == 1), "CPU storage retirement lost writer");
            }
            fb.depth = fb.stencil = saved_planes;
            const auto producer = make(41, false), consumer = make(42, false);
            producer->storage->inverted_vertical = true;
            fb.color_texture = producer;
            auto& peer = gles.contexts_[2];
            peer.id = 2;
            peer.sharegroup = context.sharegroup;
            peer.framebuffer = 1;
            peer.framebuffers[1].color_texture = consumer;
            peer.bindings()[0] = producer;
            peer.viewport = context.viewport;
            peer.program = 17;
            std::promise<void> release_peer;
            blocker = block(release_peer);
            clear(0xff778899);
            draw(18);
            active_context = 2;
            dispatch(Gl::DrawElements);
            require(gles.has_pending_host_call(), "CPU cross-context sampler passed writer");
            release_peer.set_value();
            complete(Gl::DrawElements);
            issue(Gl::Finish);
            require(!peer.error->load() &&
                    consumer->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                        std::vector<std::uint32_t> { 0xff77889a, 0xff778899, 0xff778899, 0xff778899 },
                "CPU cross-context sampler read stale pixels");
            active_context = 1;
            gles.contexts_.erase(2);
            fixed->cpu_only = false;
        }
        // Force the producer and its self-sample to coexist on the FIFO.
        // The mock shader complements the low byte of the pre-draw pixel.
        const auto feedback_waits = arm64_perf_detail->draw_feedback_waits;
        const auto producer_waits = arm64_perf_detail->draw_producer_waits;
        for (bool cpu_only : { false, true }) {
            auto fixed = std::static_pointer_cast<FixedRenderer>(gles.renderer_);
            fixed->cpu_only = cpu_only;
            auto target = make(46, false);
            fb.color_texture = context.bindings()[0] = target;
            std::promise<void> permit;
            blocker = block(permit);
            clear(0xff112233);
            draw(18);
            draw(17);
            draw(18);
            require(!blocker->ready() && group.pending_private_draws.size() == 4,
                "private feedback waited for its producer");
            permit.set_value();
            flush_and_wait();
            require(target->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                    std::vector<std::uint32_t> { 0xff1122cc, 0xff112233, 0xff112233, 0xff112233 },
                "private feedback missed the last FIFO generation");
            fixed->cpu_only = false;
        }
        fb.color_texture = context.bindings()[0] = shared;
        for (auto first : { 17U, 18U, 99U }) {
            const std::vector<std::uint32_t> baseline { 0xff123456, 1, 2, 3 };
            require(SurfaceStore::write_shared_argb(backing, baseline, { 0, 0, 2, 2 }), "feedback baseline");
            const auto reads = DeferredRenderer::readbacks.load();
            const auto before = seed->load();
            std::promise<void> permit;
            blocker = block(permit);
            draw(first);
            draw(17);
            draw(17);
            require(!blocker->ready() && pending() && seed->load() == before,
                "deferred feedback waited or published early");
            permit.set_value();
            issue(Gl::GetError);
            require(cpu.x[0] == (first == 99 ? invalid_operation : no_error) &&
                    (first == 99 || (DeferredRenderer::readbacks == reads && pending())) &&
                    seed->load() == before + (first == 99 ? 2 : 3),
                "feedback lost rejection, seed or deferred ownership");
            auto expected = baseline;
            if (first == 17)
                expected.front() ^= 0xff;
            if (first == 18)
                ++expected.front();
            issue(Gl::Finish);
            require(SurfaceStore::read_shared_argb(backing) == expected, "feedback retry lost baseline");
        }
        require(arm64_perf_detail->draw_feedback_waits == feedback_waits &&
                arm64_perf_detail->draw_producer_waits == producer_waits, "feedback incurred a wait");
        // Seed a fresh CPU generation so the bootstrap check below does not
        // inherit the published resident sequence from the Finish above.
        require(SurfaceStore::write_shared_argb(backing, *SurfaceStore::read_shared_argb(backing), { 0, 0, 2, 2 }),
            "reset bootstrap generation");
        // Bootstrap a deferred batch without a clear. Rejection must leave
        // the unmodified CPU image and seed available for the next attempt.
        for (const auto rejected : { true, false }) {
            fb.color_texture = shared;
            context.bindings()[0] = source;
            const auto before_seed = seed->load();
            const auto waits = arm64_perf_detail->draw_confirmation_waits;
            auto expected = *SurfaceStore::read_shared_argb(backing);
            static_cast<void>(surface.mark_gpu_write());
            std::promise<void> allow;
            blocker = block(allow);
            draw(rejected ? 99 : 17);
            if (!rejected)
                draw(17);
            immediate(Gl::Flush);
            require(pending() && seed->load() == before_seed && !blocker->ready() &&
                    arm64_perf_detail->draw_confirmation_waits == waits,
                "first draw parked or published before completion");
            allow.set_value();
            issue(Gl::GetError);
            require(cpu.x[0] == (rejected ? invalid_operation : no_error) &&
                    seed->load() == before_seed + (rejected ? 0 : 2),
                "first draw lost rejection or seed");
            if (!rejected)
                expected.front() = 0xff123456;
            issue(Gl::Finish);
            require(!pending() && !gate->failed() && SurfaceStore::read_shared_argb(backing) == expected,
                "first draw rollback or Finish publication failed");
        }
        // A rejected bootstrap must preserve the complete image for the next
        // shader, partial clear or private consumer, independent of timing.
        const auto bootstrap_sample = make(43, false);
        enum class Next { Shader, SettledShader, Mask, Scissor, Sample, SettledSample, Retry, RetryTwice, Reject };
        for (auto next : { Next::Shader, Next::SettledShader, Next::Mask, Next::Scissor, Next::Sample,
                 Next::SettledSample, Next::Retry, Next::RetryTwice, Next::Reject }) {
            fb.color_texture = shared;
            context.bindings()[0] = source;
            static_cast<void>(surface.mark_gpu_write());
            std::vector<std::uint32_t> expected { 0xff112233, 0xff445566, 0xff778899, 0xffaabbcc };
            require(SurfaceStore::write_shared_argb(backing, expected, { 0, 0, 2, 2 }), "seed bootstrap pixels");
            const auto before = seed->load();
            const auto flushes = DeferredRenderer::flushes.load();
            std::promise<void> permit;
            blocker = block(permit);
            const bool retry = next == Next::Retry || next == Next::RetryTwice;
            const bool settled = next == Next::SettledSample || next == Next::SettledShader;
            draw(retry ? 18 : next == Next::Reject ? 17 : 99);
            immediate(Gl::Flush);
            immediate(Gl::Flush);
            require(!blocker->ready() && pending() && seed->load() == before &&
                    DeferredRenderer::flushes == flushes, "early bootstrap or host flush");
            if (settled) {
                permit.set_value();
                await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
                gles.reap_completed_pipelined_work();
            }
            const bool sample = next == Next::Sample || next == Next::SettledSample;
            if (sample) {
                fb.color_texture = bootstrap_sample;
                context.bindings()[0] = shared;
                context.program = 17;
                dispatch(Gl::DrawElements);
                if (next == Next::Sample)
                    require(gles.has_pending_host_call(), "leased an unconfirmed shader");
            } else if (next == Next::Mask || next == Next::Scissor) {
                context.color = 0xffabcdef;
                context.color_mask[1] = next != Next::Mask;
                context.scissor = next == Next::Scissor;
                context.scissor_rectangle = { 0, 0, 1, 1 };
                context.clear_depth = context.scissor ? 0.5F : 1.0F;
                context.clear_stencil = context.scissor ? 0x32 : 0x21;
                context.stencil_front_mask = 0xff;
                const auto stencil_before = plane.stencil->read_stencil(0, 1);
                cpu.x[1] = all_planes;
                dispatch(Gl::Clear);
                require(gles.has_pending_host_call() && plane.stencil->read_stencil(0, 1) == stencil_before,
                    "partial clear passed bootstrap");
                if (context.scissor)
                    expected[shared->storage->inverted_vertical ? 0 : 2] = context.color;
                else
                    for (auto& pixel : expected)
                        pixel = 0xffab00ef | (pixel & 0xff00);
            } else if (retry) {
                ++expected.front();
                if (next == Next::RetryTwice) {
                    draw(18);
                    ++expected.front();
                }
            } else {
                draw(next == Next::Reject ? 99 : 17);
                expected.front() = 0xff123456;
            }
            if (!settled)
                permit.set_value();
            if (sample)
                complete(Gl::DrawElements);
            if (next == Next::Mask || next == Next::Scissor)
                complete(Gl::Clear);
            context.scissor = false;
            context.color_mask.fill(true);
            issue(Gl::GetError);
            const auto writes = sample ? 0U : next == Next::RetryTwice ? 2U : 1U;
            require(cpu.x[0] == (retry ? no_error : invalid_operation) &&
                    DeferredRenderer::flushes == flushes + 1 && seed->load() == before + writes,
                "bootstrap lost error, seed or flush boundary");
            issue(Gl::Finish);
            if (next == Next::Mask || next == Next::Scissor) {
                const auto row = shared->storage->inverted_vertical ? 0U : 1U;
                require(plane.stencil->read_stencil(0, row) == context.clear_stencil &&
                        std::abs(plane.depth->read(0, row).value_or(-1) - context.clear_depth) < 0.001F &&
                        plane.stencil->read_stencil(1, row) == 0x21,
                    "bootstrap partial clear lost depth or stencil");
            }
            auto sampled_pixels = expected;
            if (!shared->storage->inverted_vertical)
                std::rotate(sampled_pixels.begin(), sampled_pixels.begin() + 2, sampled_pixels.end());
            require(!context.error->load() && !gate->failed() &&
                    SurfaceStore::read_shared_argb(backing) == expected &&
                    (!sample || bootstrap_sample->storage->target->snapshot_cpu(PerfCpuMapReason::Internal)
                        .frame.pixels == sampled_pixels), "bootstrap changed preserved pixels");
        }
        fb.color_texture = shared;
        context.bindings()[0] = source;
        DeferredRenderer::fail_flush = true;
        clear(0xff121314);
        immediate(Gl::Flush);
        issue(Gl::GetError);
        require(cpu.x[0] == invalid_operation, "failed program flush lost issuer error");
        issue(Gl::Finish);
        // Freeze the executor across production, sampling and overwrite.
        // The private shader increments pixel zero after its clear.
        const auto destination = make(37, false);
        for (const auto& output : { destination, shared }) {
            std::promise<void> allow;
            blocker = block(allow);
            const auto waits = arm64_perf_detail->draw_producer_waits;
            const auto generation = surface.pixel_generation();
            fb.color_texture = source;
            clear(0xff123400);
            draw(18);
            context.bindings()[0] = source;
            fb.color_texture = output;
            if (output == shared)
                clear(0xff000000);
            draw(17);
            fb.color_texture = source;
            clear(0xffabcdef);
            require(!blocker->ready() && surface.pixel_generation() == generation &&
                    arm64_perf_detail->draw_producer_waits == waits &&
                    (output != shared || pending()), "dependent FIFO pass parked or ran early");
            allow.set_value();
            await(blocker);
            issue(Gl::Finish);
            const auto actual = output == shared ? SurfaceStore::read_shared_argb(backing)
                : output->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels;
            require(actual == std::vector<std::uint32_t> { 0xff123401, 0xff123400, 0xff123400, 0xff123400 } &&
                    surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                        std::vector<std::uint32_t>(4, 0xffabcdef) &&
                    !context.error->load() && !gate->failed() && !pending(),
                "dependent sampler missed its producer or consumed the overwrite");
        }
        // Failed production cannot silently sample the old generation.
        {
            std::promise<void> allow;
            blocker = block(allow);
            fb.color_texture = source;
            draw(99);
            fb.color_texture = destination;
            clear(0xff224466);
            draw(17);
            allow.set_value();
            await(blocker);
            issue(Gl::GetError);
            require(cpu.x[0] == invalid_operation &&
                    destination->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                        std::vector<std::uint32_t>(4, 0xff224466),
                "failed FIFO producer supplied stale pixels");
            fb.color_texture = source;
        }
        // Force the opposite timing: reap the producer and consume its GL
        // error before sampling. No result credit survives the reap.
        for (unsigned program_id : { 99U, 98U }) {
            fb.color_texture = source;
            clear(0xff010101);
            draw(program_id);
            issue(Gl::GetError);
            require(cpu.x[0] == invalid_operation && group.pending_private_draws.empty() &&
                    source->storage->private_writer && !source->storage->private_writer->succeeded(),
                "reaping forgot a failed producer");
            if (program_id == 99)
                static_cast<void>(surface.mark_gpu_write()); // Would otherwise pick the resident path.
            fb.color_texture = destination;
            const auto before_draw = destination->storage->target->pixel_generation();
            draw(17);
            require(context.error->take() == invalid_operation && group.pending_private_draws.empty() &&
                    !gles.refresh_sampled_texture(group, *source) &&
                    destination->storage->target->pixel_generation() == before_draw,
                "reaped failure allowed sampling stale pixels");
            fb.color_texture = source;
            if (program_id == 99) {
                clear(0xff445566);
            } else {
                source->storage->internal_format = rgba;
                cpu.sp = base + 256;
                require(memory.write32(cpu.sp, unsigned_byte) && memory.write64(cpu.sp + 8, base + 320),
                    "stage subimage arguments");
                for (unsigned i = 0; i < 4; ++i)
                    require(memory.write32(base + 320 + 4 * i, 0xff445566), "stage subimage pixels");
                cpu.x[1] = texture_2d;
                cpu.x[2] = cpu.x[3] = cpu.x[4] = 0;
                cpu.x[5] = cpu.x[6] = 2;
                cpu.x[7] = bgra_apple;
                immediate(Gl::TexSubImage2D);
                require(!source->storage->private_writer, "subimage retained a failed dependency");
            }
            issue(Gl::Flush);
            fb.color_texture = destination;
            draw(17);
            issue(Gl::Finish);
            require(!context.error->load() &&
                    destination->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                        std::vector<std::uint32_t>(4, 0xff445566),
                "authoritative overwrite did not restore sampling");
        }
        // Recreating level zero replaces the failed storage itself.
        {
            auto recreated = make(38, false);
            context.bindings()[0] = recreated;
            fb.color_texture = recreated;
            draw(99);
            issue(Gl::GetError);
            const auto old = recreated->storage;
            require(cpu.x[0] == invalid_operation && old->private_writer &&
                    !old->private_writer->succeeded(), "missing failed storage before replacement");
            cpu.x[1] = texture_2d;
            cpu.x[2] = cpu.x[6] = 0;
            cpu.x[3] = rgba;
            cpu.x[4] = cpu.x[5] = 2;
            cpu.x[7] = bgra_apple;
            immediate(Gl::TexImage2D);
            require(recreated->storage && recreated->storage != old && !recreated->storage->private_writer &&
                    gles.refresh_sampled_texture(group, *recreated) && !context.error->load(),
                "level-zero replacement inherited the failed writer");
            context.bindings()[0] = source;
        }
        // A rejected dependency leaves the native sequence at the first
        // clear. A complete overwrite still commits, without losing the error.
        for (bool failed_input : { true, false }) {
            std::promise<void> allow;
            blocker = block(allow);
            fb.color_texture = source;
            if (failed_input)
                draw(99);
            fb.color_texture = shared;
            const auto prior = seed->load();
            clear(0xff111100);
            draw(failed_input ? 17 : 99);
            if (!failed_input) {
                // A masked clear still depends on the rejected predecessor.
                // It must not commit or increment the seed.
                context.color_mask[0] = false;
                clear(0xffabcdef);
                context.color_mask.fill(true);
            }
            clear(0xff222200);
            require(!blocker->ready() && pending() && seed->load() == prior, "rejection ran early");
            allow.set_value();
            await(blocker);
            issue(Gl::Finish);
            require(context.error->take() == invalid_operation && !gate->failed() && !pending() &&
                    seed->load() == prior + 2 &&
                    SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff222200),
                "pre-mutation rejection broke a queued full clear");
        }
        // Inject a write outside the bridge between producer and consumer.
        // Reject before touching the deferred destination, preserving its clear.
        for (bool queued : { true, false }) {
            std::promise<void> allow;
            blocker = block(allow);
            fb.color_texture = source;
            if (queued)
                clear(0xff445566);
            else
                static_cast<void>(surface.mark_gpu_write());
            auto mutation = enqueue_gles_host_work(0, [&](DisplayFrame&) {
                surface.replace_cpu(std::vector<std::uint32_t>(4, 0xff777777));
                return true;
            });
            fb.color_texture = shared;
            clear(0xff112233);
            draw(17);
            allow.set_value();
            await(mutation);
            issue(Gl::Finish);
            require(context.error->take() == invalid_operation && !gate->failed() && !pending() &&
                    SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff112233),
                "stale producer damaged the deferred publication");
        }
        // A confirmed batch backpressures the 65th command. Once
        // admitted, the retried draw must fence its own sampled generation.
        const auto first_seed = seed->load();
        const auto confirmation_waits = arm64_perf_detail->draw_confirmation_waits;
        fb.color_texture = shared;
        context.bindings()[0] = source;
        const auto source_version = surface.mark_gpu_write();
        std::promise<void> delayed, delayed_last;
        blocker = block(delayed);
        clear(0xff111111);
        for (unsigned n = 0; n < 63; ++n)
            draw(17);
        require(arm64_perf_detail->draw_confirmation_waits == confirmation_waits,
            "clear-first pipeline waited for confirmation");
        through_batch = enqueue_gles_host_work(0, [](DisplayFrame&) { return true; });
        stall_admitted = block(delayed_last);
        const auto deferred_before_retry = arm64_perf_detail->draw_deferred;
        dispatch(Gl::DrawElements);
        require(gles.has_pending_host_call() && gles.complete_host_calls().empty() &&
                seed->load() == first_seed && pending(), "deferred batch exceeded its credit bound");
        delayed.set_value();
        await(through_batch);
        complete(Gl::DrawElements);
        const auto reader = source->storage->last_sample.lock();
        require(reader && !reader->ready() && !stall_admitted->ready() && pending() &&
                arm64_perf_detail->draw_deferred == deferred_before_retry + 1 &&
                seed->load() == first_seed + 64 && surface.pixel_generation() == source_version,
            "deferred retry completed early or waited past admission");
        delayed_last.set_value();
        await(stall_admitted);
        stall_admitted.reset();
        through_batch.reset();
        flush_and_wait();
        require(reader->succeeded() && seed->load() == first_seed + 65 && pending() &&
                SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t> {
                    0xff123456, 0xff111111, 0xff111111, 0xff111111 } && !context.error->load(),
            "deferred pressure lost a draw, published early or dropped the sampler");

        // Resolve a sampler after its default layout has been cached, then
        // switch units twice without changing the number of locations.
        constexpr char sampler_name[] = "source";
        require(memory.write(base + 128, std::as_bytes(std::span { sampler_name })), "write sampler name");
        cpu.x[1] = 17;
        cpu.x[2] = base + 128;
        immediate(Gl::GetUniformLocation);
        require(cpu.x[0] == 0, "query sampler after first draw");
        for (auto unit : { 1U, 0U }) {
            context.texture_units[1 - unit][0].reset();
            context.texture_units[unit][0] = source;
            cpu.x[1] = 0;
            cpu.x[2] = unit;
            immediate(Gl::Uniform1i);
            clear(0xff888888);
            draw(17);
            flush_and_wait();
            require(!context.error->load() && SurfaceStore::read_shared_argb(backing) ==
                    std::vector<std::uint32_t> { 0xff123456U + unit, 0xff888888, 0xff888888, 0xff888888 },
                "sampler layout froze the default or previous unit");
        }
        const auto before = seed->load();
        const auto sampled = surface.mark_gpu_write();
        std::promise<void> producer, successor;
        blocker = block(producer);
        fb.color_texture = shared;
        context.bindings()[0] = source;
        clear(0x55667788);
        draw(17);
        context.scissor = true;
        context.scissor_rectangle = { 1, 0, 1, 1 };
        context.color_mask = { false, true, false, true };
        clear(0xaabbccdd);
        context.scissor = false;
        context.color_mask.fill(true);
        const auto name = fence();
        require(pending() && seed->load() == before, "fence published pending pixels");
        status(name, 0x9118);
        cpu.x[1] = name;
        cpu.x[2] = cpu.x[3] = 0;
        immediate(Gl::ClientWaitSync);
        require(cpu.x[0] == 0x911b, "zero timeout waited for GPU completion");
        cpu.x[3] = UINT64_MAX;
        immediate(Gl::WaitSync);
        auto later = block(successor);
        fb.color_texture = source;
        clear(0xabcdef01);
        require(surface.pixel_generation() == sampled && !source->storage->last_sample.expired(),
            "private clear advanced an in-flight resident sample");
        cpu.x[1] = name;
        cpu.x[2] = 1;
        cpu.x[3] = UINT64_MAX;
        dispatch(Gl::ClientWaitSync);
        require(gles.has_pending_host_call() && gles.complete_host_calls().empty(),
            "blocking wait did not park at the fence");
        producer.set_value();
        await(blocker);
        complete(Gl::ClientWaitSync);
        require(cpu.x[0] == 0x911c && !later->ready() && surface.pixel_generation() == sampled &&
                pending() && seed->load() == before + 3,
            "client wait consumed a later command, lost the sample or published early");
        immediate(Gl::ClientWaitSync);
        require(cpu.x[0] == 0x911a, "completed client wait was not already signaled");
        status(name, 0x9119);
        cpu.x[1] = name;
        immediate(Gl::DeleteSync);
        immediate(Gl::IsSync);
        require(!cpu.x[0], "deleted fence remained visible");
        successor.set_value();
        await(later);
        cpu.x[1] = 0x1702;
        cpu.x[2] = shared->name;
        issue(Gl::FinishObjectApple);
        require(!pending() && !context.error->load() && surface.pixel_generation() > sampled &&
                SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t> {
                    0xff123456, 0x55667788, 0x55667788, 0xaa66cc88 },
            "FinishObjectAPPLE lost the resident sample or masked deferred clear");

        fb.color_texture = shared;
        std::promise<void> reject;
        blocker = block(reject);
        clear(0xff010203);
        draw(99);
        immediate(Gl::Flush);
        const auto failed = fence();
        clear(0, UINT32_MAX);
        require(context.error->load() == invalid_value, "missing immediate clear validation error");
        reject.set_value();
        await(blocker);
        cpu.x[1] = failed;
        cpu.x[2] = 0;
        cpu.x[3] = UINT64_MAX;
        issue(Gl::ClientWaitSync);
        require(cpu.x[0] == 0x911d, "failed asynchronous draw signaled its fence");
        status(failed, 0x9118);
        issue(Gl::GetError);
        require(cpu.x[0] == invalid_operation && !context.error->load() &&
                SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff010203),
            "rejection lost the last valid sequence or superseded the earlier error");
        cpu.x[1] = failed;
        immediate(Gl::DeleteSync);
        clear(0xff102030);
        issue(Gl::Finish);
        require(!pending() && !context.error->load() &&
                SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff102030),
            "finish failed to recover after a rejected draw");

        clear(0xff334454);
        flush_and_wait();
        // Lease an unfinished IOSurface on the same worker. A later
        // overwrite may replace A only after the private draw consumed it.
        {
            std::promise<void> allow;
            blocker = block(allow);
            const auto reads = DeferredRenderer::readbacks.load();
            clear(0xff334455);
            fb.color_texture = destination;
            context.bindings()[0] = shared;
            draw(17);
            fb.color_texture = shared;
            clear(0xff667788);
            require(!blocker->ready() && pending(), "same-worker lease parked or drained");
            allow.set_value();
            await(blocker);
            flush_and_wait();
            require(!context.error->load() && pending() && DeferredRenderer::readbacks == reads &&
                    destination->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                        std::vector<std::uint32_t>(4, 0xff334455) &&
                    SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff667788) &&
                    !gate->failed(), "late lease lost FIFO order or publication");
        }

        // Sampling a completed, pending IOSurface must lease exactly the
        // latest attachment without consuming its eventual CPU publication.
        const auto before_lease = DeferredRenderer::readbacks.load();
        clear(0xff546576);
        clear(0xff987654);
        flush_and_wait();
        fb.color_texture = source;
        context.bindings()[0] = shared;
        draw(17);
        flush_and_wait();
        require(pending() && !context.error->load() && DeferredRenderer::readbacks == before_lease &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                    std::vector<std::uint32_t>(4, 0xff987654),
            "GPU sampler missed the newest lease or consumed the CPU drain");
        fb.color_texture = shared;
        context.bindings()[0] = source;
        require(SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff987654) &&
                DeferredRenderer::readbacks == before_lease + 1, "GPU lease lost CPU publication");

        // Supersede a pending backing on a different worker. The transfer
        // must never publish the old image unless the new clear is rejected.
        std::shared_ptr<GlesProgramWorker> other = GlesProgramWorker::begin_create(init);
        require(other && init, "create second deferred CPU worker");
        await(init->completion);
        other->complete_initialization(std::move(init->value));
        other->record_program(17, true);
        other->record_program(18, true);
        other->record_program(98, true);
        {
            std::promise<void> allow;
            blocker = block(allow);
            const auto reads_before = DeferredRenderer::readbacks.load();
            clear(0xff345678);
            fb.color_texture = destination;
            context.bindings()[0] = shared;
            std::swap(group.worker, other);
            context.program = 17;
            cpu.x[1] = triangles;
            cpu.x[2] = 3;
            cpu.x[3] = unsigned_byte;
            cpu.x[4] = base;
            dispatch(Gl::DrawElements);
            require(gles.has_pending_host_call() && cpu.pc == gles.gateway_ &&
                    !blocker->ready() && gles.complete_host_calls().empty() && pending(),
                "different worker bypassed the producer barrier");
            allow.set_value();
            await(blocker);
            complete(Gl::DrawElements);
            issue(Gl::Finish);
            require(!gate->failed() && !pending() && DeferredRenderer::readbacks == reads_before + 1 &&
                    !context.error->load() &&
                    destination->storage->target->snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                        std::vector<std::uint32_t>(4, 0xff345678),
                "cross-worker CPU fallback lost the exact IOSurface producer");
            std::swap(group.worker, other);
            fb.color_texture = shared;
            context.bindings()[0] = source;
        }
        auto* tracker = SurfaceStore::shared_page_tracker(backing);
        for (auto replacement : { 0xff020202U, 0xffbadbadU, 0xffdead01U, 0xffdead02U, 0xff030303U }) {
            const bool rollback = replacement != 0xff020202 && replacement != 0xff030303;
            const auto generation = tracker->generation();
            clear(replacement == 0xff030303 ? 0xffdead03 : 0xff010101);
            flush_and_wait();
            std::swap(group.worker, other);
            std::promise<void> handoff;
            blocker = block(handoff);
            clear(replacement);
            require(pending() && !blocker->ready() && tracker->generation() == generation,
                "worker transfer blocked or scattered its rollback image");
            handoff.set_value();
            await(blocker);
            issue(Gl::GetError);
            require(cpu.x[0] == (rollback ? invalid_operation : no_error) &&
                    SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(
                        4, rollback ? 0xff010101 : replacement) &&
                    tracker->generation() == *generation + 1,
                "worker handoff failed to preserve exactly one authoritative image");
        }
        init.reset();
        blocker.reset();
        later.reset();
        // Hold all 256 result credits, then release them separately from the
        // worker. Neither path may spin, consume a sync name or set GL errors.
        for (auto op : { Gl::FenceSync, Gl::Clear }) {
            std::promise<void> pressure;
            std::vector<std::shared_ptr<GlesWorkResult>> jobs;
            jobs.push_back(block(pressure));
            while (auto job = enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }))
                jobs.push_back(std::move(job));
            require(jobs.size() == 256, "executor result credits leaked before saturation");
            const auto next = gles.next_sync_name_;
            context.color = 0xff445566;
            cpu.x[1] = op == Gl::Clear ? color_buffer_bit : 0x9117;
            cpu.x[2] = 0;
            dispatch(op);
            require(gles.has_pending_host_call() && gles.complete_host_calls().empty() &&
                    cpu.pc == gles.gateway_ && cpu.x[0] == 1 && gles.next_sync_name_ == next &&
                    group.syncs.empty() && !pending() && !context.error->load(), "executor pressure lost GL state");
            pressure.set_value();
            await(jobs.back());
            require(gles.complete_host_calls().empty(), "retry ignored retained result credits");
            jobs.clear();
            complete(op);
            if (op == Gl::FenceSync) {
                require(cpu.x[0] == next && group.syncs.contains(next), "retry lost the fence name");
                cpu.x[1] = next;
                immediate(Gl::DeleteSync);
            } else {
                require(pending(), "deferred clear did not retry on capacity");
            }
            issue(Gl::Finish);
            require(!context.error->load(), "queue pressure became a GL error");
        }
        require(SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff445566),
            "retry lost deferred clear output");
        // Retained fence handles must consume no result credits.
        for (unsigned i = 0; i < 96; ++i) {
            static_cast<void>(fence());
            if (i % 16 == 15)
                await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
        }
        require(group.syncs.size() == 96 && !context.error->load(), "retained fences exhausted result credits");
        while (!group.syncs.empty()) {
            cpu.x[1] = group.syncs.begin()->first;
            immediate(Gl::DeleteSync);
        }

        // Exercise the native GLI entry, including the host retry and the
        // actual N51 CPU compositor. The mock never opens a driver context.
        constexpr auto signal_pc = 0x50000U, arguments = base + 64;
        constexpr auto service = 0x345U, connection = 0x678U;
        kernel.mobile_framebuffer_service = service;
        gles.entries_[static_cast<unsigned>(Arm64HostGles::Entry::SetInteger)] = signal_pc;
        const auto set_signal = [&](unsigned token, unsigned layer = 0, unsigned port = service) {
            require(memory.write32(arguments, port) && memory.write32(arguments + 4, token) &&
                    memory.write32(arguments + 8, layer), "write GLI signal arguments");
        };
        const auto signal = [&](KernelSharedState* state, unsigned address = arguments) {
            cpu.pc = signal_pc + 4;
            cpu.x[30] = signal_pc + 8;
            cpu.x[0] = 1;
            cpu.x[1] = eagl_gli::framebuffer_swap_signal;
            cpu.x[2] = address;
            require(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, *active_display, false, state),
                "dispatch GLI signal");
        };
        const auto finish_signal = [&] {
            const auto until = std::chrono::steady_clock::now() + 5s;
            while (gles.has_pending_host_call()) {
                static_cast<void>(gles.complete_host_calls());
                require(std::chrono::steady_clock::now() < until, "swap continuation stalled");
                std::this_thread::yield();
            }
            if (cpu.pc == signal_pc)
                signal(&kernel);
            require(cpu.pc == cpu.x[30] && !gles.has_pending_host_call(), "swap retry did not finish");
            return cpu.x[0];
        };
        const auto submit_to = [&](KernelSharedState& state, unsigned token, bool blank = false) {
            std::array<std::uint32_t, 0x138 / 4> packet {};
            packet[0x18 / 4] = token;
            if (!blank)
                packet[0x1c / 4] = iokit_abi::mobile_framebuffer_default_surface_id;
            packet[0x10c / 4] = 1;
            for (auto rect : { 0x2c, 0xcc })
                packet[rect / 4 + 2] = packet[rect / 4 + 3] = 2;
            const std::lock_guard lock(state.mach_mutex);
            auto& screen = *state.arm64_display;
            require(screen.submit_swap(1, connection, std::as_bytes(std::span { packet }), 0) == 0 &&
                    screen.has_queued_swap(token), "queue N51 scanout");
        };
        const auto submit = [&](unsigned token) { submit_to(kernel, token); };
        // Use fresh gates because failed publication must permanently close
        // each backing. Each successor is admitted before the failure runs.
        std::cerr << "Injecting three deferred bootstrap failures (publication failures expected)\n";
        enum class AfterFailure { Shader, Private, Swap };
        for (const auto next : { AfterFailure::Shader, AfterFailure::Private, AfterFailure::Swap }) {
            KernelSharedState isolated { DarwinGeneration::Ios7, "13.0.0", "11A470a" };
            isolated.mobile_framebuffer_service = service;
            isolated.arm64_display = std::make_shared<Arm64DisplayResources>(DisplayGeometry { 2, 2 });
            active_display = isolated.arm64_display.get();
            require(active_display->allocate_default_surface(), "allocate failure fixture");
            auto image = make(44, false);
            image->storage = gles.make_storage(2, 2, surface_pixel_format_bgra, {},
                active_display->surface_store().shared_pages(iokit_abi::mobile_framebuffer_default_surface_id));
            fb.color_texture = image;
            context.bindings()[0] = source;
            static_cast<void>(surface.mark_gpu_write());
            const auto& failed_backing = *image->storage->iosurface;
            const auto failed_seed = active_display->deferred_surface_seed(failed_backing);
            const auto before = failed_seed->load();
            const auto discarded = DeferredRenderer::discards.load();
            const auto swap = active_display->next_swap_token();
            const auto prior_swap = active_display->current_swap_token();
            auto independent = make(45, false);
            std::promise<void> permit;
            blocker = block(permit);
            draw(98);
            immediate(Gl::Flush);
            if (next == AfterFailure::Shader) {
                context.bindings()[0] = image;
                draw(17);
            } else if (next == AfterFailure::Private) {
                fb.color_texture = independent;
                clear(0xff223344);
                draw(18);
            } else {
                submit_to(isolated, swap);
                set_signal(swap);
                signal(&isolated);
                require(gles.waiting_for_host(1), "swap passed failed bootstrap");
            }
            require(!blocker->ready() && DeferredRenderer::discards == discarded,
                "failed bootstrap settled before release");
            permit.set_value();
            if (next == AfterFailure::Swap) {
                require(finish_signal() == 10015 && active_display->has_queued_swap(swap) &&
                        active_display->current_swap_token() == prior_swap,
                    "failed bootstrap signaled swap");
            }
            issue(Gl::GetError);
            require(cpu.x[0] == invalid_operation && failed_seed->load() == before &&
                    DeferredRenderer::discards == discarded + 1 &&
                    !SurfaceStore::read_shared_argb(failed_backing),
                "failed bootstrap escaped quarantine or discarded wrong sequence");
            if (next == AfterFailure::Private)
                require(independent->storage->target->snapshot_cpu(PerfCpuMapReason::Internal)
                        .frame.pixels.front() == 0xff223345, "failure poisoned unrelated private draw");
            fb.color_texture = shared;
            active_display = &display;
        }
        const auto token = display.next_swap_token();
        submit(token);
        const auto presented = display.display().presented_frames();
        const auto reads = DeferredRenderer::readbacks.load();
        set_signal(token);
        clear(0x44556677);
        flush_and_wait();
        signal(&kernel, base + AddressSpace64::page_size - 4);
        require(cpu.x[0] == 10014 && pending(), "bad address observed pending pixels");
        signal(nullptr);
        require(cpu.x[0] == 10008 && pending(), "null kernel observed pending pixels");
        std::promise<void> scanout;
        blocker = block(scanout);
        signal(&kernel);
        const auto key = shared->storage->key;
        require(cpu.x[0] == 1 && cpu.pc == signal_pc && gles.waiting_for_host(1) &&
                !gles.host_call_may_progress() && gles.complete_host_calls().empty() && !pending() &&
                !gate->try_begin_draw({ key.owner, key.surface, reinterpret_cast<std::uintptr_t>(&context) },
                    [] { return true; }) &&
                display.has_queued_swap(token) && display.display().presented_frames() == presented,
            "swap stalled the session, exposed the retiring attachment or signaled early");
        // A physical alias can be the first observer. It must join the
        // staged readback, and cannot consume the swap's Mach signal.
        auto observer = std::async(std::launch::async, [&] { return SurfaceStore::read_shared_argb(backing); });
        const auto claim_deadline = std::chrono::steady_clock::now() + 5s;
        while (!gate->draining()) {
            require(std::chrono::steady_clock::now() < claim_deadline, "reader did not claim swap drain");
            std::this_thread::yield();
        }
        require(observer.wait_for(0ms) == std::future_status::timeout, "reader saw pre-draw pixels");
        set_signal(0, 4); // The accepted call owns its three input words.
        scanout.set_value();
        await(blocker);
        require(observer.get() == std::vector<std::uint32_t>(4, 0x44556677) &&
                gles.host_call_may_progress() && display.has_queued_swap(token) &&
                gles.complete_host_calls() == std::vector<std::uint32_t> { 1 } &&
                display.current_swap_token() == token && !display.has_queued_swap(token) &&
                display.display().presented_frames() == presented + 1 &&
                display.display().snapshot().pixels == std::vector<std::uint32_t>(4, 0xff556677) &&
                DeferredRenderer::readbacks == reads + 1 && !context.error->load(),
            "swap read back twice, changed the guest alpha, or reordered presentation");
        // A signal handler can enter the very same veneer with a different
        // stack but the same argument address. Do not steal the saved return.
        const auto original_sp = cpu.sp;
        cpu.sp += 0x1000;
        signal(&kernel);
        require(finish_signal() == 10008 && gles.swap_results_.size() == 1,
            "nested signal handler consumed the original result");
        cpu.sp = original_sp;
        gles.wait_for_program(2, context, [] { return true; });
        signal(&kernel);
        require(!cpu.x[0] && cpu.pc == cpu.x[30] && gles.swap_results_.empty() &&
                !gles.waiting_for_host(1) && gles.waiting_for_host(2) &&
                gles.complete_host_calls() == std::vector<std::uint32_t> { 2 },
            "completed swap was reparked behind an unrelated host call");
        set_signal(token, 0, service + 1);
        signal(&kernel);
        require(finish_signal() == 10008, "wrong framebuffer service accepted");
        set_signal(token);
        signal(&kernel);
        require(finish_signal() == 10008, "retired token signaled twice");

        auto& begun = kernel.iokit_display_connections[connection];
        begun.pending_swap_token = display.next_swap_token();
        set_signal(begun.pending_swap_token, 2);
        std::promise<void> render;
        blocker = block(render);
        clear(0xff454647);
        immediate(Gl::Flush);
        signal(&kernel);
        require(gles.waiting_for_host(1) && !begun.signaled_swap_layers &&
                gles.complete_host_calls().empty() && !pending(), "swap raced a pending writer");
        render.set_value();
        await(blocker);
        require(finish_signal() == 0 && begun.signaled_swap_layers == 4 &&
                SurfaceStore::read_shared_argb(backing) == std::vector<std::uint32_t>(4, 0xff454647),
            "pre-submission layer was signaled before its pixels became visible");

        // Two independent guest PIDs and workers share the executor. Use a
        // separate display for the destructive failed-publication case.
        KernelSharedState failed_kernel { DarwinGeneration::Ios7, "13.0.0", "11A470a" };
        failed_kernel.mobile_framebuffer_service = service;
        failed_kernel.arm64_display = std::make_shared<Arm64DisplayResources>(DisplayGeometry { 2, 2 });
        require(failed_kernel.arm64_display->allocate_default_surface(), "allocate teardown fixture");
        struct SwapStorage final : std::pmr::memory_resource {
            bool reject {};
            void* do_allocate(std::size_t bytes, std::size_t alignment) override
            {
                if (std::exchange(reject, false))
                    throw std::bad_alloc();
                return std::pmr::new_delete_resource()->allocate(bytes, alignment);
            }
            void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
            {
                std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
            }
            bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
            {
                return this == &other;
            }
        };
        Cpu64 core(memory);
        for (const bool fail : { false, true }) {
            auto& state = fail ? failed_kernel : kernel;
            auto& screen = *state.arm64_display;
            SwapStorage storage;
            Arm64GlesBridge bridge;
            bridge.host_ = std::make_shared<Arm64HostGles>(storage);
            auto& peer = *bridge.host_;
            peer.renderer_ = gles.renderer_;
            peer.gateway_ = 0x60000;
            peer.entries_[static_cast<unsigned>(Arm64HostGles::Entry::SetInteger)] = signal_pc;
            peer.operations_[0] = Gl::Clear;
            auto& client = peer.contexts_[1];
            client.framebuffer = 1;
            auto& owner = peer.sharegroups_[client.sharegroup];
            owner.worker = other;
            owner.probed_programs = true;
            owner.limits.emplace();
            auto texture = std::make_shared<Texture>();
            texture->name = 1;
            texture->target = texture_2d;
            client.framebuffers[1].color_texture = texture;
            Arm64State regs {};
            const auto call = [&](std::uint64_t pc, unsigned arg) {
                regs.pc = pc + 4;
                regs.x[30] = pc + 8;
                regs.x[0] = 1;
                regs.x[1] = arg;
                regs.x[2] = arguments;
                require(bridge.dispatch(memory, regs, Arm64HostGles::gateway_svc, 2, 1, screen, false, &state),
                    "dispatch PID 2 command");
            };
            if (!fail) {
                // Poll PID 1 first, then let PID 2 reap the only available
                // credits. No worker completion can mask a missing wake.
                texture->storage = peer.make_storage(2, 2, surface_pixel_format_bgra);
                std::promise<void> first, entered, last;
                blocker = block(first);
                for (unsigned i = 0; i != 64; ++i)
                    call(peer.gateway_, color_buffer_bit);
                require(owner.pending_private_draws.size() == 64 && !bridge.has_pending_host_call(),
                    "PID 2 did not own all private credits");
                fb.color_texture = source;
                cpu.x[1] = color_buffer_bit;
                dispatch(Gl::Clear);
                require(gles.waiting_for_host(1), "PID 1 exceeded global private credits");
                auto stopped = enqueue_gles_host_work(0,
                    [&entered, done = last.get_future().share()](DisplayFrame&) {
                        entered.set_value();
                        return done.wait_for(5s) == std::future_status::ready;
                    });
                first.set_value();
                require(stopped && entered.get_future().wait_for(5s) == std::future_status::ready &&
                        gles.complete_host_calls().empty(), "PID 1 bypassed unreaped results");
                const auto epoch = gles_completion_generation();
                require(bridge.complete_host_calls().empty() && owner.pending_private_draws.empty() &&
                        gles_completion_generation() != epoch &&
                        gles.complete_host_calls() == std::vector<std::uint32_t> { 1 } && !stopped->ready(),
                    "PID 2 released private credits without waking PID 1");
                last.set_value();
                await(stopped);
                flush_and_wait();
                fb.color_texture = shared;
            }
            texture->storage = peer.make_storage(2, 2, surface_pixel_format_bgra, {},
                screen.surface_store().shared_pages(iokit_abi::mobile_framebuffer_default_surface_id));
            client.color = fail ? 0xffdead04 : 0xff858687;
            if (!fail) {
                const auto a = display.next_swap_token();
                submit(a);
                set_signal(a);
                std::promise<void> producer;
                blocker = block(producer);
                clear(0xff818283);
                signal(&kernel);
                require(gles.waiting_for_host(1) && !pending() && gles.pending_swap_ &&
                        gles.swap_results_.empty() && gles.swap_results_.capacity() >= 1,
                    "accepted swap did not reserve the unfinished producer");
                producer.set_value();
                await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
                // The writer has finished but PID 1 has not polled yet.
                call(peer.gateway_, color_buffer_bit);
                require(regs.pc == peer.gateway_ && bridge.waiting_for_host(1) &&
                        bridge.complete_host_calls().empty() && display.has_queued_swap(a) &&
                        finish_signal() == 0 && display.current_swap_token() == a &&
                        display.display().snapshot().pixels == std::vector<std::uint32_t>(4, 0xff818283) &&
                        bridge.complete_host_calls() == std::vector<std::uint32_t> { 1 },
                    "PID 2 superseded PID 1 between producer completion and readback");
            }
            call(peer.gateway_, color_buffer_bit);
            require(regs.pc == regs.x[30] && !bridge.has_pending_host_call(), "PID 2 clear did not resume");
            await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
            const auto b = screen.next_swap_token();
            submit_to(state, b);
            const auto successor = screen.next_swap_token();
            if (fail)
                submit_to(state, successor, true); // Ready, but behind B in the FIFO.
            const auto before = screen.display().presented_frames();
            set_signal(b);
            std::promise<void> teardown;
            blocker = block(teardown);
            // The producer is complete and staging could enqueue immediately.
            // A failed return-slot allocation must leave its original drain
            // intact, with neither a queued readback nor a pending host call.
            const auto staged_before = arm64_perf_detail->swap_readbacks;
            storage.reject = true;
            call(signal_pc, eagl_gli::framebuffer_swap_signal);
            const auto peer_key = texture->storage->key;
            auto* peer_gate = SurfaceStore::shared_page_publication_gate(*texture->storage->iosurface);
            require(!storage.reject && regs.pc == regs.x[30] && regs.x[0] == 10015 &&
                    !bridge.has_pending_host_call() && !peer.pending_swap_ && peer.swap_results_.empty() &&
                    screen.has_queued_swap(b) && arm64_perf_detail->swap_readbacks == staged_before &&
                    peer_gate && peer_gate->pending_for({ peer_key.owner, peer_key.surface,
                        reinterpret_cast<std::uintptr_t>(&client) }),
                "swap allocation failure stranded its reservation or submitted a readback");
            call(signal_pc, eagl_gli::framebuffer_swap_signal);
            require(bridge.waiting_for_host(1) && screen.has_queued_swap(b) &&
                    peer.pending_swap_ && peer.swap_results_.capacity() >= 1 &&
                    arm64_perf_detail->swap_readbacks == staged_before + 1, "teardown missed pending swap");
            bridge.forget_thread(1);
            teardown.set_value();
            // Exit flush and exec reset must each finish an orphaned call,
            // and a reset after a flush must not signal the layer twice.
            if (fail) {
                std::cerr << "Injecting teardown readback failure (one publication failure expected)\n";
                bridge.flush_shared_publications();
                require(peer_gate->failed(), "teardown readback failure did not quarantine backing");
            }
            peer.gateway_ = 0; // No overrides were installed by this fixture.
            bridge.reset(core);
            require(!screen.has_queued_swap(std::nullopt) && screen.display().presented_frames() == before + 1 &&
                    screen.current_swap_token() == (fail ? successor : b) &&
                    (fail || screen.display().snapshot().pixels == std::vector<std::uint32_t>(4, 0xff858687)),
                "teardown stranded the display queue or presented the wrong transaction");
        }
        // Teardown and failed allocations must return every ordinary result
        // credit. With all of them held, only the emergency drain can run.
        blocker.reset();
        clear(0xff78797a);
        flush_and_wait();
        {
            std::vector<std::shared_ptr<GlesWorkResult>> held;
            for (unsigned i = 0; i < 256; ++i) {
                held.push_back(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
                await(held.back());
            }
            const auto saturated = display.next_swap_token();
            submit(saturated);
            set_signal(saturated);
            const auto before = arm64_perf_detail->swap_readbacks;
            signal(&kernel);
            require(!gles.has_pending_host_call() && !gles.pending_swap_ && gles.swap_results_.empty() &&
                    cpu.x[0] == 0 && cpu.pc == cpu.x[30] && display.current_swap_token() == saturated &&
                    arm64_perf_detail->swap_readbacks == before &&
                    display.display().snapshot().pixels == std::vector<std::uint32_t>(4, 0xff78797a),
                "ordinary credit exhaustion lost the swap's emergency drain");
        }
        const auto next_token = display.next_swap_token();
        submit(next_token);
        set_signal(next_token);
        require(SurfaceStore::fill_shared_argb(backing, 0xff135724, { 0, 0, 1, 1 }), "alias update");
        signal(&kernel);
        require(finish_signal() == 0 && display.display().snapshot().pixels.front() == 0xff135724,
            "display reused a published frame after an alias write");
        const auto failed_token = display.next_swap_token();
        submit(failed_token);
        set_signal(failed_token);
        clear(0xffdead04);
        flush_and_wait();
        std::promise<void> fail_readback;
        blocker = block(fail_readback);
        signal(&kernel);
        require(gles.waiting_for_host(1) && !pending(), "failed readback was not staged");
        fail_readback.set_value();
        await(blocker);
        // Simulate a competing observer retiring the failed batch before
        // the original caller is polled. A retry must still return the error.
        std::cerr << "Injecting swap readback failure (one publication failure expected)\n";
        require(!Arm64HostGles::drain_lazy_shared() && Arm64HostGles::drain_lazy_shared() &&
                finish_signal() == 10015 && context.error->take() == invalid_operation &&
                display.has_queued_swap(failed_token) && display.current_swap_token() == next_token &&
                !SurfaceStore::read_shared_argb(backing), "failed swap exposed pixels or signaled Mach");
        signal(&kernel);
        require(finish_signal() == 10015 && context.error->take() == invalid_operation &&
                display.has_queued_swap(failed_token) && display.current_swap_token() == next_token,
            "a second signal forgot a failed backing after batch retirement");

        // A legal 64 MiB retained image leaves no room for DrawPacket.
        // Exercise the real payload check and a one-pixel CPU publication.
        constexpr unsigned side = 4096;
        Arm64DisplayResources large { { side, side } };
        require(large.allocate_default_surface(), "allocate maximum IOSurface");
        auto image = gles.make_storage(side, side, surface_pixel_format_bgra, {},
            large.surface_store().shared_pages(iokit_abi::mobile_framebuffer_default_surface_id));
        require(image && image->iosurface && image->ensure_publication_target(), "create maximum attachment");
        image->resident_cpu_frame = image->target->replace_cpu_retained(std::vector<std::uint32_t>(side * side));
        auto* large_tracker = SurfaceStore::shared_page_tracker(*image->iosurface);
        require(large_tracker && !image->resident_cpu_frame.expired(), "missing maximum retained baseline");
        const auto old_generation = large_tracker->generation();
        image->resident_surface_generation = old_generation;
        context.framebuffer = 2;
        auto& maximum = context.framebuffers[2];
        maximum.color = std::make_shared<Buffer>();
        maximum.color->storage = image;
        context.scissor = true;
        context.scissor_rectangle = { 0, side - 1, 1, 1 };
        context.color = 0xff444444;
        cpu.x[1] = color_buffer_bit;
        gles.gl(memory, cpu, context, Gl::Clear, 1, large);
        const auto cleared = image->resident_cpu_frame.lock();
        require(old_generation && large_tracker->generation() == *old_generation + 1 && cleared &&
                cleared->pixels[0] == context.color && cleared->pixels[1] == 0 &&
                !gles.has_pending_host_call() && !context.error->load(), "maximum clear failed CPU fallback");
        const auto& counters = *arm64_perf_detail;
        require(counters.draw_ordinary_waits == counters.draw_feedback_waits +
                counters.draw_private_capture_waits + counters.draw_own_batch_waits +
                counters.draw_no_seed_waits + counters.draw_untracked_waits, "ordinary wait partition");
        const auto report = perf.finish();
        require(report.find("draw_admission_waits=2 ") != std::string::npos &&
                report.find("swap_readbacks=6 ") != std::string::npos &&
                report.find("swap_waits=0") == std::string::npos, "missing draw or swap attribution");
    }

    static void check_wrapped()
    {
        SurfaceStore store;
        AddressSpace64 producer, consumer;
        constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
        constexpr auto base = 0x20000U;
        const std::vector pages { std::make_shared<GuestPageBacking>(),
            std::make_shared<GuestPageBacking>() };
        require(producer.map_page_backings(base, pages, rw) &&
            consumer.map_page_backings(base * 2, pages, rw), "map wrapped sampler aliases");
        const SurfaceStore::Backing backing { .id = store.allocate_identifier(),
            .allocation_size = 8, .width = 1, .height = 2,
            .bytes_per_row = 4, .pixel_format = surface_pixel_format_bgra };
        auto lease = store.publish_shared_pages(backing, guest_memory_page_size - 4, pages);
        Arm64HostGles gles;
        gles.renderer_ = std::make_shared<FixedRenderer>(true);
        Arm64HostGles::Texture texture { 1, gles_abi::texture_2d, {},
            gles.make_storage(1, 2, surface_pixel_format_bgra) };
        texture.storage->iosurface = store.shared_pages(backing.id);
        require(lease && texture.storage->iosurface &&
            !SurfaceStore::shared_page_tracker(*texture.storage->iosurface),
            "wrapper unexpectedly became a physical owner");
        Arm64HostGles::Sharegroup group;
        Arm64PerfWindow window { "wrapped sampler" };
        const auto sample = [&](unsigned reads, std::uint32_t first, std::uint32_t last) {
            for (int repeat = 0; repeat < 3; ++repeat) {
                require(gles.refresh_sampled_texture(group, texture), "refresh wrapper");
                const auto pixels = group.sampled_textures.texture(1)->levels.at(0).pixels();
                require(pixels[0] == last && pixels[1] == first &&
                    arm64_perf->samples[static_cast<unsigned>(Arm64Phase::Readback)].calls == reads,
                    "wrapped cache missed or failed to observe an alias write");
            }
        };
        sample(1, 0, 0);
        require(producer.write32(base + guest_memory_page_size, 0xff102030), "write last page");
        sample(2, 0, 0xff102030);
        require(consumer.write32(base * 2 + guest_memory_page_size - 4, 0xff405060), "write first page");
        sample(3, 0xff405060, 0xff102030);
    }

    static void check_sampling(std::shared_ptr<GlesProgramWorker> worker, bool vulkan)
    {
        using namespace gles_abi;
        using Gl = Arm64HostGles::Gl;
        Arm64HostGles gles;
        if (vulkan) {
            configure_gles_backend(GlesBackend::Vulkan);
            gles.renderer_ = shared_gles_renderer();
            require(gles.renderer_ && worker->shares_target_with(*gles.renderer_),
                "private sampler requires matching Vulkan and EGL devices");
            check_gpu_triangle_fill(*gles.renderer_);
        } else {
            gles.renderer_ = std::make_shared<FixedRenderer>(true);
        }
        Arm64DisplayResources display { { 2, 2 } };
        require(display.allocate_default_surface(), "allocate lazy destination");
        auto& context = gles.contexts_[1];
        auto& group = gles.sharegroups_[context.sharegroup];
        group.worker = worker;
        group.probed_programs = true;
        group.limits.emplace();
        AddressSpace64 memory;
        constexpr auto base = 0x20000U;
        require(memory.map_page_backings(base, std::vector { std::make_shared<GuestPageBacking>() },
            MemoryPermission::Read | MemoryPermission::Write), "map GL inputs");
        constexpr std::array<float, 8> quad { -1, -1, 1, -1, -1, 1, 1, 1 };
        require(memory.write(base, std::as_bytes(std::span { quad })), "write quad");
        const auto link = [&](unsigned name, const char* fragment) {
            auto job = worker->enqueue_link(name,
                "attribute vec2 p; varying highp vec2 uv; void main(){"
                "gl_Position=vec4(p,0.,1.);uv=p*.5+.5;}", fragment, {{"p", 0}});
            require(bool(job), "queue private shader");
            await(job->completion);
            require(job->value.result.linked && (group.programs.program(name) ||
                group.programs.create_program(name) == name),
                "link private shader");
            auto& program = *group.programs.program(name);
            program.linked = true;
            program.deferred_cpu_compatible = job->value.result.deferred_cpu_compatible;
            program.attributes = job->value.result.attributes;
            program.active_uniforms = job->value.result.active_uniforms;
            group.forget_layout(name);
            worker->record_program(name, true);
        };
        auto* destination = &display;
        link(20, "void main(){gl_FragColor=vec4(0.,0.,1.,1.);}");
        link(18, "void main(){gl_FragColor=vec4(1.,0.,0.,1.);}");
        link(19, "varying highp vec2 uv; uniform sampler2D t;"
            "void main(){gl_FragColor=texture2D(t,uv).bgra;}");
        context.vertices[0] = { base, 2, 8, float_type, true, false };
        context.viewport = { 0, 0, 2, 2 };
        context.framebuffer = 1;
        auto& color = context.framebuffers[1].color_texture;
        auto& source = context.bindings()[0];
        const auto make = [&](unsigned name) {
            auto texture = std::make_shared<Arm64HostGles::Texture>();
            texture->name = name;
            texture->target = texture_2d;
            texture->sampler.min_filter = texture->sampler.mag_filter = nearest;
            texture->storage = gles.make_storage(2, 2, surface_pixel_format_rgba);
            texture->storage->internal_format = rgba;
            return texture;
        };
        const auto attach_surface = [&](Arm64DisplayResources& owner, std::uint32_t target,
                                        std::uint32_t width = 2) {
            const std::array<std::uint32_t, 9> words {
                iokit_abi::mobile_framebuffer_default_surface_id, target, 0, width, 2, 0, 0, 0, 0
            };
            require(memory.write(base + 256, std::as_bytes(std::span { words })), "write GLI attachment");
            return gles.set_integer(memory, context, eagl_gli::iosurface_attachment,
                base + 256, 1, owner, nullptr);
        };
        const auto orient = [&](bool inverted) {
            require(memory.write32(base + 256, texture_2d) && memory.write32(base + 260, !inverted) &&
                    !gles.set_integer(memory, context, eagl_gli::iosurface_orientation,
                        base + 256, 1, display, nullptr), "set GLI texture orientation");
        };
        auto shared = make(10);
        source = shared;
        require(!attach_surface(display, texture_2d) && !shared->storage->target,
            "attaching A allocated a private CPU frame");
        auto* tracker = SurfaceStore::shared_page_tracker(*shared->storage->iosurface);
        Arm64State cpu;
        gles.gateway_ = 0x40000;
        const auto issue = [&](Gl op, std::uint32_t expected_error = no_error) {
            gles.operations_[0] = op;
            const auto entry_pc = gles.gateway_ + 4;
            cpu.x[30] = entry_pc + 4;
            cpu.x[0] = 1;
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            do {
                require(std::chrono::steady_clock::now() < deadline, "GL retry stalled");
                cpu.pc = entry_pc;
                require(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, *destination),
                    "dispatch GL command");
                while (gles.has_pending_host_call()) {
                    static_cast<void>(gles.complete_host_calls());
                    require(std::chrono::steady_clock::now() < deadline, "private draw stalled");
                    std::this_thread::yield();
                }
            } while (cpu.pc == gles.gateway_);
            require(cpu.pc == cpu.x[30], "GL command did not return to caller");
            require(context.error->load() == expected_error, "unexpected GL command error");
        };
        const auto flush_and_wait = [&] {
            issue(Gl::Flush);
            issue(Gl::GetError);
            require(cpu.x[0] == no_error, "unexpected error after flush");
        };
        const auto draw = [&](unsigned program) {
            context.program = program;
            cpu.x[1] = triangle_strip;
            cpu.x[2] = 0;
            cpu.x[3] = 4;
            issue(Gl::DrawArrays);
        };
        const auto clear = [&] {
            context.color = 0xff0000ff;
            cpu.x[1] = color_buffer_bit;
            issue(Gl::Clear);
        };
        constexpr auto red = 0xffff0000U, blue = 0xff0000ffU;
        Arm64PerfWindow perf { "EGL feedback" };
        link(22, "varying highp vec2 uv; uniform sampler2D t,u;"
            "void main(){gl_FragColor=vec4(texture2D(t,uv).b,texture2D(u,uv).r,0.,1.);}");
        const auto u_location = group.programs.program(22)->remember_uniform_location("u");
        require(u_location >= 0 && group.programs.set_uniform(22, u_location, 1),
            "assign second feedback unit");
        for (bool iosurface : { false, true }) {
            color = source = iosurface ? shared : make(50);
            context.texture_units[1][0] = source;
            const auto generation = tracker->generation();
            const auto before = arm64_perf_detail->draw_deferred;
            const auto private_before = arm64_perf_detail->draw_private;
            std::promise<void> permit;
            auto blocked = enqueue_gles_host_work(0, [allow = permit.get_future().share()](DisplayFrame&) {
                return allow.wait_for(5s) == std::future_status::ready;
            });
            require(bool(blocked), "block EGL feedback");
            draw(18);
            draw(19);
            draw(22);
            require(!blocked->ready() && tracker->generation() == generation &&
                    !arm64_perf_detail->draw_feedback_waits && !arm64_perf_detail->draw_producer_waits &&
                    (iosurface ? arm64_perf_detail->draw_deferred == before + 3 :
                        arm64_perf_detail->draw_private == private_before + 3),
                "feedback did not pipeline behind blocked worker");
            permit.set_value();
            flush_and_wait();
            DisplayFrame output;
            require(tracker->generation() == generation &&
                    (iosurface ? SurfaceStore::read_shared_argb(*shared->storage->iosurface) ==
                            std::vector<std::uint32_t>(4, red) :
                        gles.renderer_->read_surface(*color->storage->target, output) &&
                            output.pixels == std::vector<std::uint32_t>(4, red)),
                "feedback snapshot sampled stale pixels");
        }
        auto mixed_source = make(51);
        color = mixed_source;
        draw(18);
        flush_and_wait();
        color = source = shared;
        context.texture_units[1][0] = mixed_source;
        draw(20);
        draw(22);
        require(SurfaceStore::read_shared_argb(*shared->storage->iosurface) ==
                std::vector<std::uint32_t>(4, 0xffffff00U), "mixed feedback sampler lost input");
        context.texture_units[1][0].reset();
        auto mismatch = make(52);
        source = mismatch;
        require(!attach_surface(display, texture_2d), "attach feedback alias");
        mismatch->storage->inverted_vertical = !shared->storage->inverted_vertical;
        draw(19);
        require(arm64_perf_detail->draw_feedback_waits == 1, "orientation mismatch pipelined");
        source = shared;
        source->sampler.min_filter = nearest_mipmap_linear;
        draw(19);
        source->sampler.min_filter = nearest;
        require(arm64_perf_detail->draw_feedback_waits == 2 &&
                SurfaceStore::read_shared_argb(*shared->storage->iosurface) ==
                    std::vector<std::uint32_t>(4, 0xff000000), "incomplete mip feedback pipelined");
        if (!vulkan) {
            // Independent stores deliberately reuse the same numeric ID.
            Arm64DisplayResources second { { 2, 2 } }, third { { 2, 2 } };
            require(second.allocate_default_surface() && third.allocate_default_surface(),
                "allocate IOSurface consumers");
            auto b = make(12), c = make(13);
            source = b;
            require(!attach_surface(second, texture_2d), "attach B");
            source = c;
            require(!attach_surface(third, texture_2d), "attach C");
            const auto& a = *shared->storage->iosurface;
            auto* gate = SurfaceStore::shared_page_publication_gate(a);
            const auto key = shared->storage->key;
            const auto pending = [&] {
                return gate->pending_for({ key.owner, key.surface,
                    reinterpret_cast<std::uintptr_t>(&context) });
            };
            const auto verify = [](const auto& texture, unsigned expected) {
                auto pixels = SurfaceStore::read_shared_argb(*texture->storage->iosurface);
                if (pixels && *pixels != std::vector<std::uint32_t>(4, expected)) {
                    std::cerr << "texture " << texture->name << " expected " << std::hex << expected;
                    for (auto pixel : *pixels)
                        std::cerr << " " << pixel;
                    std::cerr << std::dec << "\n";
                }
                require(pixels && *pixels == std::vector<std::uint32_t>(4, expected),
                    "unexpected IOSurface pixels");
            };
            const auto producer = worker;
            const auto render = [&](unsigned program) {
                destination = &display;
                group.worker = producer;
                color = shared;
                draw(program);
                require(pending(), "producer failed to defer A");
            };
            const auto sample = [&](const auto& output, const auto& consumer, unsigned program = 19) {
                destination = output == b ? &second : output == c ? &third : &display;
                group.worker = consumer;
                color = output;
                source = shared;
                draw(program);
            };
            group.textures.emplace(shared->name, shared);
            group.textures.emplace(b->name, b);
            auto rb = std::make_shared<Arm64HostGles::Renderbuffer>();
            rb->storage = b->storage;
            group.renderbuffers.emplace(7, rb);
            // The producer occupies this worker's deferred slot. The first
            // ordinary draw to C must create its publication cache on demand.
            render(18);
            require(!shared->storage->target && !c->storage->target,
                "deferred draw or attachment allocated a CPU frame");
            sample(c, producer);
            verify(c, blue);
            require(pending() && c->storage->target, "first ordinary draw lost its publication");
            verify(shared, red);
            for (const auto attach : { Gl::FramebufferTexture, Gl::FramebufferRenderbuffer }) {
                const auto generation = tracker->generation();
                render(18);
                destination = &second;
                cpu.x[1] = framebuffer;
                cpu.x[2] = 1;
                issue(Gl::BindFramebuffer);
                cpu.x[2] = color_attachment0;
                cpu.x[3] = attach == Gl::FramebufferTexture ? texture_2d : renderbuffer;
                cpu.x[4] = attach == Gl::FramebufferTexture ? b->name : 7;
                cpu.x[5] = 0;
                issue(attach);
                require(pending() && context.framebuffers.at(1).color_storage() == b->storage,
                    "replacing the FBO attachment published A or failed to attach B");
                context.color = 0xff00ff00;
                cpu.x[1] = color_buffer_bit;
                issue(Gl::Clear);
                verify(b, 0xff00ff00);
                require(pending(), "clearing B published A");
                cpu.x[1] = texture_2d;
                cpu.x[2] = shared->name;
                issue(Gl::BindTexture);
                cpu.x[2] = texture_min_filter;
                cpu.x[3] = nearest;
                issue(Gl::TexParameter);
                require(pending(), "binding or configuring the sampler published A");
                draw(19);
                verify(b, blue);
                require(pending() && tracker->generation() == generation, "same-worker sampler drained A");
                verify(shared, red);
                require(!pending(), "CPU observer did not drain A");
                context.framebuffers.at(1).color.reset();
            }

            render(20);
            const auto before_finish = tracker->generation();
            issue(Gl::Finish);
            require(!pending() && tracker->generation() != before_finish, "finish did not publish A");
            verify(shared, blue);

            std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
            // Fill the stream with A and 15 independent destinations. Worker 17
            // samples A, so both that draw and the next must evict older outputs.
            render(18);
            std::vector<std::unique_ptr<Arm64DisplayResources>> stores;
            std::vector<decltype(shared)> outputs;
            const auto output_pending = [&](std::size_t index) {
                const auto& storage = *outputs[index]->storage;
                return SurfaceStore::shared_page_publication_gate(*storage.iosurface)->pending_for(
                    { storage.key.owner, storage.key.surface, reinterpret_cast<std::uintptr_t>(&context) });
            };
            for (unsigned i = 0; i < 17; ++i) {
                worker = GlesProgramWorker::begin_create(init);
                require(worker && init, "create LRU worker");
                await(init->completion);
                worker->complete_initialization(std::move(init->value));
                init.reset();
                if (i == 15)
                    link(19, "varying highp vec2 uv; uniform sampler2D t;"
                        "void main(){gl_FragColor=texture2D(t,uv).bgra;}");
                else
                    link(18, "void main(){gl_FragColor=vec4(1.,0.,0.,1.);}");
                stores.push_back(std::make_unique<Arm64DisplayResources>(DisplayGeometry { 2, 2 }));
                destination = stores.back().get();
                require(destination->allocate_default_surface(), "allocate LRU surface");
                group.worker = worker;
                source = make(100 + i);
                require(!attach_surface(*destination, texture_2d), "attach LRU surface");
                outputs.push_back(source);
                color = source;
                source = shared;
                draw(i == 15 ? 19 : 18);
                require(pending() && output_pending(i), "LRU lost source or newest draw");
                for (unsigned j = 0; j <= i; ++j)
                    require(output_pending(j) == (i - j < 15), "unexpected pending LRU order");
            }
            require(Arm64HostGles::drain_lazy_shared(), "drain capped stream");
            verify(shared, red);
            for (unsigned i = 0; i < outputs.size(); ++i)
                verify(outputs[i], i == 15 ? blue : red);

            worker = GlesProgramWorker::begin_create(init);
            require(worker && init, "create second EGL worker");
            await(init->completion);
            worker->complete_initialization(std::move(init->value));
            init.reset();
            link(19, "varying highp vec2 uv; uniform sampler2D t;"
                "void main(){gl_FragColor=texture2D(t,uv).bgra;}");
            // Quantize the half-texel blend to avoid driver-specific rounding of 127.5.
            link(21, "uniform sampler2D t; void main(){"
                "gl_FragColor=step(vec4(.25),texture2D(t,vec2(1.,.5)));}");
            destination = &display;
            group.worker = producer;
            color = source = shared;
            const auto before_clear = tracker->generation();
            clear();
            require(pending() && tracker->generation() == before_clear &&
                    !shared->storage->target && shared->storage->resident_draw_sequence,
                "full clear did not stay on the GPU");
            verify(shared, blue);
            require(!pending(), "CPU observation did not publish the clear");
            for (bool inverted : { false, true }) {
                orient(inverted);
                const auto before = tracker->generation();
                clear();
                context.scissor = true;
                context.scissor_rectangle = { 0, 0, 1, 1 };
                context.color = 0xbf8040ffU;
                cpu.x[1] = color_buffer_bit;
                issue(Gl::Clear);
                context.scissor = false;
                require(pending() && tracker->generation() == before,
                    "scissored clear drained the full clear");
                std::vector<std::uint32_t> pixels(4, blue);
                pixels[inverted ? 0 : 2] = context.color;
                require(SurfaceStore::read_shared_argb(a) == pixels,
                    "scissored clear lost orientation, channels or untouched pixels");
            }
            orient(false);
            clear();
            const auto before_sample = tracker->generation();
            sample(b, worker);
            verify(b, red);
            require(pending() && tracker->generation() == before_sample,
                "cross-context clear sampling drained the producer");
            render(18);
            sample(b, worker);
            verify(b, blue);
            require(pending() && tracker->generation() == before_sample,
                "clear then draw lost deferred sampling");
            destination = &display;
            color = source = shared;
            group.worker = worker;
            clear();
            require(pending() && tracker->generation() == before_sample,
                "worker handoff scattered the superseded draw");
            verify(shared, blue);

            auto view = make(14);
            for (bool inverted : { false, true }) {
                source = shared;
                orient(inverted);
                const auto generation = tracker->generation();
                render(18);
                context.scissor = true;
                context.scissor_rectangle = { 0, 0, 2, 1 };
                render(20);
                context.scissor = false;
                issue(Gl::Flush);

                group.worker = worker;
                source = view;
                require(!attach_surface(display, texture_2d) && !view->storage->target &&
                        view->storage != shared->storage && pending(),
                    "attaching the consumer view published A or copied its pixels");
                // Exercise an actual change even for the default orientation.
                orient(!inverted);
                orient(inverted);
                require(pending() && tracker->generation() == generation,
                    "consumer orientation drained the producer");
                destination = &second;
                color = b;
                draw(19);
                require(SurfaceStore::read_shared_argb(*b->storage->iosurface) ==
                        std::vector<std::uint32_t> { blue, blue, red, red } &&
                        pending() && tracker->generation() == generation && !view->storage->target,
                    "attached cross-worker sample lost rows or observed CPU pixels");
                source = shared;
                orient(!inverted);
                require(!pending() && SurfaceStore::read_shared_argb(a) ==
                        (inverted ? std::vector<std::uint32_t> { blue, blue, red, red }
                                  : std::vector<std::uint32_t> { red, red, blue, blue }),
                    "producer orientation did not publish the original row order");
            }

            // Replacing the only texture reference to a pending producer must
            // leave its previous storage alive through the gate callback.
            source = color = view;
            destination = &display;
            group.worker = producer;
            const auto old_key = view->storage->key;
            draw(18);
            require(!attach_surface(third, texture_2d) &&
                    gate->pending_for({ old_key.owner, old_key.surface,
                        reinterpret_cast<std::uintptr_t>(&context) }),
                "rebinding a producer drained the old backing");
            verify(shared, red);

            constexpr auto green = 0xff00ff00U, white = 0xffffffffU, magenta = 0xffff00ffU;
            const std::array initial { red, green, blue, white };
            require(SurfaceStore::write_shared_argb(a, initial, { 0, 0, 2, 2 }),
                "populate CPU-backed A");
            context.renderbuffer = 7;
            require(!attach_surface(display, renderbuffer) && !rb->storage->target,
                "attach CPU-backed renderbuffer");
            const auto original = rb->storage;
            require(attach_surface(display, renderbuffer, 3) == 10008 && rb->storage == original,
                "invalid GLI width did not return bad_value or replaced storage");
            color.reset();
            context.framebuffers.at(1).color = rb;
            cpu.x[1] = cpu.x[2] = 0;
            cpu.x[3] = cpu.x[4] = 2;
            cpu.x[5] = rgba;
            cpu.x[6] = unsigned_byte;
            cpu.x[7] = base + 128;
            issue(Gl::ReadPixels);
            require(memory.read32(base + 128) == red && memory.read32(base + 132) == white &&
                    memory.read32(base + 136) == blue && memory.read32(base + 140) == green,
                "ReadPixels lost CPU-backed rows or RGBA byte order");
            context.scissor = true;
            context.scissor_rectangle = { 0, 0, 1, 1 };
            context.color_mask = { true, false, false, false };
            context.color = red;
            cpu.x[1] = color_buffer_bit;
            issue(Gl::Clear);
            context.color_mask.fill(true);
            context.scissor = false;
            require(SurfaceStore::read_shared_argb(a) ==
                    std::vector<std::uint32_t> { red, green, magenta, white },
                "masked scissored clear lost CPU-backed channels");
            context.framebuffers.at(1).color.reset();
            source = view;
            require(!attach_surface(display, texture_2d), "attach CPU-populated sampler");
            color = b;
            destination = &second;
            draw(19);
            require(SurfaceStore::read_shared_argb(*b->storage->iosurface) ==
                    std::vector<std::uint32_t> { blue, green, magenta, white } &&
                    !view->storage->target, "CPU sampler read a blank private frame");
            destination = &display;
            cpu.sp = base + 64;
            require(memory.write32(cpu.sp, unsigned_byte) && memory.write64(cpu.sp + 8, base + 128) &&
                    memory.write32(base + 128, green), "prepare attached texture subimage");
            cpu.x[1] = texture_2d;
            cpu.x[2] = cpu.x[3] = cpu.x[4] = 0;
            cpu.x[5] = cpu.x[6] = 1;
            cpu.x[7] = rgba;
            issue(Gl::TexSubImage2D);
            require(SurfaceStore::read_shared_argb(a) ==
                    std::vector<std::uint32_t> { red, green, green, white } &&
                    !view->storage->target, "subimage failed to preserve untouched IOSurface pixels");

            const auto fixed = std::static_pointer_cast<FixedRenderer>(gles.renderer_);
            const auto before_flush = tracker->generation();
            render(18);
            issue(Gl::Flush);
            require(fixed->flushed == key && pending(), "flush skipped fixed target or published A");
            sample(b, worker);
            verify(b, blue);
            require(pending() && tracker->generation() == before_flush,
                "cross-worker sampling after flush published A");
            verify(shared, red);
            require(!pending(), "post-flush CPU read did not publish A");

            render(20);
            fixed->fail_flush = true;
            issue(Gl::Flush, invalid_operation);
            fixed->fail_flush = false;
            issue(Gl::GetError);
            require(cpu.x[0] == invalid_operation, "lost fixed renderer flush error");
            issue(Gl::GetError);
            require(cpu.x[0] == no_error && pending(), "flush error repeated or drained A");
            cpu.x[1] = cpu.x[2] = 0;
            cpu.x[3] = cpu.x[4] = 1;
            cpu.x[5] = rgba;
            cpu.x[6] = unsigned_byte;
            cpu.x[7] = base + 128;
            issue(Gl::ReadPixels);
            require(!pending() && memory.read32(base + 128) == 0xffff0000U,
                "ReadPixels did not publish blue in RGBA byte order");

            render(18);
            sample(b, worker);
            require(pending(), "cross-worker sampler drained A");
            render(20);
            verify(b, blue);
            sample(c, worker);
            verify(c, red);
            require(pending(), "second cross-worker sampler drained A");
            verify(shared, blue);

            constexpr auto alias = 0x30000U;
            require(memory.map_page_backings(alias, a.pages,
                MemoryPermission::Read | MemoryPermission::Write), "map sampled alias");
            render(18);
            issue(Gl::Flush);
            require(pending() && memory.read32(alias) == red && !pending(),
                "guest alias read did not publish the flushed draw");
            for (const auto& consumer : { producer, worker }) {
                render(18);
                for (unsigned y = 0; y < 2; ++y)
                    require(memory.write64(alias + y * a.mapping.metadata.bytes_per_row,
                        0xff0000ffff0000ffULL), "write alias blue");
                sample(b, consumer);
                verify(b, red);
                require(!pending(), "alias write left stale pending texture");
            }
            render(18);
            sample(shared, producer);
            verify(shared, blue);

            render(18);
            context.scissor = true;
            context.scissor_rectangle = { 1, 0, 1, 2 };
            render(20);
            context.scissor = false;
            shared->sampler.wrap_s = clamp_to_edge;
            sample(b, worker, 21);
            verify(b, blue);
            shared->sampler.wrap_s = repeat;
            shared->sampler.min_filter = shared->sampler.mag_filter = linear;
            sample(c, worker, 21);
            verify(c, 0xffff00ff);
            require(pending(), "sampler changes drained A");
            // Verify confirmed deferred IOSurface batches pipeline compatible
            // draws without parking until an observing command.
            require(Arm64HostGles::drain_lazy_shared(), "drain before pipelined deferred test");
            color = shared;
            destination = &display;
            group.worker = producer;
            context.scissor = false;
            clear();
            require(pending(), "pipeline test clear did not start batch");
            flush_and_wait();
            const auto seed = display.deferred_surface_seed(a);
            require(bool(seed), "missing pipeline surface seed");
            const auto before = seed->load();
            for (unsigned pass = 0; pass < 3; ++pass) {
                context.scissor = true;
                context.scissor_rectangle = { static_cast<std::int32_t>(pass & 1U),
                    static_cast<std::int32_t>((pass >> 1U) & 1U), 1, 1 };
                context.program = (pass & 1U) ? 20 : 18;
                cpu.x[0] = 1;
                cpu.x[1] = triangle_strip;
                cpu.x[2] = 0;
                cpu.x[3] = 4;
                gles.operations_[0] = Gl::DrawArrays;
                cpu.pc = gles.gateway_ + 4;
                cpu.x[30] = cpu.pc + 4;
                require(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, *destination),
                    "dispatch pipelined deferred draw");
                require(!gles.has_pending_host_call(),
                    "confirmed deferred draw unexpectedly parked");
            }
            context.scissor = false;
            flush_and_wait();
            require(seed->load() == before + 3, "pipelined draws lost a seed increment");
            require(pending(), "flush of pipelined batch unexpectedly published A");
            sample(b, worker);
            require(pending(), "sampling pipelined batch drained A");
            {
                const auto sampled_pixels = SurfaceStore::read_shared_argb(*b->storage->iosurface);
                const auto direct_pixels = SurfaceStore::read_shared_argb(a);
                require(sampled_pixels && *sampled_pixels == std::vector<std::uint32_t> { blue, red, blue, red },
                    "pipelined texture sample returned stale pixels");
                require(direct_pixels && direct_pixels->size() == 4 &&
                        (*direct_pixels)[2] == red && (*direct_pixels)[3] == blue &&
                        (*direct_pixels)[0] == red && (*direct_pixels)[1] == blue,
                    "pipelined deferred batch produced wrong pixels");
            }
            require(Arm64HostGles::drain_lazy_shared(), "drain pipelined deferred test");

            // Force a consumer to encounter an unfinished producer. It must
            // leave its SVC retryable without blocking the session thread.
            render(18);
            std::promise<void> allow_producer;
            auto stalled = enqueue_gles_host_work(0,
                [permit = allow_producer.get_future().share()](DisplayFrame&) {
                    return permit.wait_for(5s) == std::future_status::ready;
                });
            require(bool(stalled), "block deferred producer");
            render(20);
            issue(Gl::Flush);
            require(!stalled->ready() && pending(), "flush consumed the cross-worker producer");
            group.worker = worker;
            destination = &second;
            color = b;
            source = shared;
            context.program = 19;
            cpu.x[0] = 1;
            cpu.x[1] = triangle_strip;
            cpu.x[2] = 0;
            cpu.x[3] = 4;
            cpu.pc = gles.gateway_ + 4;
            cpu.x[30] = cpu.pc + 4;
            gles.operations_[0] = Gl::DrawArrays;
            require(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, *destination) &&
                    gles.has_pending_host_call() && cpu.pc == gles.gateway_ && !stalled->ready(),
                "sampler blocked the session or failed to rewind");
            allow_producer.set_value();
            await(stalled);
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (gles.has_pending_host_call()) {
                static_cast<void>(gles.complete_host_calls());
                require(std::chrono::steady_clock::now() < deadline, "producer wait stalled");
                std::this_thread::yield();
            }
            sample(b, worker);
            verify(b, red);
            require(pending(), "cooperative wait consumed the producer");
            verify(shared, blue);

            // Two rejected successors must recover the last actual EGL
            // sequence, even when neither command has a guest continuation.
            render(18);
            flush_and_wait();
            const auto seed_before_rejection = seed->load();
            require(group.programs.create_program(74) == 74, "create rejected program");
            auto& missing = *group.programs.program(74);
            missing.linked = missing.deferred_cpu_compatible = true;
            producer->record_program(74, true);
            std::promise<void> allow_rejection;
            auto blocked = enqueue_gles_host_work(0,
                [permit = allow_rejection.get_future().share()](DisplayFrame&) {
                    return permit.wait_for(5s) == std::future_status::ready;
                });
            require(bool(blocked), "block rejected batch");
            render(74); // missing EGL executable
            render(20); // predecessor never became the live attachment
            allow_rejection.set_value();
            await(blocked);
            issue(Gl::GetError);
            require(cpu.x[0] == invalid_operation && seed->load() == seed_before_rejection,
                "rejected chain lost its error or advanced the seed");
            verify(shared, red);
            producer->record_program(74, false);

            render(20);
            require(memory.write32(base + 64, 1), "write framebuffer name");
            cpu.x[1] = 1;
            cpu.x[2] = base + 64;
            issue(Gl::DeleteFramebuffers);
            require(!context.framebuffer && !context.framebuffers.contains(1) && pending(),
                "deleting the bound framebuffer published A or left it bound");
            verify(shared, blue);
            require(!pending(), "CPU read after FBO deletion did not drain A");
            require(Arm64HostGles::drain_lazy_shared(), "drain sampled surfaces");
            std::cout << "EGL direct IOSurface sampling, flush, finish, FBO changes, aliases, feedback and sampler isolation passed\n";
            return;
        }
        for (bool inverted : { false, true }) {
            color = shared;
            const auto generation = tracker->generation();
            draw(18);
            color = source = make(11);
            clear();
            cpu.sp = base + 64;
            require(memory.write32(cpu.sp, unsigned_byte) && memory.write64(cpu.sp + 8, 0),
                "set up texture input");
            cpu.x[1] = texture_2d;
            cpu.x[2] = cpu.x[6] = 0;
            cpu.x[3] = cpu.x[7] = rgba;
            cpu.x[4] = cpu.x[5] = 2;
            issue(Gl::TexImage2D);
            source->storage->inverted_vertical = inverted;
            clear();
            issue(Gl::GetError);
            require(!cpu.x[0] && tracker->generation() == generation,
                "unrelated clear, upload or error query drained a healthy batch");
            context.scissor = true;
            context.scissor_rectangle = { 0, 0, 2, 1 };
            draw(18);
            context.scissor = false;
            color = make(12);
            color->storage->inverted_vertical = true;
            draw(19);
            require(source->storage->target->generations().gpu_newer() &&
                tracker->generation() == generation,
                "private drawing published the shared target or read back its sampler");
            const auto verify = [&](unsigned bottom, unsigned top) {
                flush_and_wait();
                require(tracker->generation() == generation,
                    "flushing private draw published the shared target");
                DisplayFrame output;
                require(gles.renderer_->read_surface(*color->storage->target, output) &&
                    output.pixels == std::vector<std::uint32_t>{bottom, bottom, top, top},
                    "resident draw sampled incorrect rows or channels");
            };
            verify(blue, red);
            color = source;
            draw(19);
            verify(inverted ? blue : red, inverted ? red : blue);
            clear();
            color = make(13);
            draw(19);
            verify(red, red);
            source->sampler.min_filter = nearest_mipmap_linear;
            draw(19);
            verify(0xff000000, 0xff000000);
            source->sampler.min_filter = nearest;
            require(memory.write64(cpu.sp + 8, base + 128) &&
                memory.write64(base + 128, 0xff0000ffff0000ffULL), "upload red row");
            cpu.x[1] = texture_2d;
            cpu.x[2] = cpu.x[3] = cpu.x[4] = 0;
            cpu.x[5] = 2;
            cpu.x[6] = 1;
            cpu.x[7] = rgba;
            issue(Gl::TexSubImage2D);
            color->storage->inverted_vertical = true;
            draw(19);
            verify(blue, red);
            color = shared;
            clear();
            require(tracker->generation() == generation,
                "shared clear unnecessarily published the pending draw");
            draw(18);
            cpu.x[1] = cpu.x[2] = 0;
            cpu.x[3] = cpu.x[4] = 1;
            cpu.x[5] = rgba;
            cpu.x[6] = unsigned_byte;
            cpu.x[7] = base + 128;
            issue(Gl::ReadPixels);
            require(tracker->generation() == *generation + 1 &&
                memory.read32(base + 128) == 0xff0000ff, "read did not publish red pixels");
        }
        // Verify confirmed private Vulkan target pipelines multi-draw sequences
        // without parking until a barrier (GetError/ReadPixels).
        color = make(15);
        color->storage->inverted_vertical = true;
        clear();
        draw(18);
        for (unsigned pass = 0; pass < 3; ++pass) {
            context.scissor = true;
            context.scissor_rectangle = { static_cast<std::int32_t>(pass & 1U), 0, 1, 2 };
            context.program = (pass & 1U) ? 20 : 18;
            cpu.x[0] = 1;
            cpu.x[1] = triangle_strip;
            cpu.x[2] = 0;
            cpu.x[3] = 4;
            gles.operations_[0] = Gl::DrawArrays;
            cpu.pc = gles.gateway_ + 4;
            cpu.x[30] = cpu.pc + 4;
            require(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, *destination),
                "dispatch pipelined private draw");
            require(!gles.has_pending_host_call(),
                "confirmed private Vulkan draw unexpectedly parked");
        }
        context.scissor = false;
        flush_and_wait();
        {
            DisplayFrame output;
            require(gles.renderer_->read_surface(*color->storage->target, output) &&
                    output.pixels == std::vector<std::uint32_t> { red, blue, red, blue },
                "pipelined private Vulkan draws produced wrong pixels");
        }
        // Hold the render FIFO so the no-park assertions cannot pass just
        // because the driver completed a draw between two guest calls.
        const auto immediate = [&](Gl op, unsigned issuer = 1) {
            gles.operations_[0] = op;
            cpu.x[0] = issuer;
            cpu.pc = gles.gateway_ + 4;
            cpu.x[30] = cpu.pc + 4;
            require(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, *destination) &&
                    !gles.has_pending_host_call() && cpu.pc == cpu.x[30],
                "independent command blocked behind private work");
        };
        const auto immediate_draw = [&](unsigned program) {
            context.program = program;
            cpu.x[1] = triangle_strip;
            cpu.x[2] = 0;
            cpu.x[3] = 4;
            immediate(Gl::DrawArrays);
        };
        std::promise<void> release;
        auto blocker = enqueue_gles_host_work(0,
            [permit = release.get_future().share()](DisplayFrame&) {
                return permit.wait_for(5s) == std::future_status::ready;
            });
        require(bool(blocker), "cannot block private FIFO");
        context.texture_units.back()[0] = color; // unused by the solid shader
        immediate_draw(18);
        cpu.x[1] = 0x9117; // GL_SYNC_GPU_COMMANDS_COMPLETE
        cpu.x[2] = 0;
        immediate(Gl::FenceSync);
        const auto fence = cpu.x[0];
        require(fence != 0, "private fence admission failed");
        for (unsigned pass = 1; pass < 64; ++pass)
            immediate_draw(18);
        require(group.pending_private_draws.size() == 64, "private pipeline did not fill");
        cpu.x[1] = fence;
        cpu.x[2] = cpu.x[3] = 0;
        immediate(Gl::ClientWaitSync);
        require(cpu.x[0] == 0x911b, "zero timeout did not return GL_TIMEOUT_EXPIRED");
        cpu.x[1] = fence;
        cpu.x[2] = 0x9114; // GL_SYNC_STATUS
        cpu.x[3] = 1;
        cpu.x[4] = 0;
        cpu.x[5] = base + 128;
        immediate(Gl::GetSyncIv);
        require(memory.read32(base + 128) == 0x9118, "pending fence reported signaled");
        release.set_value();
        await(blocker);
        for (unsigned pass = 64; pass < 80; ++pass) {
            draw(18);
            require(group.pending_private_draws.size() <= 64, "private ticket limit exceeded");
        }
        context.texture_units.back()[0].reset();
        require(group.programs.create_shader(vertex_shader, 70) == 70 &&
                group.programs.create_shader(fragment_shader, 71) == 71 &&
                group.programs.create_program(72) == 72, "create credit test objects");
        group.programs.shader(70)->source = "attribute vec2 p; void main(){gl_Position=vec4(p,0.,1.);}";
        group.programs.shader(71)->source = "void main(){gl_FragColor=vec4(1.);}";
        for (auto name : { 70U, 71U }) {
            cpu.x[1] = name;
            issue(Gl::CompileShader);
            require(group.programs.shader(name)->compiled && group.programs.attach_shader(72, name),
                "shader compilation after private burst failed");
        }
        cpu.x[1] = 72;
        issue(Gl::LinkProgram);
        require(group.programs.program(72)->linked && group.pending_private_draws.empty(),
            "private results retained credits across shader compilation");
        cpu.x[1] = fence;
        issue(Gl::DeleteSync);

        // Deliberately omit the EGL program while keeping valid frontend
        // metadata. The accepted draw must fail on the worker, not at dispatch.
        auto& other = gles.contexts_[2];
        other.sharegroup = context.sharegroup;
        require(group.programs.create_program(73) == 73, "create missing backend program");
        group.programs.program(73)->linked = true;
        worker->record_program(73, true);
        immediate_draw(73);
        require(!group.pending_private_draws.empty(), "failure did not enter the private pipeline");
        await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
        immediate(Gl::GetError, 2);
        require(cpu.x[0] == no_error, "context B consumed context A's failure");
        immediate(Gl::GetError);
        require(cpu.x[0] == invalid_operation, "context A lost its failure");
        immediate(Gl::GetError);
        require(cpu.x[0] == no_error, "private failure delivered twice");
        worker->record_program(73, false);
        std::cout << "Private Vulkan/EGL sampling, feedback and scoped barriers passed\n";
    }

    static void check_shared()
    {
        using Gl = Arm64HostGles::Gl;
        Arm64DisplayResources display { { 2, 2 } };
        require(display.allocate_default_surface(), "allocate shared clear target");
        const auto renderer = std::make_shared<FixedRenderer>(true);
        Arm64HostGles gles;
        gles.renderer_ = renderer;
        Arm64HostGles::Context context;
        auto& group = gles.sharegroups_[context.sharegroup];
        auto& texture = context.framebuffers[1].color_texture;
        context.framebuffer = 1;
        texture = std::make_shared<Arm64HostGles::Texture>();
        texture->name = 9;
        texture->target = gles_abi::texture_2d;
        texture->storage = gles.make_storage(2, 2, surface_pixel_format_bgra);
        require(bool(texture->storage), "create shared storage");
        auto& image = *texture->storage;
        image.iosurface = display.surface_store().shared_pages(
            iokit_abi::mobile_framebuffer_default_surface_id);
        require(image.iosurface.has_value(), "retain shared clear target");
        const auto& shared = *image.iosurface;
        auto* gate = SurfaceStore::shared_page_publication_gate(shared);
        auto* tracker = SurfaceStore::shared_page_tracker(shared);
        AddressSpace64 memory;
        constexpr auto base = 0x20000U;
        require(gate && tracker && memory.map_page_backings(base, shared.pages,
                    MemoryPermission::Read | MemoryPermission::Write),
            "map shared clear target");
        Arm64State cpu;
        cpu.v[0][0] = std::bit_cast<std::uint32_t>(0.5F);
        cpu.v[1][0] = std::bit_cast<std::uint32_t>(0.25F);
        cpu.v[2][0] = std::bit_cast<std::uint32_t>(1.0F);
        cpu.v[3][0] = std::bit_cast<std::uint32_t>(0.75F);
        gles.gl(memory, cpu, context, Gl::ClearColor, 1, display);
        require(context.color == 0xbf8040ffU, "incorrect rounded clear channels");
        DisplayFrame reference { 2, 2, 0, std::vector<std::uint32_t>(4) };
        Arm64PerfWindow window { "shared sampler" };
        const auto reads = [] {
            return arm64_perf->samples[static_cast<unsigned>(Arm64Phase::Readback)].calls;
        };
        const auto clear = [&] {
            cpu.x[1] = gles_abi::color_buffer_bit;
            gles.gl(memory, cpu, context, Gl::Clear, 1, display);
            clear_gles_frame(reference, context.color, context.color_mask,
                context.scissor ? std::optional(context.scissor_rectangle) : std::nullopt,
                image.inverted_vertical);
            const auto retained = image.resident_cpu_frame.lock();
            require(!context.error->load() && !renderer->readbacks &&
                    SurfaceStore::read_shared_argb(shared) == reference.pixels &&
                    retained && retained->pixels == reference.pixels &&
                    image.resident_surface_generation == tracker->generation() &&
                    !image.resident_draw_sequence,
                "shared clear lost guest pixels or the retained baseline");
        };
        image.resident_draw_sequence = 42;
        clear();
        context.scissor = true;
        context.scissor_rectangle = { 0, 0, 1, 1 };
        context.color = 0x12345678;
        clear();
        require(!reads(), "full or retained scissored clear read back its target");

        const auto sample = [&](std::uint64_t expected_reads) {
            auto expected = reference.pixels;
            if (!image.inverted_vertical)
                std::swap_ranges(expected.begin(), expected.begin() + 2, expected.begin() + 2);
            for (unsigned i = 0; i < 3; ++i) {
                require(gles.refresh_sampled_texture(group, *texture) &&
                        std::ranges::equal(group.sampled_textures.texture(texture->name)
                            ->levels.at(0).pixels(), expected) && reads() == expected_reads,
                    "shared sampler used stale pixels or repeated a readback");
            }
        };
        sample(1);
        reference.pixels[1] = 0xff335599;
        require(memory.write32(base + 4, reference.pixels[1]), "write through shared alias");
        sample(2);
        auto pending = gate->try_begin_draw({ 1, 2, 3 }, [] { return true; });
        require(bool(pending), "reserve pending sampler input");
        reference.pixels[3] = 0x11223344;
        pending.accept([&](const auto& authority) {
            return SurfaceStore::publish_deferred_shared_argb(shared,
                std::span { reference.pixels }.subspan(3), { 1, 1, 1, 1 }, authority);
        });
        sample(3);
        image.inverted_vertical = true;
        sample(4);
        require(group.sampled_textures.define_texture_2d(texture->name, 0, gles_abi::rgba,
                    2, 2, std::vector<std::uint32_t>(4)) == gles_abi::no_error,
            "replace shared sampler level");
        sample(5);
        context.color = 0x1122aabb;
        clear();
        sample(reads() + 1);
        context.scissor = false;
        clear();
        const auto cached = SurfaceStore::find_published_argb_frame(shared, *tracker->generation());
        require(cached && cached == image.resident_cpu_frame.lock(), "full clear missed frame cache");
        sample(reads());
        auto& sampled = group.sampled_textures.texture(texture->name)->levels.at(0);
        require(sampled.pixels().data() == cached->pixels.data(), "cached sampler copied pixels");
        sampled.writable_pixels()[0] = 0;
        require(cached->pixels == reference.pixels, "texture mutation changed immutable pixels");
        const auto prior = cached->pixels;
        context.scissor = true;
        context.color = 0x22446688;
        clear();
        const auto patched = image.resident_cpu_frame.lock();
        require(patched && patched->pixels == reference.pixels && cached->pixels == prior &&
                patched != cached, "partial fill mutated a published frame");
        auto failed = gate->try_begin_draw({ 1, 2, 3 }, [] { return true; });
        require(bool(failed), "reserve failed sampler input");
        failed.accept([](const auto&) { return false; });
        require(!gles.refresh_sampled_texture(group, *texture),
            "shared sampler reused a snapshot past failed publication");
    }

    static void run()
    {
        using namespace gles_abi;
        constexpr std::uint32_t rgba8 = 0x8058;
        const auto renderer = std::make_shared<FixedRenderer>(true);
        Arm64HostGles gles;
        gles.renderer_ = renderer;
        const std::vector<std::uint32_t> pixels {
            0xffff0000, 0xff00ff00, 0xff0000ff, 0xff123456
        };
        const std::vector<std::uint32_t> flipped {
            pixels[2], pixels[3], pixels[0], pixels[1]
        };
        Arm64HostGles::Sharegroup group;
        Arm64HostGles::Context context;
        auto& texture = context.bindings()[0];
        texture = std::make_shared<Arm64HostGles::Texture>();
        texture->name = 7;
        texture->target = texture_2d;
        texture->storage = gles.make_storage(2, 2, surface_pixel_format_rgba, pixels);
        require(static_cast<bool>(texture->storage), "create private sampled storage");
        auto& surface = *texture->storage->target;
        surface.mark_gpu_synchronized(surface.cpu_generation());
        const auto level = [&](std::uint32_t name) -> const GlesResourceStore::TextureLevel& {
            return group.sampled_textures.texture(name)->levels.at(0);
        };
        const auto refresh = [&](const Arm64HostGles::Texture& input, const auto& expected) {
            require(gles.refresh_sampled_texture(group, input) &&
                    std::ranges::equal(level(input.name).pixels(), expected),
                "private sampler did not freeze the expected pixels");
        };
        refresh(*texture, flipped);
        const auto revision = level(texture->name).revision;
        refresh(*texture, flipped);
        require(renderer->readbacks == 0 && level(texture->name).revision == revision,
            "equal CPU/GPU generations did not avoid a private readback");

        auto alias = *texture;
        alias.name = 8;
        alias.sampler.mag_filter = nearest;
        refresh(alias, flipped);
        require(level(alias.name).revision != revision &&
                group.sampled_textures.texture(alias.name)->mag_filter == nearest,
            "two names sharing storage lost their independent image and sampler state");

        const std::array names { texture->name };
        const auto queued = group.sampled_textures.snapshot_textures(names);
        AddressSpace64 memory;
        constexpr std::uint64_t argument = 0x1'0010'0000ULL;
        require(memory.map(argument, AddressSpace64::page_size,
                    MemoryPermission::Read | MemoryPermission::Write) &&
                memory.write32(argument, texture_2d) && memory.write32(argument + 4, 0),
            "write EAGL orientation arguments");
        Arm64DisplayResources display { { 2, 2 } };
        require(gles.set_integer(memory, context, eagl_gli::iosurface_orientation,
                    argument, 1, display, nullptr) == 0,
            "set private sampler orientation");
        refresh(*texture, pixels);
        refresh(alias, pixels);
        require(std::ranges::equal(queued.texture(texture->name)->levels.at(0).pixels(), flipped),
            "orientation change modified an already prepared image");

        refresh(*texture, pixels);
        require(group.sampled_textures.define_texture_2d(texture->name, 0, rgba8, 2, 2,
                    std::vector<std::uint32_t>(4)) == no_error,
            "redefine sampled level outside the refresh");
        refresh(*texture, pixels);
        texture->storage->internal_format = rgba;
        refresh(*texture, pixels);
        require(level(texture->name).internal_format == rgba,
            "cached sampler ignored a changed content format");

        renderer->native_pixels = flipped;
        static_cast<void>(surface.mark_gpu_write());
        renderer->after_capture = [&] { surface.replace_cpu(pixels); };
        {
            Arm64PerfWindow window { "sampler" };
            display.display().set_headless_observer([&] { window.frame(); });
            display.display().present();
            refresh(*texture, flipped);
            refresh(*texture, pixels);
            display.display().present();
            display.display().set_headless_observer({});
            const auto report = window.finish();
            require(report.find("frames=2 ") != std::string::npos &&
                    report.find("readback_sync_calls=1") != std::string::npos &&
                    report.find("tex_upload_calls=2") != std::string::npos,
                "headless frames or sampler readback and upload accounting changed");
        }
        require(renderer->readbacks == 1,
            "a newer CPU write adopted the earlier GPU capture's sampled stamp");

        auto pending = std::make_shared<GlesWorkResult>();
        pending->assign_sequence(17);
        std::shared_ptr<const GlesWorkCompletion> previous;
        require(surface.begin_write(pending->completion(), previous) &&
                !gles.refresh_sampled_texture(group, *texture),
            "private sampler observed past a pending writer");
        pending->publish(false);
        require(!gles.refresh_sampled_texture(group, *texture),
            "private sampler ignored a failed writer");
        surface.abandon_write(pending->completion(), std::move(previous));
    }
};

} // namespace ilemu::runtime_detail

namespace {
void check_sampling_egl(const std::shared_ptr<GlesProgramWorker>& worker, bool vulkan)
{
    ilemu::runtime_detail::Arm64HostGlesSamplingCheck::check_sampling(worker, vulkan);
    if (vulkan)
        shutdown_gles_renderer();
}
}

int main(int argc, char** argv)
{
    check_perf_window();
    check_readback_pixels();
    check_chunked_layers();
    check_framebuffer_background();
    check_texture_unpack();
    check_shared_surface_rows();
    check_published_frame_cache();
    check_owned_surface_generation();
    check_deferred_draw_seed();
    check_deferred_surface_publication();
    check_deferred_arm32_import_order();
    check();
    for (bool slice_local : { false, true }) {
        ilemu::runtime_detail::Arm64HostGlesSamplingCheck::check_fifo(slice_local);
        ilemu::shutdown_gles_program_worker();
    }
    const bool vulkan = argc == 2 && std::string_view(argv[1]) == "--vulkan";
    require(argc == 1 || vulkan || (argc == 2 && std::string_view(argv[1]) == "--egl"),
        "usage: ilemu_gles_draw_readback_check [--egl|--vulkan]");
    check_resident_hint_cache();
    ilemu::runtime_detail::Arm64HostGlesSamplingCheck::run();
    ilemu::runtime_detail::Arm64HostGlesSamplingCheck::check_shared();
    ilemu::runtime_detail::Arm64HostGlesSamplingCheck::check_wrapped();
    if (argc == 2)
        check_resident_egl(vulkan);
    std::cout << "GLES ordered readback and subsequent program link passed\n";
}
