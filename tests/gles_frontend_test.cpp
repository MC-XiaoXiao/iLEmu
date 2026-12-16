// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "kernel/kernel.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "graphics/surface_store.hpp"
#include "graphics/surface_transport_abi.hpp"

#include "../src/execution/native_a32/protocol.h"
#include "../src/kernel/graphics/opengles_dispatch_hle.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstring>
#include <iostream>
#include <thread>

using namespace ilemu;

static void check_lazy_surface()
{
    const HostSurfaceDescriptor descriptor { 3, 2, 12, surface_pixel_format_bgra };
    HostSurface surface({}, descriptor);
    assert(surface.cpu_frame_.pixels.empty());
    const auto initial = surface.snapshot_cpu(PerfCpuMapReason::Internal);
    assert(initial.frame.width == 3 && initial.frame.height == 2);
    assert(initial.frame.pixels == std::vector<std::uint32_t>(6, 0));
    assert(surface.cpu_frame_.pixels.empty());
    surface.replace_cpu_region({ 1, 1, 1, 1 }, std::array { 42U });
    assert(!surface.commit_cpu_readback(initial));
    {
        auto mapping = surface.try_map_current_cpu(true);
        assert(mapping && mapping->frame().pixels ==
            (std::vector<std::uint32_t> { 0, 0, 0, 0, 42, 0 }));
        mapping->frame().pixels[0] = 7;
    }
    assert(surface.cpu_generation() == initial.cpu_generation + 2);
    assert(surface.map_cpu(false).frame().pixels[0] == 7);
    HostSurface native({}, descriptor);
    (void)native.mark_gpu_write();
    assert(!native.try_map_current_cpu(false) && native.cpu_frame_.pixels.empty());
    auto captured = native.snapshot_cpu(PerfCpuMapReason::GpuReadback);
    captured.frame.pixels[2] = 19;
    assert(native.commit_cpu_readback(captured));
    assert(native.map_cpu(false).frame().pixels[2] == 19);
    constexpr std::array pixels { 1U, 2U, 3U, 4U, 5U, 6U };
    HostSurface full({}, descriptor), supplied({}, descriptor, pixels);
    full.replace_cpu(pixels);
    assert(full.map_cpu(false).frame().pixels == supplied.map_cpu(false).frame().pixels);
    HostSurface zeros({}, descriptor);
    assert(zeros.map_cpu(false).frame().pixels == initial.frame.pixels);
}

struct PacketRenderer : GlesProgramRenderer {
    std::optional<Limits> limits() override { return {}; }
    LinkResult link(std::uint32_t, std::string_view, std::string_view,
        const std::map<std::string, std::uint32_t, std::less<>>&) override { return {}; }
    bool erase(std::uint32_t) override { return true; }
    bool contains(std::uint32_t) const override { return true; }
    std::optional<std::array<std::int32_t, 3>> precision(
        std::uint32_t, std::uint32_t) override { return {}; }
    bool readback(DisplayFrame&, GlesRenderTargetKey) override { return false; }
    void discard_target(GlesRenderTargetKey) override { }
    std::string_view name() const override { return "packet test"; }
    bool draw(const DisplayFrame& frame, GlesRenderTargetKey, const GlesProgramDraw& draw,
        std::uint32_t, const GlesRasterState& state) override
    {
        if (draw.stencil_clears) {
            assert(frame.pixels.size() == 2048U * 2048U && frame.pixels.back() == 42);
            const auto covers = [](const auto& entry) {
                const auto [x, y, w, h] = *entry.scissor;
                return x <= 171 && x + w > 171 && y <= 6 && y + h > 6;
            };
            auto depth = state.depth.attachment->snapshot->value(6 * 2048 + 171);
            unsigned stencil = 0;
            state.depth.clears->replay(0, [&](const auto& entry) {
                if (covers(entry))
                    depth = entry.value;
            });
            draw.stencil_clears->replay(0, [&](const auto& entry) {
                if (covers(entry))
                    stencil = (stencil & ~entry.mask) | (entry.value & entry.mask);
            });
            assert(depth == 0.75F && stencil == 0xa6);
            return true;
        }
        if (state.depth.attachment) {
            // Model eviction of a second image while the first is retained.
            using Snapshot = GlesDepthStorage::Snapshot;
            Snapshot spill(Snapshot::budget / sizeof(std::uint32_t));
            assert(false);
        }
        assert(!draw.state && draw.frozen_uniforms->at(0).integer == 3);
        assert(draw.indices.data() == indices && draw.indices.back() == 39);
        assert(draw.attributes[0].client.data() == client);
        assert(draw.attributes[1].buffer.data() == draw.attributes[1].client.data());
        assert(draw.attributes[1].buffer[0] == std::byte { 7 });
        return true;
    }
    static inline const std::uint16_t* indices;
    static inline const std::byte* client;
};

static void wait_for_work(const std::shared_ptr<GlesWorkResult>& ticket, bool success = true)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    assert(ticket);
    while (!ticket->ready()) {
        const auto generation = gles_completion_generation();
        assert(std::chrono::steady_clock::now() < deadline);
        if (!ticket->ready())
            wait_gles_host_activity(generation, std::chrono::milliseconds(10));
    }
    assert(ticket->succeeded() == success);
}

static void check_compacted_clears(GlesProgramWorker& worker)
{
    GlesClearHistory<GlesDepthClear> depth(32, 16);
    GlesClearHistory<GlesStencilClear> stencil(32, 16);
    for (unsigned i = 0; i < 512; ++i) {
        const std::array box { static_cast<int>(i % 32), static_cast<int>(i / 32), 1, 1 };
        depth.append({ i + 1, float(i) / 512.F, box });
        stencil.append({ i + 1, i, 1U << (i % 8), box });
    }
    assert(depth.size() == 32 && stencil.size() == 32);
    unsigned count {};
    depth.replay(256, [&](const auto& entry) {
        const auto& box = *entry.scissor;
        const auto index = static_cast<unsigned>(32 * box[1] + box[0]);
        assert(index >= 256 && entry.value == float(index) / 512.F);
        ++count;
    });
    assert(count == 256);
    count = 0;
    stencil.replay(0, [&](const auto& entry) {
        const auto& box = *entry.scissor;
        const auto index = static_cast<unsigned>(32 * box[1] + box[0]);
        assert(entry.mask == (1U << (index % 8)) &&
            (entry.value & entry.mask) == (index & entry.mask));
        ++count;
    });
    assert(count == 512);

    // Tall strips used to consume 32,768 sparse nodes per clear. Cross
    // them with horizontal bands to force the dense checkpoint as well.
    GlesClearHistory<GlesStencilClear> strips(2048, 2048);
    for (unsigned i = 0; i < 256; ++i)
        strips.append({ i + 1, i, 255, {{ static_cast<int>(i), 0, 1, 2048 }} });
    assert(strips.bytes() < 512U * 1024U);
    const auto frozen = strips;
    for (unsigned i = 0; i < 64; ++i)
        strips.append({ i + 257, i, 15, {{ 0, static_cast<int>(i), 2048, 1 }} });
    const auto sample = [](const auto& history, int x, int y) {
        unsigned value = 0;
        history.replay(0, [&](const auto& entry) {
            const auto [left, bottom, width, height] = *entry.scissor;
            if (x >= left && x < left + width && y >= bottom && y < bottom + height)
                value = (value & ~entry.mask) | (entry.mask & entry.value);
        });
        return value;
    };
    assert(strips.size() == 32 && strips.bytes() < 9U * 1024U * 1024U);
    assert(sample(frozen, 171, 3) == 171 && sample(strips, 171, 3) == 0xa3);
    assert(sample(strips, 171, 2047) == 171 && sample(strips, 2000, 7) == 7);

    GlesClearHistory<GlesDepthClear> crossed(2048, 2048);
    for (int x = 0; x < 256; ++x)
        crossed.append({ static_cast<unsigned>(x + 1), 0.25F, {{ x, 0, 1, 2048 }} });
    for (int y = 0; y < 96; ++y)
        crossed.append({ static_cast<unsigned>(y + 257), 0.75F, {{ 0, 2 * y, 2048, 1 }} });
    assert(crossed.size() == 32 && crossed.bytes() < 12U * 1024U * 1024U);
    for (const auto after : { 0U, 256U }) {
        float intersection = 1.F, untouched = 1.F;
        crossed.replay(after, [&](const auto& entry) {
            const auto [x, y, width, height] = *entry.scissor;
            if (x <= 42 && x + width > 42) {
                if (y <= 6 && y + height > 6)
                    intersection = entry.value;
                if (y <= 7 && y + height > 7)
                    untouched = entry.value;
            }
        });
        assert(intersection == 0.75F && untouched == (after ? 1.F : 0.25F));
    }

    // Crossing 65535 live records adds only one byte per pixel. Verify
    // both the new index bits and the original admission limit.
    for (int i = 0; i < 65536; ++i)
        crossed.append({ static_cast<unsigned>(i + 353), 0.5F, {{ i % 2048, 512 + i / 2048, 1, 1 }} });
    unsigned replayed {};
    crossed.replay(65536, [&](const auto& entry) {
        assert(entry.value == 0.5F);
        ++replayed;
    });
    assert(replayed == 352);
    // Retain both dense checkpoints (including the extra depth index
    // plane), a 16 MiB depth snapshot and a real CPU Load in one credit.
    using Snapshot = GlesDepthStorage::Snapshot;
    {
        GlesRasterState raster;
        raster.depth.attachment = std::make_shared<GlesDepthStorage>();
        raster.depth.attachment->publish(std::make_shared<Snapshot>(2048U * 2048U));
        raster.depth.clears = std::make_shared<decltype(crossed)>(crossed);
        GlesProgramState::Program program;
        GlesProgramDraw draw;
        draw.state = &program;
        draw.stencil_clears = std::make_shared<decltype(strips)>(strips);
        draw.attributes.emplace_back().client.resize(128);
        const auto histories = raster.depth.clears->bytes() + draw.stencil_clears->bytes();
        assert(histories > 16U * 1024U * 1024U);
        std::size_t bytes {};
        const auto packet = worker.prepare_draw(
            { 2048, 2048, 0, std::vector<std::uint32_t>(2048U * 2048U, 42) },
            {}, std::move(draw), 0, raster, 0, bytes, AttachmentInitMode::Load, false, SurfaceStore {});
        assert(packet && bytes >= 32U * 1024U * 1024U + histories && bytes <= Snapshot::budget);
        wait_for_work(worker.enqueue_input_readback(packet, shared_gles_renderer(), {}));
        GlesResourceStore resources;
        worker.complete_inputs(packet, resources);
        wait_for_work(worker.enqueue_draw(packet));
        worker.forget_target({}, true);
    }
    const auto baseline = Snapshot::retained_bytes();
    GlesDepthStorage parent;
    parent.publish(std::make_shared<Snapshot>(16));
    GlesDepthStorage child(parent);
    parent.publish({});
    assert(Snapshot::retained_bytes() == baseline + 64 && child.snapshot_bytes == 64);
    child.publish({});
    assert(Snapshot::retained_bytes() == baseline);
}

