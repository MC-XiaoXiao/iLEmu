// SPDX-License-Identifier: MPL-2.0

#if defined(ILEMU_TEST_EGL)
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "kernel/opengles_hle.hpp"
#include "egl_program_renderer.hpp"
#endif
#include "graphics/display.hpp"
#include "graphics/surface_store.hpp"
#include "fd_program_target.hpp"
#include "vulkan_gles_renderer.hpp"
#include "program_target_fence.hpp"
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <fcntl.h>
#include <iostream>
#include <utility>

using namespace ilemu;

// Inject one queue rejection without changing the renderer or Vulkan driver.
static bool reject_next_submit;
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __real_vkQueueSubmit(
    VkQueue, std::uint32_t, const VkSubmitInfo*, VkFence);
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(
    VkQueue queue, std::uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
    if (std::exchange(reject_next_submit, false))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    return __real_vkQueueSubmit(queue, count, submits, fence);
}

static void check_fences()
{
    int descriptors[2];
    assert(pipe(descriptors) == 0);
    {
        // A missing entry point leaves ownership with the caller.
        ProgramTargetFence unresolved { descriptors[0] };
        assert(unresolved.get() == descriptors[0]);
    }
    assert(fcntl(descriptors[0], F_GETFD) == -1);
    for (bool success : { false, true }) {
        // EGL can consume the descriptor and recycle its number even
        // before a failed import returns to the caller.
        const auto create_sync = [success](int fd) {
            assert(close(fd) == 0);
            const int other = open("/dev/null", O_RDONLY);
            assert(other >= 0);
            if (other != fd) {
                assert(dup2(other, fd) == fd);
                assert(close(other) == 0);
            }
            return success;
        };
        {
            ProgramTargetFence imported { descriptors[1] };
            assert(create_sync(imported.take()) == success);
        }
        assert(fcntl(descriptors[1], F_GETFD) >= 0);
    }
    std::vector<std::shared_ptr<int>> pins { std::make_shared<int>(1) };
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const auto image = std::make_shared<int>(2);
        const auto fd = open("/dev/null", O_RDONLY);
        assert(fd >= 0);
        try {
            ProgramTargetFence incoming { fd };
            incoming.import_and_pin(pins, image, [](int) {
                throw std::runtime_error { "rejected fence import" };
            });
            assert(false);
        } catch (const std::runtime_error&) { }
        assert(fcntl(fd, F_GETFD) == -1 && image.use_count() == 1);
        assert(pins.size() == 1 && *pins.front() == 1);
    }
    ProgramTargetFence ready { -1 };
    ready.publish(-1, [](int) { return -1; });
    assert(ready.take() == -1);
    try {
        ready.publish(descriptors[1], [](int input) -> int {
            assert(close(input) == 0);
            throw std::runtime_error { "return fence and wait failed" };
        });
        assert(false);
    } catch (const std::runtime_error&) { }
    for (int attempt = 0; attempt < 2; ++attempt) {
        try {
            static_cast<void>(ready.take());
            assert(false);
        } catch (const std::runtime_error&) { }
    }
    assert(pipe(descriptors) == 0);
    try {
        ready.publish(descriptors[0], [](int) { assert(false); return -1; });
        assert(false);
    } catch (const std::runtime_error&) { }
    assert(fcntl(descriptors[0], F_GETFD) == -1);
    assert(close(descriptors[1]) == 0);
}

#if defined(ILEMU_TEST_EGL)
// Use the real guest-call gate, render FIFO, surfaceless GLES compiler and
// Vulkan renderer. Only the guest address space and GL object names are synthetic.
static void check_egl_cache()
{
    auto egl = create_egl_program_renderer(nullptr);
    assert(egl);
    assert(egl->link(1, "void main(){gl_Position=vec4(0.,0.,0.,1.);gl_PointSize=1.;}",
        "precision mediump float;uniform sampler2D s;void main(){gl_FragColor=texture2D(s,vec2(0.5));}",
        {}).linked);
    GlesResourceStore resources;
    GlesRasterState state;
    state.resources = &resources;
    state.viewport_width = state.viewport_height = 1;
    GlesProgramDraw draw;
    draw.program = draw.vertex_count = 1;
    draw.init = AttachmentInitMode::Clear;
    draw.samplers.set(0);
    draw.frozen_uniforms = std::make_shared<GlesProgramState::Program::Uniforms>();
    constexpr HostSurfaceKey key { 7, 9 };
    const auto render = [&](unsigned name, unsigned width, unsigned color) {
        resources.ensure_texture(name);
        auto& object = *resources.texture(name);
        object.parameters[gles_abi::texture_min_filter] = gles_abi::nearest;
        object.levels[0] = { width, 1, gles_abi::rgba, std::vector<unsigned>(width, color), {}, 7 };
        draw.textures[0] = name;
        return egl->draw({ 1, 1, 0, {} }, key, draw, gles_abi::points, state);
    };
    assert(!egl->draw({}, key, draw, gles_abi::points, state));
    // A driver-rejected upload must retry even with an unchanged revision.
    assert(!render(1, 1U << 20, 0xff123456U));
    assert(render(1, 1, 0xff123456U));
    DisplayFrame output;
    assert(egl->readback(output, key) && output.pixels.front() == 0xff123456U);
    for (unsigned name = 2; name <= 258; ++name)
        assert(render(name, 1, 0xffabcdefU));
    // Reuse the oldest name and revision. Only eviction forces a fresh upload.
    assert(render(1, 1, 0xff456789U));
    assert(egl->readback(output, key) && output.pixels.front() == 0xff456789U);
    egl->discard_target(key);
    assert(!egl->readback(output, key));
    draw.init = AttachmentInitMode::Continue;
    assert(!render(1, 1, 0xff456789U));
    draw.init = AttachmentInitMode::Clear;
    assert(render(1, 1, 0xff456789U));
}

// Exercise 1024 different window depths, including values that cannot
// round-trip through D24 comparisons made with float clip coordinates.
static void check_depth_precision()
{
    namespace gl = gles_abi;
    auto egl = create_egl_program_renderer(nullptr);
    assert(egl && egl->link(1,
        "attribute vec2 p; void main(){gl_Position=vec4(p,(p.x+32.*p.y)/33.,1.);}",
        "void main(){gl_FragColor=vec4(1.);}", { { "p", 0 } }).linked);
    constexpr std::array quad { -1.F, -1.F, 1.F, -1.F, -1.F, 1.F, 1.F, 1.F };
    GlesProgramDraw draw;
    draw.program = 1;
    draw.vertex_count = 4;
    draw.init = AttachmentInitMode::Clear;
    draw.depth_test = true;
    draw.frozen_uniforms = std::make_shared<GlesProgramState::Program::Uniforms>();
    auto& position = draw.attributes.emplace_back();
    position.location = 0;
    position.type = gl::float_type;
    position.size = 2;
    position.buffer = std::as_bytes(std::span { quad });
    GlesRasterState state;
    state.viewport_width = state.viewport_height = 32;
    constexpr HostSurfaceKey key { 8, 1 };
    const auto render = [&](const auto& plane) {
        state.depth.attachment = plane;
        assert(egl->draw({ 32, 32, 0, {} }, key, draw, gl::triangle_strip, state));
    };
    std::array<std::shared_ptr<GlesDepthStorage>, gles_target_count + 1> planes;
    for (auto& plane : planes) {
        plane = std::make_shared<GlesDepthStorage>();
        render(plane);
    }
    assert(planes.front()->snapshot); // LRU spill.
    assert(planes.back()->synchronize()); // Fork barrier.
    draw.depth_write = false;
    draw.depth_function = 0x0202U; // GL_EQUAL
    for (const auto& plane : { planes.front(), std::make_shared<GlesDepthStorage>(*planes.back()) }) {
        for (bool stencil : { false, true, false }) {
            draw.stencil_attachment = stencil;
            draw.stencil_identity = stencil ? std::make_shared<int>(1) : nullptr;
            render(plane);
            DisplayFrame output;
            assert(egl->readback(output, key) && output.pixels.size() == 1024);
            assert(std::ranges::all_of(output.pixels, [](auto pixel) { return pixel == 0xffffffffU; }));
        }
    }
}

