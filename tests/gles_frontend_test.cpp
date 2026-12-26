// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "graphics/program_target_cache.hpp"
#include "../src/host/graphics/egl_pending_samples.hpp"
#include "../src/execution/native_a32/protocol.h"
#ifdef GLES_TEST_EGL
#include "../src/host/graphics/egl_program_renderer.hpp"
#endif
#include "graphics/gles_program_renderer.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "../src/foundation/frontend_patches.hpp"
#include "execution/native_memory.hpp"
#include "foundation/output.hpp"
#include "foundation/macho.hpp"
#include "kernel/kernel.hpp"
#include "../src/kernel/graphics/opengles_dispatch_hle.hpp"

#ifdef GLES_TEST_VULKAN
#include "../src/host/graphics/vulkan_gles_renderer.hpp"
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <iostream>
#include <sstream>

using namespace ilemu;

#ifdef GLES_TEST_VULKAN
static void check_vulkan_queue()
{
    std::shared_ptr<GlesRenderer> renderer = create_vulkan_gles_renderer(
        {}, nullptr, GlesDeviceSelection::PreferHardware);
    if (!renderer)
        return; // Headless build hosts may lack an ICD.
    const HostSurfaceDescriptor descriptor { 48, 45, 192, 0x42475241 };
    const HostRectangle full { 0, 0, 48, 45 };
    auto source = renderer->create_surface({ 1, 1 }, descriptor);
    auto target = renderer->create_surface({ 1, 2 }, descriptor);
    auto commands = renderer->create_command_encoder();
    GlesRenderer::FenceProbe first;
    // Wrap the command ring twice. Keep an observer of the first batch
    // while overwriting the source after each cross-target transfer.
    for (unsigned i = 0; i < 14; ++i) {
        assert(commands->fill(source, full, 0xff123400U + i));
        assert(commands->submit(PerfSubmitReason::GlesSync));
        if (!i)
            assert(renderer->insert_fence(source->key(), first) && first);
        assert(commands->copy(source, target, full, full));
        assert(commands->submit(PerfSubmitReason::Compositor));
    }
    assert(commands->fill(source, full, 0xff000000));
    assert(first(true) && first(false));
    DisplayFrame pixels;
    assert(renderer->read_surface(*target, pixels));
    assert(pixels.pixels.size() == 48 * 45);
    assert(std::ranges::all_of(pixels.pixels, [](auto p) { return p == 0xff12340d; }));
    assert(renderer->read_surface(*source, pixels));
    assert(std::ranges::all_of(pixels.pixels, [](auto p) { return p == 0xff000000; }));
    std::cout << "PASS Vulkan slot reuse, retained fence and ordered readback\n";
}
#endif

static void check_full_color_overwrite()
{
    constexpr auto vertex = R"(
        uniform highp mat4 vertex_matrix;
        uniform highp mat4 vertex_velocity_matrix;
        attribute highp vec4 vertex_position;
        attribute highp vec2 vertex_texcoord0;
        uniform highp vec4 texmat0;
        varying highp vec2 texcoord0_0;
        varying mediump vec2 velocity;
        void main() {
            gl_Position = vertex_matrix * vertex_position;
            highp vec4 vp1 = vertex_position;
            highp vec4 vp0 = vertex_velocity_matrix * vertex_position;
            velocity = (vp1.xy / vp1.w) - (vp0.xy / vp0.w);
            texcoord0_0 = vertex_texcoord0 * texmat0.xy + texmat0.zw;
        })";
    constexpr auto fragment = R"(
        uniform lowp sampler2D texture0;
        varying highp vec2 texcoord0_0;
        void main() { gl_FragData[0] = texture2D(texture0, texcoord0_0); })";
    const auto writes = [](std::string_view vs, std::string_view fs) {
        return GlesProgramInterfaceProfile::from_sources(vs, fs).unconditional_color_write;
    };
    assert(writes(vertex, fragment));
    assert(!writes(vertex, "void main(){ if (true) gl_FragData[0] = vec4(1.); }"));
    assert(!writes(vertex, "void main(){ gl_FragData[0] = vec4(1.); discard; }"));
    assert(!writes(vertex, "void main(){ gl_FragData[0] = gl_LastFragData[0]; }"));
    assert(!writes(vertex, "void main(){ gl_FragData[0].rgb = vec3(1.); }"));
    assert(!writes(vertex, "void main(){ gl_FragData[0] == vec4(1.); }"));
    assert(!writes(vertex, "void main(){ dis\\\ncard; gl_FragData[0] = vec4(1.); }"));
    assert(!writes(vertex, std::string("#define OUTPUT discard\n") + fragment));
    auto modified = std::string { vertex };
    modified.insert(modified.rfind('}'), "gl_Position.x = 0.;");
    assert(!writes(modified, fragment));

    GlesProgramState::Program program;
    program.interface_profile = GlesProgramInterfaceProfile::from_sources(vertex, fragment);
    program.draw_attributes.position = 3;
    program.draw_uniforms.vertex_matrix = 7;
    auto& matrix = program.uniforms[7];
    matrix.name = "vertex_matrix";
    matrix.type = 0x8b5cU;
    matrix.values = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    DisplayFrame frame;
    frame.width = 160;
    frame.height = 32;
    GlesRasterState raster;
    raster.viewport_width = frame.width;
    raster.viewport_height = frame.height;
    raster.scissor_enabled = true;
    raster.scissor_box = { -1, -1, 162, 34 };
    GlesProgramDraw draw;
    draw.state = &program;
    draw.vertex_count = 6;
    draw.indices = { 0, 1, 2, 2, 3, 0 };
    std::array<float, 16> corners { -2, -2, 0, 1, 2, -2, 0, 1, 2, 2, 0, 1, -2, 2, 0, 1 };
    auto& a = draw.attributes.emplace_back();
    a.location = 3;
    a.type = gles_abi::float_type;
    a.stride = 16;
    a.size = 4;
    a.buffer = std::as_bytes(std::span { corners });
    const auto covers = [&] { return draw.overwrites_color(frame, gles_abi::triangles, raster); };
    assert(covers());
    for (auto* flag : { &raster.stencil_test, &raster.blend_enabled, &raster.cull_enabled,
             &draw.depth_test, &raster.depth.test, &a.integer }) {
        *flag = true;
        assert(!covers());
        *flag = false;
    }
    raster.color_mask[2] = false;
    assert(!covers());
    raster.color_mask[2] = true;
    raster.scissor_box[2] = 160;
    assert(!covers());
    raster.scissor_enabled = false;
    matrix.values[3] = .2F;
    assert(!covers());
    matrix.values[3] = 0;
    corners[4] = 0;
    assert(!covers());
    corners[4] = 2;
    draw.indices[5] = 1;
    assert(!covers());
    draw.indices[5] = 0;
    assert(covers());
    raster.viewport_x = 1;
    assert(!covers());
    raster.viewport_x = 0;
    draw.instance_count = 2;
    assert(!covers());
    draw.instance_count = 1;
    // A device may flush either multiplicand to zero before projection.
    for (const auto small_scale : { false, true }) {
        matrix.values[0] = small_scale ? 0x1.8p-127F : 0x1.8p127F;
        corners[4] = corners[8] = small_scale ? 0x1.8p127F : 0x1.8p-127F;
        corners[0] = corners[12] = -corners[4];
        assert(!covers());
    }
    matrix.values[0] = 1;
    draw.vertex_count = 4;
    draw.indices.clear();
    a.size = 2;
    a.stride = 3 * sizeof(float);
    std::array<float, 12> strip { -1, -1, 0, 1, -1, 0, -1, 1, 0, 1, 1, 0 };
    a.buffer = std::as_bytes(std::span { strip });
    const auto covers_strip = [&] {
        return draw.overwrites_color(frame, gles_abi::triangle_strip, raster);
    };
    assert(covers_strip());
    draw.indices = { 0, 1, 2, 3 };
    assert(covers_strip());
    assert(!draw.overwrites_color(frame, gles_abi::triangle_fan, raster));
    a.size = 3;
    assert(covers_strip());
    a.buffer = a.buffer.first(a.buffer.size() - 1);
    assert(!covers_strip());
    a.buffer = std::as_bytes(std::span { strip });
    matrix.values[1] = 1;
    matrix.values[4] = -1;
    assert(!covers_strip());
    matrix.values[1] = matrix.values[4] = 0;
    strip[3] = strip[9] = 0.99F;
    assert(!covers_strip());
    strip[3] = strip[9] = 1;
    raster.scissor_enabled = true;
    assert(!covers_strip());
    raster.scissor_enabled = false;
    draw.vertex_count = 6;
    draw.indices = { 0, 1, 2, 1, 3, 2 };
    assert(covers());
    draw.indices = { 0, 1, 2, 3, 2, 1 };
    assert(covers());
    std::swap(strip[6], strip[9]);
    assert(!covers()); // Same bounds, but the triangles share a side.
    draw.indices = { 0, 1, 2, 0, 2, 3 };
    assert(covers());
    draw.vertex_count = 4;
    draw.indices.clear();
    assert(draw.overwrites_color(frame, gles_abi::triangle_fan, raster));
    draw.indices_u32 = { 0, 1, 2, 3 };
    assert(draw.overwrites_color(frame, gles_abi::triangle_fan, raster));
    draw.indices_u32.clear();
    draw.vertex_count = 6;
    a.size = 2;
    a.stride = 2 * sizeof(float);
    std::array<float, 12> list { -1, -1, 1, -1, 1, 1, -1, -1, 1, 1, -1, 1 };
    a.buffer = std::as_bytes(std::span { list });
    assert(covers());
    list[10] = 1;
    assert(!covers());
    std::cout << "PASS full color overwrite, projection and raster exclusions\n";
}