static void check_reference_depth_fork()
{
    const auto renderer = shared_gles_renderer();
    GlesRasterState state;
    state.viewport_width = state.viewport_height = 2;
    auto& depth = state.depth;
    depth.attachment = std::make_shared<GlesDepthStorage>();
    depth.test = true;
    depth.range_near = depth.range_far = 0.25F;
    std::array<GlesRasterVertex, 3> triangle {};
    triangle[0].position = { -1, -1, 0, 1 };
    triangle[1].position = { 3, -1, 0, 1 };
    triangle[2].position = { -1, 3, 0, 1 };
    DisplayFrame frame { 2, 2, 0, std::vector<std::uint32_t>(4) };
    assert(renderer->draw(frame, {}, triangle, gles_abi::triangles, state));
    assert(frame.pixels.front() && depth.attachment->synchronize());
    const auto parent = depth.attachment;
    assert(parent->snapshot && parent->snapshot->value(0) == 0.25F);
    depth.attachment = std::make_shared<GlesDepthStorage>(*parent);
    depth.range_near = depth.range_far = 0.75F;
    std::ranges::fill(frame.pixels, 0U);
    assert(renderer->draw(frame, {}, triangle, gles_abi::triangles, state));
    assert(!frame.pixels.front() && !depth.attachment->snapshot && parent->snapshot);
}

static void check_uniform_snapshot_lifetime()
{
    GlesProgramState programs;
    const auto name = programs.create_program();
    auto& program = *programs.program(name);
    program.linked = true;
    program.writable_uniforms()[0].type = 0x1406;
    program.writable_uniforms()[1].type = 0x1404;
    const auto original = program.uniforms;
    std::shared_ptr<const GlesProgramState::Program::Uniforms> snapshot;
    std::atomic_bool ready { false };
    constexpr int rounds = 4096;
    std::thread worker([&] {
        for (int i = 0; i < 2 * rounds; ++i) {
            while (!ready.load())
                std::this_thread::yield();
            snapshot.reset();
            ready.store(false);
        }
    });
    const auto handoff = [&] {
        while (ready.load())
            std::this_thread::yield();
        snapshot = program.uniforms;
        ready.store(true);
    };
    for (int i = 1; i <= rounds; ++i) {
        handoff();
        assert(programs.set_uniform(name, 0, std::array { static_cast<float>(i) }));
        handoff();
        assert(programs.set_uniform(name, 1, i));
    }
    worker.join();
    assert(original->at(0).values.empty() && !original->at(1).integer);
    assert(program.uniforms->at(0).values.at(0) == rounds &&
        program.uniforms->at(1).integer == rounds);
    std::int32_t count = 2;
    program.writable_uniforms()[0].type = 0;
    assert(!programs.validate_uniform(name, 0, 4, count, false, false) && count == 2);
}

static void check_packet()
{
    configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
        return std::make_unique<PacketRenderer>();
    });
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    auto worker = GlesProgramWorker::begin_create(init);
    wait_for_work(init->completion);
    worker->complete_initialization(std::move(init->value));
    check_compacted_clears(*worker);
    GlesProgramState programs;
    const auto name = programs.create_program();
    auto& program = *programs.program(name);
    program.linked = program.native_execution = true;
    program.active_uniforms = { { "source", 0x8b5e }, { "env", 0x8b60 },
        { "matrix", 0x8b5c } };
    program.refresh_samplers();
    constexpr auto cube = gles_abi::programmable_texture_unit_count;
    assert(program.samplers.count() == 2 && program.samplers[0] && program.samplers[cube]);
    program.uniform_locations.emplace("source", 0);
    program.writable_uniforms()[0].name = "source";
    assert(programs.set_uniform(name, 0, 3));
    assert(program.samplers[3] && !program.samplers[0] && program.samplers[cube]);
    GlesProgramDraw draw;
    draw.state = &program;
    draw.samplers = program.samplers;
    for (std::uint16_t i = 0; i < 40; ++i)
        draw.indices.push_back(i);
    draw.attributes.resize(2);
    draw.attributes[0].client.resize(16);
    std::array vbo { std::byte { 7 } };
    draw.attributes[1].buffer = vbo;
    PacketRenderer::indices = draw.indices.data();
    PacketRenderer::client = draw.attributes[0].client.data();
    const auto original = program.uniforms;
    std::size_t bytes = 0;
    SurfaceStore surfaces;
    auto packet = worker->prepare_draw({}, {}, std::move(draw), 0, {}, 0, bytes,
        AttachmentInitMode::Continue, false, surfaces);
    assert(packet && worker->inputs_ready(packet) && bytes && original.use_count() == 3);
    vbo[0] = std::byte { 9 };
    assert(programs.set_uniform(name, 0, 3) && original == program.uniforms);
    assert(programs.set_uniform(name, 0, 4) && original != program.uniforms);
    assert(program.samplers[4] && !program.samplers[3]);
    wait_for_work(worker->enqueue_draw(packet));
    worker->forget_target({}, true);
    {
        GlesRasterState raster;
        raster.depth.attachment = std::make_shared<GlesDepthStorage>();
        const auto prepare_depth = [&] {
            GlesProgramDraw probe;
            probe.state = &program;
            return worker->prepare_draw({}, { 7, 1 }, std::move(probe), 0, raster,
                1, bytes, AttachmentInitMode::Clear, false, surfaces);
        };
        assert(prepare_depth());
        const auto initial = bytes;
        using Snapshot = GlesDepthStorage::Snapshot;
        const auto baseline = Snapshot::retained_bytes();
        raster.depth.attachment->publish(std::make_shared<Snapshot>(16));
        const auto charged = prepare_depth();
        assert(charged && bytes == initial + 64);
        wait_for_work(worker->enqueue_draw(charged), false);
        assert(worker->collect_errors().at(1) == gles_abi::out_of_memory);
        assert(Snapshot::retained_bytes() == baseline + 64);
        worker->forget_target({ 7, 1 });
        worker->retire_issuer(1);
    }
    // A rejected admission must not create an observer for an unissued draw.
    std::vector<std::shared_ptr<GlesWorkResult>> held;
    while (auto ticket = enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }))
        held.push_back(std::move(ticket));
    for (unsigned i = 1; i <= 32; ++i) {
        GlesProgramDraw abandoned;
        abandoned.state = &program;
        auto rejected = worker->prepare_draw({}, { 7, i }, std::move(abandoned),
            0, {}, 0, bytes, AttachmentInitMode::Clear, false, surfaces);
        assert(rejected && !worker->enqueue_draw(rejected));
        assert(!worker->capture_count());
    }
    held.clear();
    worker->retire_issuer(0);
    const auto prepare = [&](unsigned issuer) {
        GlesProgramDraw pending;
        pending.state = &program;
        return worker->prepare_draw({}, { 7, issuer }, std::move(pending),
            0, {}, issuer, bytes, AttachmentInitMode::Clear, false, surfaces);
    };
    const auto stale = prepare(1);
    assert(stale);
    worker->retire_issuer(1);
    for (unsigned i = 1; i <= 1024; ++i) {
        assert(prepare(i));
        worker->retire_issuer(i);
        assert(!worker->issuer_count() && worker->issuer_ready(i));
    }
    const auto fresh = prepare(1);
    assert(fresh && worker->issuer_count() == 1);
    try {
        (void)worker->enqueue_draw(stale);
        assert(false);
    } catch (const std::invalid_argument&) {
    }
    assert(!worker->issuer_boundary(1) && !worker->defer_error(1, gles_abi::invalid_enum));
    program.active_uniforms = { { "array[0]", 0x8b5e, 2 } };
    program.refresh_samplers();
    assert(program.samplers.all());
    program.active_uniforms = { { "unknown", 0xffff } };
    program.refresh_samplers();
    assert(program.samplers.all());
    packet.reset();
    worker.reset();
    shutdown_gles_program_worker();
    configure_gles_program_renderer_factory(nullptr);
}

struct Imported final : GlesProgramTarget {
    Imported(std::shared_ptr<GlesRenderer> renderer, std::shared_ptr<HostSurface> surface)
        : GlesProgramTarget(std::move(renderer), std::move(surface)) { }
    Api api() const override { return Api::ExternalMemoryFd; }
};

// Exercise the actual HLE suspension and commit protocol without requiring a GPU.
struct CopyRenderer final : GlesRenderer {
    unsigned copies {}, readbacks {}, flushes {}, finishes {}, exports {};
    std::map<HostSurfaceKey, std::vector<std::uint32_t>> colors;
    GlesProgramTarget::Api program_target_api() const override
    {
        return GlesProgramTarget::Api::ExternalMemoryFd;
    }
    std::shared_ptr<GlesProgramTarget> capture_program_target(
        std::shared_ptr<HostSurface> surface, bool, AttachmentInitMode) override
    {
        ++exports;
        return std::make_shared<Imported>(shared_from_this(), std::move(surface));
    }
    FlushStatus status { FlushStatus::Unknown };
    mutable std::map<HostSurfaceKey, HostNativeImage> images;
    bool fail {}, fail_encoder {}, fail_fill {};
    unsigned fill_attempts {};
    struct Encoder final : CommandEncoder {
        CopyRenderer& renderer;
        explicit Encoder(CopyRenderer& owner) : renderer(owner) { }
        bool fill(const std::shared_ptr<HostSurface>& target, HostRectangle area,
            std::uint32_t color, HostCompositeMode, std::uint8_t) override
        {
            assert(area == (HostRectangle { 0, 0, 2, 2 }));
            ++renderer.fill_attempts;
            if (renderer.fail_fill)
                return false;
            renderer.colors[target->key()].assign(4, color);
            (void)target->mark_gpu_write();
            return true;
        }
        bool copy(const std::shared_ptr<HostSurface>& from,
            const std::shared_ptr<HostSurface>& to, HostRectangle src, HostRectangle dst,
            HostCompositeMode mode, std::uint8_t alpha, HostFilter filter,
            HostRotation rotation, std::optional<HostRectangle> clip) override
        {
            assert(from->key() != to->key() && to->cpu_frame_.pixels.empty());
            assert(src == dst && src == (HostRectangle { 0, 0, 2, 2 }));
            assert(mode == HostCompositeMode::Copy && alpha == 255 && !clip &&
                filter == HostFilter::Nearest && rotation == HostRotation::Identity);
            ++renderer.copies;
            if (renderer.fail)
                return false;
            (void)to->mark_gpu_write();
            return true;
        }
        bool submit(PerfSubmitReason) override { return true; }
        bool finish(PerfSubmitReason) override { return true; }
    };
    HostNativeImage native_image(const HostSurface& source) const override
    {
        auto& image = images[source.key()];
        if (!image.incarnation)
            image.incarnation = image.revision = image.submitted = 1;
        image.api = HostNativeImage::Api::Vulkan;
        image.generation = source.gpu_generation();
        return image;
    }
    std::unique_ptr<CommandEncoder> create_command_encoder() override
    {
        return fail_encoder ? nullptr : std::make_unique<Encoder>(*this);
    }
    bool draw(DisplayFrame&, GlesRenderTargetKey, std::span<const GlesRasterVertex>,
        std::uint32_t, const GlesRasterState&) override { return false; }
    FlushStatus try_flush_status() const override { return status; }
    bool flush(GlesRenderTargetKey) override
    {
        ++flushes;
        status = FlushStatus::Clean;
        return true;
    }
    bool finish(GlesRenderTargetKey) override { ++finishes; return true; }
    bool synchronize(DisplayFrame& frame, GlesRenderTargetKey key,
        std::optional<HostRectangle>*, ReadbackStamp* stamp) override
    {
        ++readbacks;
        if (stamp)
            *stamp = { 1, 1, 1 };
        if (const auto found = colors.find(key); found != colors.end())
            frame.pixels = found->second;
        else
            frame.pixels.assign(4, 42);
        return true;
    }
    void invalidate(GlesRenderTargetKey) override { }
    bool release(std::span<const GlesRenderTargetKey>) override { return true; }
    bool release_owner(std::uint64_t) override { return true; }
    std::string_view name() const override { return "copy test"; }
    bool accelerated() const override { return true; }
    bool software_fallback_allowed() const override { return false; }
    PerfFallbackReason failure_reason() const override { return PerfFallbackReason::None; }
};