static void check_program_passes(const std::shared_ptr<GlesRenderer>& renderer)
{
    namespace gl = gles_abi;
    auto memory = std::make_unique<AddressSpace>();
    Output output(std::cout);
    Dynarmic::ExclusiveMonitor monitor { 1 };
    Cpu cpu(0, *memory, monitor);
    UserlandHleRegistry registry(*memory, output);
    OpenGlesHle hle(registry, std::make_shared<DisplayState>(DisplayGeometry { 4, 4 }));
    hle.renderer_ = renderer;
    hle.renderer_lifetime_ = std::make_shared<GlesRendererOwner>(renderer, hle.renderer_owner_);
    hle.command_encoder_ = renderer->create_command_encoder();
    hle.enable_jit_draws();
    auto& context = hle.contexts_[1];
    context.client_api = 2;
    hle.threads_[0].context = 1;
    constexpr std::uint32_t stack = 0x10000000, positions = stack + 128,
        indices = stack + 256, values = stack + 512, pixels = stack + 1024;
    assert(memory->map_anonymous(stack, AddressSpace::page_size,
        MemoryPermission::Read | MemoryPermission::Write,
        AddressSpace::AnonymousMappingMode::Anywhere));
    const auto drain = [](UserlandHleCall& call) {
        const bool parked = call.has_pending_completion();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (call.has_pending_completion()) {
            while (!call.pending_ready_()) {
                assert(std::chrono::steady_clock::now() < deadline);
                wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(2));
            }
            call.pending_ready_ = {};
            auto resume = std::exchange(call.pending_completion_, {});
            resume(call);
        }
        return parked;
    };
    const auto dispatch_to = [&](UserlandHleRegistry& calls, Cpu& core, AddressSpace& space,
                              std::string_view symbol,
                              std::initializer_list<std::uint32_t> arguments) {
        const auto entry = std::ranges::find(calls.registrations_, symbol,
            &UserlandHleRegistry::Registration::symbol);
        assert(entry != calls.registrations_.end());
        core.registers()[13] = stack;
        const auto args = std::span { arguments };
        const auto n = std::min<std::size_t>(4, args.size());
        std::copy_n(args.begin(), n, core.registers().begin());
        if (args.size() > n)
            assert(space.copy_in(stack, std::as_bytes(args.subspan(n))));
        UserlandHleCall call(calls, core, space, output, 1, symbol);
        calls.invoke(call, *entry);
        return drain(call);
    };
    const auto dispatch = [&](std::string_view symbol,
                              std::initializer_list<std::uint32_t> arguments) {
        return dispatch_to(registry, cpu, *memory, symbol, arguments);
    };
    const auto invoke = [&](std::string_view symbol,
                            std::initializer_list<std::uint32_t> arguments = {},
                            std::uint32_t error = gl::no_error) {
        const bool parked = dispatch(symbol, arguments);
        // An earlier draw may still own the first-error slot. Observe
        // expected errors at the guest's ordered query boundary.
        if (error != gl::no_error)
            dispatch("_glGetError", {});
        const auto actual = error == gl::no_error ? context.gl_error : cpu.registers()[0];
        if (actual != error)
            std::cerr << symbol << " returned GL error " << actual << '\n';
        assert(actual == error);
        return parked;
    };
    const auto program = [&](const char* fragment) {
        const auto name = hle.programs_.create_program();
        for (const auto type : { gl::vertex_shader, gl::fragment_shader }) {
            const auto shader = hle.programs_.create_shader(type);
            auto& state = *hle.programs_.shader(shader);
            state.source = type == gl::vertex_shader
                ? "attribute vec2 pos; varying vec2 uv; void main() {"
                  "uv=pos*0.5+0.5; gl_Position=vec4(pos,0.,1.); }"
                : fragment;
            state.compiled = true;
            assert(hle.programs_.attach_shader(name, shader));
        }
        assert(hle.programs_.bind_attribute(name, 0, "pos"));
        invoke("_glLinkProgram", { name });
        assert(hle.programs_.program(name)->native_execution);
        return name;
    };
    const auto solid = program(
        "precision mediump float; uniform vec4 tint; void main() { gl_FragColor=tint; }");
    const auto rotate = program(
        "precision mediump float; uniform sampler2D tex; varying vec2 uv;"
        "void main() { gl_FragColor=texture2D(tex,uv).gbra; }");
    const auto transform = program(
        "precision mediump float; uniform mat4 matrix; uniform ivec4 bias;"
        "void main() { gl_FragColor=matrix*vec4(bias); }");
    const auto tint = static_cast<std::uint32_t>(hle.programs_.uniform_location(solid, "tint"));
    const auto bind = [&](unsigned name) { invoke("_glBindFramebuffer", { gl::framebuffer, name }); };
    const auto texture = [&](unsigned name) { invoke("_glBindTexture", { gl::texture_2d, name }); };
    const auto allocate = [&](unsigned name, unsigned size = 4) {
        texture(name);
        invoke("_glTexImage2D", { gl::texture_2d, 0, gl::rgba, size, size, 0,
            gl::rgba, gl::unsigned_byte, 0 });
        invoke("_glTexParameteri", { gl::texture_2d, gl::texture_min_filter, gl::nearest });
        invoke("_glTexParameteri", { gl::texture_2d, gl::texture_mag_filter, gl::nearest });
        bind(name);
        invoke("_glFramebufferTexture2D", { gl::framebuffer, gl::color_attachment0,
            gl::texture_2d, name, 0 });
    };
    const auto color = [&](std::array<float, 4> rgba) {
        assert(memory->copy_in(values, std::as_bytes(std::span { rgba })));
        invoke("_glUniform4fv", { tint, 1, values });
    };
    const auto clear = [&](std::uint32_t argb) {
        context.clear_argb = argb;
        assert(!invoke("_glClear", { gl::color_buffer_bit }));
    };
    const auto read = [&](unsigned x, unsigned y) {
        invoke("_glReadPixels", { x, y, 1, 1, gl::bgra_apple, gl::unsigned_byte, pixels });
        return memory->read32(pixels).value();
    };
    const std::array vertices { -1.F, -1.F, 1.F, -1.F, 1.F, 1.F, -1.F, 1.F };
    const std::array<std::uint16_t, 6> elements { 0, 1, 2, 2, 3, 0 };
    assert(memory->copy_in(positions, std::as_bytes(std::span { vertices })));
    assert(memory->copy_in(indices, std::as_bytes(std::span { elements })));
    invoke("_glVertexAttribPointer", { 0, 2, gl::float_type, 0, 0, positions });
    invoke("_glEnableVertexAttribArray", { 0 });
    invoke("_glViewport", { 0, 0, 4, 4 });
    const auto draw = [&](std::uint32_t offset) {
        return invoke("_glDrawElements", { gl::triangles, 6, gl::unsigned_short, offset });
    };
    constexpr auto red = 0xffff0000U, green = 0xff00ff00U, blue = 0xff0000ffU;
    auto& perf = performance_counters();
    perf.reset(true);
    const auto events = [&](PerfGlesSync kind) {
        return perf.snapshot().gles_sync[static_cast<std::size_t>(kind)];
    };
    for (unsigned name = 1; name <= 3; ++name)
        allocate(name);
    bind(1);
    invoke("_glUseProgram", { transform });
    const auto matrix = static_cast<std::uint32_t>(hle.programs_.uniform_location(transform, "matrix"));
    const auto bias = static_cast<std::uint32_t>(hle.programs_.uniform_location(transform, "bias"));
    std::array<float, 16> identity {};
    identity[0] = identity[5] = identity[10] = identity[15] = 1;
    assert(memory->copy_in(values, std::as_bytes(std::span { identity })));
    invoke("_glUniformMatrix4fv", { matrix, 1, 0, values });
    invoke("_glUniformMatrix4fv", { matrix, 0, 0, 0 });
    invoke("_glUniformMatrix4fv", { matrix, 2, 0, values }, gl::invalid_operation);
    invoke("_glUniformMatrix4fv", { matrix, 1, 0, stack + AddressSpace::page_size - 4 },
        gl::invalid_operation);
    invoke("_glUniformMatrix4fv", { matrix, 1, 1, values }, gl::invalid_value);
    const std::array<std::int32_t, 4> ints { 0, 1, 0, 1 };
    assert(memory->copy_in(values, std::as_bytes(std::span { ints })));
    invoke("_glUniform4iv", { bias, 1, values });
    invoke("_glUniform4iv", { bias, 0, 0 });
    clear(red);
    draw(indices);
    assert(read(1, 2) == green);
    perf.reset(true);
    invoke("_glUseProgram", { solid });
    color({ 1, 0, 0, 1 });
    invoke("_glUniform4fv", { tint, 0, 0 });
    invoke("_glUniform4fv", { tint, 1, stack + AddressSpace::page_size - 4 },
        gl::invalid_operation);
    clear(blue);
    invoke("_glEnable", { gl::scissor_test });
    invoke("_glScissor", { 0, 0, 4, 2 });
    assert(!draw(indices));
    invoke("_glDisable", { gl::scissor_test });
    invoke("_glUseProgram", { rotate });
    for (unsigned name = 2; name <= 3; ++name) {
        bind(name);
        texture(name - 1);
        clear(0);
        assert(!draw(indices));
    }
    invoke("_glGetError");
    assert(!cpu.registers()[0]);
    assert(hle.pending_targets_.size() == 3);
    assert(events(PerfGlesSync::DeferredClear) == 3);
    assert(events(PerfGlesSync::ClearElidedExport) == 3);
    assert(events(PerfGlesSync::ResidentSample) == 2);
    assert(!events(PerfGlesSync::TargetExport) && !events(PerfGlesSync::TargetImport));
    assert(!perf.snapshot().readback_bytes);
    invoke("_glFlush");
    assert(hle.pending_targets_.size() == 3);
    assert(read(0, 0) == green && read(3, 3) == red);
    assert(hle.pending_targets_.size() == 2);
    bind(2);
    assert(read(0, 0) == blue && read(3, 3) == green);
    bind(1);
    assert(read(0, 0) == red && read(3, 3) == blue);

    // Full-cover scissor, partial native fill and masked CPU preservation.
    invoke("_glEnable", { gl::scissor_test });
    invoke("_glScissor", { ~0U, ~0U, 5, 5 });
    clear(0xff112233U);
    invoke("_glScissor", { 1, 1, 2, 2 });
    context.clear_argb = red;
    invoke("_glClear", { gl::color_buffer_bit });
    assert(read(0, 0) == 0xff112233U && read(1, 1) == red);
    invoke("_glColorMask", { 0, 1, 0, 0 });
    context.clear_argb = green;
    invoke("_glClear", { gl::color_buffer_bit });
    assert(read(0, 0) == 0xff112233U && read(1, 1) == 0xffffff00U);
    invoke("_glDisable", { gl::scissor_test });
    invoke("_glColorMask", { 1, 1, 1, 1 });
    clear(0x7f123456U);
    assert(read(3, 2) == 0x7f123456U);

    // The fixed-function frame encoder consumes the deferred fill first.
    invoke("_glUseProgram", { 0 });
    invoke("_glVertexPointer", { 2, gl::float_type, 0, positions });
    invoke("_glEnableClientState", { gl::vertex_array });
    invoke("_glColor4f", { 0, std::bit_cast<std::uint32_t>(1.F), 0,
        std::bit_cast<std::uint32_t>(1.F) });
    invoke("_glViewport", { 0, 0, 2, 4 });
    clear(blue);
    draw(indices);
    assert(read(0, 0) == green && read(3, 0) == blue);
    invoke("_glViewport", { 0, 0, 4, 4 });
    texture(2);
    clear(red);
    invoke("_glCopyTexImage2D", { gl::texture_2d, 0, gl::rgba, 0, 0, 4, 4, 0 });
    clear(blue);
    invoke("_glCopyTexSubImage2D", { gl::texture_2d, 0, 1, 1, 0, 0, 2, 2 });
    bind(2);
    assert(read(0, 0) == red && read(1, 1) == blue);
    bind(1);
    clear(red);
    invoke("_glUseProgram", { rotate });
    texture(1);
    bind(2);
    clear(0);
    const auto before_sample = events(PerfGlesSync::ResidentSample);
    const auto before_readback = perf.snapshot().readback_bytes;
    assert(!draw(indices));
    invoke("_glGetError");
    assert(!cpu.registers()[0]);
    assert(events(PerfGlesSync::ResidentSample) == before_sample + 1);
    assert(perf.snapshot().readback_bytes == before_readback);
    assert(read(2, 3) == blue);
    // Change sampler unit and switch back to a dirty FBO without a reload.
    const auto tex = static_cast<std::uint32_t>(hle.programs_.uniform_location(rotate, "tex"));
    invoke("_glActiveTexture", { gl::texture0 + 1 });
    texture(1);
    invoke("_glUniform1i", { tex, 1 });
    invoke("_glActiveTexture", { gl::texture0 });
    texture(2);
    bind(3);
    clear(red);
    assert(!draw(indices));
    bind(1);
    clear(green);
    bind(3);
    assert(!draw(indices));
    assert(read(0, 0) == red);
    invoke("_glUniform1i", { tex, 0 });
    texture(1);
    bind(1);
    invoke("_glUseProgram", { solid });
    // A color-only FBO passes fragments even with GL_NEVER.
    color({ 1, 0, 0, 1 });
    invoke("_glEnable", { 0x0b71U });
    invoke("_glDepthFunc", { 0x0200U });
    clear(blue);
    draw(indices);
    assert(read(1, 1) == red);
    invoke("_glDepthFunc", { 0x0201U });
    invoke("_glDisable", { 0x0b71U });
    invoke("_glGenRenderbuffers", { 1, values });
    const auto depth_name = memory->read32(values).value();
    invoke("_glBindRenderbuffer", { gl::renderbuffer, depth_name });
    invoke("_glRenderbufferStorage", { gl::renderbuffer, gl::depth_component16, 4, 4 });
    const auto attach_depth = [&](unsigned name) {
        invoke("_glFramebufferRenderbuffer", { gl::framebuffer, gl::depth_attachment,
            gl::renderbuffer, name });
    };
    attach_depth(depth_name);
    // Freeze depth at glClear, even if the clear value changes before draw.
    invoke("_glClearDepthf", { 0 });
    context.clear_argb = blue;
    assert(!invoke("_glClear", { gl::color_buffer_bit | gl::depth_buffer_bit }));
    assert(read(0, 0) == blue); // Materialize color before changing the clear value.
    invoke("_glClearDepthf", { std::bit_cast<std::uint32_t>(1.F) });
    invoke("_glEnable", { 0x0b71U }); // GL_DEPTH_TEST
    draw(indices);
    invoke("_glDisable", { 0x0b71U });
    assert(read(1, 1) == blue);
    // Supersede a dirty color while the depth mask preserves the zero
    // clear. Neither a deferred publication nor poison may restore old red.
    clear(blue);
    draw(indices);
    auto& poisoned = hle.resources_.texture(hle.texture_names_.at(1))->levels.at(0);
    poisoned.publication_failed = true;
    invoke("_glDepthMask", { 0 });
    const auto deferred = events(PerfGlesSync::DeferredClear);
    context.clear_argb = green;
    invoke("_glClear", { gl::color_buffer_bit | gl::depth_buffer_bit });
    assert(!poisoned.publication_failed && read(1, 1) == green);
    invoke("_glDepthMask", { 1 });
    invoke("_glEnable", { 0x0b71U });
    draw(indices);
    assert(read(1, 1) == green);
    invoke("_glDisable", { 0x0b71U });
    invoke("_glStencilMask", { 0x7f });
    invoke("_glClear", { gl::color_buffer_bit | gl::stencil_buffer_bit });
    invoke("_glStencilMask", { 0xff });
    assert(events(PerfGlesSync::DeferredClear) == deferred);
    // Distinct D16 and S8 storage must form a complete host framebuffer.
    // Changing the partner must retain depth writes in both directions.
    const auto new_plane = [&](unsigned format, unsigned size) {
        invoke("_glGenRenderbuffers", { 1, values });
        const auto name = memory->read32(values).value();
        invoke("_glBindRenderbuffer", { gl::renderbuffer, name });
        invoke("_glRenderbufferStorage", { gl::renderbuffer, format, size, size });
        return name;
    };
    const auto attach_stencil = [&](unsigned name) {
        invoke("_glFramebufferRenderbuffer", { gl::framebuffer, gl::stencil_attachment,
            gl::renderbuffer, name });
    };
    const auto stencil_name = new_plane(gl::stencil_index8, 4);
    constexpr auto quarter = std::bit_cast<unsigned>(0.25F);
    constexpr auto farther = std::bit_cast<unsigned>(0.75F);
    invoke("_glDepthRangef", { quarter, quarter });
    invoke("_glEnable", { 0x0b71U });
    invoke("_glClear", { gl::depth_buffer_bit });
    clear(blue);
    draw(indices);
    assert(read(1, 1) == red);
    const auto check_equal_depth = [&] {
        invoke("_glDepthMask", { 0 });
        for (const auto function : { 0x0201U, 0x0202U, 0x0203U }) { // LESS, EQUAL, LEQUAL
            invoke("_glDepthFunc", { function });
            clear(green);
            draw(indices);
            assert(read(1, 1) == (function == 0x0201U ? green : red));
        }
        invoke("_glDepthFunc", { 0x0201U });
        invoke("_glDepthMask", { 1 });
    };
    check_equal_depth();
    attach_stencil(stencil_name);
    check_equal_depth();
    invoke("_glDepthRangef", { farther, farther });
    invoke("_glClear", { gl::stencil_buffer_bit });
    clear(green);
    draw(indices);
    assert(read(1, 1) == green);
    invoke("_glDepthRangef", { quarter, quarter });
    invoke("_glClear", { gl::depth_buffer_bit });
    draw(indices);
    assert(read(1, 1) == red);
    attach_stencil(0);
    check_equal_depth();
    invoke("_glDepthRangef", { farther, farther });
    clear(green);
    draw(indices);
    assert(read(1, 1) == green);
    attach_depth(0);
    attach_stencil(stencil_name);
    clear(green);
    draw(indices);
    assert(read(1, 1) == red);
    attach_stencil(0);

    // Keep all ten rasterized images live while cycling one color FBO.
    for (unsigned i = 0; i < 10; ++i) {
        attach_depth(new_plane(gl::depth_component16, 4));
        invoke("_glClear", { gl::depth_buffer_bit });
        clear(blue);
        draw(indices);
        assert(read(0, 0) == red);
    }
    attach_depth(depth_name);
    clear(green);
    draw(indices);
    assert(read(1, 1) == green);
    invoke("_glDisable", { 0x0b71U });

    invoke("_glDepthRangef", { 0, std::bit_cast<unsigned>(1.F) });
    // Freeze masked/scissored clears per attachment, independently of color.
    invoke("_glGenRenderbuffers", { 1, values });
    const auto packed_name = memory->read32(values).value();
    invoke("_glBindRenderbuffer", { gl::renderbuffer, packed_name });
    invoke("_glRenderbufferStorage", { gl::renderbuffer, gl::depth24_stencil8, 4, 4 });
    for (unsigned attachment : { gl::depth_attachment, gl::stencil_attachment })
        invoke("_glFramebufferRenderbuffer", { gl::framebuffer, attachment, gl::renderbuffer, packed_name });
    invoke("_glClearDepthf", { std::bit_cast<unsigned>(1.F) });
    invoke("_glClear", { gl::depth_buffer_bit });
    invoke("_glEnable", { gl::scissor_test });
    invoke("_glScissor", { 0, 0, 2, 4 });
    invoke("_glClearDepthf", { 0 });
    invoke("_glClearStencil", { 0x35 });
    invoke("_glStencilMask", { 0xf });
    invoke("_glClear", { gl::depth_buffer_bit | gl::stencil_buffer_bit });
    invoke("_glDisable", { gl::scissor_test });
    invoke("_glClearDepthf", { std::bit_cast<unsigned>(1.F) });
    invoke("_glClearStencil", { 0xff });
    invoke("_glStencilMask", { 0xff });
    const auto& packed = context.sharegroup->renderbuffers.at(packed_name);
    const auto stencil = packed.stencil_clears;
    assert(stencil && stencil->size() == 1 && stencil->front().value == 0x35 &&
        stencil->front().mask == 0xf && stencil->front().scissor.value()[2] == 2);
    invoke("_glEnable", { 0x0b71U });
    color({ 1, 0, 0, 1 });
    clear(blue);
    draw(indices);
    assert(read(0, 1) == blue && read(3, 1) == red);
    clear(green);
    draw(indices);
    assert(read(0, 1) == green && read(3, 1) == green);
    // Fork both programmable EGL and fixed-function Vulkan depth writers.
    for (const bool fixed : { false, true }) {
        invoke("_glUseProgram", { fixed ? 0U : solid });
        invoke("_glClear", { gl::depth_buffer_bit });
        invoke("_glDepthRangef", { quarter, quarter });
        clear(blue);
        draw(indices);
        assert(read(1, 1) == (fixed ? green : red));
        clear(blue);
        invoke("_glFinish");
        assert(hle.fork_preparation_required());
        UserlandHleCall fork_call(registry, cpu, *memory, output, 1, "fork");
        bool prepared = false;
        hle.prepare_fork(fork_call, [&](UserlandHleCall&, bool ok) { prepared = ok; });
        drain(fork_call);
        assert(prepared && packed.depth->identity->snapshot);
        auto child_memory = std::make_unique<AddressSpace>();
        assert(child_memory->map_anonymous(stack, AddressSpace::page_size,
            MemoryPermission::Read | MemoryPermission::Write,
            AddressSpace::AnonymousMappingMode::Anywhere));
        assert(child_memory->copy_in(positions, std::as_bytes(std::span { vertices })));
        assert(child_memory->copy_in(indices, std::as_bytes(std::span { elements })));
        Cpu child_cpu(0, *child_memory, monitor);
        UserlandHleRegistry child_registry(*child_memory, output);
        OpenGlesHle child(child_registry, hle.display_);
        child.renderer_ = renderer;
        child.command_encoder_ = renderer->create_command_encoder();
        child.enable_jit_draws();
        child.inherit_state(hle, 1, 2, 0, *child_memory);
        auto& child_context = child.contexts_.at(1);
        const auto& inherited = child_context.sharegroup->renderbuffers.at(packed_name);
        assert(inherited.depth->identity != packed.depth->identity &&
            inherited.stencil_identity != packed.stencil_identity);
        assert(inherited.depth->clears == packed.depth->clears &&
            inherited.stencil_clears == packed.stencil_clears);
        const auto in_child = [&](std::string_view symbol, std::initializer_list<unsigned> args) {
            dispatch_to(child_registry, child_cpu, *child_memory, symbol, args);
            assert(!child_context.gl_error);
        };
        in_child("_glDepthRangef", { farther, farther });
        in_child("_glDrawElements", { gl::triangles, 6, gl::unsigned_short, indices });
        in_child("_glReadPixels", { 1, 1, 1, 1, gl::bgra_apple, gl::unsigned_byte, pixels });
        assert(child_memory->read32(pixels).value() == blue);
        in_child("_glClear", { gl::depth_buffer_bit });
        in_child("_glDrawElements", { gl::triangles, 6, gl::unsigned_short, indices });
        in_child("_glReadPixels", { 1, 1, 1, 1, gl::bgra_apple, gl::unsigned_byte, pixels });
        assert(child_memory->read32(pixels).value() == (fixed ? green : red));
        child_context.depth_clear = 0.25F;
        child.record_depth_clear(*child_context.sharegroup->renderbuffers.at(packed_name).depth,
            child_context);
        assert(inherited.depth->clears->back().value == 0.25F &&
            packed.depth->clears->back().value == 1.F);
        // The parent's other renderer must see the same immutable depth.
        invoke("_glUseProgram", { fixed ? solid : 0U });
        invoke("_glDepthRangef", { farther, farther });
        draw(indices);
        assert(read(1, 1) == blue);
    }
    invoke("_glUseProgram", { solid });
    invoke("_glDepthRangef", { 0, std::bit_cast<unsigned>(1.F) });
    // Overflow the short clear list. Offscreen rectangles contribute
    // nothing. A value compacted out of the tail must still block a draw.
    invoke("_glClearDepthf", { std::bit_cast<unsigned>(1.F) });
    invoke("_glClear", { gl::depth_buffer_bit | gl::stencil_buffer_bit });
    invoke("_glEnable", { gl::scissor_test });
    invoke("_glScissor", { 9, 9, 2, 2 });
    invoke("_glClear", { gl::depth_buffer_bit | gl::stencil_buffer_bit });
    assert(packed.depth->clears->size() == 1 && packed.stencil_clears->size() == 1);
    invoke("_glScissor", { ~0U, ~0U, 2, 2 });
    invoke("_glClearDepthf", { 0 });
    invoke("_glClearStencil", { 0x59 });
    invoke("_glClear", { gl::depth_buffer_bit | gl::stencil_buffer_bit });
    assert(packed.stencil_clears->back().scissor.value()[2] == 1);
    for (unsigned i = 0; i < 384; ++i) {
        invoke("_glScissor", { 1U + i % 3, (i / 3) % 4, 1 + i / 12, 1 + i % 5 });
        invoke("_glClearStencil", { i });
        invoke("_glStencilMask", { 1U << (i % 8) });
        invoke("_glClear", { gl::depth_buffer_bit | gl::stencil_buffer_bit });
        assert(packed.depth->clears->size() <= 32 && packed.stencil_clears->size() <= 32);
    }
    unsigned compacted = 0;
    packed.stencil_clears->replay(0, [&](const auto& record) {
        const auto& box = record.scissor;
        if (!box || (!(*box)[0] && !(*box)[1]))
            compacted = (compacted & ~record.mask) | (record.value & record.mask);
    });
    assert(compacted == 0x59);
    invoke("_glStencilMask", { 255 });
    invoke("_glDisable", { gl::scissor_test });
    clear(blue);
    draw(indices);
    assert(read(0, 0) == blue && read(0, 3) == red && read(3, 3) == blue);
    const auto previous_depth = packed.depth->identity;
    invoke("_glRenderbufferStorage", { gl::renderbuffer, gl::depth24_stencil8, 4, 4 });
    assert(packed.depth->identity != previous_depth && !packed.stencil_clears);
    clear(blue);
    draw(indices);
    assert(read(1, 1) == red);
    invoke("_glDisable", { 0x0b71U });
    for (unsigned attachment : { gl::depth_attachment, gl::stencil_attachment })
        invoke("_glFramebufferRenderbuffer", { gl::framebuffer, attachment, gl::renderbuffer, 0 });
    // Reuse index/layout snapshots, mutate both VBOs and change draw state.
    invoke("_glUseProgram", { solid });
    invoke("_glBindBuffer", { gl::array_buffer, 7 });
    invoke("_glBufferData", { gl::array_buffer, sizeof(vertices), positions, gl::static_draw });
    invoke("_glVertexAttribPointer", { 0, 2, gl::float_type, 0, 8, 0 });
    invoke("_glBindBuffer", { gl::element_array_buffer, 8 });
    invoke("_glBufferData", { gl::element_array_buffer, sizeof(elements), indices, gl::static_draw });
    clear(blue);
    invoke("_glViewport", { 0, 0, 2, 4 });
    draw(0);
    invoke("_glViewport", { 2, 0, 2, 4 });
    color({ 0, 1, 0, 1 });
    invoke("_glColorMask", { 1, 1, 0, 1 });
    draw(0);
    invoke("_glColorMask", { 1, 1, 1, 1 });
    invoke("_glEnable", { gl::blend });
    invoke("_glBlendFunc", { gl::zero, gl::one });
    draw(0);
    invoke("_glDisable", { gl::blend });
    assert(read(0, 0) == red && read(3, 0) == 0xff00ffffU);
    invoke("_glViewport", { 0, 0, 4, 4 });
    const std::array<std::uint16_t, 6> empty {};
    assert(memory->copy_in(values, std::as_bytes(std::span { empty })));
    invoke("_glBufferSubData", { gl::element_array_buffer, 0, sizeof(empty), values });
    clear(red);
    draw(0);
    assert(read(1, 1) == red);
    invoke("_glBufferSubData", { gl::element_array_buffer, 0, sizeof(elements), indices });
    const std::array<float, 8> degenerate {};
    assert(memory->copy_in(values, std::as_bytes(std::span { degenerate })));
    invoke("_glBufferSubData", { gl::array_buffer, 0, sizeof(vertices), values });
    draw(0);
    assert(read(1, 1) == red);
    invoke("_glBufferSubData", { gl::array_buffer, 0, sizeof(vertices), positions });
    draw(0);
    // Feedback takes a frozen source and must never bind its own color.
    texture(1);
    invoke("_glUseProgram", { rotate });
    const auto samples = events(PerfGlesSync::ResidentSample);
    draw(0);
    assert(read(2, 2) == red && events(PerfGlesSync::ResidentSample) == samples);

    invoke("_glUseProgram", { solid });
    clear(red);
    draw(0);
    assert(memory->write32(values, 0xffff0000U)); // RGBA blue
    invoke("_glTexSubImage2D", { gl::texture_2d, 0, 0, 0, 1, 1, gl::rgba, gl::unsigned_byte, values });
    assert(read(0, 0) == blue && read(3, 3) == green);
    clear(red);
    const auto before_patch = perf.snapshot().readback_bytes;
    invoke("_glTexSubImage2D", { gl::texture_2d, 0, 1, 1, 1, 1, gl::rgba, gl::unsigned_byte, values });
    assert(perf.snapshot().readback_bytes == before_patch);
    assert(read(1, 1) == blue && read(3, 3) == red);
    clear(blue);
    draw(0);
    allocate(1, 2);
    assert(hle.pending_targets_.empty());
    clear(red);
    draw(0);
    assert(memory->write32(values, 1));
    invoke("_glDeleteTextures", { 1, values });
    assert(hle.pending_targets_.empty() && !hle.texture_names_.contains(1));

    // Two different color FBOs share the same rasterized depth. The first
    // 0.5 passes against 1, the second fails GL_LESS against 0.5.
    bind(3);
    attach_depth(depth_name);
    invoke("_glEnable", { 0x0b71U });
    invoke("_glClearDepthf", { std::bit_cast<unsigned>(1.F) });
    context.clear_argb = red;
    invoke("_glClear", { gl::color_buffer_bit | gl::depth_buffer_bit });
    draw(0);
    assert(read(1, 1) == green);
    bind(2);
    attach_depth(depth_name);
    clear(red);
    draw(0);
    assert(read(1, 1) == red);
    invoke("_glDisable", { 0x0b71U });
    // Churn the color pool. Replaying the original clear alone would
    // incorrectly allow another depth-0.5 draw on FBO 3 below.
    for (unsigned name = 10; name < 20; ++name) {
        allocate(name);
        context.clear_argb = blue;
        invoke("_glClear", { gl::color_buffer_bit });
        draw(0);
        assert(hle.pending_targets_.size() <= gles_target_count);
    }
    assert(events(PerfGlesSync::ResidentPublishEvict) >= 2);
    const auto dirty_count = hle.pending_targets_.size();
    assert(!invoke("_glDeleteTextures", { 0x1000001U, values }, gl::out_of_memory));
    assert(!invoke("_glDeleteTextures", { 2, 0xfffffffcU }, gl::invalid_value));
    invoke("_glGetError");
    assert(cpu.registers()[0] == gl::no_error);
    assert(hle.pending_targets_.size() == dirty_count);
    std::array<unsigned, 512> deletion {};
    deletion[507] = 16;
    deletion[508] = 17;
    deletion[509] = 18;
    deletion[510] = 19;
    deletion[511] = 16;
    assert(memory->copy_in(values, std::as_bytes(std::span { deletion })));
    invoke("_glDeleteTextures", { deletion.size(), values });
    assert(hle.pending_targets_.size() == dirty_count - 4);
    for (unsigned i = 16; i < 20; ++i)
        assert(!hle.texture_names_.contains(i));
    bind(10);
    assert(read(1, 1) == green);
    invoke("_glFinish");
    bind(3);
    clear(blue);
    invoke("_glEnable", { 0x0b71U });
    draw(0);
    invoke("_glDisable", { 0x0b71U });
    assert(read(1, 1) == blue);
    assert(hle.pending_targets_.empty());
    // Reflected types, array strides and bool normalization are validated
    // before a guest read. A later element update preserves its neighbors.
    const auto arrays = program(
        "precision mediump float; uniform mat4 m[2]; uniform vec4 v[2];"
        "uniform bool on; uniform ivec2 pair[2]; void main() {"
        "gl_FragColor = on ? m[0]*v[0]+m[1]*v[1] : vec4(pair[0],pair[1]); }");
    invoke("_glUseProgram", { arrays });
    const auto location = [&](const char* name) {
        const auto result = hle.programs_.uniform_location(arrays, name);
        assert(result >= 0);
        return static_cast<unsigned>(result);
    };
    const auto m = location("m[0]"), v = location("v"), on = location("on");
    assert(location("m[1]") == m + 1 && location("v[1]") == v + 1);
    assert(hle.programs_.uniform_location(arrays, "v[2]") == -1);
    assert(hle.programs_.uniform_location(arrays, "on[0]") == -1);
    std::array<float, 32> matrices {};
    std::copy(identity.begin(), identity.end(), matrices.begin());
    std::copy(identity.begin(), identity.end(), matrices.begin() + 16);
    assert(memory->copy_in(values, std::as_bytes(std::span { matrices })));
    invoke("_glUniformMatrix4fv", { m, 2, 0, values });
    constexpr auto end = stack + AddressSpace::page_size;
    assert(memory->copy_in(end - 64, std::as_bytes(std::span { identity })));
    invoke("_glUniformMatrix4fv", { m + 1, 0x7fffffffU, 0, end - 64 });
    invoke("_glUniformMatrix4fv", { m + 1, 2, 0, 0 }, gl::invalid_operation);
    invoke("_glUniform4fv", { m, 0x7fffffffU, 0 }, gl::invalid_operation);
    invoke("_glUniformMatrix4fv", { ~0U, 0, 1, 0 }, gl::invalid_value);
    invoke("_glUniformMatrix4fv", { m, ~0U, 0, 0 }, gl::invalid_value);
    invoke("_glUniform4fv", { m, 1, 0 }, gl::invalid_operation);
    invoke("_glUniform4iv", { v, 1, values }, gl::invalid_operation);
    invoke("_glUniform1f", { v, 0 }, gl::invalid_operation);
    invoke("_glUniform1iv", { on, 2, 0 }, gl::invalid_operation);
    const std::array vectors { 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F };
    assert(memory->copy_in(values, std::as_bytes(std::span { vectors })));
    invoke("_glUniform4fv", { v, 2, values });
    invoke("_glUniform4f", { v + 1, 0, std::bit_cast<unsigned>(1.F), 0, 0 });
    invoke("_glUniform1f", { on, std::bit_cast<unsigned>(-2.F) });
    assert(hle.programs_.uniform(arrays, "on")->integer == 1);
    const auto pair = location("pair");
    invoke("_glUniform2iv", { pair, 2, values });
    assert(memory->write32(end - 8, 3) && memory->write32(end - 4, 4));
    invoke("_glUniform2iv", { pair + 1, 2, end - 8 });
    assert(hle.programs_.uniform(arrays, "pair")->integers.at(3) == 4);
    invoke("_glUniform2i", { pair + 1, 3, 4 });
    assert(hle.programs_.uniform(arrays, "pair")->integers.at(2) == 3);
    bind(10);
    clear(blue);
    draw(0);
    assert(read(0, 0) == 0xffffff00U);

    // The guest exposes limited NPOT support even if desktop EGL has full support.
    allocate(41, 3);
    clear(red);
    invoke("_glUseProgram", { rotate });
    const auto sample_source = [&](std::uint32_t expected) {
        bind(10);
        clear(green);
        draw(0);
        assert(read(1, 1) == expected);
    };
    const auto resident_before = events(PerfGlesSync::ResidentSample);
    sample_source(0xff000000U);
    invoke("_glTexParameteri", { gl::texture_2d, gl::texture_wrap_s, gl::clamp_to_edge });
    invoke("_glTexParameteri", { gl::texture_2d, gl::texture_wrap_t, gl::clamp_to_edge });
    invoke("_glTexParameteri", { gl::texture_2d, gl::texture_min_filter, gl::nearest_mipmap_linear });
    sample_source(0xff000000U);
    assert(events(PerfGlesSync::ResidentSample) == resident_before);
    invoke("_glTexParameteri", { gl::texture_2d, gl::texture_min_filter, gl::nearest });
    sample_source(blue);
    assert(events(PerfGlesSync::ResidentSample) == resident_before + 1);
    allocate(42);
    clear(red);
    invoke("_glTexParameteri", { gl::texture_2d, gl::texture_min_filter, gl::nearest_mipmap_linear });
    sample_source(0xff000000U);
    invoke("_glFinish");

    // A non-EGL surface consumer sees a canonical writer on every shared draw.
    constexpr unsigned shared_id = 91;
    assert(hle.surface_store_->publish(*memory, { shared_id, stack + 2048, 64,
        4, 4, 16, surface_pixel_format_bgra, {}, {} }));
    allocate(43);
    const auto shared_name = hle.texture_names_.at(43);
    assert(!hle.resources_.import_surface_texture(*memory, shared_name,
        *hle.surface_store_, shared_id, true));
    const auto shared = hle.surface_store_->host_surface(shared_id);
    context.clear_argb = 0xff112233U;
    invoke("_glClear", { gl::color_buffer_bit });
    assert(hle.pending_targets_.empty() && shared->gpu_generation() > shared->cpu_generation());
    // An independent client changed one pixel after the full GPU clear.
    assert(memory->write32(stack + 2048 + 4, 0xff998877U));
    invoke("_glColorMask", { 0, 1, 0, 0 });
    invoke("_glEnable", { gl::scissor_test });
    invoke("_glScissor", { 1, 1, 2, 2 });
    context.clear_argb = green;
    invoke("_glClear", { gl::color_buffer_bit });
    invoke("_glDisable", { gl::scissor_test });
    invoke("_glColorMask", { 1, 1, 1, 1 });
    assert(read(0, 0) == 0xff112233U && read(1, 1) == 0xff11ff33U);
    assert(read(1, 0) == 0xff998877U);
    invoke("_glUseProgram", { solid });
    color({ 1, 0, 0, 1 });
    const auto previous_writer = shared->writer();
    draw(0);
    assert(hle.pending_targets_.empty() && shared->writer() != previous_writer &&
        shared->writer()->succeeded());
    DisplayFrame independent;
    assert(renderer->read_surface(*shared, independent));
    assert(independent.pixels == std::vector<std::uint32_t>(16, red));

    // Force EGL setup failure before a shared writer touches canonical
    // storage. Its predecessor must remain independently readable.
    {
        GlesProgramDraw invalid;
        invalid.state = hle.programs_.program(solid);
        invalid.program = ~0U;
        std::size_t bytes {};
        const auto before = shared->write_stamp();
        const auto packet = hle.program_renderer_->prepare_draw(
            { 4, 4, 0, {}, shared }, shared->key(), std::move(invalid), gl::triangles,
            {}, 1, bytes, AttachmentInitMode::Clear, true, *hle.surface_store_, renderer);
        const auto result = hle.program_renderer_->enqueue_draw(packet, shared,
            hle.surface_store_->acquire_transport_lease(shared_id), renderer);
        assert(result);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!result->ready()) {
            assert(std::chrono::steady_clock::now() < deadline);
            wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(2));
        }
        assert(!result->succeeded() && shared->write_stamp() == before);
        assert(hle.program_renderer_->collect_errors().at(1) == gl::invalid_operation);
        assert(renderer->read_surface(*shared, independent) && independent.pixels[0] == red);
        // An uncertain write, in contrast, stays quarantined until a full overwrite.
        const auto failed = enqueue_gles_surface_write(shared, [shared](DisplayFrame&) {
            shared->begin_mutation();
            return false;
        }, {}, {}, nullptr, false, true);
        while (!failed->ready()) {
            assert(std::chrono::steady_clock::now() < deadline);
            wait_gles_host_activity(gles_completion_generation(), std::chrono::milliseconds(2));
        }
        assert(!shared->work_succeeded());
        context.clear_argb = red;
        invoke("_glDepthMask", { 0 });
        invoke("_glClear", { gl::color_buffer_bit | gl::depth_buffer_bit });
        invoke("_glDepthMask", { 1 });
        assert(shared->work_succeeded() && read(0, 0) == red);
    }

    // Read surface 0 can name a different pixmap than the current draw surface.
    auto& pixmap = hle.surfaces_[71];
    pixmap.backing_identifier = shared_id;
    pixmap.resize(4, 4);
    hle.threads_[0].read_surface = 71;
    bind(0);
    assert(read(2, 2) == red);
    // Make vertical orientation observable for both a whole-image blit
    // and a clipped source copied into a subregion.
    bind(43);
    context.clear_argb = blue;
    invoke("_glEnable", { gl::scissor_test });
    invoke("_glScissor", { 0, 0, 4, 1 });
    invoke("_glClear", { gl::color_buffer_bit });
    invoke("_glDisable", { gl::scissor_test });
    bind(0);
    const auto lower = read(0, 0), upper = read(0, 3);
    assert(lower != upper);
    texture(42);
    invoke("_glCopyTexImage2D", { gl::texture_2d, 0, gl::rgba, 0, 0, 4, 4, 0 });
    bind(42);
    assert(read(3, 0) == lower && read(3, 3) == upper);
    bind(0);
    invoke("_glCopyTexSubImage2D", { gl::texture_2d, 0, 1, 3, 0, 0, 2, 1 });
    bind(42);
    assert(read(1, 3) == lower && read(3, 3) == upper);
    hle.threads_[0].read_surface = 0;
    bind(0);
    hle.display_->replace_pixels(std::vector<std::uint32_t>(16, 0x7f124568U), 1);
    for (const auto& [format, expected] : std::array {
             std::pair { gl::rgb, 0xff124568U }, std::pair { gl::alpha, 0x7f000000U },
             std::pair { gl::luminance, 0xff121212U }, std::pair { gl::luminance_alpha, 0x7f121212U },
             std::pair { gl::rgba, 0x7f124568U } }) {
        bind(0);
        invoke("_glCopyTexImage2D", { gl::texture_2d, 0, format, 0, 0, 4, 4, 0 });
        bind(42);
        assert(read(0, 0) == expected);
        bind(10);
        clear(0x7f124568U);
        const auto before_copy = perf.snapshot().readback_bytes;
        invoke("_glCopyTexImage2D", { gl::texture_2d, 0, format, 0, 0, 4, 4, 0 });
        assert(perf.snapshot().readback_bytes == before_copy);
        bind(42);
        assert(read(0, 0) == expected);
        if (format == gl::rgb) {
            // RGB sources cannot supply the alpha channel of an RGBA destination.
            texture(10);
            invoke("_glCopyTexSubImage2D", { gl::texture_2d, 0, 0, 0, 0, 0, 1, 1 },
                gl::invalid_operation);
            texture(42);
        }
    }
    // Sized RGB renderbuffers do not provide an alpha component.
    bind(70);
    invoke("_glGenRenderbuffers", { 1, values });
    const auto rgb_buffer = memory->read32(values).value();
    invoke("_glBindRenderbuffer", { gl::renderbuffer, rgb_buffer });
    for (auto sized : { 0x8d62U, 0x8051U }) {
        invoke("_glRenderbufferStorage", { gl::renderbuffer, sized, 4, 4 });
        invoke("_glFramebufferRenderbuffer", { gl::framebuffer, gl::color_attachment0,
            gl::renderbuffer, rgb_buffer });
        for (const auto format : { gl::rgba, gl::alpha, gl::luminance_alpha })
            invoke("_glCopyTexImage2D", { gl::texture_2d, 0, format, 0, 0, 1, 1, 0 },
                gl::invalid_operation);
        invoke("_glCopyTexSubImage2D", { gl::texture_2d, 0, 0, 0, 0, 0, 1, 1 },
            gl::invalid_operation);
    }
    bind(10);
    invoke("_glBindTexture", { gl::texture_cube_map, 81 });
    for (auto target : { gl::texture_2d, gl::cube_positive_x, gl::cube_negative_z })
        invoke("_glCopyTexImage2D", { target, 1, gl::rgb, 0, 0, 3, 3, 0 }, gl::invalid_value);
    invoke("_glCopyTexImage2D", { gl::texture_2d, 1, gl::rgb, 0, 0, 4, 4, 0 });
    invoke("_glCopyTexSubImage2D", { gl::texture_2d, 1, 0, 0, 0, 0, 3, 3 });
    const auto profile = context.guest_capabilities;
    context.guest_capabilities = OpenGlesGuestCapabilitySet::Sgx543;
    invoke("_glCopyTexImage2D", { gl::texture_2d, 11, gl::rgb, 0, 0, 1, 1, 0 });
    invoke("_glCopyTexImage2D", { gl::texture_2d, 11, gl::rgb, 0, 0, 2, 1, 0 }, gl::invalid_value);
    invoke("_glCopyTexImage2D", { gl::texture_2d, 12, gl::rgb, 0, 0, 1, 1, 0 }, gl::invalid_value);
    context.guest_capabilities = profile;
    invoke("_glCopyTexImage2D", { gl::texture_2d, 13, gl::rgb, 0, 0, 1, 1, 0 }, gl::invalid_value);
    invoke("_glCopyTexImage2D", { gl::texture_2d, 12, gl::rgb, 0, 0, 2, 2, 0 }, gl::invalid_value);
    invoke("_glCopyTexImage2D", { gl::texture_2d, 0, gl::rgba, 0, 0, 0, 1, 0 });
    assert(!hle.resources_.texture(hle.texture_names_.at(42))->levels.at(0).width);
    invoke("_glCopyTexSubImage2D", { gl::texture_2d, 0, 0, 0, 0, 0, 1, 1 }, gl::invalid_value);
    auto& msaa = context.sharegroup->renderbuffers[55];
    msaa.samples = 4;
    context.framebuffers[10].color_renderbuffer = 55;
    ++context.framebuffers[10].revision;
    invoke("_glCopyTexImage2D", { gl::texture_2d, 0, gl::rgba, 0, 0, 1, 1, 0 }, gl::invalid_operation);
    invoke("_glReadPixels", { 0, 0, 1, 1, gl::rgba, gl::unsigned_byte, pixels }, gl::invalid_operation);
    context.framebuffers[10].color_renderbuffer = 0;
    ++context.framebuffers[10].revision;

    // A drawable presentation is a consumer even without a shader draw.
    constexpr auto receiver = 17U;
    hle.eagl_contexts_[{ 1, receiver }] = 1;
    context.bound_renderbuffer = 72;
    auto& buffer = context.sharegroup->renderbuffers[72];
    buffer.width = buffer.height = 4;
    buffer.color_texture = context.framebuffers.at(10).color_texture;
    context.framebuffers.at(10).color_renderbuffer = 72;
    clear(red);
    invoke("-[EAGLContext presentRenderbuffer:]", { receiver, 0, gl::renderbuffer });
    assert(cpu.registers()[0] == 1 && hle.pending_targets_.empty());
    const auto display = hle.display_->snapshot();
    assert(display.pixels.size() == 16 && std::ranges::all_of(display.pixels,
        [](auto pixel) { return pixel == 0xffff0000U; }));
    // The byte ceiling can force eviction well before eight images.
    allocate(30, 1280);
    clear(blue);
    draw(0);
    const auto evictions = events(PerfGlesSync::ResidentPublishEvict);
    allocate(31, 1280);
    context.clear_argb = red;
    invoke("_glClear", { gl::color_buffer_bit });
    assert(events(PerfGlesSync::ResidentPublishEvict) > evictions);
    assert(hle.pending_targets_.size() == 1);
    bind(30);
    assert(read(100, 100) == blue);
    invoke("_glFinish");
    // Two live 1280-square depths plus an active color/fetch reservation
    // exceed 24 MiB. The first depth must survive a spill and reload.
    invoke("_glEnable", { 0x0b71U });
    invoke("_glClearDepthf", { std::bit_cast<unsigned>(1.F) });
    const auto large_depth = new_plane(gl::depth_component16, 1280);
    for (auto name : { large_depth, new_plane(gl::depth_component16, 1280) }) {
        attach_depth(name);
        invoke("_glClear", { gl::depth_buffer_bit });
        clear(blue);
        draw(0);
        assert(read(1, 1) == red);
    }
    attach_depth(large_depth);
    clear(green);
    draw(0);
    assert(read(1, 1) == green);
    invoke("_glDisable", { 0x0b71U });
    attach_depth(0);
    // A transient is too large to defer. Only a successful full overwrite
    // can recover the same storage from a previous failed publication.
    allocate(32, 1500);
    auto& large = hle.resources_.texture(hle.texture_names_.at(32))->levels.at(0);
    context.clear_argb = blue;
    invoke("_glClear", { gl::color_buffer_bit });
    large.publication_failed = true;
    invoke("_glColorMask", { 1, 0, 1, 1 });
    invoke("_glClear", { gl::color_buffer_bit }, gl::invalid_operation);
    assert(large.publication_failed);
    invoke("_glColorMask", { 1, 1, 1, 1 });
    context.clear_argb = green;
    invoke("_glDepthMask", { 0 });
    invoke("_glClear", { gl::color_buffer_bit | gl::depth_buffer_bit });
    invoke("_glDepthMask", { 1 });
    assert(!large.publication_failed && read(100, 100) == green);
    draw(0);
    assert(hle.pending_targets_.empty() && !hle.program_renderer_->capture_count());
    assert(read(100, 100) == green);
    assert(!context.gl_error);
    perf.reset(false);
}
#endif