static void check_program_target_retirement()
{
    struct Import {
        std::shared_ptr<int> fence;
        void sampled_until(std::shared_ptr<int> value) { fence = std::move(value); }
    };
    EglPendingSamples<Import> pending_imports;
    std::array<std::shared_ptr<Import>, 23> imports;
    for (auto& sample : imports) {
        sample = std::make_shared<Import>();
        pending_imports.retain(sample);
        pending_imports.retain(sample);
        assert(sample.use_count() == 2);
    }
    pending_imports.retire(std::shared_ptr<int>{});
    assert(!pending_imports.empty());
    auto fence = std::make_shared<int>(1);
    pending_imports.retire(fence);
    assert(pending_imports.empty());
    for (const auto& sample : imports)
        assert(sample->fence == fence && sample.use_count() == 1);

    ProgramTargetPool<int> pool;
    auto target = std::make_shared<int>(42);
    auto slot = target;
    pool.retain(target, 8, 9);
    assert(!pool.take(8, 9));
    target.reset();
    assert(!pool.take(8, 9));
    slot.reset();
    assert(!pool.take(9, 8));
    const auto recycled = pool.take(8, 9);
    assert(recycled && *recycled == 42 && !pool.take(8, 9));
    ProgramTargetPool<int> samples;
    samples.retain(recycled, 8, 9);
    auto pending = std::make_shared<int>(19);
    samples.retain(pending, 8, 9);
    bool signaled = false;
    const auto retired = [&](int value) { return value == 19 && signaled; };
    assert(!samples.take(8, 9, retired));
    pending.reset();
    assert(!samples.take(8, 9, retired));
    signaled = true;
    assert(!pool.take(8, 9));
    assert(*samples.take(8, 9, retired) == 19);
    class Sample final : public GlesProgramTarget {
    public:
        explicit Sample(std::shared_ptr<HostSurface> surface)
            : GlesProgramTarget({}, std::move(surface)) {}
        Api api() const override { return Api::AndroidHardwareBuffer; }
    };
    const auto make_surface = [] {
        return std::make_shared<HostSurface>(HostSurfaceKey { 1, 2 },
            HostSurfaceDescriptor { 8, 9, 32, 0x42475241 });
    };
    auto source = make_surface();
    ProgramSample sample { std::make_shared<Sample>(source), 1, 2 };
    assert(sample.current(source.get(), 1, 2));
    assert(!sample.current(make_surface().get(), 1, 2));
    assert(!sample.current(source.get(), 1, 3));
    assert(!sample.current(source.get(), 3, 2));
    ProgramSampleCache cache;
    std::vector<std::shared_ptr<HostSurface>> surfaces;
    for (int i = 0; i < 9; ++i) {
        auto s = make_surface();
        surfaces.push_back(s);
        cache.put(std::make_shared<Sample>(s), 1, 2);
    }
    // LRU evicted the oldest entry (surfaces[0]) while retaining the 8 newest.
    assert(!cache.find(surfaces[0].get(), 1, 2));
    assert(cache.find(surfaces[1].get(), 1, 2) != nullptr);
    assert(cache.find(surfaces[8].get(), 1, 2) != nullptr);
    assert(!cache.find(surfaces[8].get(), 1, 3));
    cache.erase(surfaces[8].get());
    assert(!cache.find(surfaces[8].get(), 1, 2));
    // Pool enforces pixel budget and LRU eviction cleanly.
    ProgramTargetPool<int> budgeted;
    std::vector<std::shared_ptr<int>> kept;
    for (int i = 0; i < 10; ++i) {
        auto item = std::make_shared<int>(100 + i);
        budgeted.retain(item, 1024, 1024);
        kept.push_back(std::move(item));
    }
    kept.clear();
    int recycled_count = 0;
    while (budgeted.take(1024, 1024))
        ++recycled_count;
    assert(recycled_count == 6);
}