static void check_target_clone(OpenGlesHle& hle, UserlandHleRegistry& registry,
    Cpu& cpu, AddressSpace& memory, Output& output)
{
    auto renderer = std::make_shared<CopyRenderer>();
    hle.renderer_ = renderer;
    hle.renderer_owner_ = allocate_gles_renderer_owner();
    hle.renderer_lifetime_ = std::make_shared<GlesRendererOwner>(renderer, hle.renderer_owner_);
    assert(hle.renderer_lifetime_->activate());
    hle.command_encoder_ = renderer->create_command_encoder();
    auto& context = hle.contexts_.at(1);
    context.bound_framebuffer = 7;
    const auto name = hle.resources_.generate_texture();
    hle.resources_.ensure_texture(name);
    context.framebuffers[7].color_texture = name;
    auto& image = hle.resources_.texture(name)->levels[0];
    image = { 2, 2, gles_abi::rgba, std::vector<std::uint32_t>(4), {}, 1 };
    const auto resolve = [&] {
        return hle.resources_.ensure_texture_render_target(name, 0, renderer,
            hle.renderer_lifetime_, hle.renderer_owner_, hle.texture_render_target_namespace, true);
    };
    assert(resolve());
    const auto drain = [](UserlandHleCall& call, auto before_resume) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (call.has_pending_completion()) {
            while (!call.pending_ready_()) {
                assert(std::chrono::steady_clock::now() < deadline);
                wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(5));
            }
            before_resume();
            call.pending_ready_ = {};
            auto resume = std::exchange(call.pending_completion_, {});
            resume(call);
        }
    };
    // A copy which cannot acquire an encoder leaves the canonical writer
    // untouched. A full CPU fallback must also recover publication poison.
    renderer->fail_encoder = true;
    const auto destination = image.host_surface;
    const auto before_copy = destination->write_stamp();
    UserlandHleCall copy(registry, cpu, memory, output, 1, "_glCopyTexSubImage2D");
    bool failed_copy = false;
    hle.submit_host_work_async(copy, 0, [renderer](DisplayFrame&) {
        return bool(renderer->create_command_encoder());
    }, [&](UserlandHleCall&, const auto& result) {
        failed_copy = result && !result->succeeded();
    }, {}, {}, destination);
    drain(copy, [] {});
    assert(failed_copy && before_copy == destination->write_stamp());
    image.publication_failed = true;
    UserlandHleCall fallback(registry, cpu, memory, output, 1, "_glClear");
    cpu.registers()[0] = gles_abi::color_buffer_bit;
    const auto binding = hle.resolve_render_target(fallback, context, true);
    assert(binding);
    hle.write_native_async(fallback, *binding, { 0, 0, 2, 2 }, 0);
    drain(fallback, [] {});
    assert(!image.publication_failed && destination->work_succeeded() && !context.gl_error);
    renderer->fail_encoder = false;
    enum class Case { Clone, Readback, Fallback, CpuWrite, GpuWrite };
    for (const auto attempt : { Case::Clone, Case::Readback, Case::Fallback,
             Case::CpuWrite, Case::GpuWrite }) {
        renderer->fail = attempt == Case::Fallback;
        const auto copies = renderer->copies;
        const auto readbacks = renderer->readbacks;
        const auto source = image.host_surface;
        const auto retained = image.native_lifetime;
        image.host_generation = source->mark_gpu_write();
        const auto before = image.revision;
        cpu.registers()[0] = gles_abi::color_buffer_bit;
        UserlandHleCall call(registry, cpu, memory, output, 1, "_glClear");
        bool resumed = false;
        const auto handler = [&](UserlandHleCall&) {
            assert(resolve());
            resumed = true;
        };
        assert(hle.prepare_texture_target(call, OpenGlesHle::GraphicsHandler { handler }));
        drain(call, [&] {
            if (attempt == Case::Readback) {
                auto snapshot = source->snapshot_cpu(PerfCpuMapReason::GpuReadback);
                assert(snapshot.cpu_generation < snapshot.gpu_generation);
                snapshot.frame.pixels.assign(4, 42);
                assert(source->commit_cpu_readback(snapshot));
            } else if (attempt == Case::CpuWrite) {
                source->replace_cpu(std::array { 1U, 2U, 3U, 4U });
            } else if (attempt == Case::GpuWrite) {
                (void)source->mark_gpu_write();
            }
        });
        assert(renderer->copies == copies + 1);
        const auto error = std::exchange(context.gl_error, gles_abi::no_error);
        if (attempt == Case::GpuWrite || attempt == Case::CpuWrite) {
            assert(!resumed && image.host_surface == source && image.revision == before);
            assert(error == gles_abi::invalid_operation);
            continue;
        }
        assert(error == gles_abi::no_error);
        assert(resumed && image.host_surface != source && image.native_lifetime != retained);
        assert(image.revision != before && image.pixels().size() == 4);
        if (renderer->fail) {
            assert(renderer->readbacks == readbacks + 1 && image.pixels()[0] == 42);
            continue;
        }
        assert(renderer->readbacks == readbacks && image.host_surface->cpu_frame_.pixels.empty());
        assert(image.host_generation > image.argb_generation);
        if (attempt == Case::Clone) {
            assert(image.pixels()[0] == 0);
            context.bound_framebuffer = 0;
            context.texture_units[context.active_texture_unit].bound_texture_2d = name;
            for (std::string_view symbol : { "_glGenerateMipmap", "_glGenerateMipmapOES" }) {
                auto* entry = registry.select_registration("/OpenGLES.framework/OpenGLES", symbol);
                assert(entry);
                cpu.registers()[0] = gles_abi::texture_2d;
                UserlandHleCall mip(registry, cpu, memory, output, 1, symbol);
                registry.invoke(mip, *entry);
                assert(mip.has_pending_completion() == (symbol == "_glGenerateMipmap"));
                drain(mip, [] {});
                assert(context.gl_error == gles_abi::no_error);
                assert(renderer->readbacks == readbacks + 1);
                assert(image.host_generation == image.argb_generation && image.pixels()[0] == 42);
                const auto& level = hle.resources_.texture(name)->levels.at(1);
                assert(level.width == 1 && level.height == 1 && level.pixels()[0] == 42);
            }
            context.bound_framebuffer = 7;
        }
    }
}

static void check_residency()
{
    const auto renderer = std::make_shared<CopyRenderer>();
    const HostSurfaceDescriptor descriptor { 2, 2, 8, surface_pixel_format_bgra };
    auto a = renderer->create_surface({ 1, 1 }, descriptor);
    auto b = renderer->create_surface({ 1, 2 }, descriptor);
    Imported first(renderer, a), second(renderer, b);
    const auto reusable = [&](const Imported& image) {
        return image.reusable_by(*renderer, *image.surface(), 0);
    };
    assert(!reusable(first));
    (void)a->mark_gpu_write();
    first.published();
    (void)b->mark_gpu_write();
    second.published();
    assert(reusable(first) && reusable(second));
    assert(!first.reusable_by(*renderer, *b, 0));
    assert(!first.reusable_by(CopyRenderer {}, *a, 0));
    assert(!first.reusable_by(*renderer, *renderer->create_surface(a->key(), descriptor), 0));

    // Sampling in the FIFO does not dirty the image. Recording another
    // native write invalidates it even before publication to HostSurface.
    GlesWorkResult read;
    read.assign_sequence(1);
    a->record_read(read.completion());
    read.publish(true);
    assert(reusable(first));
    auto& native = renderer->images[a->key()];
    ++native.revision;
    assert(!reusable(first) && reusable(second));
    first.published();
    assert(!reusable(first));
    native.submitted = native.revision;
    (void)a->mark_gpu_write();
    first.published();
    assert(reusable(first));
    ++native.incarnation;
    assert(!reusable(first));
    first.published();
    assert(reusable(first));
    first.invalidate_publication();
    assert(!reusable(first));

    // A host readback commits CPU visibility only to its captured generation.
    DisplayFrame frame;
    assert(renderer->read_surface(*b, frame) && frame.pixels[0] == 42);
    assert(!reusable(second));
    (void)b->mark_gpu_write();
    second.published();
    assert(reusable(second));
    b->replace_cpu(std::array { 1U, 2U, 3U, 4U });
    assert(!reusable(second));
    (void)b->mark_gpu_write();
    second.published();
    GlesWorkResult pending;
    pending.assign_sequence(3);
    std::shared_ptr<const GlesWorkCompletion> previous;
    const auto before_write = b->write_stamp();
    assert(b->begin_write(pending.completion(), previous));
    assert(!b->write_stamp().succeeded());
    GlesWorkResult stale;
    stale.assign_sequence(4);
    try {
        (void)b->begin_write(stale.completion(), previous, {}, &before_write);
        assert(false);
    } catch (const std::runtime_error&) { }
    assert(!reusable(second) && second.reusable_by(*renderer, *b, 2));
    pending.publish(false);
    assert(!b->write_stamp().succeeded() && !reusable(second));
}

