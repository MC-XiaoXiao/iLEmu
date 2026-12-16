// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "kernel/kernel.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <iostream>

using namespace ilemu;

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
    assert(memory->read32(base + 8) == 0);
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
}