static void check_bridge_replay(AddressSpace& memory, Output& output, Cpu& cpu)
{
    using Registry = UserlandHleRegistry;
    Registry registry(memory, output);
    std::vector<unsigned> seen;
    constexpr unsigned context = 0x1234;
    for (const auto& [symbol, abi] : { std::pair { "_glViewport", Registry::StateAbi::Words4 },
             std::pair { "_glVertexAttribPointer", Registry::StateAbi::Words6 } }) {
        registry.register_state_function("/test", symbol, [&](UserlandHleCall& call) {
            assert(call.prefix_argument(0) == context);
            seen.push_back(call.argument(0));
            seen.push_back(call.argument(call.symbol() == "_glViewport" ? 3 : 5));
        }, abi);
        const auto& entry = registry.registrations_.back();
        const unsigned pc = 0x20000 + 4U * entry.id;
        registry.installed_calls_[pc] = { entry.id, symbol, false, {}, 1 };
        assert(registry.register_calls(entry, pc, context));
    }
    auto& batch = registry.register_calls_;
    assert(batch.stack_words[0] == 3 && batch.stack_words[1] == 1);
    batch.calls[0] = { 1, { context, 11, 2, 3, 44 } };
    batch.calls[1] = { 0, { context, 55, 2, 3, 4, 5, 66 } };
    const auto registers = cpu.registers();
    registry.replay_register_calls(cpu, 1, 2);
    assert((seen == std::vector<unsigned> { 11, 44, 55, 66 }));
    assert(batch.stack_words[0] == 1 && batch.stack_words[1] == 3);
    batch.calls[0] = { 1, { context, 77, 2, 3, 4, 5, 88 } };
    registry.replay_register_calls(cpu, 1, 1);
    assert(seen[4] == 77 && seen[5] == 88);
    assert(cpu.registers() == registers);
    registry.register_state_function("/test", "_glUniformMatrix4fv", [&](UserlandHleCall& call) {
        assert(call.argument(0) == 3 && call.argument(1) == 1 && call.argument(2) == 0);
        assert(call.uniform_payload().size() == 16 && call.uniform_payload()[15] == 99);
        seen.push_back(call.uniform_payload()[0]);
    }, Registry::StateAbi::Matrix4);
    const auto& matrix = registry.registrations_.back();
    const unsigned pc = 0x20000 + 4U * matrix.id;
    registry.installed_calls_[pc] = { matrix.id, std::string { matrix.symbol }, false, {}, 1 };
    assert(registry.register_calls(matrix, pc, context));
    assert(batch.stack_words[0] == 8);
    batch.calls[0] = { 0, { context, 3, 1, 0, 77 } };
    batch.calls[0].arguments[19] = 99;
    registry.replay_register_calls(cpu, 1, 1);
    assert(seen.back() == 77 && cpu.registers() == registers);
    // Exercise the last guarded slot and promote its matrix ABI with it.
    static_assert(execution::RegisterCallBatch::capacity == 32);
    std::swap(batch.entries[0], batch.entries[30]);
    std::swap(batch.stack_words[0], batch.stack_words[30]);
    batch.calls[0].index = 30;
    batch.calls.fill(batch.calls[0]);
    const auto before = seen.size();
    registry.replay_register_calls(cpu, 1, batch.capacity);
    assert(seen.size() == before + 32 && batch.stack_words[0] == 8);
    assert(batch.entries[0].address == pc && cpu.registers() == registers);
    UserlandHleCall alias { registry, cpu, memory, output, 1, "_other" };
    assert(alias.callable_entry(matrix.id, "_other", 0));
    assert(registry.register_calls_image_ == "/test" && batch.entries[0].address == pc);
    for (auto size : { 2U, 3U }) {
        const auto symbol = "_glUniformMatrix" + std::to_string(size) + "fv";
        registry.register_state_function("/test", symbol, [size](UserlandHleCall& call) {
            assert(call.uniform_payload().size() == size * size);
            assert(call.uniform_payload().back() == 42);
        }, size == 2 ? Registry::StateAbi::Matrix2 : Registry::StateAbi::Matrix3);
        const auto& entry = registry.registrations_.back();
        const unsigned site = 0x20000 + 4U * entry.id;
        registry.installed_calls_[site] = { entry.id, symbol, false, {}, 1 };
        assert(registry.register_calls(entry, site, context));
        assert(batch.stack_words[0] == 11 + size);
        assert(ilemu_a32_payload_words(11 + size, 1) == size * size);
        assert(!ilemu_a32_payload_words(11 + size, 2));
        batch.calls[0] = { 0, { context, 3, 1, 0 } };
        batch.calls[0].arguments[3 + size * size] = 42;
        registry.replay_register_calls(cpu, 1, 1);
    }
    for (unsigned width = 1; width <= 4; ++width) {
        assert(!ilemu_a32_payload_words(8 + width, 16 / width + 1));
        assert(!ilemu_a32_payload_words(8 + width, UINT32_MAX));
        for (auto suffix : { "iv", "fv" }) {
            const auto symbol = "_glUniform" + std::to_string(width) + suffix;
            registry.register_state_function("/test", symbol, [width](UserlandHleCall& call) {
                assert(call.uniform_payload().size() == width * call.argument(1));
                assert(call.uniform_payload().back() == 123);
            }, static_cast<Registry::StateAbi>(static_cast<unsigned>(Registry::StateAbi::Vector1) + width - 1));
            const auto& entry = registry.registrations_.back();
            const unsigned site = 0x20000 + 4U * entry.id;
            registry.installed_calls_[site] = { entry.id, symbol, false, {}, 1 };
            assert(registry.register_calls(entry, site, context));
            assert(batch.stack_words[0] == 8 + width);
            for (unsigned count = 1; count <= 16 / width; ++count) {
                assert(ilemu_a32_payload_words(8 + width, count) == width * count);
                batch.calls[0] = { 0, { context, 3, count, 0 } };
                batch.calls[0].arguments[3 + count * width] = 123;
                registry.replay_register_calls(cpu, 1, 1);
            }
        }
    }
    registry.reset_mappings();
    assert(registry.register_calls_image_.empty());
    assert(!registry.register_calls(registry.registrations_.back(), 0, context));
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

static void check_symbol_sharing(AddressSpace& memory, Output& output, Cpu& cpu)
{
    using Registry = UserlandHleRegistry;
    Registry parent(memory, output), child(memory, output);
    for (auto* registry : { &parent, &child }) {
        Registry::SymbolBatch batch { *registry, {} };
        batch.changes.emplace("_glZ", Registry::SymbolBinding { 12, true });
        batch.changes.emplace("_glA", Registry::SymbolBinding { 8, false });
        assert(batch.data("_glData", 16));
        assert(!batch.data("_glData", 20));
        batch.commit();
        registry->installed_calls_[8] = {};
        registry->installed_calls_[12] = {};
    }
    assert(parent.binding("_glA") == child.binding("_glA"));
    assert(!parent.binding("_glData")->thumb.has_value());
    UserlandHleCall call(parent, cpu, memory, output, 1, "test");
    assert((call.installed_functions("_gl") ==
        std::vector<std::string> { "_glA", "_glZ" }));
    child.inherit_mappings(parent);
    assert(child.installed_symbols_ == parent.installed_symbols_);
    Registry::SymbolBatch update { child, {} };
    assert(!update.data("_glZ", 24));
    assert(update.data("_glB", 28));
    update.commit();
    assert(child.symbol_address("_glZ") == 24 && *child.binding("_glZ")->thumb);
    assert(parent.symbol_address("_glZ") == 12 && !parent.symbol_address("_glB"));
    parent.reset_mappings();
    assert(!parent.symbol_address("_glA") && child.symbol_address("_glA") == 8);
}

struct TestSession final : execution::NativeMemorySession {
    bool supports_anywhere_search() const noexcept override { return true; }
    std::optional<std::uint32_t> find_anywhere_range(
        std::uint32_t start, std::uint32_t size, std::uint32_t end) override
    {
        const auto base = std::max(start, 0x10000000U);
        if (std::uint64_t { base } + size > end)
            return { };
        return base;
    }
};

#ifdef GLES_TEST_ARM_IMAGE
static constexpr std::uint8_t producer[] {
#include "gles_guest_test.inc"
};
static_assert(sizeof(producer) <= 4096);

static auto frontend_symbols()
{
    constexpr auto& commands = OpenGlesHle::GuestFrontend::commands;
    std::array<std::string_view, std::size(commands)> names;
    for (unsigned i = 0; i < names.size(); ++i)
        names[i] = commands[i].symbol;
    return names;
}
#endif

static void check_thumb_extents(AddressSpace& memory, Cpu& cpu, Output& output)
{
    using Registry = UserlandHleRegistry;
    Registry registry(memory, output, Registry::RoutinePolicy::PreferFirmware);
    constexpr auto base = 0x32000000U;
    auto image = std::make_shared<MachOImage>();
    auto& text = image->segments_.emplace_back();
    text.vm_address = base;
    text.vm_size = text.file_size = 4096;
    text.initial_protection = 5;
    text.sections.push_back({ "__text", "__TEXT", base, 28 });
    image->bytes_ = std::make_shared<const std::vector<std::byte>>(4096);
    constexpr std::array<std::string_view, 3> names { "_local", "_safe", "_end" };
    for (unsigned i = 0; i < names.size(); ++i) {
        registry.register_function("/extent", std::string(names[i]),
            [](UserlandHleCall&) {});
        image->symbols_.push_back({ std::string(names[i]), base + 12 * i,
            0x0f, 1, 8 });
        image->symbol_file_locations_.push_back({ i, 12 * i });
    }
    // Neither local appears in the mapped symbol list. Exactly +8 is safe.
    image->symbols_.push_back({ "private", base + 6, 0x0e, 1 });
    image->symbols_.push_back({ "boundary", base + 20, 0x1e, 1 });
    assert(memory.map_anonymous(base, 4096,
        MemoryPermission::Read | MemoryPermission::Execute,
        AddressSpace::AnonymousMappingMode::Exclusive));
    assert(registry.install_mapped_image_impl(cpu, 1, "/extent", "/extent",
        {}, {}, base, 4096, 0, ArmArchitectureVersion::Armv7, image) == 3);
    Registry child(memory, output, Registry::RoutinePolicy::PreferFirmware);
    child.inherit_mappings(registry);
    for (auto* owner : { &registry, &child }) {
        assert(!owner->installed_calls_.at(base).thumb_patchable_8);
        assert(owner->installed_calls_.at(base + 12).thumb_patchable_8);
        assert(!owner->installed_calls_.at(base + 24).thumb_patchable_8);
    }
    constexpr std::array<std::uint32_t, 4> code { 8, 12, 0xe12fff1e, 0xef000000 };
    const std::span bytes(reinterpret_cast<const std::uint8_t*>(code.data()),
        sizeof(code));
    UserlandHleCall call(registry, cpu, memory, output, 1, "install");
    for (auto i : { 0U, 2U }) {
        assert(!call.install_arm_frontend(std::span { names }.subspan(i, 1),
            bytes, {}));
        assert(memory.read16(base + 12 * i) == (0xdf00U | userland_hle_thumb_svc));
    }
    assert(call.install_arm_frontend(std::span { names }.subspan(1, 1), bytes, {}));
}

static void check_patch_rollback(AddressSpace& memory, Cpu& cpu, unsigned text)
{
    const AddressSpace::ExclusiveAccess access { memory };
    const auto original = memory.read_bytes(text, 40);
    assert(original);
    constexpr std::array<unsigned, 2> branch { 0xf000f8df, 0x12345678 };
    const auto data = std::as_bytes(std::span { branch });
    using Patch = AddressSpace::CopyInOperation;
    const std::array patches { Patch { text, data.first(4) },
        Patch { text + 16, data }, Patch { text + 34, data.first(4) } };
    bool wrote_prefix = false;
    assert(!apply_frontend_patches(memory, cpu, patches, [&](auto writes) {
        assert(memory.copy_in_batch(writes.first(2)));
        assert(memory.read32(text) == branch[0]);
        assert(memory.read32(text + 20) == branch[1]);
        wrote_prefix = true;
        return false;
    }));
    assert(wrote_prefix && memory.read_bytes(text, 40) == original);
}

static void check_install(Output& output, ArmCpuModelKind kind)
{
    using Registry = UserlandHleRegistry;
    auto space = std::make_unique<AddressSpace>();
    auto& memory = *space;
    memory.native_memory_session_ = std::make_unique<TestSession>();
    auto model = make_arm_cpu_model(kind, 600000000);
    CpuCluster cluster(1, 1, memory, true, *model);
    auto& cpu = cluster.cpu(0);
    if (kind == ArmCpuModelKind::CortexA8)
        check_thumb_extents(memory, cpu, output);
    Registry registry(memory, output, Registry::RoutinePolicy::PreferFirmware);
    UserlandHleCall call(registry, cpu, memory, output, 1, "install");
    constexpr auto text = 0x308e3000U;
    constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
    assert(memory.map_anonymous(
        text, 4096, rx, AddressSpace::AnonymousMappingMode::Exclusive));
    Registry::SymbolBatch batch { registry, { } };
    unsigned dispatched = 0;
    const auto publish = [&](std::string_view name, unsigned offset,
                             bool thumb) {
        const auto address = text + offset;
        registry.register_function(
            "/test", std::string(name), [&](UserlandHleCall& entry) {
                dispatched = entry.registration_id_;
            });
        const auto id = registry.registrations_.back().id;
        batch.changes.emplace(name, Registry::SymbolBinding { address, thumb });
        registry.installed_calls_[address] = { id, std::string(name), thumb,
            std::vector<std::byte>(4) };
        registry.installed_calls_[address].thumb_patchable_8 = thumb;
        const auto trap = thumb ? 0xbf00df00U | userland_hle_thumb_svc
                                : 0xef000000U | userland_hle_svc_namespace | id;
        assert(memory.copy_in(address, std::as_bytes(std::span { &trap, 1 })));
    };
    publish("_glLoadIdentity", 0, false);
    publish("_thumb", 16, true);
    publish("_unaligned", 34, true);
    publish("_nearData", 48, true);
    publish("_nearCall", 64, true);
    publish("_wrongTrap", 80, true);
    batch.data("_nearby", text + 52);
    registry.installed_calls_[text + 70] = { };
    batch.commit();
    check_patch_rollback(memory, cpu, text);
    const std::uint16_t wrong = 0xbf00;
    assert(memory.copy_in(text + 80, std::as_bytes(std::span { &wrong, 1 })));
    constexpr std::array<std::string_view, 7> symbols { "_missing",
        "_glLoadIdentity", "_thumb", "_unaligned", "_nearData",
        "_nearCall", "_wrongTrap" };
    std::array<std::uint32_t, 28> image { };
    for (unsigned i = 0; i < symbols.size(); ++i) {
        image[2 * i] = 56 + 8 * i;
        image[2 * i + 1] = 60 + 8 * i;
        image[14 + 2 * i] = 0xe12fff1e; // bx lr
        image[15 + 2 * i] = 0xef000000;
    }
    const std::span bytes(
        reinterpret_cast<const std::uint8_t*>(image.data()), sizeof(image));
    std::size_t count = 0;
    assert(!call.install_arm_frontend(symbols, bytes, { }));
    const auto arm = call.install_arm_frontend(
        std::span { symbols }.first<2>(), bytes, { }, nullptr, true, &count);
    assert(arm && count == 1);
    assert((*memory.read32(text) >> 24) == 0xea);
    assert(memory.read32(*arm - 4096 + 68) ==
           (0xef000000U | userland_hle_svc_namespace | 1));
    const auto data =
        call.install_arm_frontend(symbols, bytes, { }, nullptr, true, &count);
    for (auto offset : { 34U, 48U, 64U })
        assert(
            memory.read16(text + offset) == (0xdf00U | userland_hle_thumb_svc));
    assert(memory.read16(text + 80) == wrong);
    if (kind == ArmCpuModelKind::Arm1176JzfS) {
        assert(!data && !count &&
               memory.read16(text + 16) == (0xdf00U | userland_hle_thumb_svc));
        return;
    }
    assert(data && count == 1);
    const auto code = *data - 4096;
    assert(text - code > (1U << 25));
    assert(memory.read32(text + 16) == 0xf000f8dfU &&
           memory.read32(text + 20) == code + 72);
    const auto svc = userland_hle_svc_namespace | 2U;
    assert(memory.read32(code + 76) == (0xef000000U | svc));
    cpu.set_cpsr(0x10);
    cpu.registers()[15] = code + 80;
    cpu.registers()[14] = text + 129;
    assert(registry.dispatch(cpu, 1, svc));
    assert(dispatched == 2 && cpu.registers()[15] == text + 128 &&
           (cpu.cpsr() & 32));

#ifdef GLES_TEST_ARM_IMAGE
    const auto names = frontend_symbols();
    for (unsigned i = 43; i < names.size(); ++i)
        publish(names[i], 256 + i * 16, true);
    batch.commit();
    constexpr auto stack = 0x20000800U;
    assert(memory.map_anonymous(stack - 2048, 4096,
        MemoryPermission::Read | MemoryPermission::Write,
        AddressSpace::AnonymousMappingMode::Exclusive));
    constexpr std::array<unsigned, 6> header { 0, stack >> 12, 1, 0, 32, 0 };
    const auto queue = call.install_arm_frontend(names, producer,
        std::as_bytes(std::span(header)), nullptr, true, &count);
    assert(queue && count == 20);
    constexpr std::uint16_t sentinel = 0xdf70;
    assert(
        memory.copy_in(text + 128, std::as_bytes(std::span { &sentinel, 1 })));
    cpu.set_svc_dispatch_mode(SvcDispatchMode::Deferred);
    const auto execute = [&](unsigned opcode, unsigned r1, unsigned r2,
                             unsigned r3, unsigned words, unsigned r0 = 5) {
        auto& regs = cpu.registers();
        regs[0] = r0;
        regs[1] = r1;
        regs[2] = r2;
        regs[3] = r3;
        regs[13] = stack;
        regs[14] = text + 129;
        regs[15] = text + 256 + opcode * 16;
        cpu.set_cpsr(0x30);
        const auto before = *memory.read32(*queue + 16);
        const auto result = cpu.run(10000);
        assert(result.svc && regs[13] == stack && regs[14] == text + 129);
        const auto after = *memory.read32(*queue + 16);
        if (!words) {
            const auto id =
                registry.installed_calls_.at(text + 256 + opcode * 16).id;
            assert(*result.svc == (userland_hle_svc_namespace | id) &&
                   before == after);
            assert(regs[0] == r0 && regs[1] == r1 && regs[2] == r2 &&
                   regs[3] == r3);
            return;
        }
        assert(*result.svc == 0x70 && after == before + 4 * (1 + words));
        assert(memory.read32(*queue + before) ==
               ((opcode << 16) | (after - before)));
        const std::array args { r0, r1, r2, r3 };
        const auto prefix = opcode <= 56 ? std::min(words, 4U)
                                         : opcode >= 61 ? 3U : 2U;
        for (unsigned i = 0; i < prefix; ++i)
            assert(memory.read32(*queue + before + 4 * (i + 1)) == args[i]);
        for (unsigned i = 0; i < words - prefix; ++i)
            assert(memory.read32(*queue + before + 4 * (prefix + 1 + i)) ==
                   100 + i);
    };
    for (unsigned i = 0; i < 16; ++i)
        assert(memory.write32(stack + i * 4, 100 + i));
    constexpr auto bad = 0x50000000U;
    assert(!memory.accessible(bad, 4, MemoryPermission::Read));
    execute(60, 1, bad, 0, 0, ~0U);
    execute(62, 1, 0, bad, 0, 0);
    constexpr unsigned sizes[] { 1, 1, 1, 1, 1, 2, 2, 4, 4, 2, 2, 5 };
    for (unsigned i = 43; i <= 54; ++i)
        execute(i, 11, 22, 33, sizes[i - 43]);
    // A queued nonzero name cannot establish validity without a host drain.
    assert(memory.read32(*queue + 20) == 0);
    execute(60, 1, bad, 0, 0);
    assert(memory.write32(*queue + 20, 1));
    execute(60, 1, bad, 0, 0, ~0U);
    execute(44, 0, 0, 0, 1, 0);
    assert(memory.read32(*queue + 20) == 0);
    execute(62, 1, 0, bad, 0, 0);
    assert(memory.write32(*queue + 20, 1));
    execute(55, 3, 0x1406, 0, 6);
    execute(56, 1, 2, 3, 5);
    for (unsigned i = 57; i <= 60; ++i) {
        execute(i, 1, stack, 0, i - 54);
        execute(i, 2, stack, 0, 0);
    }
    for (unsigned i : { 61U, 62U }) {
        execute(i, 1, 0, stack, i == 61 ? 12 : 19);
        execute(i, 2, 0, stack, 0);
        execute(i, 1, 1, stack, 0);
    }
#endif
}

// Optional argument: the extracted 7A341 OpenGLES framework binary.
static void check_public_entries(const std::filesystem::path& path,
    UserlandHleRegistry& registry, Cpu& cpu, AddressSpace& memory,
    [[maybe_unused]] Output& output)
{
    const auto image = MachOImage::parse(path);
    const auto& text = image.segments().front();
    assert(text.name == "__TEXT" && text.file_offset == 0);
    const auto map = [&](std::uint32_t base) {
        assert(memory.map_anonymous(base, text.vm_size,
            MemoryPermission::Read | MemoryPermission::Execute,
            AddressSpace::AnonymousMappingMode::Exclusive));
        assert(memory.copy_in(base, image.byte_span().first(text.file_size)));
        assert(registry.install_mapped_image(cpu, 1, path, base, text.vm_size, 0));
    };
    map(text.vm_address);
    for (const auto& command : std::span { OpenGlesHle::GuestFrontend::commands }.first<43>()) {
        const auto* binding = registry.binding(command.symbol);
        assert(binding && binding->thumb == false && !(binding->address & 3));
        const auto& call = registry.installed_calls_.at(binding->address);
        assert(call.symbol == command.symbol && !call.thumb && !call.original_entry &&
            !call.prefix_arguments);
        const auto* rule = registry.find_registration(call.id);
        assert(rule && !rule->prefix && rule->symbol == command.symbol &&
            rule->kind == UserlandHleRegistry::RoutineKind::Bridge &&
            rule->patch == UserlandHleRegistry::EntryPatch::Memory);
        assert(memory.read32(binding->address, MemoryPermission::Execute) ==
            (0xef000000U | userland_hle_svc_namespace | call.id));
    }
#ifdef GLES_TEST_ARM_IMAGE
    memory.native_memory_session_ = std::make_unique<TestSession>();
    UserlandHleCall install(registry, cpu, memory, output, 1, "install");
    std::size_t count = 0;
    assert(install.install_arm_frontend(frontend_symbols(), producer, {}, nullptr, true, &count));
    assert(count == 61);
    std::cout << "7A341 GLES guest installed=" << count << '\n';
    memory.native_memory_session_.reset();
#endif
    // A temporary alias cannot supersede a live entry. Once the first
    // mapping disappears, the next publication must select the new address.
    const auto address = registry.symbol_address("_glBindTexture").value();
    constexpr auto slide = 0x100000U;
    map(text.vm_address + slide);
    assert(registry.symbol_address("_glBindTexture") == address);
    assert(memory.unmap(text.vm_address, text.vm_size));
    map(text.vm_address + 2 * slide);
    assert(registry.symbol_address("_glBindTexture") == address + 2 * slide);
}

#ifdef GLES_TEST_EGL
static void check_resident_commands(OpenGlesHle& hle, UserlandHleRegistry& registry,
    Cpu& cpu, AddressSpace& memory, Output& output)
{
    namespace gl = gles_abi;
    auto& context = hle.contexts_[3];
    hle.threads_[0].context = 3;
    context.client_api = 2;
    context.viewport = { 0, 0, 2, 2 };
    auto& targets = hle.pending_program_targets_;
    const auto invoke = [&](std::string_view symbol, std::initializer_list<unsigned> args) {
        std::copy(args.begin(), args.end(), cpu.registers().begin());
        UserlandHleCall call { registry, cpu, memory, output, 1, symbol };
        if (symbol == "_IOMobileFramebufferSwapEnd")
            hle.await_graphics_call(call, [](UserlandHleCall&) {});
        else
            registry.invoke(call, *registry.select_registration("/OpenGLES.framework/OpenGLES", symbol));
        const bool suspended = call.has_pending_completion();
        while (call.has_pending_completion()) {
            while (!call.pending_ready_())
                wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(5));
            call.pending_ready_ = {};
            auto resume = std::move(call.pending_completion_);
            resume(call);
        }
        assert(hle.threads_[0].gl_error == gl::no_error);
        return suspended;
    };
    const auto id = hle.programs_.create_program();
    auto& program = *hle.programs_.program(id);
    program.attributes = { { "pos", 0 }, { "uv", 1 } };
    auto link = hle.program_renderer_->enqueue_link(id,
        "attribute vec2 pos,uv; varying vec2 v; void main(){gl_Position=vec4(pos,0.,1.);v=uv;}",
        "precision mediump float; uniform sampler2D tex; varying vec2 v;"
        "void main(){gl_FragColor=texture2D(tex,v);}", program.attributes);
    assert(link);
    while (!link->completion->ready())
        wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(5));
    assert(link->completion->succeeded() && link->value.result.linked);
    hle.program_renderer_->record_program(id, true);
    link.reset();
    context.current_program = id;
    program.linked = program.native_execution = true;
    program.draw_attributes.position = 0;
    program.draw_attributes.textures[0] = 1;
    program.draw_uniforms.vertex_matrix = 0;
    program.draw_uniforms.transforms[0] = 1;
    program.draw_uniforms.texture0 = 2;
    program.uniforms[0].values.resize(16);
    program.uniforms[1].values.resize(4);
    auto& sampler = program.uniforms[2];
    sampler.name = "tex";
    sampler.type = 0x8b5eU;
    sampler.sampler = true;
    sampler.count = 1;
    sampler.integers = { 0 };
    for (auto name : { "color_dodge", "color_lighten" }) {
        const auto location = static_cast<int>(program.uniforms.size());
        program.uniform_locations[name] = location;
        program.uniforms[location].name = name;
        program.uniforms[location].values.resize(4);
    }
    constexpr auto base = 0x10000100U;
    constexpr std::array<float, 12> vertices { -1,-1, 3,-1, -1,3, 0,0, 2,0, 0,2 };
    for (unsigned i = 0; i < vertices.size(); ++i)
        assert(memory.write32(base + 4 * i, std::bit_cast<unsigned>(vertices[i])));
    for (unsigned i : { 0U, 1U })
        context.vertex_arrays().generic_arrays[i] =
            { 2, gl::float_type, 8, base + 24 * i, 0, false, true };

    const auto texture = [&](unsigned fbo, std::optional<unsigned> surface = {}) {
        const auto name = hle.resources_.generate_texture();
        hle.resources_.ensure_texture(name);
        auto& tex = *hle.resources_.texture(name);
        tex.target = gl::texture_2d;
        tex.min_filter = tex.mag_filter = gl::nearest;
        tex.levels[0] = { 2, 2, gl::rgba, std::vector<unsigned>(4, 0xff010203), surface, name };
        tex.levels[0].render_target_inverted_vertical = true;
        if (fbo)
            context.framebuffers[fbo].color_attachments[0].texture = name;
        return name;
    };
    const auto input = texture(0), a = texture(1), b = texture(2);
    const auto draw = [&](unsigned fbo, unsigned src) {
        context.bound_framebuffer = fbo;
        context.texture_units[0].bound_texture_2d = src;
        return invoke("_glDrawArrays", { gl::triangles, 0, 3 });
    };
    draw(1, input);
    assert(targets.size() == 1);
    const auto key = targets.begin()->first;
    program.interface_profile.opaque_texture_copy = true;
    assert(hle.can_copy_opaque_texture(context, program));
    assert(!draw(1, input)); // Only the destination is resident.
    context.clear_argb = 0xff123456;
    assert(!invoke("_glClear", { gl::color_buffer_bit }));
    context.enabled_capabilities.insert(gl::scissor_test);
    context.scissor_box = { 0, 0, 1, 1 };
    context.color_mask = { true, false, true, false };
    context.clear_argb = 0x00aa00bb;
    assert(!invoke("_glClear", { gl::color_buffer_bit }));
    context.color_mask.fill(true);
    context.enabled_capabilities.erase(gl::scissor_test);
    assert(targets.contains(key));
    draw(2, a); // Only the sampled source is resident.
    assert(targets.size() == 2 && targets.contains(key));
    program.interface_profile.opaque_texture_copy = false;
    program.interface_profile.fragment_operation = GlesFragmentOperation::ColorDodgeThenInverseLuminance;
    assert(hle.can_composite_texture(context, program));
    assert(!draw(1, b));
    assert(targets.size() == 2);
    constexpr unsigned surface = 457;
    assert(hle.surface_store_->publish(memory,
        { surface, base + 256, 16, 2, 2, 8, 0x42475241, {}, {} }));
    texture(3, surface);
    for (auto boundary : { "_glFlush", "_IOMobileFramebufferSwapEnd" }) {
        draw(3, a);
        assert(targets.size() == 3);
        invoke(boundary, {});
        assert(memory.read32(base + 256) == 0xffaa34bb);
        assert(targets.size() == 2 && targets.contains(key));
        assert(std::ranges::none_of(targets, [](const auto& item) {
            return item.second.binding.backing_identifier.has_value();
        }));
    }
    invoke("_glFinish", {});
    assert(targets.empty());
    // Reap the finish continuation before the register-batching fixture.
    invoke("_glGetError", {});
    assert(cpu.registers()[0] == gl::no_error);
    const std::array<unsigned, 4> expected { 0xffaa34bb, 0xff123456, 0xff123456, 0xff123456 };
    for (auto name : { a, b })
        assert(std::ranges::equal(hle.resources_.texture(name)->levels.at(0).pixels(), expected));
    hle.threads_[0].context = 1;
    hle.contexts_.erase(3);
    hle.programs_.delete_program(id);
    std::cout << "PASS EGL resident copy, composite, masked clear and selective barriers\n";
}
#endif