// Exercise capture, draw and publication through the real worker FIFO.
static void check_shared_draws()
{
    static std::atomic_uint retired;
    struct SharedRenderer final : PacketRenderer {
        void discard_target(GlesRenderTargetKey key) override
        {
            images.erase(key);
            ++retired;
        }
        std::map<HostSurfaceKey, std::shared_ptr<GlesProgramTarget>> images;
        std::map<HostSurfaceKey, bool> stencils;
        std::optional<HostSurfaceKey> cpu_target;
        GlesProgramTarget::Api program_target_api() const override
        {
            return GlesProgramTarget::Api::ExternalMemoryFd;
        }
        bool reuse_shared_target(const GlesRenderer& renderer,
            const std::shared_ptr<HostSurface>& surface, bool, bool stencil, AttachmentInitMode) override
        {
            const auto found = images.find(surface->key());
            return found != images.end() && stencils.at(surface->key()) == stencil &&
                   found->second->reusable_by(
                renderer, *surface, gles_executing_work_sequence());
        }
        bool draw_shared_target(const DisplayFrame&, HostSurfaceKey key,
            const GlesProgramDraw& draw, std::uint32_t, const GlesRasterState&,
            std::shared_ptr<GlesProgramTarget> input) override
        {
            stencils[key] = draw.stencil_attachment;
            images[key] = std::move(input);
            return true;
        }
        bool draw(const DisplayFrame& frame, HostSurfaceKey key,
            const GlesProgramDraw& draw, std::uint32_t, const GlesRasterState&) override
        {
            if (draw.init == AttachmentInitMode::Clear) {
                cpu_target = key;
                return true;
            }
            assert(stencils.at(key) == draw.stencil_attachment);
            assert(frame.pixels.empty());
            images.at(key)->invalidate_publication();
            return true;
        }
        bool readback(DisplayFrame& frame, HostSurfaceKey key) override
        {
            if (cpu_target == key) {
                frame.width = frame.height = 1500;
                frame.pixels.resize(1500U * 1500U);
                return true;
            }
            auto& input = *images.at(key);
            frame.host_surface = input.surface();
            (void)frame.host_surface->mark_gpu_write();
            input.published();
            return true;
        }
    };
    configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
        return std::make_unique<SharedRenderer>();
    });
    auto renderer = std::make_shared<CopyRenderer>();
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    auto worker = GlesProgramWorker::begin_create(init);
    wait_for_work(init->completion);
    worker->complete_initialization(std::move(init->value));
    assert(worker->shares_target_with(*renderer));
    GlesProgramState::Program program;
    GlesResourceStore resources;
    SurfaceStore surfaces;
    const auto run = [&](const std::shared_ptr<HostSurface>& surface, bool stencil = false) {
        std::size_t bytes {};
        GlesProgramDraw draw;
        draw.stencil_attachment = stencil;
        draw.state = &program;
        const auto key = surface->key();
        DisplayFrame frame;
        frame.width = frame.height = 2;
        auto packet = worker->prepare_draw(frame, key, std::move(draw), 0,
            {}, 0, bytes, AttachmentInitMode::Load, true, surfaces);
        assert(packet && !worker->inputs_ready(packet));
        wait_for_work(worker->enqueue_input_readback(packet, renderer, surface));
        worker->complete_inputs(packet, resources);
        wait_for_work(worker->enqueue_draw(packet));
        wait_for_work(worker->enqueue_readback(key, 0, renderer, surface, {}));
        assert(worker->capture_count() == 1);
        worker->forget_target(key, true);
    };
    const HostSurfaceDescriptor descriptor { 2, 2, 8, surface_pixel_format_bgra };
    auto a = renderer->create_surface({ 1, 1 }, descriptor);
    auto b = renderer->create_surface({ 1, 2 }, descriptor);
    run(a);
    run(b);
    run(a);
    run(b);
    assert(renderer->exports == 2 && !renderer->readbacks);
    DisplayFrame frame;
    assert(renderer->read_surface(*a, frame));
    run(a);
    run(b);
    assert(renderer->exports == 3 && renderer->readbacks == 1);
    b->replace_cpu(std::array { 1U, 2U, 3U, 4U });
    run(b);
    assert(renderer->exports == 4);
    run(b, true);
    run(b, true);
    assert(renderer->exports == 5);
    run(b, false);
    assert(renderer->exports == 6);
    // A CPU commit must retire an oversized pin without another draw.
    GlesProgramDraw transient;
    transient.state = &program;
    std::size_t bytes {};
    const HostSurfaceKey cpu_key { 1, 3 };
    const auto packet = worker->prepare_draw({ 1500, 1500, 0, {} }, cpu_key,
        std::move(transient), 0, {}, 0, bytes, AttachmentInitMode::Clear, false, surfaces);
    wait_for_work(worker->enqueue_draw(packet));
    wait_for_work(worker->enqueue_readback(cpu_key, 1500U * 1500U * 4U, {}, {}, {}));
    assert(!retired && worker->capture_count() == 1);
    worker->forget_target(cpu_key, true, true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!retired.load()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
    }
    assert(retired == 1);
    // Transport-visible draws retire on the publication worker itself.
    const auto large = renderer->create_surface({ 1, 4 },
        { 1500, 1500, 6000, surface_pixel_format_bgra });
    GlesProgramDraw shared;
    shared.state = &program;
    const auto immediate = worker->prepare_draw({ 1500, 1500, 0, {}, large },
        large->key(), std::move(shared), 0, {}, 0, bytes, AttachmentInitMode::Clear,
        true, surfaces, renderer);
    wait_for_work(worker->enqueue_draw(immediate, large, large, renderer));
    assert(retired == 2 && !worker->capture_count());
    worker.reset();
    shutdown_gles_program_worker();
    configure_gles_program_renderer_factory(nullptr);
}

