// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "kernel/kernel.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "graphics/surface_store.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <iostream>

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

struct PacketRenderer final : GlesProgramRenderer {
    std::optional<Limits> limits() override { return {}; }
    LinkResult link(std::uint32_t, std::string_view, std::string_view,
        const std::map<std::string, std::uint32_t, std::less<>>&) override { return {}; }
    bool erase(std::uint32_t) override { return true; }
    bool contains(std::uint32_t) const override { return true; }
    std::optional<std::array<std::int32_t, 3>> precision(
        std::uint32_t, std::uint32_t) override { return {}; }
    bool readback(DisplayFrame&, GlesRenderTargetKey) override { return false; }
    std::string_view name() const override { return "packet test"; }
    bool draw(const DisplayFrame&, GlesRenderTargetKey, const GlesProgramDraw& draw,
        std::uint32_t, const GlesRasterState&) override
    {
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

static void check_packet()
{
    configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
        return std::make_unique<PacketRenderer>();
    });
    const auto wait = [](const std::shared_ptr<GlesWorkResult>& ticket) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        assert(ticket);
        while (!ticket->ready()) {
            const auto generation = gles_completion_generation();
            assert(std::chrono::steady_clock::now() < deadline);
            if (!ticket->ready())
                wait_gles_host_activity(generation, std::chrono::milliseconds(10));
        }
        assert(ticket->succeeded());
    };
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    auto worker = GlesProgramWorker::begin_create(init);
    wait(init->completion);
    worker->complete_initialization(std::move(init->value));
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
        false, false, surfaces);
    assert(packet && worker->inputs_ready(packet) && bytes && original.use_count() == 3);
    vbo[0] = std::byte { 9 };
    assert(programs.set_uniform(name, 0, 3) && original == program.uniforms);
    assert(programs.set_uniform(name, 0, 4) && original != program.uniforms);
    assert(program.samplers[4] && !program.samplers[3]);
    wait(worker->enqueue_draw(packet));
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

// Exercise the actual HLE suspension and commit protocol without requiring a GPU.
struct CopyRenderer final : GlesRenderer {
    unsigned copies {}, readbacks {};
    bool fail {};
    struct Encoder final : CommandEncoder {
        CopyRenderer& renderer;
        explicit Encoder(CopyRenderer& owner) : renderer(owner) { }
        bool fill(const std::shared_ptr<HostSurface>&, HostRectangle,
            std::uint32_t, HostCompositeMode, std::uint8_t) override { return false; }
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
        HostNativeImage image {};
        image.api = HostNativeImage::Api::Vulkan;
        image.generation = source.gpu_generation();
        return image;
    }
    std::unique_ptr<CommandEncoder> create_command_encoder() override
    {
        return std::make_unique<Encoder>(*this);
    }
    bool draw(DisplayFrame&, GlesRenderTargetKey, std::span<const GlesRasterVertex>,
        std::uint32_t, const GlesRasterState&) override { return false; }
    bool flush(GlesRenderTargetKey) override { return true; }
    bool finish(GlesRenderTargetKey) override { return true; }
    bool synchronize(DisplayFrame& frame, GlesRenderTargetKey,
        std::optional<HostRectangle>*, ReadbackStamp* stamp) override
    {
        ++readbacks;
        assert(stamp);
        *stamp = { 1, 1, 1 };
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
        const auto error = std::exchange(hle.threads_[0].gl_error, gles_abi::no_error);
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
                assert(hle.threads_[0].gl_error == gles_abi::no_error);
                assert(renderer->readbacks == readbacks + 1);
                assert(image.host_generation == image.argb_generation && image.pixels()[0] == 42);
                const auto& level = hle.resources_.texture(name)->levels.at(1);
                assert(level.width == 1 && level.height == 1 && level.pixels()[0] == 42);
            }
            context.bound_framebuffer = 7;
        }
    }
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
    check_packet();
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
        assert(std::exchange(hle.threads_[0].gl_error, gl::no_error) == error);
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
}