static void check_residency(OpenGlesHle& hle, UserlandHleRegistry& registry,
    Cpu& cpu, AddressSpace& memory, Output& output)
{
    namespace gl = gles_abi;
    using Key = GlesRenderTargetKey;
    auto& targets = hle.pending_program_targets_;
    const Key a { 9, 1 }, b { 9, 2 };
    auto& context = hle.contexts_.at(1);
    for (auto key : { a, b }) {
        auto& item = targets[key];
        item.binding.key = key;
        item.binding.inverted_vertical = true;
        item.size = { 2, 2 };
        auto name = hle.resources_.generate_texture();
        hle.resources_.ensure_texture(name);
        auto& tex = *hle.resources_.texture(name);
        tex.target = gl::texture_2d;
        tex.min_filter = gl::nearest;
        tex.levels[0] = { 2, 2, gl::rgba, {}, {}, 1 };
        item.binding.framebuffer_texture = name;
        context.framebuffers[static_cast<unsigned>(key.surface)].color_attachments[0].texture = name;
    }
    const auto name = targets.at(a).binding.framebuffer_texture;
    GlesProgramDraw draw;
    draw.textures[0] = name;
    auto check = [&](Key destination) {
        draw.resident_sample_targets = {};
        return hle.program_draw_flush(targets.at(destination).binding, draw);
    };
    assert(!check(b) && draw.resident_sample_targets[0] == a);
    assert(check(a) == a);
    targets.at(a).binding.inverted_vertical = false;
    assert(check(b) == a);
    targets.at(a).binding.inverted_vertical = true;
    hle.resources_.texture(name)->min_filter = gl::nearest_mipmap_linear;
    assert(check(b) == a);
    draw.samplers[0].emplace().min_filter = gl::linear;
    assert(!check(b));
    context.read_framebuffer = 1;
    context.bound_framebuffer = 2;
    auto boundary = [&](const char* symbol, unsigned mask = 0) {
        cpu.registers()[0] = mask;
        UserlandHleCall call { registry, cpu, memory, output, 1, symbol };
        return hle.boundary_target(call);
    };
    assert(boundary("_glReadPixels") == a);
    assert(boundary("_glClear", gl::color_buffer_bit) == b);
    assert(!boundary("_glClear", gl::depth_buffer_bit | gl::stencil_buffer_bit));
    assert(!hle.es3_framebuffer_access("_glDiscardFramebufferEXT"));
    assert(!hle.es3_framebuffer_access("_glInvalidateFramebuffer"));
    for (unsigned i = 1; i <= 12; ++i)
        targets[{ 9, i }].last_used = i == 4 ? 0 : i;
    auto destination = targets.at(b).binding;
    destination.key = { 9, 13 };
    assert((hle.program_draw_flush(destination, draw) == Key { 9, 4 }));
    assert(!check(b));
    // Exercise the actual deletion gate. An external alias must publish,
    // while private deletion enters the FIFO without a readback wait.
    std::erase_if(targets, [](const auto& item) { return item.first.surface > 2; });
    hle.texture_names_[73] = name;
    constexpr auto address = 0x10000000U;
    assert(memory.write32(address, 73));
    cpu.registers()[1] = address;
    targets.at(a).binding.backing_identifier = 123;
    assert(boundary("_glDeleteTextures", 1) == a);
    targets.at(a).binding.backing_identifier.reset();
    targets.at(b).binding.backing_identifier = 456;
    assert(!boundary("_glDeleteTextures", 1));
#ifdef GLES_TEST_EGL
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    hle.program_renderer_ = GlesProgramWorker::begin_create(init);
    assert(init);
    while (!init->completion->ready())
        wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(10));
    if (init->completion->succeeded()) {
        hle.program_renderer_->complete_initialization(std::move(init->value));
        init.reset();
        UserlandHleCall deletion { registry, cpu, memory, output, 1, "_glDeleteTextures" };
        registry.invoke(deletion, *registry.select_registration("/OpenGLES.framework/OpenGLES",
            "_glDeleteTextures"));
        assert(!deletion.has_pending_completion() && !hle.resources_.texture(name));
        assert(!targets.contains(a) && targets.contains(b));
        targets.clear();
        check_resident_commands(hle, registry, cpu, memory, output);
    }
    hle.program_renderer_.reset();