static void check_context_dispatch(OpenGlesHle& hle, UserlandHleRegistry& registry,
    Cpu& cpu, AddressSpace& memory, Output& output, std::uint32_t scratch)
{
    namespace gl = gles_abi;
    using Batch = execution::RegisterCallBatch;
    using Status = GlesRenderer::FlushStatus;
    const auto renderer = std::static_pointer_cast<CopyRenderer>(hle.renderer_);
    auto& dispatch = *hle.dispatch_hle_;
    dispatch.profile_ = EaglContextFirstArm32Profile { 256 };
    dispatch.dispatch_.push_back(1);
    constexpr auto a = 0x1000U, b = 0x2000U;
    dispatch.contexts_[a].host_context = 1;
    dispatch.contexts_[b].host_context = 2;
    auto& first = hle.contexts_.at(1);
    auto& second = hle.contexts_.at(2);
    first.read_framebuffer = first.bound_framebuffer;
    second.bound_framebuffer = second.read_framebuffer = 0;
    hle.threads_[0].context = 2; // Deliberately different from the first alias.
    UserlandHleCall setup(registry, cpu, memory, output, 1, "setup");
    // Neither an existing read-only mapping nor a replacement of a
    // partially used RX page belongs to the trampoline allocator.
    constexpr auto page = AddressSpace::page_size;
    constexpr auto sentinel = 0xaabbccddU;
    const auto foreign = [&](std::uint32_t address) {
        assert(memory.map_anonymous(address, page,
            MemoryPermission::Read | MemoryPermission::Write,
            AddressSpace::AnonymousMappingMode::Exclusive));
        assert(memory.write32(address, sentinel) && memory.write32(address + 4, sentinel));
        assert(memory.protect(address, page, MemoryPermission::Read));
    };
    const auto start = registry.persistent_trampoline_cursor_;
    foreign(start);
    auto observer = memory.observe_mapping(start, page);
    const std::array code { std::byte { 0 } };
    assert(observer.valid() && !memory.write_code_page(start, code, observer));
    const auto original = setup.callable_handler("/OpenGLES.framework/OpenGLES", "_glEnable", 1);
    assert(original && *original == start + page && memory.read32(start) == sentinel);
    assert(memory.unmap(*original, page));
    foreign(*original);
    std::map<std::string_view, std::uint32_t> aliases;
    for (const auto* name : { "_glEnable", "_glDisable", "_glFrontFace", "_glDepthMask",
             "_glTranslatef", "_glLoadIdentity", "_glLineWidth", "_glGetError", "_glIsEnabled",
             "_glVertexAttrib2f", "_glDepthFunc",
             "_glClearColor", "_glClear", "_glDrawArrays", "_glDeleteTextures", "_glBindTexture",
             "_glTexParameteri", "_glFlush", "_glFinish", "_glReadPixels",
             "_glTexImage2D", "_glTexSubImage2D", "_glGenerateMipmap" }) {
        const auto address = setup.callable_handler("/OpenGLES.framework/OpenGLES", name, 1);
        assert(address && memory.accessible(*address, 4, MemoryPermission::Execute));
        assert(!memory.accessible(*address, 4, MemoryPermission::Write));
        aliases.emplace(name, *address);
    }
    assert(aliases.at("_glEnable") == start + 2 * page);
    assert(memory.read32(*original) == sentinel && memory.read32(*original + 4) == sentinel);
    assert(!memory.accessible(start, 4, MemoryPermission::Execute));
    Batch* batch = nullptr;
    const auto trap = [&](std::string_view name, unsigned handle,
                          std::array<unsigned, 3> arguments = {}) {
        const auto address = aliases.at(name);
        cpu.registers()[0] = handle;
        std::copy(arguments.begin(), arguments.end(), cpu.registers().begin() + 1);
        cpu.registers()[13] = scratch;
        cpu.registers()[14] = scratch + 128;
        cpu.registers()[15] = address + 4;
        const auto opcode = memory.read32(address, MemoryPermission::Execute);
        assert(opcode && registry.dispatch(cpu, 1, *opcode & 0xffffffU, &batch));
        return cpu.registers()[0];
    };
    const auto resume = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (registry.pending_call(0)) {
            assert(std::chrono::steady_clock::now() < deadline);
            if (registry.pending_call_ready(0))
                (void)registry.complete_pending_call(cpu, 1);
            else
                wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(2));
        }
    };
    // A still-observed legacy queue excludes even validated GLI entries.
    auto& guest = *hle.guest_;
    guest.mapping = memory.observe_mapping(guest.data, AddressSpace::page_size);
    trap("_glEnable", a, { gl::blend });
    assert(!batch);
    guest.disarm(memory);
    assert(!guest.mapping.valid());
    trap("_glEnable", a, { gl::blend });
    trap("_glDisable", a, { gl::blend });
    trap("_glDepthMask", a, { 1 });
    trap("_glLoadIdentity", a);
    trap("_glTranslatef", a);
    trap("_glFrontFace", a, { gl::clockwise });
    trap("_glLineWidth", a, { std::bit_cast<unsigned>(1.0F) });
    assert(batch && batch->required_r0 == a);
    unsigned count = 0;
    const auto record = [&](std::string_view name, unsigned handle,
                            std::array<unsigned, 3> arguments = {}) {
        std::array<std::uint32_t, 2 * Batch::capacity> wire {};
        static_assert(sizeof(wire) == sizeof(batch->entries));
        std::memcpy(wire.data(), batch->entries.data(), sizeof(wire));
        ilemu_a32_require_r0(wire.data(), *batch->required_r0);
        const auto pc = aliases.at(name);
        const auto opcode = *memory.read32(pc, MemoryPermission::Execute);
        for (unsigned i = 0; i < Batch::capacity; ++i) {
            if (!ilemu_a32_register_match(wire.data(), i, pc, opcode, handle))
                continue;
            assert(wire[2 * i] != pc); // Old helpers cannot bypass the guard.
            assert(!ilemu_a32_register_match(wire.data(), i, pc, opcode ^ 1U, handle));
            batch->calls[count++] = { i, { handle, arguments[0], arguments[1], arguments[2] } };
            return true;
        }
        return false;
    };
    const auto drain = [&] {
        const auto registers = cpu.registers();
        registry.replay_register_calls(cpu, 1, std::exchange(count, 0U));
        assert(cpu.registers() == registers);
    };
    assert(record("_glEnable", a, { gl::blend }));
    assert(record("_glDisable", a, { gl::blend }));
    assert(record("_glEnable", a, { gl::blend }));
    assert(record("_glTranslatef", a, { std::bit_cast<unsigned>(1.0F),
        std::bit_cast<unsigned>(2.0F), std::bit_cast<unsigned>(3.0F) }));
    assert(!record("_glEnable", b, { gl::blend }));
    drain();
    assert(first.modelview_matrix.values()[14] == 3.0F);
    assert(first.enabled_capabilities.contains(gl::blend));
    trap("_glDisable", b, { gl::blend });
    trap("_glVertexAttrib2f", b);
    trap("_glDepthFunc", b, { 0x0201U });
    assert(batch && batch->required_r0 == b);
    assert(record("_glEnable", b, { gl::blend }));
    assert(record("_glVertexAttrib2f", b, { 1, std::bit_cast<unsigned>(2.0F),
        std::bit_cast<unsigned>(3.0F) }));
    assert(record("_glDepthFunc", b, { 0x0203U }));
    assert(!record("_glDisable", a, { gl::blend }));
    drain();
    assert(second.current_generic_attributes[1][1] == 3.0F);
    assert(second.depth_function == 0x0203U);
    assert(trap("_glIsEnabled", b, { gl::blend }) == 1);
    trap("_glDisable", a, { gl::blend });
    assert(second.enabled_capabilities.contains(gl::blend));
    assert(!first.enabled_capabilities.contains(gl::blend));

    // Four-argument setters need the caller's stack. Resource mutation,
    // queries, draws, readback and explicit synchronization always trap.
    for (const auto* name : { "_glClearColor", "_glBindTexture", "_glTexParameteri",
             "_glDeleteTextures", "_glDrawArrays", "_glReadPixels", "_glFinish",
             "_glFlush", "_glGetError", "_glIsEnabled" }) {
        assert(record("_glDepthMask", a, { 0 }));
        assert(!record(name, a));
        drain();
        assert(!first.depth_mask);
        if (std::string_view(name) == "_glDrawArrays")
            trap(name, a, { gl::triangles, 0, 0 });
        else if (std::string_view(name) == "_glDeleteTextures")
            trap(name, a);
        else if (std::string_view(name) == "_glClearColor") {
            assert(memory.write32(scratch, std::bit_cast<unsigned>(1.0F)));
            trap(name, a);
        } else if (std::string_view(name) == "_glBindTexture")
            trap(name, a, { gl::texture_2d, 0 });
        else if (std::string_view(name) == "_glTexParameteri")
            trap(name, a, { gl::texture_2d, gl::texture_min_filter, gl::nearest });
        assert(!record(name, a));
        first.depth_mask = true;
    }
    assert(trap("_glGetError", a) == gl::no_error);
    assert(record("_glFrontFace", a, { 0 }));
    assert(record("_glLineWidth", a, { 0 })); // Preserve the first pending error.
    assert(record("_glDepthMask", a, { 0 }));
    drain();
    assert(trap("_glGetError", b) == gl::no_error);
    trap("_glLineWidth", b, { 0 });
    assert(trap("_glGetError", a) == gl::invalid_enum);
    assert(trap("_glGetError", b) == gl::invalid_value);
    trap("_glFrontFace", 0, { 0 });
    assert(trap("_glGetError", b) == gl::no_error);
    assert(trap("_glGetError", 0) == gl::invalid_operation);
    assert(trap("_glGetError", a) == gl::no_error && !first.depth_mask);
    assert(trap("_glGetError", 0) == gl::no_error && !batch);

    performance_counters().reset(true);
    renderer->status = Status::Unknown;
    trap("_glFlush", a);
    assert(registry.pending_call(0));
    resume();
    assert(renderer->flushes == 1);
    const auto wait_idle = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!GlesCopyAssist::flush_redundant(*renderer)) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
    };
    wait_idle();
    trap("_glFlush", a);
    assert(!registry.pending_call(0) && renderer->flushes == 1);
    renderer->status = Status::Covered;
    trap("_glFlush", a);
    assert(!registry.pending_call(0) && renderer->flushes == 1);
    trap("_glFinish", a);
    assert(registry.pending_call(0));
    resume();
    assert(renderer->finishes == 1);
    const auto before = renderer->readbacks;
    const std::array extra { 1U, gl::bgra_apple, gl::unsigned_byte, scratch + 256 };
    assert(memory.copy_in(scratch, std::as_bytes(std::span { extra })));
    trap("_glReadPixels", a, { 0, 0, 1 });
    assert(registry.pending_call(0));
    resume();
    assert(renderer->readbacks == before + 1 && memory.read32(scratch + 256) == 42);
    assert(trap("_glGetError", a) == gl::no_error);
    const auto stats = performance_counters().snapshot();
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::CoveredElided)] == 1);
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::CleanElided)] >= 1);
    performance_counters().reset(false);

    // Queued work invalidates any earlier proof, even if a different FBO
    // is current and the backend still reports a covered stream.
    std::atomic_bool release {};
    const auto work = enqueue_gles_host_work(0, [&](DisplayFrame&) {
        release.wait(false);
        return true;
    });
    assert(work);
    trap("_glFlush", b);
    assert(registry.pending_call(0));
    release.store(true);
    release.notify_all();
    resume();
    assert(work->succeeded() && renderer->flushes == 2);

    auto binding = OpenGlesHle::RenderTargetBinding {};
    binding.kind = OpenGlesHle::RenderTargetKind::Framebuffer;
    binding.framebuffer_texture = first.framebuffers.at(first.bound_framebuffer).color_texture;
    binding.host_surface = hle.resources_.texture(binding.framebuffer_texture)->levels.at(0).host_surface;
    binding.key = binding.host_surface->key();
    binding.inverted_vertical = true;
    auto& pending = hle.pending_targets_.emplace_back();
    pending.binding = binding;
    pending.issuer = { 1, first.identity };
    pending.resident = true;
    pending.stamp = binding.host_surface->write_stamp();
    GlesProgramDraw probe;
    assert(!hle.prepare_resident_samples(binding, first, probe));
    // Stencil changes now rebind separate renderbuffer storage. They
    // leave the same color capture usable in both directions.
    binding.stencil_attachment = true;
    assert(!hle.prepare_resident_samples(binding, first, probe));
    pending.binding = binding;
    binding.stencil_attachment = false;
    assert(!hle.prepare_resident_samples(binding, first, probe));
    pending.binding = binding;
    binding.inverted_vertical = false;
    assert(hle.prepare_resident_samples(binding, first, probe) == &pending);
    binding.inverted_vertical = true;
    const auto alias = hle.resources_.generate_texture();
    hle.resources_.ensure_texture(alias);
    hle.resources_.texture(alias)->levels[0].host_surface = binding.host_surface;
    probe.textures[0] = alias;
    assert(hle.prepare_resident_samples(binding, first, probe) == &pending);
    ++binding.key.surface;
    assert(hle.prepare_resident_samples(binding, first, probe) == &pending);
    probe.textures[0] = 0;
    assert(!hle.prepare_resident_samples(binding, first, probe));
    hle.pending_targets_.clear();

    // Hold the worker until a later setter has reported its error. A query
    // on the other context must neither wait nor consume either error.
    enum class Fault { None, Draw, Import, Publish, ReturnFence, Cpu };
    static Fault fault;
    static std::atomic_bool proceed;
    static unsigned publications, discards, cpu_size;
    struct TestRenderer final : PacketRenderer {
        std::shared_ptr<GlesProgramTarget> attachment;
        std::vector<std::uint32_t> pixels;
        GlesProgramTarget::Api program_target_api() const override
        {
            return GlesProgramTarget::Api::ExternalMemoryFd;
        }
        bool draw(const DisplayFrame&, HostSurfaceKey, const GlesProgramDraw&,
            std::uint32_t, const GlesRasterState&) override
        {
            proceed.wait(false);
            assert(attachment || fault == Fault::Cpu);
            if (fault == Fault::Draw)
                return false;
            pixels.assign(fault == Fault::Cpu ? cpu_size * cpu_size : 4U, 0xff123456U);
            return true;
        }
        bool draw_shared_target(const DisplayFrame&, HostSurfaceKey,
            const GlesProgramDraw&, std::uint32_t, const GlesRasterState&,
            std::shared_ptr<GlesProgramTarget> input) override
        {
            proceed.wait(false);
            if (fault == Fault::Import) {
                assert(attachment); // A previous publication is still cached.
                throw std::runtime_error { "failed replacement" };
            }
            attachment = std::move(input);
            pixels = { 11, 22, 33, 44 };
            return true;
        }
        bool readback(DisplayFrame& frame, HostSurfaceKey) override
        {
            ++publications;
            if (fault == Fault::Cpu) {
                frame.width = frame.height = cpu_size;
                frame.pixels = pixels;
                return true;
            }
            assert(attachment);
            if (fault == Fault::Publish)
                return false;
            frame.host_surface = attachment->surface();
            static_cast<CopyRenderer&>(*attachment->owner_).colors[frame.host_surface->key()] = pixels;
            (void)frame.host_surface->mark_gpu_write();
            if (fault == Fault::ReturnFence)
                throw std::runtime_error { "lost return fence after queue acceptance" };
            attachment->published();
            return true;
        }
        void discard_target(HostSurfaceKey) override
        {
            ++discards;
            attachment.reset();
            pixels.clear();
        }
    };
    configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
        return std::make_unique<TestRenderer>();
    });
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    hle.program_renderer_ = GlesProgramWorker::begin_create(init);
    wait_for_work(init->completion);
    hle.program_renderer_->complete_initialization(std::move(init->value));
    GlesProgramState::Program program;
    const auto issue = [&](Fault failure) {
        fault = failure;
        proceed.store(false);
        cpu.registers()[0] = a;
        UserlandHleCall issuing(registry, cpu, memory, output, 1, "_glDrawArrays", 1);
        GlesProgramDraw draw;
        draw.state = &program;
        hle.execute_program_draw(issuing, binding, DisplayFrame { 2, 2, 0, {} },
            std::move(draw), gl::triangles, {}, false);
        if (issuing.has_pending_completion()) {
            registry.park_call(issuing);
            resume();
        }
        assert(!hle.pending_targets_.empty());
    };
    const auto unblock = [&] {
        proceed.store(true);
        proceed.notify_all();
        resume();
    };
    binding = {};
    binding.kind = OpenGlesHle::RenderTargetKind::Framebuffer;
    binding.framebuffer_texture = first.framebuffers.at(first.bound_framebuffer).color_texture;
    binding.host_surface = hle.resources_.texture(binding.framebuffer_texture)->levels.at(0).host_surface;
    binding.key = binding.host_surface->key();
    assert(hle.native_target_live(binding));
    for (const auto failure : { Fault::None, Fault::Draw }) {
        issue(failure);
        if (failure == Fault::Draw) {
            // Reject without a publication wait. The earlier draw failure
            // must still win over the later oversized deletion error.
            trap("_glDeleteTextures", a, { 0x1000001U, scratch });
            assert(!registry.pending_call(0));
        }
        trap("_glDepthMask", a, { 1 });
        assert(record("_glFrontFace", a, { 0 }));
        assert(record("_glLineWidth", a, { 0 }));
        drain();
        assert(first.gl_error == gl::no_error);
        assert(trap("_glGetError", b) == gl::no_error && !registry.pending_call(0));
        trap("_glGetError", a);
        assert(registry.pending_call(0));
        unblock();
        assert(cpu.registers()[0] ==
            (failure == Fault::Draw ? gl::invalid_operation : gl::invalid_enum));
        assert(trap("_glGetError", b) == gl::no_error);
        assert(trap("_glGetError", a) == gl::no_error);
        assert(!hle.pending_targets_.empty() && !discards && !publications);
    }
    // Draw 2 failed before modifying the attachment. Draw 1's color is
    // still pending, even after the guest has consumed draw 2's error.
    trap("_glFlush", a);
    resume();
    assert(hle.pending_targets_.empty() && !discards && publications == 1);
    DisplayFrame published;
    assert(renderer->read_surface(*binding.host_surface, published));
    assert((published.pixels == std::vector<std::uint32_t> { 11, 22, 33, 44 }));
    assert(trap("_glGetError", a) == gl::no_error);

    // Queue publication before the import finishes, so checking only the
    // core's last observed result cannot prevent a stale readback.
    const auto initial_exports = renderer->exports;
    constexpr std::array attempts { Fault::None, Fault::Import, Fault::None,
        Fault::Publish, Fault::None, Fault::ReturnFence, Fault::None };
    for (const auto failure : attempts) {
        const auto prior = binding.host_surface->writer();
        const auto generation = binding.host_surface->gpu_generation();
        const auto before_publication = publications;
        const auto before_discard = discards;
        issue(failure);
        trap("_glFlush", a);
        assert(registry.pending_call(0));
        unblock();
        assert(hle.pending_targets_.empty());
        assert(binding.host_surface->work_succeeded());
        const bool failed = failure != Fault::None;
        assert(trap("_glGetError", a) == (failed ? gl::invalid_operation : gl::no_error));
        assert(trap("_glGetError", a) == gl::no_error);
        assert(publications == before_publication + (failure != Fault::Import));
        assert(discards == before_discard + failed);
        if (failed)
            assert(binding.host_surface->writer() == prior);
        if (failed && failure != Fault::ReturnFence)
            assert(binding.host_surface->gpu_generation() == generation);
        else
            assert(binding.host_surface->gpu_generation() > generation);
    }
    assert(renderer->exports == initial_exports + attempts.size());

    // Supersede a blocked import. Its failure must not turn a failed
    // independent fill into a retry of the same readback forever.
    issue(Fault::Import);
    assert(hle.pending_targets_.front().resident);
    first.clear_argb = 0xff1289abU;
    trap("_glClear", a, { gl::color_buffer_bit });
    assert(!registry.pending_call(0) && !hle.pending_targets_.front().resident);
    assert(hle.program_renderer_->capture_count() == 1);
    const auto fills = renderer->fill_attempts;
    renderer->fail_fill = true;
    assert(memory.copy_in(scratch, std::as_bytes(std::span { extra })));
    trap("_glReadPixels", a, { 0, 0, 1 });
    assert(registry.pending_call(0));
    unblock();
    assert(renderer->fill_attempts == fills + 1 && !hle.program_renderer_->capture_count());
    assert(hle.pending_targets_.size() == 1 && hle.pending_targets_.front().clear);
    assert(trap("_glGetError", a) == gl::invalid_operation);
    assert(trap("_glGetError", a) == gl::no_error);
    renderer->fail_fill = false;
    trap("_glReadPixels", a, { 0, 0, 1 });
    resume();
    assert(memory.read32(scratch + 256) == first.clear_argb && hle.pending_targets_.empty());
    issue(Fault::None);
    trap("_glFlush", a);
    unblock();

    // Queue the read while the first Clear draw is still blocked. Import
    // failure reports the draw error but publishes the already accepted fill.
    first.clear_argb = 0xff0956acU;
    trap("_glClear", a, { gl::color_buffer_bit });
    assert(hle.pending_targets_.size() == 1 && hle.pending_targets_.front().clear);
    issue(Fault::Import);
    assert(memory.copy_in(scratch, std::as_bytes(std::span { extra })));
    trap("_glReadPixels", a, { 0, 0, 1 });
    assert(registry.pending_call(0));
    unblock();
    assert(memory.read32(scratch + 256) == first.clear_argb);
    assert(hle.pending_targets_.empty() && !hle.program_renderer_->capture_count());
    assert(trap("_glGetError", a) == gl::invalid_operation);
    assert(trap("_glGetError", a) == gl::no_error);

    // An unrelated flush must also drain B's own outstanding commands.
    const auto flushes = renderer->flushes;
    renderer->status = Status::Unknown;
    issue(Fault::Publish);
    trap("_glFlush", b);
    assert(registry.pending_call(0));
    unblock();
    assert(hle.pending_targets_.empty() && renderer->flushes == flushes + 1);
    assert(trap("_glGetError", b) == gl::no_error);
    assert(trap("_glGetError", a) == gl::invalid_operation);
    assert(trap("_glGetError", a) == gl::no_error);

    // Swap uses the thread's EGL context. Present uses the receiver, which
    // can differ from TLS, and selects the bound renderbuffer's framebuffer.
    hle.display_ = std::make_shared<DisplayState>(DisplayGeometry { 2, 2 });
    constexpr auto swap = "_eglSwapBuffers";
    constexpr auto present = "-[EAGLContext presentRenderbuffer:]";
    for (const auto* symbol : { swap, present, "_eglDestroyContext" }) {
        const auto entry = std::ranges::find(registry.registrations_, symbol,
            &UserlandHleRegistry::Registration::symbol);
        assert(entry != registry.registrations_.end());
        aliases.emplace(symbol, setup.callable_entry(entry->id, symbol, 0).value());
    }
    hle.surfaces_[9].resize(2, 2);
    const auto frames = hle.frame_count_;
    for (const unsigned caller : { 1U, 2U }) {
        hle.threads_[0].context = caller;
        issue(Fault::Publish);
        trap(swap, 1, { 9 });
        assert(registry.pending_call(0));
        unblock();
        assert(cpu.registers()[0] == (caller == 2));
        assert(hle.frame_count_ == frames + (caller == 2));
        assert(trap("_glGetError", b) == gl::no_error);
        assert(trap("_glGetError", a) == gl::invalid_operation);
    }

    hle.eagl_contexts_[{ 1, b }] = 2;
    hle.threads_[0].context = 1;
    const auto other = hle.resources_.generate_texture();
    hle.resources_.ensure_texture(other);
    hle.resources_.texture(other)->levels[0] =
        { 2, 2, gl::rgba, std::vector<std::uint32_t>(4), {}, 1 };
    second.bound_renderbuffer = 17;
    auto& buffer = second.sharegroup->renderbuffers[17];
    buffer.width = buffer.height = 2;
    second.framebuffers[10].color_renderbuffer = 17;
    for (const auto texture : { binding.framebuffer_texture, other }) {
        buffer.color_texture = second.framebuffers[10].color_texture = texture;
        issue(Fault::Publish);
        trap(present, b, { 0, gl::renderbuffer });
        assert(registry.pending_call(0));
        unblock();
        assert(cpu.registers()[0] == (texture == other));
        assert(trap("_glGetError", b) == gl::no_error);
        assert(trap("_glGetError", a) == gl::invalid_operation);
    }
    hle.threads_[0].context = 2;

    // B supplies the publication boundary for A. Its own clear must still
    // run and validate the shared backing once A's writer is rolled back.
    second.bound_framebuffer = second.read_framebuffer = 8;
    second.framebuffers[8].color_texture = binding.framebuffer_texture;
    second.clear_argb = 0xff13579bU;
    issue(Fault::Publish);
    trap("_glClear", b, { gl::color_buffer_bit });
    assert(registry.pending_call(0));
    unblock();
    assert(hle.pending_targets_.size() == 1 && hle.pending_targets_.front().clear);
    trap("_glFinish", b);
    resume();
    assert(hle.pending_targets_.empty());
    assert(trap("_glGetError", b) == gl::no_error);
    assert(trap("_glGetError", a) == gl::invalid_operation);
    assert(trap("_glGetError", a) == gl::no_error);
    const auto cleared = hle.resources_.texture(binding.framebuffer_texture)->levels.at(0).host_surface;
    assert(renderer->read_surface(*cleared, published));
    assert(published.pixels == std::vector<std::uint32_t>(4, second.clear_argb));
    // A failed publication must block the consuming mutation and later
    // retries through the other context, even after its pending entry is gone.
    auto& destination = *hle.resources_.texture(binding.framebuffer_texture);
    second.texture_units[second.active_texture_unit].bound_texture_2d = binding.framebuffer_texture;
    ++second.texture_revision;
    const auto original_revision = destination.levels.at(0).revision;
    const auto level_count = destination.levels.size();
    const std::array patch { 0U, 1U, 1U, gl::rgba, gl::unsigned_byte, scratch + 256 };
    assert(memory.copy_in(scratch, std::as_bytes(std::span { patch })));
    issue(Fault::Publish);
    trap("_glTexSubImage2D", b, { gl::texture_2d, 0, 0 });
    assert(registry.pending_call(0));
    unblock();
    assert(trap("_glGetError", a) == gl::invalid_operation);
    assert(trap("_glGetError", b) == gl::invalid_operation);
    assert(hle.pending_targets_.empty() && destination.levels.at(0).publication_failed);
    trap("_glGenerateMipmap", b, { gl::texture_2d });
    assert(trap("_glGetError", b) == gl::invalid_operation);
    assert(memory.copy_in(scratch, std::as_bytes(std::span { extra })));
    trap("_glReadPixels", b, { 0, 0, 1 });
    assert(trap("_glGetError", b) == gl::invalid_operation);
    assert(destination.levels.at(0).revision == original_revision &&
        destination.levels.size() == level_count);
    trap("_glClear", b, { gl::color_buffer_bit });
    trap("_glFinish", b);
    resume();
    assert(!destination.levels.at(0).publication_failed);
    assert(trap("_glGetError", b) == gl::no_error);

    // Losing the observer cannot turn a failed publication into a stale
    // successful read by another context.
    issue(Fault::Publish);
    UserlandHleCall cancelled_failure(registry, cpu, memory, output, 1, "cancelled_failure");
    hle.await_program_flush(cancelled_failure, [](UserlandHleCall&) { assert(false); });
    const auto failure_ticket = hle.sync_lease_->result;
    hle.cancel_pending_work(0);
    proceed.store(true);
    proceed.notify_all();
    wait_for_work(failure_ticket, false);
    hle.service_graphics_completions();
    assert(hle.pending_targets_.empty() && !hle.program_renderer_->capture_count());
    assert(destination.levels.at(0).publication_failed);
    assert(trap("_glGetError", a) == gl::invalid_operation);
    trap("_glReadPixels", b, { 0, 0, 1 });
    assert(trap("_glGetError", b) == gl::invalid_operation);
    trap("_glClear", b, { gl::color_buffer_bit });
    trap("_glFinish", b);
    resume();
    assert(!destination.levels.at(0).publication_failed);
    assert(trap("_glGetError", b) == gl::no_error);

    // A persistent fill failure must stop at one attempt per consumer.
    // The clear survives reads and invalid definitions, then retires only
    // after a successful base-level replacement.
    renderer->fail_fill = true;
    auto attempts_before = renderer->fill_attempts;
    trap("_glClear", b, { gl::color_buffer_bit });
    trap("_glReadPixels", b, { 0, 0, 1 });
    resume();
    assert(renderer->fill_attempts == ++attempts_before);
    assert(trap("_glGetError", b) == gl::invalid_operation);
    assert(hle.pending_targets_.size() == 1 && hle.pending_targets_.front().clear);
    // A mismatched stamp fails synchronously, even for a different
    // context's finish. It must not recurse through the same dependency.
    auto& stamp = hle.pending_targets_.front().stamp;
    ++stamp.generation;
    trap("_glFinish", a);
    assert(!registry.pending_call(0) && renderer->fill_attempts == attempts_before);
    assert(trap("_glGetError", a) == gl::invalid_operation);
    assert(trap("_glGetError", b) == gl::invalid_operation);
    --stamp.generation;
    const auto redefine = [&](unsigned width) {
        const std::array params { width, 2U, 0U, gl::rgba, gl::unsigned_byte, 0U };
        assert(memory.copy_in(scratch, std::as_bytes(std::span { params })));
        trap("_glTexImage2D", b, { gl::texture_2d, 0, gl::rgba });
        resume();
        assert(renderer->fill_attempts == ++attempts_before);
        assert(trap("_glGetError", b) == gl::invalid_operation);
    };
    redefine(~0U);
    assert(hle.pending_targets_.size() == 1);
    redefine(2);
    assert(hle.pending_targets_.empty() && !destination.levels.at(0).host_surface);

    // Deleting one alias must transfer the failed fill to the surviving
    // binding. The last deletion must leave no dangling publication.
    trap("_glClear", b, { gl::color_buffer_bit });
    resume();
    assert(hle.pending_targets_.size() == 1);
    hle.resources_.texture(alias)->levels[0] = destination.levels.at(0);
    const auto erase = [&](unsigned image) {
        constexpr unsigned guest_name = 0x9001;
        hle.texture_names_[guest_name] = image;
        assert(memory.write32(scratch, guest_name));
        trap("_glDeleteTextures", b, { 1, scratch });
        resume();
        assert(renderer->fill_attempts == ++attempts_before);
        assert(trap("_glGetError", b) == gl::invalid_operation);
        assert(!hle.resources_.texture(image));
    };
    erase(binding.framebuffer_texture);
    assert(hle.pending_targets_.size() == 1 && hle.pending_texture(alias) &&
        hle.pending_targets_.front().binding.framebuffer_texture == alias);
    erase(alias);
    assert(hle.pending_targets_.empty());

    // Destruction of a private context also supersedes its failed clear.
    auto& retiring = hle.contexts_[3];
    retiring.bound_framebuffer = 1;
    retiring.framebuffers[1].color_texture = other;
    hle.threads_[0].context = 3;
    UserlandHleCall retire(registry, cpu, memory, output, 1, "_glClear");
    const auto private_target = hle.resolve_render_target(retire, retiring, true);
    assert(private_target && private_target->host_surface);
    hle.defer_clear(retire, *private_target, retiring, 0xff00ff00U);
    trap("_eglDestroyContext", 1, { 3 });
    resume();
    assert(cpu.registers()[0] == 1 && renderer->fill_attempts == attempts_before + 1);
    assert(!hle.contexts_.contains(3) && hle.pending_targets_.empty());
    hle.threads_[0].context = 2;
    renderer->fail_fill = false;

    // Cancel a CPU publication after the FIFO finished but before the core
    // committed it. A second observer must still see the same capture.
    fault = Fault::Cpu;
    cpu_size = 2;
    auto& display_surface = hle.surfaces_.at(9);
    auto display_binding = OpenGlesHle::RenderTargetBinding {};
    display_binding.key = hle.render_target_key(9);
    display_binding.display_surface = &display_surface;
    display_binding.surface_identity = display_surface.identity;
    GlesProgramDraw cpu_draw;
    cpu_draw.state = &program;
    std::size_t bytes {};
    auto packet = hle.program_renderer_->prepare_draw({ 2, 2, 0, {} },
        display_binding.key, std::move(cpu_draw), gl::triangles, {}, 1, bytes,
        AttachmentInitMode::Clear, false, *hle.surface_store_);
    assert(packet);
    wait_for_work(hle.program_renderer_->enqueue_draw(packet));
    auto& cpu_target = hle.pending_targets_.emplace_back();
    cpu_target.binding = display_binding;
    cpu_target.frame.width = cpu_target.frame.height = 2;
    cpu_target.issuer = { 1, first.identity };
    cpu_target.resident = true;
    UserlandHleCall cancelled(registry, cpu, memory, output, 1, "cancelled");
    hle.await_program_flush(cancelled, [](UserlandHleCall&) { assert(false); });
    wait_for_work(hle.sync_lease_->result);
    hle.cancel_pending_work(0);
    hle.service_graphics_completions();
    assert(hle.pending_targets_.size() == 1 && hle.program_renderer_->capture_count() == 1);
    UserlandHleCall retry(registry, cpu, memory, output, 1, "retry");
    bool committed = false;
    hle.await_program_flush(retry, [&](UserlandHleCall&) { committed = true; });
    wait_for_work(hle.sync_lease_->result);
    auto complete = std::move(retry.pending_completion_);
    complete(retry);
    assert(committed && hle.pending_targets_.empty() && !hle.program_renderer_->capture_count());
    assert(display_surface.pixels == std::vector<unsigned>(4, 0xff123456U));

    // Oversized CPU targets retire even if the only observer exits.
    // A later observer must use the saved pixels without another readback.
    cpu_size = 1500;
    display_surface.width = display_surface.height = cpu_size;
    GlesProgramDraw oversized;
    oversized.state = &program;
    packet = hle.program_renderer_->prepare_draw({ cpu_size, cpu_size, 0, {} },
        display_binding.key, std::move(oversized), gl::triangles, {}, 1, bytes,
        AttachmentInitMode::Clear, false, *hle.surface_store_);
    assert(packet);
    wait_for_work(hle.program_renderer_->enqueue_draw(packet));
    auto& transient = hle.pending_targets_.emplace_back();
    transient.binding = display_binding;
    transient.frame.width = transient.frame.height = cpu_size;
    transient.issuer = { 1, first.identity };
    transient.resident = true;
    UserlandHleCall abandoned(registry, cpu, memory, output, 1, "abandoned");
    hle.await_program_flush(abandoned, [](UserlandHleCall&) { assert(false); });
    wait_for_work(hle.sync_lease_->result);
    const auto before_discard = discards, before_retry = publications;
    hle.retire_thread(0, memory);
    hle.service_graphics_completions();
    wait_for_work(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
    assert(discards == before_discard + 1 && !hle.program_renderer_->capture_count());
    assert(!transient.resident && transient.frame.pixels.size() == cpu_size * cpu_size);
    UserlandHleCall later(registry, cpu, memory, output, 1, "observer");
    committed = false;
    hle.threads_[0].context = 2;
    hle.await_program_flush(later, [&](UserlandHleCall&) { committed = true; });
    assert(committed && hle.pending_targets_.empty() && publications == before_retry);
    assert(display_surface.pixels.size() == cpu_size * cpu_size &&
        display_surface.pixels.back() == 0xff123456U);

    // Dependent operations never execute after a failed publication.
    const OpenGlesHle::ProgramFlush failed { { 1, first.identity }, binding.key,
        OpenGlesHle::FlushScope::Context };
    for (const auto* symbol : { "_glTexSubImage2D", "_glGenerateMipmap", "_glReadPixels" }) {
        UserlandHleCall blocked(registry, cpu, memory, output, 1, symbol);
        hle.fail_program_flush(blocked, [](UserlandHleCall&) { assert(false); },
            failed, gl::invalid_operation);
        assert(std::exchange(second.gl_error, 0U) == gl::invalid_operation);
        first.gl_error = 0;
    }
    for (const auto* op : { "Lock", "LockPlane", "Unlock", "UnlockPlane",
             "FlushProcessorCaches", "GetBaseAddress", "Release" }) {
        const auto symbol = std::string { surface_transport::core_surface_client_buffer.symbol_prefix } + op;
        UserlandHleCall gate(registry, cpu, memory, output, 1, symbol);
        bool released = false;
        hle.fail_program_flush(gate, [&](UserlandHleCall&) { released = true; },
            failed, gl::invalid_operation);
        assert(released == symbol.ends_with("Release"));
        if (!released)
            assert(cpu.registers()[0] == (symbol.ends_with("GetBaseAddress") ? 0U : 1U));
        first.gl_error = 0;
    }
    hle.program_renderer_.reset();
    configure_gles_program_renderer_factory(nullptr);
}