int main()
{
    static_assert(gles_target_bytes(1024, 1024) == 12U * 1024U * 1024U);
    check_fences();
    using Status = GlesRenderer::FlushStatus;
    configure_gles_accelerated_factory(create_vulkan_gles_renderer);
    std::shared_ptr<GlesRenderer> renderer;
    try {
        renderer = shared_gles_renderer();
    } catch (const std::runtime_error&) {
        return 77;
    } // Vulkan may be built on machines without an installed ICD.

#if defined(ILEMU_TEST_EGL)
    check_egl_cache();
    check_depth_precision();
    configure_gles_program_renderer_factory(create_egl_program_renderer);
    check_program_passes(renderer);
    shutdown_gles_program_worker();
    configure_gles_program_renderer_factory(nullptr);
#endif
    auto encoder = renderer->create_command_encoder();
    const HostSurfaceDescriptor descriptor { 2, 2, 8, surface_pixel_format_bgra };
    const HostRectangle full { 0, 0, 2, 2 };
    const auto a = renderer->create_surface({ 1, 1 }, descriptor);
    const auto b = renderer->create_surface({ 1, 2 }, descriptor);
    const auto image = [&](const auto& surface) {
        return renderer->native_image(*surface);
    };
    auto& counters = performance_counters();
    counters.reset(true);
    constexpr auto color = 0xff332211U;
    assert(encoder->fill(a, full, color));
    const auto write = image(a);
    assert(write.incarnation && write.revision > write.submitted);
    assert(renderer->try_flush_status() == Status::Unknown);
    // Reading A from the same stream must not force a submission or readback.
    assert(encoder->copy(a, b, full, full));
    assert(image(a).revision == write.revision);
    assert(counters.snapshot().submits == 0);
    assert(encoder->submit(PerfSubmitReason::Compositor));
    assert(renderer->try_flush_status() == Status::Covered);
    assert(image(a).submitted == write.revision);
    assert(image(b).submitted == image(b).revision);
    assert(renderer->flush(a->key()) && renderer->flush(b->key()));
    assert(counters.snapshot().submits == 1);
    assert(renderer->finish(b->key()));
    assert(image(a).completed == write.revision);
    assert(image(b).completed == image(b).revision);
    assert(counters.snapshot().readback_bytes == 0);

    // A flush on a different or unallocated FBO still drains earlier work.
    assert(encoder->fill(a, full, 0xffabcdefU));
    assert(image(a).revision > write.revision);
    assert(renderer->flush({ 1, 3 }));
    assert(image(a).submitted == image(a).revision);
    assert(renderer->try_flush_status() == Status::Clean);
    assert(renderer->finish({ 1, 3 }));
    assert(image(a).completed == image(a).revision);
    DisplayFrame frame;
    assert(renderer->read_surface(*b, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, color));
    assert(b->cpu_generation() == b->gpu_generation());

    // Invalidating an unrelated image must not break the batch. An access
    // to the invalidated image itself still needs a lifetime boundary.
    assert(encoder->fill(a, full, color));
    const auto before = counters.snapshot().submits;
    renderer->invalidate(b->key());
    assert(counters.snapshot().submits == before);
    assert(renderer->finish(a->key()));
    assert(encoder->copy(a, b, full, full));
    renderer->invalidate(b->key());
    assert(counters.snapshot().submits == before + 2);

    // Retiring and reusing a key must not credit an old fence to its new image.
    assert(encoder->fill(a, full, color));
    assert(renderer->release(std::array { a->key() }));
    auto replacement = renderer->create_surface(a->key(), descriptor);
    assert(encoder->fill(replacement, full, color));
    const auto fresh = image(replacement);
    assert(fresh.incarnation != write.incarnation);
    assert(!fresh.submitted && !fresh.completed);
    assert(renderer->read_surface(*replacement, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, color));
    assert(image(replacement).completed == fresh.revision);
    const auto stats = counters.snapshot();
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::Flush)] == 1);
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::Finish)] == 1);
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::CleanElided)] == 2);
    assert(stats.submit_reasons[static_cast<unsigned>(PerfSubmitReason::GlesSync)] == 2);
    assert(stats.submit_reasons[static_cast<unsigned>(PerfSubmitReason::CpuReadback)] == 2);

    // A narrow multi-row download must use the destination frame's stride
    // and preserve the previously synchronized column.
    constexpr HostRectangle column { 1, 0, 1, 2 };
    constexpr auto patch_color = 0xff13579bU;
    assert(encoder->fill(replacement, column, patch_color));
    std::optional<HostRectangle> damage;
    assert(renderer->read_surface(*replacement, frame, PerfCpuMapReason::GpuReadback, nullptr, &damage));
    assert(damage == column);
    assert((frame.pixels == std::vector<std::uint32_t> { color, patch_color, color, patch_color }));

    const auto reject_source_upload = [&](const auto& surface, auto reject) {
        const auto destination = renderer->create_surface({ 3, 2 }, descriptor);
        const auto prior = surface->gpu_generation();
        constexpr std::array pixels { 0xff112233U, 0xff445566U, 0xff778899U, 0xffaabbccU };
        surface->replace_cpu(pixels);
        const auto cpu = surface->cpu_generation();
        assert(prior < cpu);
        assert(encoder->copy(surface, destination, full, full));
        assert(surface->gpu_generation() == prior);
        reject();
        assert(surface->gpu_generation() == prior && surface->cpu_generation() == cpu);
        assert(surface->cpu_damage() == full);
        assert(renderer->release(std::array { destination->key() }));
        // A GPU consumer must upload the new pixels again. Reading the
        // source's CPU shadow directly would hide stale Vulkan residency.
        const auto retry = renderer->create_surface({ 3, 3 }, descriptor);
        assert(encoder->copy(surface, retry, full, full));
        assert(renderer->finish(retry->key()));
        assert(surface->gpu_generation() == cpu);
        assert(renderer->read_surface(*retry, frame));
        assert(std::ranges::equal(frame.pixels, pixels));
        assert(renderer->release(std::array { retry->key() }));
    };
    reject_source_upload(replacement, [&] {
        reject_next_submit = true;
        assert(!renderer->flush(replacement->key()) && !reject_next_submit);
    });

    // A partial CPU region update after a GPU-only fill must not lose the
    // surrounding GPU pixels if the first copy submission is rejected.
    {
        const auto partial = renderer->create_surface({ 3, 4 }, descriptor);
        assert(encoder->fill(partial, full, 0xff224466U));
        assert(renderer->finish(partial->key()));
        const auto prior = partial->gpu_generation();
        constexpr HostRectangle corner { 0, 0, 1, 1 };
        constexpr std::array patch { 0xff998877U };
        partial->replace_cpu_region(corner, patch);
        const auto cpu = partial->cpu_generation();
        assert(prior < cpu);
        const auto dropped = renderer->create_surface({ 3, 5 }, descriptor);
        assert(encoder->copy(partial, dropped, full, full));
        reject_next_submit = true;
        assert(!renderer->flush(dropped->key()) && !reject_next_submit);
        assert(renderer->release(std::array { dropped->key() }));

        const auto retry = renderer->create_surface({ 3, 6 }, descriptor);
        assert(encoder->copy(partial, retry, full, full));
        assert(renderer->finish(retry->key()));
        assert(renderer->read_surface(*retry, frame));
        constexpr std::array expected { 0xff998877U, 0xff224466U, 0xff224466U, 0xff224466U };
        assert(std::ranges::equal(frame.pixels, expected));
        assert(renderer->release(std::array { retry->key(), partial->key() }));
    }

    // External semaphore FDs are optional on Linux software drivers. Exercise
    // the real capture and publication paths wherever they are available.
    if (renderer->program_target_api() == GlesProgramTarget::Api::ExternalMemoryFd) {
        const auto surface = renderer->create_surface({ 3, 1 }, descriptor);
        assert(encoder->fill(surface, full, color));
        assert(renderer->finish(surface->key()));
        auto imported = std::static_pointer_cast<FdProgramTarget>(
            renderer->capture_program_target(surface, false));
        assert(imported && renderer->finish(surface->key()));
        const auto prior = image(surface);
        assert(prior.generation > surface->cpu_generation());
        const auto reject_publication = [&] {
            // The wrapper rejects the submit before the queue can wait
            // on the unsignalled external semaphore.
            assert(close(imported->begin_publication()) == 0);
            reject_next_submit = true;
            try {
                static_cast<void>(imported->publish());
                assert(false);
            } catch (const std::runtime_error&) { }
            assert(!reject_next_submit);
        };
        reject_publication();
        imported.reset();
        const auto restored = image(surface);
        assert(restored.incarnation == prior.incarnation && restored.image == prior.image);
        assert(restored.layout == prior.layout && restored.revision == prior.revision);
        assert(restored.submitted == prior.submitted && restored.completed == prior.completed);
        assert(surface->gpu_generation() == prior.generation);
        assert(surface->cpu_generation() < prior.generation);
        assert(renderer->try_flush_status() == Status::Clean);
        imported = std::static_pointer_cast<FdProgramTarget>(
            renderer->capture_program_target(surface, false));
        assert(imported);
        assert(renderer->read_surface(*surface, frame));
        assert(frame.pixels == std::vector<std::uint32_t>(4, color));
        std::clog << "Recovered GPU-only pixels after rejected external publication\n";

        reject_source_upload(surface, reject_publication);
        std::clog << "Retried CPU upload after rejected external publication\n";
        imported = std::static_pointer_cast<FdProgramTarget>(
            renderer->capture_program_target(surface, false));
        assert(imported);

        // A normal draw already advertised in the same rejected batch
        // must still be quarantined, even with a publication at the end.
        assert(encoder->fill(surface, full, 0xffabcdefU));
        reject_publication();
        assert(!image(surface).incarnation);
        assert(!renderer->read_surface(*surface, frame));
        assert(renderer->release(std::array { surface->key() }));
    }

    // Reject a batch writing both an established and a new backing. A
    // read-only input must survive, and neither old nor zero pixels may be
    // committed as the failed GPU generation.
    const auto source = renderer->create_surface({ 2, 1 }, descriptor);
    const auto fresh_target = renderer->create_surface({ 2, 2 }, descriptor);
    assert(encoder->fill(source, full, 0xffabcdefU));
    assert(renderer->finish(source->key()));
    const auto source_image = image(source);
    const auto baseline = replacement->cpu_generation();
    assert(encoder->copy(source, replacement, full, full));
    assert(encoder->fill(fresh_target, full, color));
    const auto rejected = image(replacement).revision;
    reject_next_submit = true;
    assert(!renderer->flush(replacement->key()) && !reject_next_submit);
    assert(!encoder->try_finish());
    assert(renderer->try_flush_status() == Status::Unknown);
    for (const auto& failed : { replacement, fresh_target }) {
        assert(!image(failed).incarnation);
        assert(!renderer->flush(failed->key()));
        assert(!renderer->finish(failed->key()));
        assert(!renderer->read_surface(*failed, frame));
        assert(!renderer->synchronize(frame, failed->key()));
        assert(!encoder->copy(failed, source, full, full));
        assert(failed->cpu_generation() < failed->gpu_generation());
    }
    assert(replacement->cpu_generation() == baseline);
    assert(image(source).revision == source_image.revision);
    assert(renderer->read_surface(*source, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, 0xffabcdefU));
    assert(renderer->try_flush_status() == Status::Unknown);
    replacement->replace_cpu(std::array { color, color, color, color });
    assert(encoder->fill(replacement, { 0, 0, 1, 1 }, 0xffabcdefU));
    assert(renderer->finish(replacement->key()));
    assert(image(replacement).revision > rejected);
    assert(renderer->read_surface(*replacement, frame));
    assert((frame.pixels == std::vector<std::uint32_t> { 0xffabcdefU, color, color, color }));
    assert(renderer->try_flush_status() == Status::Unknown);
    assert(renderer->release(std::array { fresh_target->key() }));
    assert(renderer->try_flush_status() == Status::Clean);
    assert(!renderer->read_surface(*fresh_target, frame));

    // Readback itself can be the first submission boundary. A later
    // invalidation must not make its stale HostSurface shadow readable.
    assert(encoder->fill(source, full, color));
    reject_next_submit = true;
    assert(!renderer->read_surface(*source, frame) && !reject_next_submit);
    assert(renderer->try_flush_status() == Status::Unknown);
    assert(!renderer->read_surface(*source, frame));
    renderer->invalidate(source->key());
    assert(!renderer->read_surface(*source, frame));
    assert(encoder->fill(source, full, color));
    assert(renderer->finish(source->key()));
    assert(renderer->read_surface(*source, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, color));
    source->replace_cpu(std::array { color, color, color, color });
    assert(renderer->read_surface(*source, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, color));
}