#endif
    targets.clear();
    context.read_framebuffer = context.bound_framebuffer = 0;
    context.framebuffers.clear();
    for (unsigned width = 1; width <= 4; ++width) {
        const auto* entry = registry.select_registration("/OpenGLES.framework/OpenGLES",
            "_glUniform" + std::to_string(width) + "iv");
        assert(entry && entry->state_abi == static_cast<UserlandHleRegistry::StateAbi>(
            static_cast<unsigned>(UserlandHleRegistry::StateAbi::Vector1) + width - 1));
    }
}

#ifdef GLES_TEST_EGL
static void check_egl_ping_pong()
{
    namespace gl = gles_abi;
    std::string error;
    auto renderer = create_egl_program_renderer(&error);
    if (!renderer) {
        std::cout << "SKIP EGL " << error << '\n';
        return;
    }
    const auto vertex = "attribute vec2 pos; void main(){gl_Position=vec4(pos,0.,1.);}";
    const auto fragment = "precision mediump float; uniform sampler2D tex;"
        "void main(){gl_FragColor=texture2D(tex,gl_FragCoord.xy*0.5);}";
    assert(renderer->link(1, vertex, fragment, {{"pos", 0}}).linked);
    GlesResourceStore resources;
    auto name = resources.generate_texture();
    resources.ensure_texture(name);
    auto& texture = *resources.texture(name);
    texture.target = gl::texture_2d;
    texture.min_filter = texture.mag_filter = gl::nearest;
    GlesRasterState raster;
    raster.resources = &resources;
    raster.viewport_width = raster.viewport_height = 2;
    raster.render_target_inverted_vertical = true;
    GlesProgramState::Program program;
    GlesProgramDraw draw;
    draw.program = 1;
    draw.state = &program;
    draw.vertex_count = 3;
    std::array<float, 6> vertices { -1, -1, 3, -1, -1, 3 };
    auto& attr = draw.attributes.emplace_back();
    attr.location = 0;
    attr.size = 2;
    attr.type = gl::float_type;
    attr.stride = 8;
    attr.buffer = std::as_bytes(std::span { vertices });
    draw.textures[0] = name;
    const std::vector<std::uint32_t> colors { 0xffff0000, 0xff00ff00, 0xff123456, 0xff0000ff };
    texture.levels[0] = { 2, 2, gl::rgba, colors, {}, 1 };
    const GlesRenderTargetKey a { 7, 1 }, b { 7, 2 };
    DisplayFrame initial { 2, 2, 0, { 0, 0, 0, 0 } };
    assert(renderer->draw(initial, a, draw, gl::triangles, raster));
    // Stale CPU pixels must never be uploaded by either subsequent pass.
    texture.levels[0] = { 2, 2, gl::rgba, { 0, 0, 0, 0 }, {}, 2 };
    draw.resident_sample_targets[0] = a;
    assert(renderer->draw(initial, b, draw, gl::triangles, raster));
    draw.resident_sample_targets[0] = b;
    assert(renderer->draw({ 2, 2, 0, {} }, a, draw, gl::triangles, raster));
    DisplayFrame out;
    assert(renderer->readback(out, a) && out.pixels == colors);
    draw.resident_sample_targets[0] = {};
    for (unsigned i = 3; i < 22; ++i) {
        assert(renderer->draw(initial, { 7, i }, draw, gl::triangles, raster));
        renderer->discard_target({ 7, i });
    }
    assert(renderer->readback(out, b) && out.pixels == colors);
    renderer->discard_target(b);
    assert(!renderer->readback(out, b));
    // A display-oriented target flips rows only on readback. GL scissor
    // coordinates still start at the lower left.
    raster.render_target_inverted_vertical = false;
    assert(renderer->draw(initial, b, draw, gl::triangles, raster));
    assert(renderer->clear(b, { 1, 0, 0, 1 }, { true, true, true, true },
        true, { 0, 0, 1, 1 }));
    assert(renderer->readback(out, b));
    assert((out.pixels == std::vector<unsigned> { 0, 0, 0xffff0000, 0 }));
    assert(!renderer->clear(b, {}, {}, false, {}));
    std::cout << "PASS EGL resident ping-pong and dirty eviction protection\n";
}
#endif