static void check_worker_credits()
{
    // A failed probe must arm the release wake, even with no queued commands.
    constexpr std::size_t limit = 64U * 1024 * 1024;
    auto payload = reserve_gles_host_preparation(limit);
    assert(payload && !gles_host_preparation_capacity(1));
    const auto generation = gles_completion_generation();
    payload.reset();
    assert(gles_completion_generation() != generation);
    assert(gles_host_preparation_capacity(limit));

    auto result = enqueue_gles_host_work(limit, [](DisplayFrame&) { return true; });
    assert(result && !gles_host_work_capacity(1));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!result->ready()) {
        const auto observed = gles_completion_generation();
        assert(std::chrono::steady_clock::now() < deadline);
        if (!result->ready())
            wait_gles_host_activity(observed, std::chrono::milliseconds(50));
    }
    assert(result->succeeded());
    result.reset();
    while (!gles_host_work_capacity(limit)) {
        const auto observed = gles_completion_generation();
        assert(std::chrono::steady_clock::now() < deadline);
        if (!gles_host_work_capacity(limit))
            wait_gles_host_activity(observed, std::chrono::milliseconds(50));
    }
    shutdown_gles_program_worker();
}

int main()
{
    check_lazy_surface();
    check_reference_depth_fork();
    check_uniform_snapshot_lifetime();
    check_residency();
    check_packet();
    check_shared_draws();
    check_worker_credits();
    enable_jit_gles_worker();
    check_worker_credits();
    namespace gl = gles_abi;
    auto memory = std::make_unique<AddressSpace>();
    Output output(std::cout);
    Dynarmic::ExclusiveMonitor monitor { 1 };
    Cpu cpu(0, *memory, monitor);
    auto kernel = std::make_unique<CompatibilityKernel>(*memory, output,
        std::filesystem::path {}, DeviceModel::default_model(), std::nullopt,
        LockdownCapabilities {}, std::nullopt, nullptr,
        UserlandHleRegistry::RoutinePolicy::PreferFirmware);
    auto& registry = kernel->userland_hle_;
    auto& hle = kernel->opengles_hle_;
    auto& first = hle.contexts_[1];
    auto& second = hle.contexts_[2];
    second.sharegroup = first.sharegroup;
    hle.threads_[0].context = 1;

    // Exercise the real queue decoder on hosts without an ARM runner.
    constexpr auto base = 0x10000000U;
    assert(memory->map_anonymous(base, AddressSpace::page_size,
        MemoryPermission::Read | MemoryPermission::Write,
        AddressSpace::AnonymousMappingMode::Anywhere));
    auto& guest = *hle.guest_;
    guest.data = base;
    guest.attempted = true;
    guest.mapping = memory->observe_mapping(base, AddressSpace::page_size);
    hle.sync_guest_frontend(*memory);
    assert(memory->read32(base + 8) == 1);
    auto cursor = guest.header_size;
    const auto queue = [&](std::string_view symbol, std::initializer_list<unsigned> args) {
        const auto* command = std::find_if(std::begin(guest.commands),
            std::end(guest.commands), [&](auto& item) { return item.symbol == symbol; });
        assert(command != std::end(guest.commands));
        const auto opcode = static_cast<unsigned>(command - guest.commands);
        const auto size = static_cast<unsigned>((args.size() + 1) * 4);
        assert(memory->write32(base + cursor, (opcode << 16) | size));
        assert(memory->copy_in(base + cursor + 4, std::as_bytes(std::span(args))));
        cursor += size;
        assert(memory->write32(base + 16, cursor));
    };
    const auto invoke = [&](std::string_view symbol, std::initializer_list<unsigned> args,
                            bool expect_batching = false, unsigned error = gl::no_error) {
        auto* entry = registry.select_registration("/OpenGLES.framework/OpenGLES", symbol);
        assert(entry);
        std::copy(args.begin(), args.end(), cpu.registers().begin());
        UserlandHleCall call(registry, cpu, *memory, output, 1, symbol);
        registry.invoke(call, *entry);
        assert(!call.has_pending_completion());
        assert(call.allow_register_calls_ == expect_batching);
        assert(guest.host_read_offset == cursor);
        auto* context = hle.current_context(call);
        auto& pending = context ? context->gl_error : hle.threads_[0].gl_error;
        assert(std::exchange(pending, gl::no_error) == error);
        return cpu.registers()[0];
    };
    queue("_glTexParameteri", { gl::texture_2d, gl::texture_min_filter, gl::nearest });
    queue("_glBindTexture", { gl::texture_2d, 701 });
    queue("_glEnable", { gl::blend });
    queue("_glEnable", { gl::lighting });
    queue("_glEnableClientState", { gl::normal_array });
    queue("_glTexEnvfv", { gl::texture_filter_control, gl::texture_lod_bias,
        std::bit_cast<unsigned>(-0.5F) });
    queue("_glTexEnvi", { 0x8861, 0x8862, 1 }); // POINT_SPRITE_OES, COORD_REPLACE_OES
    assert(invoke("_glIsEnabled", { gl::normal_array }) == 1);
    assert(first.default_texture_2d && first.texture_units[0].coordinate_replace);
    assert(first.texture_units[0].texture_environment.lod_bias == -0.5F);
    assert(first.draw_flags & first.draw_flag(gl::blend));
    assert(first.enabled_capabilities.contains(gl::lighting));
    assert(hle.guest_texture_name(first.texture_units[0].bound_texture_2d) == 701);
    assert(first.texture_units[0].bound_texture_2d != first.default_texture_2d);

    // GLint arrives as a raw ARM word in both the live and queued paths.
    const auto& bias = first.texture_units[0].texture_environment.lod_bias;
    const auto negative_one = static_cast<std::uint32_t>(-1);
    invoke("_glTexEnvi", { gl::texture_filter_control, gl::texture_lod_bias, negative_one });
    assert(bias == -1.0F);
    invoke("_glTexEnvi", { gl::texture_filter_control, gl::texture_lod_bias, 0 });
    assert(bias == 0.0F);
    queue("_glTexEnvi", { gl::texture_filter_control, gl::texture_lod_bias, negative_one });
    invoke("_glIsEnabled", { gl::lighting });
    assert(bias == -1.0F);

    // A host-only lighting call consumes the queued modelview immediately.
    const std::array position { 1.0F, 0.0F, 0.0F, 1.0F };
    assert(memory->copy_in(base + 3072, std::as_bytes(std::span(position))));
    queue("_glTranslatef", { std::bit_cast<unsigned>(2.0F), 0, 0 });
    invoke("_glLightfv", { gl::light0, gl::position, base + 3072 });
    assert(first.lights[0].position[0] == 3.0F);
    queue("_glLoadIdentity", {});
    invoke("_glDepthRangex", { 16384, 49152 });
    assert(first.depth_range_near == 0.25F && first.depth_range_far == 0.75F);

    queue("_glColor4f", { 0, 0, 0, 0 });
    invoke("_glColor4x", { 65536, 32768, 0, 65536 });
    assert(first.current_color[0] == 1 && first.current_color[1] == 0.5F);
    invoke("_glLineWidthx", { 98304 });
    assert(first.line_width == 1.5F);
    assert(memory->write32(base + 3072, 32768));
    invoke("_glTexEnvxv", { gl::texture_filter_control, gl::texture_lod_bias, base + 3072 });
    assert(first.texture_units[0].texture_environment.lod_bias == 0.5F);

    hle.threads_[0].context = 2;
    queue("_glTexParameteri", { gl::texture_2d, gl::texture_min_filter, gl::nearest });
    assert(invoke("_glIsEnabled", { gl::lighting }) == 0);
    assert(second.default_texture_2d && second.default_texture_2d != first.default_texture_2d);
    second.client_api = 2;
    hle.sync_guest_frontend(*memory);
    assert(memory->read32(base + 8) == 0);
    const auto program_name = hle.programs_.create_program();
    auto& program = *hle.programs_.program(program_name);
    program.linked = true;
    program.writable_uniforms()[0].name = "matrix";
    invoke("_glUseProgram", { program_name });
    invoke("_glUseProgram", { program_name });
    invoke("_glBindFramebufferOES", { gl::framebuffer, 11 });
    invoke("_glBindFramebufferOES", { gl::read_framebuffer_apple, 12 });
    invoke("_glBindFramebufferOES", { gl::framebuffer, 11 });
    assert(second.bound_framebuffer == 11 && second.read_framebuffer == 11);
    invoke("_glBindTexture", { gl::texture_2d, 701 });
    const auto binding = second.texture_units[0].bound_texture_2d;
    invoke("_glBindTexture", { gl::texture_2d, 701 });
    assert(binding == second.texture_units[0].bound_texture_2d && binding != 701);
    invoke("_glBindTexture", { gl::texture_2d, 0 });
    invoke("_glBindTexture", { gl::texture_2d, 0 });
    assert(!second.texture_units[0].bound_texture_2d);
    invoke("_glBindTexture", { 0, 0 }, false, gl::invalid_enum);
    invoke("_glBindFramebufferOES", { 0, 11 }, false, gl::invalid_enum);
    program.linked = false;
    invoke("_glUseProgram", { program_name }, false, gl::invalid_operation);
    program.linked = true;
    std::array<float, 16> matrix {};
    matrix[0] = 1;
    assert(memory->copy_in(base + 3072, std::as_bytes(std::span(matrix))));
    invoke("_glUniformMatrix4fv", { 0, 1, 0, base + 3072 });
    const auto snapshot = program.uniforms;
    invoke("_glUniformMatrix4fv", { 0, 1, 0, base + 3072 });
    invoke("_glUniformMatrix4fv", { negative_one, 1, 0, 0 });
    invoke("_glUniformMatrix4fv", { 0, 0, 0, 0 });
    invoke("_glUniformMatrix4fv", { 0, 1, 1, base + 3072 }, false, gl::invalid_value);
    invoke("_glUniformMatrix4fv", { 0, 2, 0, base + 3072 }, false, gl::invalid_value);
    invoke("_glUniformMatrix4fv", { 9, 1, 0, base + 3072 }, false, gl::invalid_operation);
    invoke("_glUniformMatrix4fv", { 0, 1, 0, base + AddressSpace::page_size - 4 },
        false, gl::invalid_operation);
    assert(snapshot == program.uniforms && snapshot->at(0).values[0] == 1);
    assert(memory->write32(base + 3076, std::bit_cast<unsigned>(-0.0F)));
    invoke("_glUniformMatrix4fv", { 0, 1, 0, base + 3072 });
    assert(snapshot != program.uniforms && program.uniforms->at(0).value_count == 16);
    assert(std::bit_cast<unsigned>(program.uniforms->at(0).values[1]) == 0x80000000U);
    assert(hle.programs_.set_uniform(program_name, 0, std::array { 2.0F }));
    assert(program.uniforms->at(0).values.size() == 16);
    invoke("_glUniformMatrix4fv", { negative_one, 0, 1, 0 }, false, gl::invalid_value);
    invoke("_glUniform4fv", { negative_one, negative_one, 0 }, false, gl::invalid_value);
    // Last aligned word is a legal 32-bit range. A second word wraps.
    assert(memory->map_anonymous(0xfffff000U, AddressSpace::page_size,
        MemoryPermission::Read | MemoryPermission::Write,
        AddressSpace::AnonymousMappingMode::Exclusive));
    assert(memory->write32(0xfffffffcU, std::bit_cast<unsigned>(3.F)));
    invoke("_glUniform1fv", { 0, 1, 0xfffffffcU });
    assert(program.uniforms->at(0).values.front() == 3.F);
    invoke("_glUniform2fv", { 0, 1, 0xfffffffcU }, false, gl::invalid_operation);
    invoke("_glDeleteTextures", { 0x1000001U, base }, false, gl::out_of_memory);
    invoke("_glDeleteTextures", { 2, 0xfffffffcU }, false, gl::invalid_value);
    invoke("_glDeleteTextures", { negative_one, base }, false, gl::invalid_value);
    invoke("_glDeleteTextures", { 0, 0 });
    // Both contexts cache a complete shared attachment before deletion.
    second.sharegroup->renderbuffers.try_emplace(88);
    assert(!hle.ensure_renderbuffer_storage(second, 88, 2, 2, gl::rgba));
    for (auto* owner : { &first, &second }) {
        auto& fb = owner->framebuffers[88];
        fb.color_renderbuffer = 88;
        fb.color_texture = second.sharegroup->renderbuffers.at(88).color_texture;
        assert(hle.framebuffer_level(*owner, 88));
    }
    assert(memory->write32(base + 3072, 88));
    invoke("_glDeleteRenderbuffers", { 1, base + 3072 });
    assert(!hle.framebuffer_level(first, 88) && !first.framebuffers.at(88).color_renderbuffer);
    second.sharegroup->renderbuffers.try_emplace(88);
    assert(!hle.ensure_renderbuffer_storage(second, 88, 2, 2, gl::rgba));
    assert(!hle.framebuffer_level(first, 88));
    first.framebuffers[88].color_renderbuffer = 88;
    hle.refresh_renderbuffer_attachments(second, 88, second.sharegroup->renderbuffers.at(88).color_texture);
    assert(hle.framebuffer_level(first, 88));
    hle.refresh_renderbuffer_attachments(second, 88, 0);
    assert(!hle.framebuffer_level(first, 88));
    // Packed runs may straddle an unmapped gap only at unused indices.
    constexpr auto page = AddressSpace::page_size;
    assert(memory->map_anonymous(base + 2 * page, page,
        MemoryPermission::Read | MemoryPermission::Write,
        AddressSpace::AnonymousMappingMode::Anywhere));
    assert(memory->write32(base + 2 * page, 77));
    program.attributes["p"] = 0;
    auto& attribute = second.vertex_arrays().generic_arrays[0];
    attribute = { 1, gl::float_type, 4, base, 0, false, true };
    GlesProgramDraw sparse;
    sparse.state = &program;
    sparse.vertex_count = 3;
    sparse.maximum_index = 2 * page / 4;
    sparse.indices = { 0, 1, sparse.maximum_index };
    UserlandHleCall draw_call(registry, cpu, *memory, output, 1, "_glDrawElements");
    assert(hle.prepare_program_attributes(draw_call, second, 0, sparse));
    assert(sparse.attributes[0].client[2 * page] == std::byte { 77 });
    // The temporary ES2 switch can be reversed, so batching stays off.
    invoke("_glIsEnabled", { gl::blend });
    hle.threads_[0].context = 1;
    hle.sync_guest_frontend(*memory);
    // A read-only header cannot confirm disarm. Keep observing the queue
    // even when the host has marked the owner retired.
    auto failed_disarm = guest;
    assert(memory->protect(base, AddressSpace::page_size, MemoryPermission::Read));
    failed_disarm.disarm(*memory);
    assert(failed_disarm.owner_retired && failed_disarm.mapping.valid());
    assert(memory->read32(base + 8) == 1);
    assert(memory->protect(base, AddressSpace::page_size,
        MemoryPermission::Read | MemoryPermission::Write));

    queue("_glDisable", { gl::blend });
    hle.retire_thread(0, *memory);
    assert(!(first.draw_flags & first.draw_flag(gl::blend)));
    assert(memory->read32(base + 8) == 0);
    assert(guest.owner_retired && guest.host_read_offset == cursor);

    // Reusing the processor slot must not revive the retired ARM producer.
    hle.threads_[0].context = 1;
    hle.sync_guest_frontend(*memory);
    assert(memory->read32(base + 8) == 0);
    invoke("_glEnable", { gl::blend }, true);
    assert(first.draw_flags & first.draw_flag(gl::blend));
    check_target_clone(hle, registry, cpu, *memory, output);
    check_context_dispatch(hle, registry, cpu, *memory, output, base + 512);
}