int main(int argc, char** argv)
{
#ifdef GLES_TEST_EGL
    check_egl_ping_pong();
    configure_gles_program_renderer_factory(create_egl_program_renderer);
#endif
    check_worker_credits();
    enable_jit_gles_worker();
    check_worker_credits();
    namespace gl = gles_abi;
    std::ostringstream log;
    Output output(log);
    check_install(output, ArmCpuModelKind::Arm1176JzfS);
    check_install(output, ArmCpuModelKind::CortexA8);
    auto memory = std::make_unique<AddressSpace>();
    Dynarmic::ExclusiveMonitor monitor { 1 };
    Cpu cpu(0, *memory, monitor);
    check_symbol_sharing(*memory, output, cpu);
    check_program_target_retirement();
    check_full_color_overwrite();
    check_bridge_replay(*memory, output, cpu);
#ifdef GLES_TEST_VULKAN
    check_vulkan_queue();
#endif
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
    check_residency(hle, registry, cpu, *memory, output);
    auto& guest = *hle.guest_;
    {
        // A surface bridge can only re-offer a live, prefixed GL table.
        auto& dispatch = *hle.dispatch_hle_;
        dispatch.profile_ = EaglContextFirstArm32Profile::from_dispatch_bytes(0xe24);
        dispatch.dispatch_.push_back(1);
        constexpr auto handle = 0x1234U;
        constexpr auto image = "/OpenGLES.framework/OpenGLES";
        constexpr auto wrap = "_IOSurfaceClientWrapClientImage";
        const auto* setter = registry.select_registration(image, "_glUseProgram");
        assert(setter);
        constexpr auto site = 0x20000U;
        registry.installed_calls_[site] = { setter->id, "_glUseProgram", false, {}, 1 };
        assert(registry.register_calls(*setter, site, handle));
        const auto& gate = registry.call_gates_.at("/IOSurface.framework/IOSurface");
        const auto check = [&](std::string_view name, bool expected) {
            UserlandHleCall call(registry, cpu, *memory, output, 1, name);
            unsigned runs = 0;
            gate(call, [&](UserlandHleCall&) { ++runs; });
            assert(runs == 1 && call.resume_register_calls_ == expected);
        };
        check(wrap, false);
        dispatch.contexts_[handle].host_context = 1;
        assert(hle.renderer_lifetime_->activate());
        check(wrap, true);
        // Exercise the prefix registration through dispatch, including its
        // normal failure return for a zero-sized image and the caller's LR.
        const auto* bridge = registry.select_registration("/IOSurface.framework/IOSurface", wrap);
        assert(bridge);
        const auto saved = cpu.registers();
        const auto flags = cpu.cpsr();
        constexpr auto entry = site + 4;
        registry.installed_calls_[entry] = { bridge->id, wrap, false, {}, 0 };
        cpu.registers()[0] = 0;
        cpu.registers()[13] = base;
        cpu.registers()[14] = site;
        cpu.registers()[15] = entry + 4;
        execution::RegisterCallBatch* offered = nullptr;
        assert(registry.dispatch(cpu, 1, userland_hle_svc_namespace | bridge->id, &offered));
        assert(cpu.registers()[0] == 0 && cpu.registers()[15] == site);
        assert(offered == &registry.register_calls_ && offered->required_r0 == handle);
        assert(offered->entries.front().address == site);
        // Context, index and two components occupy r0-r3. The final
        // component must survive the captured stack word.
        const auto* attrib = registry.select_registration(image, "_glVertexAttrib3f");
        assert(attrib);
        registry.installed_calls_[site + 8] = { attrib->id, "_glVertexAttrib3f", false, {}, 1 };
        assert(registry.register_calls(*attrib, site + 8, handle));
        assert(offered->stack_words[0] == 1);
        offered->calls[0] = { 0, { handle, 2, 0, 0, std::bit_cast<unsigned>(3.25F) } };
        registry.replay_register_calls(cpu, 1, 1);
        assert(first.current_generic_attributes[2][2] == 3.25F);
        registry.installed_calls_.erase(site + 8);
        registry.installed_calls_.erase(entry);
        cpu.registers() = saved;
        cpu.set_cpsr(flags);
        check("_IOSurfaceClientLookup", false);
        guest.mapping = memory->observe_mapping(base, AddressSpace::page_size);
        check(wrap, false);
        guest.mapping = {};
        registry.register_calls_image_.clear();
        check(wrap, false);
        registry.installed_calls_.erase(site);
        dispatch.reset();
    }
    // The host stub records attempts without installing Android ARM code.
    constexpr auto setter = "+[EAGLContext setCurrentContext:]";
    const auto method = std::ranges::find(registry.registrations_, setter,
        &UserlandHleRegistry::Registration::symbol);
    assert(method != registry.registrations_.end());
    {
        UserlandHleRegistry peer(*memory, output);
        peer.register_function(std::string { method->image_suffix }, setter,
            [](UserlandHleCall&) {});
        const auto& copy = peer.registrations_.front();
        assert(copy.symbol.data() == method->symbol.data());
        assert(copy.image_suffix.data() == method->image_suffix.data());
        assert(&copy.handler != &method->handler);
    }
    hle.eagl_contexts_[{ 1, 100 }] = 1;
    const auto bind = [&] {
        cpu.registers()[2] = 100;
        UserlandHleCall call(registry, cpu, *memory, output, 1, setter);
        registry.invoke(call, *method);
        assert(cpu.registers()[0] == 1 && hle.threads_[0].context == 1);
    };
    first.client_api = 3;
    bind();
    assert(!guest.attempted);
    first.client_api = 2;
    for (const auto name : { "_gliCreateContext", "_gliCreateContextWithShared",
             "_EAGLGetCurrentMacroContextPrivate" }) {
        UserlandHleRegistry::SymbolBatch batch { registry, {} };
        batch.data(name, 4);
        batch.commit();
        bind();
        assert(!guest.attempted);
        registry.reset_mappings();
    }
    bind();
    assert(guest.attempted);
    const auto skip = log.str().find("GLES guest skipped pid=1 reason=client_api\n");
    assert(skip != std::string::npos);
    assert(log.str().find("GLES guest skipped", skip + 1) == std::string::npos);
    hle.eagl_contexts_.clear();
    first.client_api = 1;
    guest.data = base;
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
                            bool expect_batching = false) {
        auto* entry = registry.select_registration("/OpenGLES.framework/OpenGLES", symbol);
        assert(entry);
        std::copy(args.begin(), args.end(), cpu.registers().begin());
        UserlandHleCall call(registry, cpu, *memory, output, 1, symbol);
        registry.invoke(call, *entry);
        assert(!call.has_pending_completion());
        assert(call.allow_register_calls_ == expect_batching);
        assert(guest.host_read_offset == cursor);
        assert(hle.threads_[0].gl_error == gl::no_error);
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
    assert(memory->read32(base + 8) == 1);
    const auto program = hle.programs_.create_program();
    auto& linked = *hle.programs_.program(program);
    linked.linked = true;
    for (int i = 0; i < 5; ++i)
        linked.uniforms[i] = {};
    constexpr auto one = std::bit_cast<unsigned>(1.0F);
    constexpr auto two = std::bit_cast<unsigned>(2.0F);
    queue("_glUseProgram", { program });
    queue("_glDepthFunc", { 0x0204 });
    queue("_glEnableVertexAttribArray", { 2 });
    queue("_glVertexAttribPointer", { 2, 3, gl::float_type, 1, 16, 0x1234 });
    queue("_glVertexAttrib4f", { 3, one, two, 0, one });
    queue("_glBlendFuncSeparate", { gl::one, gl::zero, gl::zero, gl::one });
    queue("_glBlendEquationSeparate", { 0x800a, 0x800b });
    queue("_glUniform1i", { 0, 17 });
    queue("_glUniform1f", { 1, two });
    queue("_glUniform4f", { 2, one, 0, two, one });
    queue("_glUniform4fv", { 3, 1, two, one, 0, two });
    queue("_glUniformMatrix4fv", { 4, 1, 0, one, 0, 0, 0, 0, one, 0, 0,
        0, 0, one, 0, two, 0, 0, one });
    assert(invoke("_glGetError", {}) == gl::no_error);
    assert(memory->read32(base + 20) == 1);
    assert(second.current_program == program && second.depth_function == 0x0204);
    const auto& array = second.vertex_arrays().generic_arrays[2];
    assert(array.enabled && array.normalized && array.stride == 16 && array.pointer == 0x1234);
    assert(second.current_generic_attributes[3][1] == 2.0F);
    assert(second.blend_alpha && (*second.blend_alpha)[1] == gl::one);
    assert(second.blend_equation_rgb == 0x800a && second.blend_equation_alpha == 0x800b);
    assert(linked.uniforms[0].integer == 17 && linked.uniforms[1].values.at(0) == 2.0F);
    assert((linked.uniforms[2].values == std::vector<float> { 1, 0, 2, 1 }));
    assert((linked.uniforms[3].values == std::vector<float> { 2, 1, 0, 2 }));
    assert(linked.uniforms[4].value_count == 16 && linked.uniforms[4].values[12] == 2);
    queue("_glDisableVertexAttribArray", { 2 });
    queue("_glDepthFunc", { 0 });
    assert(invoke("_glGetError", {}) == gl::invalid_enum);
    assert(!array.enabled && second.depth_function == 0x0204);
    assert(memory->copy_in(base + 3072, std::as_bytes(std::span(position))));
    const auto snapshot = linked.uniforms;
    assert(snapshot.begin() == linked.uniforms.begin());
    invoke("_glUniform2fv", { 3, 2, base + 3072 });
    assert((snapshot.find(3)->second.values == std::vector<float> { 2, 1, 0, 2 }));
    assert((linked.uniforms[3].values == std::vector<float> { 1, 0, 0, 1 }));
    for (const auto count : { 1U, 2U }) {
        auto* rule = registry.select_registration("/OpenGLES.framework/OpenGLES", "_glUniformMatrix4fv");
        cpu.registers()[0] = 4;
        cpu.registers()[1] = count;
        cpu.registers()[2] = count == 1;
        UserlandHleCall call(registry, cpu, *memory, output, 1, rule->symbol);
        registry.invoke(call, *rule);
        assert(invoke("_glGetError", {}) == gl::invalid_value);
    }
    invoke("_glUseProgram", { 0 });
    assert(memory->read32(base + 20) == 0);
    invoke("_glUseProgram", { program });
    assert(memory->read32(base + 20) == 1);
    invoke("_glLinkProgram", { program }); // No shaders, link fails.
    assert(!linked.linked && memory->read32(base + 20) == 0);
    linked.linked = true;
    invoke("_glUseProgram", { program });
    const auto shader = invoke("_glCreateShader", { gl::vertex_shader });
    invoke("_glAttachShader", { program, shader });
    assert(!linked.linked && memory->read32(base + 20) == 0);
    linked.linked = true;
    invoke("_glUseProgram", { program });
    assert(memory->read32(base + 20) == 1);
    invoke("_glDeleteProgram", { program });
    assert(!second.current_program && memory->read32(base + 20) == 0);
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
    if (argc == 2)
        check_public_entries(argv[1], registry, cpu, *memory, output);
    // Retire all GL owners and join the worker while the driver is still live.
    kernel.reset();
    shutdown_gles_renderer();
}
