// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_host_gles.hpp"
#include "lazy_shared_resident.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_abi.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/opengles_guest_capabilities.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <utility>

namespace ilemu::runtime_detail {
namespace {
    using Profile = EaglContextFirstArm64Profile;
    constexpr auto read_write = MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto read_execute = MemoryPermission::Read | MemoryPermission::Execute;
    constexpr auto host_svc = Arm64HostGles::gateway_svc;
    using eagl_gli::iosurface_attachment;
    constexpr std::uint32_t trap = 0xd4000001U | (host_svc << 5U);
    constexpr std::uint32_t bad_attribute = 10000;
    constexpr std::uint32_t bad_context = 10004;
    constexpr std::uint32_t bad_value = 10008;
    constexpr std::uint32_t bad_address = 10014;
    constexpr std::uint32_t bad_renderer = 10015;
    constexpr std::uint32_t renderer_id = 0x01020000U;
    constexpr std::uint32_t rgba8 = 0x8058;
    constexpr std::uint32_t shading_language_version = 0x8b8c;
    constexpr std::uint32_t shader_compiler = 0x8dfa;
    constexpr std::uint32_t current_program = 0x8b8d;
    constexpr std::uint32_t dither = 0x0bd0;
    constexpr auto maximum_target_dimension = gles_abi::maximum_texture_dimension;
    constexpr std::size_t maximum_format_words = 50;

    bool queries_program_limits(std::uint32_t query)
    {
        return query == gles_abi::maximum_vertex_attributes_query ||
            query == gles_abi::maximum_vertex_uniform_vectors ||
            query == gles_abi::maximum_fragment_uniform_vectors ||
            query == gles_abi::maximum_varying_vectors ||
            query == gles_abi::maximum_texture_anisotropy ||
            query == shader_compiler || query == gles_abi::maximum_texture_image_units ||
            query == gles_abi::maximum_combined_texture_image_units;
    }

    bool valid_blend_factor(std::uint32_t factor, bool source)
    {
        using namespace gles_abi;
        constexpr std::uint32_t destination_alpha = 0x0304;
        constexpr std::uint32_t one_minus_destination_alpha = 0x0305;
        constexpr std::uint32_t destination_color = 0x0306;
        constexpr std::uint32_t one_minus_destination_color = 0x0307;
        constexpr std::uint32_t source_alpha_saturate = 0x0308;
        constexpr std::uint32_t constant_color = 0x8001;
        constexpr std::uint32_t one_minus_constant_color = 0x8002;
        constexpr std::uint32_t constant_alpha = 0x8003;
        constexpr std::uint32_t one_minus_constant_alpha = 0x8004;

        switch (factor) {
        case zero:
        case one:
        case source_color:
        case one_minus_source_color:
        case source_alpha:
        case one_minus_source_alpha:
        case destination_alpha:
        case one_minus_destination_alpha:
        case destination_color:
        case one_minus_destination_color:
        case constant_color:
        case one_minus_constant_color:
        case constant_alpha:
        case one_minus_constant_alpha:
            return true;
        case source_alpha_saturate:
            return source;
        default:
            return false;
        }
    }

    bool allows_high_priority(KernelSharedState* kernel, std::uint32_t pid)
    {
        if (!kernel)
            return false;
        const std::lock_guard lock { kernel->mach_mutex };
        const auto process = kernel->processes.find(pid);
        return process != kernel->processes.end() && !process->second.exited &&
               CodeSignature::has_boolean_entitlement(
                   process->second.code_signature_entitlements,
                   eagl_gli::explicit_priority_entitlement);
    }

    bool format_attribute_has_value(std::uint32_t attribute)
    {
        return attribute == 7 || attribute == 8 || attribute == 11 ||
               attribute == 12 || attribute == 13 || attribute == 14;
    }

    std::uint64_t allocate_handle(AddressSpace64& memory)
    {
        constexpr auto size = AddressSpace64::page_size;
        return memory.allocate(size, read_write, 0, size,
            { .maximum_permissions = read_write, .inheritance = VmInheritance::None })
            .value_or(0);
    }

    void release_handle(AddressSpace64& memory, std::uint64_t address)
    {
        static_cast<void>(memory.unmap(address, AddressSpace64::page_size));
    }

    float clamped_channel(std::uint64_t value)
    {
        const auto f = std::bit_cast<float>(static_cast<std::uint32_t>(value));
        return std::isnan(f) ? 0.0F : std::clamp(f, 0.0F, 1.0F);
    }

    std::uint32_t channel(std::uint64_t value)
    {
        return static_cast<std::uint32_t>(
            std::lround(clamped_channel(value) * 255.0F));
    }

    HostRectangle clip_scissor(const std::array<std::int32_t, 4>& box,
        std::uint32_t width, std::uint32_t height, bool inverted_vertical)
    {
        const auto [x, y, w, h] = box;
        const auto left = std::clamp<std::int64_t>(x, 0, width);
        const auto right =
            std::clamp<std::int64_t>(std::int64_t { x } + w, 0, width);
        const auto bottom = std::clamp<std::int64_t>(y, 0, height);
        const auto top =
            std::clamp<std::int64_t>(std::int64_t { y } + h, 0, height);
        return { static_cast<std::int32_t>(left),
            static_cast<std::int32_t>(
                inverted_vertical ? bottom : height - top),
            static_cast<std::uint32_t>(right - left),
            static_cast<std::uint32_t>(top - bottom) };
    }
}

bool Arm64HostGles::Storage::ensure_publication_target()
{
    if (!target && iosurface) {
        target = renderer->create_surface(key,
            { width, height, width * 4U, iosurface->mapping.metadata.pixel_format });
    }
    return bool(target);
}

Arm64HostGles::Storage::~Storage()
{
    if (target)
        static_cast<void>(renderer->release(std::span { &key, 1 }));
}

// The anonymous gateway is inherited with the address space. Native entry
// traps belong to a CPU and must be installed again after fork.
bool install_gles_overrides(Cpu64& cpu, std::span<const std::uint64_t> entries,
    std::uint32_t instruction)
{
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!cpu.set_instruction_fetch_override(entries[i], instruction)) {
            for (const auto entry : entries.first(i))
                cpu.remove_instruction_fetch_override(entry);
            return false;
        }
    }
    return true;
}

bool Arm64HostGles::install(AddressSpace64& memory, const Functions& functions,
    std::uint32_t slide, Output* output, Cpu64* cpu)
{
    if (!functions.host || functions.host->slots.size() != fixed_gl_count)
        return false;
    const auto& host = *functions.host;
    const std::array native_entries { host.choose_pixel_format, host.destroy_pixel_format,
        host.create_context, functions.create_context_with_shared,
        functions.destroy_context, functions.get_integer, functions.set_integer,
        host.create_shared, host.retain_shared, host.release_shared,
        host.bind_view, host.present_view, host.get_version };
    const auto addresses = std::span { native_entries }.first(
        native_entries.size() - (host.get_version ? 0U : 1U));
    if (!host.surface_id || host.surface_id > UINT64_MAX - slide ||
        !memory.read32(host.surface_id + slide, MemoryPermission::Execute))
        return false;
    surface_id_ = host.surface_id + slide;
    std::array<std::uint32_t, entry_count> originals;
    for (std::size_t i = 0; i < addresses.size(); ++i) {
        const auto previous = addresses.first(i);
        if (!addresses[i] || addresses[i] > UINT64_MAX - slide ||
            std::ranges::find(previous, addresses[i]) != previous.end())
            return false;
        const auto value = memory.read32(addresses[i] + slide, MemoryPermission::Execute);
        if (!value || *value == trap)
            return false;
        originals[i] = *value;
    }
    operations_.fill(Gl::Count);
    for (std::size_t i = 0; i < host.slots.size(); ++i) {
        const auto slot = host.slots[i];
        if (slot >= operations_.size() || operations_[slot] != Gl::Count)
            return false;
        operations_[slot] = static_cast<Gl>(i);
    }
    static_assert(extension_gl_start - fixed_gl_count == programmable_gl_symbols.size());
    static_assert(gl_count - extension_gl_start == extension_gl_symbols.size());
    if (host.programmable_slots.size() == programmable_gl_symbols.size()) {
        std::bitset<table_length> occupied;
        constexpr auto shader = static_cast<std::size_t>(Gl::DeleteShader) - fixed_gl_count;
        constexpr auto program = static_cast<std::size_t>(Gl::DeleteProgram) - fixed_gl_count;
        programmable_slots_ = true;
        for (std::size_t i = 0; i < host.programmable_slots.size(); ++i) {
            const auto slot = host.programmable_slots[i];
            if (slot >= operations_.size() || operations_[slot] != Gl::Count ||
                (occupied.test(slot) && !(i == program && slot == host.programmable_slots[shader]))) {
                programmable_slots_ = false;
                break;
            }
            occupied.set(slot);
        }
        if (programmable_slots_) {
            for (std::size_t i = 0; i < host.programmable_slots.size(); ++i)
                operations_[host.programmable_slots[i]] = static_cast<Gl>(fixed_gl_count + i);
        }
    }
    if (host.extension_slots.size() == extension_gl_symbols.size()) {
        for (std::size_t i = 0; i < host.extension_slots.size(); ++i) {
            const auto slot = host.extension_slots[i];
            if (slot && *slot < operations_.size() && operations_[*slot] == Gl::Count)
                operations_[*slot] = static_cast<Gl>(extension_gl_start + i);
        }
    }
    const auto page = memory.allocate(AddressSpace64::user_page_size,
        read_execute, 0, AddressSpace64::user_page_size);
    if (!page)
        return false;
    static_assert((table_length + 1) * sizeof(trap) <= AddressSpace64::user_page_size);
    std::array<std::uint32_t, table_length + 1> gates;
    gates.fill(trap);
    if (!memory.copy_in(*page, std::as_bytes(std::span { gates }))) {
        static_cast<void>(memory.unmap(*page, AddressSpace64::user_page_size));
        return false;
    }
    for (std::size_t i = 0; i < addresses.size(); ++i)
        entries_[i] = addresses[i] + slide;
    if (cpu) {
        if (!install_gles_overrides(*cpu, std::span { entries_ }.first(addresses.size()), trap)) {
            static_cast<void>(memory.unmap(*page, AddressSpace64::user_page_size));
            return false;
        }
    } else {
        // Standalone users without an instruction-fetch interface.
        for (std::size_t i = 0; i < addresses.size(); ++i) {
            if (!memory.copy_in(entries_[i], std::as_bytes(std::span { &trap, 1 }))) {
                for (std::size_t previous = 0; previous < i; ++previous)
                    static_cast<void>(memory.copy_in(entries_[previous],
                        std::as_bytes(std::span { &originals[previous], 1 })));
                static_cast<void>(memory.unmap(*page, AddressSpace64::user_page_size));
                return false;
            }
        }
    }
    gateway_ = *page;
    output_ = output;
    if (host.quartzcore_bitmap &&
        host.quartzcore_bitmap->vtable < AddressSpace64::user_address_end - slide &&
        std::ranges::all_of(host.quartzcore_bitmap->uploads, [slide](const auto& entry) {
            return entry.dispatch_load < AddressSpace64::user_address_end - slide &&
                entry.return_address < AddressSpace64::user_address_end - slide;
        })) {
        quartzcore_bitmap_ = host.quartzcore_bitmap;
        quartzcore_bitmap_->vtable += slide;
        for (auto& call : quartzcore_bitmap_->uploads) {
            call.dispatch_load += slide;
            call.return_address += slide;
        }
    }
    return true;
}

std::shared_ptr<Arm64HostGles> Arm64HostGles::fork_without_contexts(Cpu64* cpu) const
{
    auto child = std::make_shared<Arm64HostGles>();
    child->entries_ = entries_;
    child->operations_ = operations_;
    child->quartzcore_bitmap_ = quartzcore_bitmap_;
    child->programmable_slots_ = programmable_slots_;
    child->gateway_ = gateway_;
    child->surface_id_ = surface_id_;
    child->string_addresses_ = string_addresses_;
    child->output_ = output_;
    const auto installed = std::span { entries_ }.first(entries_.size() - (entries_.back() ? 0U : 1U));
    if (cpu && gateway_ && !install_gles_overrides(*cpu, installed, trap))
        return {};
    return child;
}

void Arm64HostGles::remove_overrides(Cpu64& cpu) const
{
    if (gateway_) {
        for (const auto entry : entries_) {
            if (entry)
                cpu.remove_instruction_fetch_override(entry);
        }
    }
}

Arm64PerfDetail::Gl& Arm64HostGles::perf_gl(std::size_t operation)
{
    static constexpr auto names = [] {
        std::array<std::string_view, gl_count + 1 + entry_count> result {};
        static_assert(base_gl_symbols.size() + additional_gl_symbols.size() == fixed_gl_count);
        auto out = std::ranges::copy(base_gl_symbols, result.begin()).out;
        out = std::ranges::copy(additional_gl_symbols, out).out;
        out = std::ranges::copy(programmable_gl_symbols, out).out;
        out = std::ranges::copy(extension_gl_symbols, out).out;
        *out++ = "unknown";
        constexpr std::array<std::string_view, entry_count> native {
            "ChoosePixelFormat", "DestroyPixelFormat", "CreateContext", "CreateContextWithShared",
            "DestroyContext", "GetInteger", "SetInteger", "CreateShared", "RetainShared", "ReleaseShared",
            "BindViewES", "PresentViewES", "GetVersion"
        };
        std::ranges::copy(native, out);
        return result;
    }();
    static_assert(names.size() <= std::tuple_size_v<decltype(Arm64PerfDetail::gl)>);
    auto& row = arm64_perf_detail->gl[operation];
    row.name = names[operation];
    return row;
}

bool Arm64HostGles::needs_gpu(Gl operation)
{
    return operation == Gl::Clear ||
        operation == Gl::RenderbufferStorage || operation == Gl::RenderbufferStorageMultisample ||
        operation == Gl::ResolveMultisampleFramebufferAPPLE || operation == Gl::CompressedTexImage2D ||
        operation == Gl::GenerateMipmap || operation == Gl::Flush ||
        operation == Gl::Finish || operation == Gl::ReadPixels ||
        operation == Gl::DrawArrays || operation == Gl::DrawElements ||
        operation == Gl::TexImage2D || operation == Gl::TexSubImage2D ||
        operation == Gl::FenceSync || operation == Gl::WaitSync ||
        operation == Gl::FinishObjectApple;
}

Arm64Phase Arm64HostGles::gl_phase(Gl operation)
{
    switch (operation) {
    case Gl::DrawArrays:
    case Gl::DrawElements: return Arm64Phase::Draw;
    case Gl::ReadPixels:
    case Gl::ClientWaitSync: return Arm64Phase::Readback;
    case Gl::TexSubImage2D:
    case Gl::TexImage2D: return Arm64Phase::Upload;
    case Gl::CompileShader:
    case Gl::LinkProgram: return Arm64Phase::Compile;
    case Gl::Flush:
    case Gl::Finish:
    case Gl::FinishObjectApple: return Arm64Phase::Flush;
    default: return Arm64Phase::OtherGl;
    }
}

bool Arm64HostGles::dispatch_gl(AddressSpace64& memory, Arm64State& cpu,
    Context& current, Gl operation, std::uint32_t thread, Arm64DisplayResources& display)
{
    try {
        // Clear and draw check at the actual CPU fallback or
        // sampling boundary so native packets can keep queuing.
        if (current.server_wait && (operation == Gl::TexImage2D ||
                operation == Gl::TexSubImage2D || operation == Gl::ReadPixels ||
                operation == Gl::DeleteTextures || operation == Gl::DeleteRenderbuffers ||
                operation == Gl::RenderbufferStorage || operation == Gl::RenderbufferStorageMultisample ||
                operation == Gl::GenerateMipmap || operation == Gl::CompressedTexImage2D ||
                operation == Gl::ResolveMultisampleFramebufferAPPLE || operation == Gl::FinishObjectApple ||
                operation == Gl::Finish) &&
            wait_before_cpu_access(current, thread)) {
            return true;
        }
        auto& group = sharegroups_.at(current.sharegroup);
        if (operation == Gl::FinishObjectApple && static_cast<std::uint32_t>(cpu.x[1]) == 0x1702U) {
            const auto texture = group.textures.find(static_cast<std::uint32_t>(cpu.x[2]));
            if (texture != group.textures.end() && texture->second &&
                wait_for_image(current, thread, texture->second->storage))
                return true;
        }
        if (operation == Gl::TexSubImage2D && texture_binding(static_cast<std::uint32_t>(cpu.x[1])) &&
            static_cast<std::uint32_t>(cpu.x[2]) == 0) {
            const auto& texture = current.bindings()[*texture_binding(static_cast<std::uint32_t>(cpu.x[1]))];
            if (texture && texture->storage) {
                const auto reader = texture->storage->last_sample.lock();
                if (reader && !reader->ready()) {
                    wait_for_program(thread, current, [reader] { return reader->ready(); });
                    host_call_->blocked_on = reader;
                    return true;
                }
            }
        }
        if (operation != Gl::Flush && !group.pending_private_draws.empty()) {
            reap_private(group);
            if (!group.pending_private_draws.empty() &&
                needs_private_barrier(memory, cpu, current, group, operation) &&
                settle_pending_private_draw(group, current, thread, operation == Gl::GetError)) {
                if (arm64_perf_detail && (operation == Gl::DrawArrays || operation == Gl::DrawElements))
                    ++arm64_perf_detail->draw_producer_waits;
                return true;
            }
        }
        // Flush queues native submission below. Only observers wait
        // for the preceding FIFO work and consume its errors.
        if ((operation == Gl::GetError || (operation == Gl::Flush && !current.program_flushes.empty())) &&
            settle_pending_deferred_flush(current, thread, operation == Gl::GetError)) {
            return true;
        }
        if ((operation >= Gl::FinishObjectApple && operation <= Gl::GetSyncIv) ||
            operation == Gl::WaitSync || operation == Gl::Finish) {
            const bool parked = sync_gles(memory, cpu, current, operation, thread);
            return parked;
        }
        const auto query = static_cast<std::uint32_t>(cpu.x[1]);
        const bool queries_program_support =
            (operation == Gl::GetString && (query == shading_language_version || query == 0x1f03)) ||
            (operation == Gl::GetIntegerv && queries_program_limits(query));
        if (!group.probed_programs && ((operation >= Gl::ActiveTexture && operation != Gl::BlendFunc &&
                operation != Gl::BlendColor && operation != Gl::PixelStore) || queries_program_support) &&
            initialize_programs(current, thread)) {
            return true;
        }
        gl(memory, cpu, current, operation, thread, display);
        if (host_call_ && host_call_->retry_instruction) {
            return true;
        }
    } catch (const std::bad_alloc&) {
        set_error(current, gles_abi::out_of_memory);
    } catch (const std::length_error&) {
        set_error(current, gles_abi::out_of_memory);
    }
    return false;
}

Arm64HostGles::SliceLocalResult Arm64HostGles::dispatch_slice_local(AddressSpace64& memory, Arm64State& cpu,
    std::uint32_t svc, std::uint32_t thread, Arm64DisplayResources& display, bool gpu_denied, bool* check_time_next)
{
    if (svc != host_svc || !gateway_ || host_call_)
        return SliceLocalResult::Declined;
    const auto pc = cpu.pc - 4U;
    if (pc < gateway_ || pc - gateway_ >= table_length * 4U ||
        (pc - gateway_) % 4U != 0 || std::ranges::find(entries_, pc) != entries_.end())
        return SliceLocalResult::Declined;

    const auto operation = operations_[(pc - gateway_) / 4U];
    const auto phase = gl_phase(operation);
    Arm64Timer timer { phase };
    auto* detail = arm64_perf_detail ? &perf_gl(static_cast<std::size_t>(operation)) : nullptr;
    if (detail)
        timer.attribute(detail->declined);
    if (gpu_denied && needs_gpu(operation))
        return SliceLocalResult::Declined;
    const auto context = contexts_.find(cpu.x[0]);
    if (context == contexts_.end())
        return SliceLocalResult::Declined;
    auto& local = context->second;
    const auto sharegroup = sharegroups_.find(local.sharegroup);
    if (sharegroup == sharegroups_.end())
        return SliceLocalResult::Declined;
    auto& group = sharegroup->second;
    // Match full dispatch's error conversion, including guest copy and
    // name allocation failures. Never retry after a partial mutation.
    const auto invoke = [&] {
        try {
            if (operation == Gl::IsSync)
                static_cast<void>(sync_gles(memory, cpu, local, operation, thread));
            else
                gl(memory, cpu, local, operation, thread, display);
        } catch (const std::bad_alloc&) {
            set_error(local, gles_abi::out_of_memory);
        } catch (const std::length_error&) {
            set_error(local, gles_abi::out_of_memory);
        }
    };
    switch (operation) {
    case Gl::Clear:
    case Gl::Flush:
    case Gl::DrawArrays:
    case Gl::DrawElements: {
        dispatch_operation_ = static_cast<std::uint8_t>(operation);
        dispatch_phase_ = phase;
        local.id = context->first;
        const bool retry = dispatch_gl(memory, cpu, local, operation, thread, display);
        if (host_call_) {
            host_call_->retry_instruction = retry;
            cpu.pc = pc;
            if (detail)
                timer.attribute(detail->dispatch);
            if (arm64_perf)
                ++arm64_perf->samples[static_cast<unsigned>(phase)].calls;
            return SliceLocalResult::Blocked;
        }
        if (check_time_next)
            *check_time_next = true;
        break;
    }
    case Gl::BindTexture: {
        const auto target = static_cast<std::uint32_t>(cpu.x[1]);
        const auto name = static_cast<std::uint32_t>(cpu.x[2]);
        const auto binding = texture_binding(target);
        if (!binding)
            return SliceLocalResult::Declined;
        auto& current = local.bindings()[*binding];
        const auto& textures = group.textures;
        if (current) {
            // A deleted texture can remain bound in another context.
            // Keep an exact owner in the namespace so releasing this
            // binding cannot destroy storage, even after name reuse.
            const auto old = textures.find(current->name);
            if (old == textures.end() || old->second != current)
                return SliceLocalResult::Declined;
        }
        if (name) {
            const auto next = textures.find(name);
            if (next == textures.end() || !next->second || next->second->target != target) {
                // First bind creates one object. The old binding is still
                // owned by its namespace, including on allocation failure.
                invoke();
                break;
            }
            current = next->second;
        } else {
            current.reset();
        }
        break;
    }
    case Gl::UseProgram: {
        const auto name = static_cast<std::uint32_t>(cpu.x[1]);
        if (!group.probed_programs || !group.programmable() || !group.worker)
            return SliceLocalResult::Declined;
        if (name) {
            const auto* program = group.programs.program(name);
            if (!program || !program->linked || !group.worker->contains(name))
                return SliceLocalResult::Declined;
        }
        // delete_unused_program can enqueue worker maintenance when
        // the last context leaves a delete-pending program.
        if (local.program != name) {
            const auto* previous = group.programs.program(local.program);
            if (previous && previous->delete_pending)
                return SliceLocalResult::Declined;
            local.program = name;
        }
        break;
    }
    case Gl::BindRenderbuffer: {
        const auto name = static_cast<std::uint32_t>(cpu.x[2]);
        if (static_cast<std::uint32_t>(cpu.x[1]) == gles_abi::renderbuffer &&
            (!name || group.renderbuffers.contains(name)))
            local.renderbuffer = name;
        else
            invoke(); // Binding an unused name inserts at most one empty object.
        break;
    }
    case Gl::BindFramebuffer: {
        const auto name = static_cast<std::uint32_t>(cpu.x[2]);
        if (static_cast<std::uint32_t>(cpu.x[1]) == gles_abi::framebuffer &&
            (!name || local.framebuffers.contains(name)))
            local.read_framebuffer = local.framebuffer = name;
        else
            invoke();
        break;
    }
    case Gl::FramebufferTexture:
    case Gl::FramebufferRenderbuffer: {
        // Texture and Renderbuffer wrappers are session-thread only. An
        // orphan's last attachment can release renderer storage, so leave
        // that operation to full dispatch even if the name was reused.
        const auto fb = local.framebuffers.find(local.framebuffer);
        if (fb != local.framebuffers.end()) {
            const auto& attachments = fb->second;
            const auto point = static_cast<std::uint32_t>(cpu.x[2]);
            if ((point == gles_abi::color_attachment0 &&
                    (attachments.color.use_count() == 1 || attachments.color_texture.use_count() == 1)) ||
                (point == gles_abi::depth_attachment && attachments.depth.use_count() == 1) ||
                (point == gles_abi::stencil_attachment && attachments.stencil.use_count() == 1))
                return SliceLocalResult::Declined;
        }
        invoke();
        break;
    }
    case Gl::GetError: {
        reap_completed_pipelined_work();
        if (std::ranges::any_of(group.pending_private_draws,
                [&](const auto& entry) { return entry.context_id == context->first; }))
            return SliceLocalResult::Declined;
        if (!local.program_flushes.empty() || has_pending_deferred_draw(local))
            return SliceLocalResult::Declined;
        cpu.x[0] = local.error->take();
        break;
    }
    case Gl::IsSync:
        // This query only reaps completed work and tests namespace membership.
        invoke();
        break;
    case Gl::GenTextures:
    case Gl::GenFramebuffers:
    case Gl::GenRenderbuffers: {
        // Bound both the output loop and the free-name search.
        if (static_cast<std::uint32_t>(cpu.x[1]) != 1)
            return SliceLocalResult::Declined;
        const auto occupied = [](const auto& names, auto next) {
            return !next || names.contains(next);
        };
        if ((operation == Gl::GenTextures && occupied(group.textures, group.next_texture)) ||
            (operation == Gl::GenFramebuffers && occupied(local.framebuffers, local.next_framebuffer)) ||
            (operation == Gl::GenRenderbuffers && occupied(group.renderbuffers, group.next_renderbuffer)))
            return SliceLocalResult::Declined;
        invoke();
        break;
    }
    case Gl::GetString: {
        const auto name = static_cast<std::uint32_t>(cpu.x[1]);
        const bool shader_strings = name == shading_language_version || name == 0x1f03;
        if (shader_strings && !group.probed_programs)
            return SliceLocalResult::Declined;
        // First use builds and maps a page of strings outside the slice.
        if (!string_addresses_[shader_strings && group.programmable()][0])
            return SliceLocalResult::Declined;
        invoke();
        break;
    }
    case Gl::GetIntegerv:
        if (queries_program_limits(static_cast<std::uint32_t>(cpu.x[1])) &&
            !group.probed_programs)
            return SliceLocalResult::Declined;
        [[fallthrough]];
    case Gl::RenderbufferParameter:
    case Gl::TexParameter:
    case Gl::FramebufferStatus:
        invoke();
        break;
    case Gl::GetShaderIv:
    case Gl::GetProgramIv:
    case Gl::GetUniformLocation:
    case Gl::GetAttribLocation:
    case Gl::Uniform1i:
    case Gl::Uniform2fv:
    case Gl::Uniform3fv:
    case Gl::Uniform4f:
    case Gl::Uniform4fv:
    case Gl::UniformMatrix3fv:
    case Gl::UniformMatrix4fv:
    case Gl::ActiveTexture:
    case Gl::VertexAttribPointer:
    case Gl::EnableVertexAttribArray:
    case Gl::DisableVertexAttribArray:
        // First use may initialize the programmable renderer and park.
        if (!group.probed_programs)
            return SliceLocalResult::Declined;
        [[fallthrough]];
    case Gl::ClearColor:
    case Gl::ClearDepth:
    case Gl::ClearStencil:
    case Gl::DepthMask:
    case Gl::StencilMask:
    case Gl::StencilMaskSeparate:
    case Gl::Enable:
    case Gl::Disable:
    case Gl::ColorMask:
    case Gl::Viewport:
    case Gl::Scissor:
    case Gl::BlendFunc:
    case Gl::BlendColor:
    case Gl::PixelStore:
        invoke();
        break;
    default:
        return SliceLocalResult::Declined;
    }
    if (arm64_perf)
        ++arm64_perf->samples[static_cast<unsigned>(phase)].calls;
    if (detail)
        timer.attribute(detail->local);
    cpu.pc = cpu.x[30];
    return SliceLocalResult::Completed;
}

bool Arm64HostGles::dispatch(AddressSpace64& memory, Arm64State& cpu,
    std::uint32_t svc, std::uint32_t pid, std::uint32_t thread,
    Arm64DisplayResources& display, bool gpu_denied, KernelSharedState* kernel)
{
    if (svc != host_svc)
        return false;
    const auto pc = cpu.pc - 4U;
    if (gateway_ && pc == gateway_ + table_length * 4U) {
        if (!windows_.contains(thread) || windows_.at(thread).empty())
            return false;
        if (host_call_) {
            host_waiters_.insert(thread);
            cpu.pc = pc;
        } else {
            resume_window(memory, cpu, pid, thread, display);
        }
        return true;
    }
    const auto entry = pc == 0 ? entries_.end() : std::ranges::find(entries_, pc);
    const auto in_table = pc >= gateway_ && pc < gateway_ + table_length * 4U &&
                          (pc - gateway_) % 4U == 0;
    if (entry == entries_.end() && !in_table)
        return false;
    Arm64Timer dispatch_timer { Arm64Phase::OtherGl };
    static_assert(gl_count + entry_count <= UINT8_MAX);
    dispatch_operation_ = static_cast<std::uint8_t>(entry == entries_.end()
        ? static_cast<std::size_t>(operations_[(pc - gateway_) / 4U])
        : gl_count + 1 + static_cast<std::size_t>(entry - entries_.begin()));
    if (arm64_perf_detail)
        dispatch_timer.attribute(perf_gl(dispatch_operation_).dispatch);
    // Signal delivery can nest another GLI call on this thread's signal
    // stack. Return only the matching accepted invocation, even if another
    // thread has since parked the process on an unrelated host operation.
    if (!swap_results_.empty() && entry != entries_.end() &&
        static_cast<Entry>(entry - entries_.begin()) == Entry::SetInteger &&
        static_cast<std::uint32_t>(cpu.x[1]) == eagl_gli::framebuffer_swap_signal) {
        const auto result = std::ranges::find(swap_results_, swap_invocation(cpu, thread), &SwapResult::invocation);
        if (result != swap_results_.end()) {
            cpu.x[0] = result->status;
            swap_results_.erase(result);
            report_entry(pid, Entry::SetInteger, cpu.x[0], eagl_gli::framebuffer_swap_signal);
            cpu.pc = cpu.x[30];
            return true;
        }
    }
    if (host_call_) {
        host_waiters_.insert(thread);
        cpu.pc = pc;
        return true;
    }
    {
        auto phase = Arm64Phase::OtherGl;
        if (entry == entries_.end()) {
            phase = gl_phase(operations_[(pc - gateway_) / 4U]);
        } else if (static_cast<Entry>(entry - entries_.begin()) == Entry::SetInteger &&
            static_cast<std::uint32_t>(cpu.x[1]) == iosurface_attachment) {
            phase = Arm64Phase::Upload;
        }
        dispatch_phase_ = phase;
        if (arm64_perf) {
            arm64_perf->phase = phase;
            ++arm64_perf->samples[static_cast<unsigned>(phase)].calls;
        }
    }
    if (entry != entries_.end()) {
        const auto operation = static_cast<Entry>(entry - entries_.begin());
        const bool needs_gpu = operation == Entry::Create ||
            operation == Entry::CreateWithShared ||
            (operation == Entry::SetInteger &&
                static_cast<std::uint32_t>(cpu.x[1]) == iosurface_attachment);
        try {
            // Native GLI calls also retry at the SVC boundary. Do not block
            // the session thread on an outstanding private writer.
            const bool view = operation == Entry::BindView || operation == Entry::PresentView;
            if (operation == Entry::Destroy || operation == Entry::SetInteger || view) {
                if (auto it = contexts_.find(cpu.x[0]); it != contexts_.end()) {
                    auto& current = it->second;
                    if (wait_before_cpu_access(current, thread)) {
                        cpu.pc = pc;
                        return true;
                    }
                    if ((operation == Entry::Destroy || view) && wait_for_context_images(current, thread)) {
                        cpu.pc = pc;
                        return true;
                    }
                    auto& group = sharegroups_.at(current.sharegroup);
                    if (!group.pending_private_draws.empty()) {
                        const auto parameter = static_cast<std::uint32_t>(cpu.x[1]);
                        bool wait = operation == Entry::Destroy || view;
                        if (!wait && parameter == eagl_gli::iosurface_orientation) {
                            const auto target = memory.read32(cpu.x[2]);
                            const auto* image = target ? bound_image(current, *target) : nullptr;
                            wait = image && group.writing(image->get());
                        }
                        if (wait && settle_pending_private_draw(group, current, thread)) {
                            cpu.pc = pc;
                            return true;
                        }
                    }
                }
            }
            if (view && gpu_denied && (operation == Entry::PresentView || cpu.x[1])) {
                cpu.x[0] = 0;
                cpu.pc = cpu.x[30];
                return true;
            }
            const auto result = (gpu_denied && needs_gpu) ? bad_renderer
                : native(memory, cpu, operation, pid, display, kernel, thread);
            if (host_call_) {
                cpu.pc = pc;
                return true;
            }
            if (cpu.pc != pc + 4U)
                return true; // Guest native-window callback, resumed through the extra gate.
            cpu.x[0] = result;
        } catch (const std::bad_alloc&) {
            cpu.x[0] = operation == Entry::CreateShared || operation == Entry::BindView ||
                operation == Entry::PresentView ? 0 : bad_renderer;
        }
        report_entry(pid, operation, cpu.x[0], static_cast<std::uint32_t>(cpu.x[1]));
    } else if (in_table) {
        const auto slot = (pc - gateway_) / 4U;
        const auto operation = operations_[slot];
        if (operation == Gl::Count)
            report_slot(pid, slot);
        const auto context = contexts_.find(cpu.x[0]);
        if (context != contexts_.end()) {
            if (operation == Gl::Count || (gpu_denied && needs_gpu(operation))) {
                set_error(context->second, gles_abi::invalid_operation);
                cpu.x[0] = 0;
                cpu.v[0] = { };
            } else {
                context->second.id = context->first;
                if (dispatch_gl(memory, cpu, context->second, operation, thread, display)) {
                    cpu.pc = pc;
                    return true;
                }
                if (cpu.pc != pc + 4U)
                    return true;
            }
        } else {
            cpu.x[0] = operation == Gl::GetError ? gles_abi::invalid_operation : 0U;
            cpu.v[0] = { };
        }
    } else {
        return false;
    }
    cpu.pc = cpu.x[30];
    return true;
}

void Arm64HostGles::forget_thread(std::uint32_t thread)
{
    windows_.erase(thread);
    host_waiters_.erase(thread);
    sync_waits_.erase(thread);
    std::erase_if(swap_results_, [thread](const auto& item) { return item.invocation.thread == thread; });
    if (host_call_ && host_call_->thread == thread)
        host_call_->thread.reset();
}

bool Arm64HostGles::waiting_for_host(std::uint32_t thread) const
{
    return (host_call_ && host_call_->thread == thread) || host_waiters_.contains(thread);
}

std::vector<std::uint32_t> Arm64HostGles::complete_host_calls()
{
    reap_completed_pipelined_work();
    if (!host_call_may_progress())
        return { };
    host_call_->blocked_on.reset();
    Arm64Timer continuation { host_call_->phase };
    if (arm64_perf_detail)
        continuation.attribute(perf_gl(host_call_->operation).continuation);
    if (!host_call_->complete())
        return { };
    std::vector<std::uint32_t> ready;
    if (host_call_->thread)
        ready.push_back(*host_call_->thread);
    host_call_.reset();
    ready.insert(ready.end(), host_waiters_.begin(), host_waiters_.end());
    host_waiters_.clear();
    return ready;
}

std::uint32_t Arm64HostGles::choose_pixel_format(AddressSpace64& memory,
    std::uint64_t output, std::uint64_t attributes, std::uint32_t pid)
{
    const auto reject = [&](std::uint32_t result, std::string_view reason,
        std::size_t index, std::optional<std::uint32_t> attribute = {},
        std::optional<std::uint32_t> value = {},
        std::optional<std::uint32_t> maximum = {}) {
        if (!output_ || reported_context_results_.test(1))
            return result;
        std::ostringstream line;
        line << "[gles-pixel-format] pid=" << pid << " result=" << result
             << " reason=" << reason << " word_index=" << index;
        if (attribute)
            line << " attribute=" << *attribute;
        if (value)
            line << " value=" << *value;
        if (maximum)
            line << " maximum=" << *maximum;
        line << " raw_words=";
        if (attributes && attributes <= UINT64_MAX - maximum_format_words * 4U) {
            bool value_word = false;
            for (std::size_t i = 0; i < maximum_format_words; ++i) {
                const auto word = memory.read32(attributes + i * 4U);
                if (!word)
                    break;
                line << (i ? "," : "") << *word;
                if (*word == 0 && !value_word)
                    break;
                value_word = !value_word && format_attribute_has_value(*word);
            }
        }
        output_->marker(line.str());
        return result;
    };
    if (!output || !attributes || attributes > UINT64_MAX - maximum_format_words * 4U ||
        !memory.write64(output, 0))
        return reject(bad_address, "invalid-argument-address", 0);
    bool terminated = false;
    std::optional<std::size_t> depth_request;
    std::optional<std::size_t> stencil_request;
    for (std::size_t i = 0; i < maximum_format_words; ++i) {
        const auto attribute = memory.read32(attributes + 4U * i);
        if (!attribute)
            return reject(bad_address, "attribute-unreadable", i);
        if (*attribute == 0) {
            terminated = true;
            break;
        }
        if (*attribute == 4 || *attribute == 5 || *attribute == 51 ||
            *attribute == 52 || *attribute == 73 || *attribute == 74)
            continue;
        if (!format_attribute_has_value(*attribute))
            return reject(bad_attribute, "unsupported-enum", i, *attribute);
        if (++i >= maximum_format_words)
            return reject(bad_attribute, "value-beyond-list-limit", i, *attribute);
        const auto value = memory.read32(attributes + 4U * i);
        if (!value)
            return reject(bad_address, "value-unreadable", i, *attribute);
        const auto maximum = *attribute == 8 ? 32U : *attribute == 11 ? 8U
            : *attribute == 12 ? 24U : *attribute == 13 ? 8U : 0U;
        if (*value > maximum)
            return reject(bad_attribute, "unsupported-value", i, *attribute, *value, maximum);
        if (*attribute == 12 && *value != 0U) {
            if (*value != 24U)
                return reject(bad_attribute, "unsupported-depth-size", i, *attribute, *value);
            depth_request = i;
        }
        if (*attribute == 13 && *value != 0U) {
            if (*value != 8U)
                return reject(bad_attribute, "unsupported-stencil-size", i, *attribute, *value);
            stencil_request = i;
        }
    }
    if (!terminated)
        return reject(bad_attribute, "missing-terminator", maximum_format_words);
    if (!renderer_) {
        try {
            renderer_ = shared_gles_renderer();
        } catch (const std::exception&) {
            return reject(bad_renderer, "renderer-unavailable", 0);
        }
    }
    if (depth_request && !renderer_->supports_depth24())
        return reject(bad_attribute, "renderer-depth24-unavailable", *depth_request, 12, 24);
    if (stencil_request && !renderer_->supports_stencil8())
        return reject(bad_attribute, "renderer-stencil8-unavailable", *stencil_request, 13, 8);
    if (depth_request && stencil_request && !renderer_->supports_depth24_stencil8())
        return reject(bad_attribute, "renderer-packed-depth-stencil-unavailable", *stencil_request, 13, 8);
    if (pixel_format_ == 0) {
        // The first field is the linked format pointer, followed by the
        // renderer identifier and the color-format fields used by EAGL.
        constexpr std::array<std::uint32_t, 14> format {
            0, 0, renderer_id, 0x500U, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
        };
        const auto address = allocate_handle(memory);
        if (!address)
            return bad_renderer;
        if (!memory.write(address, std::as_bytes(std::span { format }))) {
            release_handle(memory, address);
            return bad_address;
        }
        pixel_format_ = address;
    }
    return memory.write64(output, pixel_format_) ? 0 : bad_address;
}

std::uint64_t Arm64HostGles::create_sharegroup(AddressSpace64& memory)
{
    const auto handle = allocate_handle(memory);
    if (!handle)
        return 0;
    try {
        sharegroups_.try_emplace(handle);
    } catch (const std::bad_alloc&) {
        release_handle(memory, handle);
        return 0;
    }
    return handle;
}

void Arm64HostGles::retire_sharegroup(AddressSpace64& memory, std::uint64_t handle)
{
    const auto group = sharegroups_.find(handle);
    if (group->second.context_references == 0 && group->second.external_references == 0) {
        sharegroups_.erase(group);
        release_handle(memory, handle);
    }
}

std::uint32_t Arm64HostGles::create_context(AddressSpace64& memory,
    const Arm64State& cpu, bool shared_is_context)
{
    const auto& x = cpu.x;
    if (pixel_format_ == 0 || !x[1] || x[1] > UINT64_MAX - 8 ||
        memory.read32(x[1] + 8) != renderer_id)
        return bad_renderer;
    const auto api = Profile::from_dispatch_bytes(Profile::dispatch_bytes)->client_api(x[5]);
    if (api != 2U)
        return bad_value;
    if (!x[0] || x[0] > UINT64_MAX - Profile::dispatch_bytes - 8U ||
        x[3] != x[0] + 8U || x[4] != x[3] + Profile::dispatch_bytes ||
        !memory.accessible(x[0], 8, MemoryPermission::Write) ||
        !memory.accessible(x[3], 2U * Profile::dispatch_bytes, MemoryPermission::Write))
        return bad_address;
    auto shared = x[2];
    if (shared_is_context && shared) {
        const auto parent = contexts_.find(shared);
        if (parent == contexts_.end())
            return bad_context;
        shared = parent->second.sharegroup;
    }
    if (shared && !sharegroups_.contains(shared))
        return bad_context;
    const auto handle = allocate_handle(memory);
    if (!handle)
        return bad_renderer;
    const bool owns_new_group = shared == 0;
    if (owns_new_group)
        shared = create_sharegroup(memory);
    if (shared == 0) {
        release_handle(memory, handle);
        return bad_renderer;
    }
    try {
        contexts_.try_emplace(handle).first->second.sharegroup = shared;
    } catch (const std::bad_alloc&) {
        if (owns_new_group)
            retire_sharegroup(memory, shared);
        release_handle(memory, handle);
        return bad_renderer;
    }
    std::array<std::uint64_t, table_length * 2> tables { };
    for (std::size_t slot = 0; slot < table_length; ++slot)
        tables[slot] = gateway_ + slot * 4U;
    if (!memory.write(x[3], std::as_bytes(std::span { tables })) ||
        !memory.write64(x[0], handle)) {
        contexts_.erase(handle);
        if (owns_new_group)
            retire_sharegroup(memory, shared);
        release_handle(memory, handle);
        return bad_address;
    }
    ++sharegroups_.at(shared).context_references;
    return 0;
}

std::uint64_t Arm64HostGles::native(AddressSpace64& memory, Arm64State& cpu,
    Entry entry, std::uint32_t pid, Arm64DisplayResources& display,
    KernelSharedState* kernel, std::uint32_t thread)
{
    const auto& x = cpu.x;
    switch (entry) {
    case Entry::GetVersion:
        // GLEngine normally probes the native graphics driver here. The
        // host GLI provider implements its own contexts and dispatch tables.
        // GLI major, minor and interface revision are independent of
        // the GLES client API selected at context creation.
        if (!x[0] || !x[1] || !x[2])
            return 0;
        return memory.write32(x[0], 2) && memory.write32(x[1], 3) &&
            memory.write32(x[2], 0x20000);
    case Entry::Choose:
        return choose_pixel_format(memory, x[0], x[1], pid);
    case Entry::DestroyFormat:
        // EAGL may make a copy of the chosen format for each sharegroup.
        // The immutable format template stays valid for the task lifetime.
        return x[0] == pixel_format_ && pixel_format_ ? 0 : bad_value;
    case Entry::Create:
    case Entry::CreateWithShared:
        return create_context(memory, cpu, entry == Entry::Create);
    case Entry::CreateShared: {
        if (!pixel_format_ || x[1] != 1 || x[2] != 0 || memory.read32(x[0]) != renderer_id)
            return 0;
        const auto group = create_sharegroup(memory);
        if (group)
            sharegroups_.at(group).external_references = 1;
        return group;
    }
    case Entry::RetainShared:
    case Entry::ReleaseShared:
        if (auto group = sharegroups_.find(x[0]); group != sharegroups_.end()) {
            auto& references = group->second.external_references;
            if (entry == Entry::RetainShared) {
                if (references == UINT32_MAX)
                    return bad_value;
                ++references;
            } else {
                if (references == 0)
                    return bad_context;
                --references;
                retire_sharegroup(memory, x[0]);
            }
            return 0;
        }
        return bad_context;
    case Entry::GetInteger:
        if (x[1] == 0xe0)
            return memory.write32(x[2], Profile::dispatch_bytes) ? 0 : bad_address;
        if (const auto context = contexts_.find(x[0]); context != contexts_.end()) {
            const auto parameter = context->second.parameters.find(static_cast<std::uint32_t>(x[1]));
            if (parameter != context->second.parameters.end())
                return memory.write32(x[2], parameter->second) ? 0 : bad_address;
            return bad_attribute;
        }
        return bad_context;
    case Entry::SetInteger:
        if (const auto context = contexts_.find(x[0]); context != contexts_.end()) {
            if (static_cast<std::uint32_t>(x[1]) == eagl_gli::framebuffer_swap_signal)
                return start_swap(memory, context->second, cpu, thread, kernel);
            return set_integer(memory, context->second,
                static_cast<std::uint32_t>(x[1]), x[2], pid, display, kernel);
        }
        return bad_context;
    case Entry::BindView:
    case Entry::PresentView: {
        const auto it = contexts_.find(x[0]);
        if (it == contexts_.end())
            return 0;
        auto& ctx = it->second;
        auto& buffers = sharegroups_.at(ctx.sharegroup).renderbuffers;
        const auto rb = buffers.find(ctx.renderbuffer);
        const bool present = entry == Entry::PresentView;
        if (rb == buffers.end() || (present && !rb->second->window)) {
            set_error(ctx, gles_abi::invalid_operation);
            return 0;
        }
        auto& buffer = *rb->second;
        if (!present && buffer.window && release_window(memory, cpu, thread, rb->second))
            return 0;
        if (!present && !x[1])
            return 1;
        if (!buffer.storage && (present || buffer.transposed_surface)) {
            set_error(ctx, gles_abi::invalid_operation);
            return 0;
        }
        if (buffer.storage && !publish_window(buffer, display)) {
            record_gpu_failure(ctx);
            return 0;
        }
        std::optional<std::vector<std::uint32_t>> retained;
        if (present && buffer.retained) {
            const auto& physical = buffer.transposed_surface ? buffer.transposed_surface : buffer.storage;
            if (!physical || !physical->iosurface ||
                !(retained = SurfaceStore::read_shared_argb(*physical->iosurface))) {
                record_gpu_failure(ctx);
                return 0;
            }
        }
        using Step = WindowCall::Step;
        auto& calls = windows_[thread];
        calls.push_back({ present ? Step::Swap : Step::Attach, x[0], x[30],
            present ? buffer.window : x[1], rb->second, present ? buffer.retained : bool(x[2] & 1),
            present ? buffer.storage->internal_format : static_cast<std::uint32_t>(x[3]) });
        auto& call = calls.back();
        call.generation = ++buffer.window_generation;
        call.retained_pixels = std::move(retained);
        if (!window_call(memory, cpu, call, call.step)) {
            calls.pop_back();
            if (calls.empty())
                windows_.erase(thread);
            set_error(ctx, gles_abi::invalid_operation);
        }
        return 0;
    }
    case Entry::Destroy:
        if (const auto it = contexts_.find(x[0]); it != contexts_.end()) {
            auto& buffers = sharegroups_.at(it->second.sharegroup).renderbuffers;
            for (auto& [_, buffer] : buffers)
                if (buffer->window_context == x[0] && release_window(memory, cpu, thread, buffer))
                    return 0;
        }
        if (const auto it = contexts_.find(x[0]); it != contexts_.end() && !publish_context(it->second)) {
            record_gpu_failure(it->second);
            return bad_renderer;
        }
        if (const auto context = contexts_.extract(x[0]); !context.empty()) {
            lazy_shared_resident::discard_context(&context.mapped());
            const auto shared = context.mapped().sharegroup;
            --sharegroups_.at(shared).context_references;
            retire_sharegroup(memory, shared);
            release_handle(memory, x[0]);
            return 0;
        }
        return bad_context;
    case Entry::Count:
        break;
    }
    return bad_attribute;
}

std::shared_ptr<Arm64HostGles::Storage> Arm64HostGles::make_storage(
    std::uint32_t width, std::uint32_t height, std::uint32_t format,
    std::span<const std::uint32_t> pixels, std::optional<SurfaceStore::SharedPages> shared) const
{
    if (!width || !height || width > maximum_target_dimension ||
        height > maximum_target_dimension)
        return nullptr;
    try {
        auto storage = std::make_shared<Storage>();
        storage->renderer = renderer_;
        storage->key = { allocate_gles_renderer_owner(), 1 };
        storage->iosurface = std::move(shared);
        if (!storage->iosurface) {
            storage->target = renderer_->create_surface(storage->key,
                { width, height, width * 4U, format }, pixels);
            if (!storage->target)
                return nullptr;
        }
        storage->width = width;
        storage->height = height;
        storage->internal_format = rgba8;
        return storage;
    } catch (const std::exception&) {
        return nullptr;
    }
}

std::shared_ptr<Arm64HostGles::Storage>* Arm64HostGles::bound_image(
    Context& context, std::uint32_t target)
{
    if (target == gles_abi::renderbuffer) {
        auto& buffers = sharegroups_.at(context.sharegroup).renderbuffers;
        const auto found = buffers.find(context.renderbuffer);
        return found != buffers.end() ? &found->second->storage : nullptr;
    }
    const auto slot = texture_binding(target);
    if (!slot || !context.bindings()[*slot])
        return nullptr;
    return &context.bindings()[*slot]->storage;
}

Arm64HostGles::SwapInvocation Arm64HostGles::swap_invocation(
    const Arm64State& cpu, std::uint32_t thread)
{
    return { thread, cpu.pc - 4U, cpu.sp, cpu.x[30], cpu.x[0], cpu.x[2] };
}

std::uint32_t Arm64HostGles::start_swap(AddressSpace64& memory, Context& context,
    const Arm64State& cpu, std::uint32_t thread, KernelSharedState* kernel)
{
    std::array<std::uint32_t, 3> words;
    if (!memory.copy_out(cpu.x[2], std::as_writable_bytes(std::span { words })))
        return bad_address;
    if (!kernel || !kernel->arm64_display)
        return bad_value;
    const auto id = swap_invocation(cpu, thread);
    auto& swap = pending_swap_.emplace(id, context, *kernel, words);
    swap.publication.surfaces = &kernel->arm64_display->surface_store();
    swap.publication.reserve(context);
    // Preserve ordering with private passes without a separate park/retry
    // before the export. Its FIFO completion covers every earlier pass.
    auto& group = sharegroups_.at(context.sharegroup);
    reap_private(group);
    if (!group.pending_private_draws.empty())
        swap.publication.private_tail = group.pending_private_draws.back().result->completion();
    if (!swap.publication.producer && !swap.publication.private_tail)
        return finish_swap();

    // Install all fallible bookkeeping before exposing a FIFO publication.
    // A failed allocation releases the reservation with its CPU drain intact.
    try {
        // The process has one host continuation. No other swap can use
        // this slot until it completes, even if older returns are consumed.
        swap_results_.reserve(swap_results_.size() + 1);
        wait_for_program(thread, context, [this] {
            const auto invocation = pending_swap_->invocation;
            auto status = bad_renderer;
            try {
                host_call_->blocked_on = pending_swap_->publication.pending();
                if (host_call_->blocked_on)
                    return false;
                status = finish_swap();
            } catch (const std::exception&) {
                // wait_for_program consumes exceptions. Retire this token
                // and return its error once instead of replaying the signal.
                cancel_pending_swap();
            }
            if (host_call_->thread)
                swap_results_.push_back({ invocation, status });
            return true;
        });
        host_call_->blocked_on = swap.publication.pending();
    } catch (...) {
        host_call_.reset();
        cancel_pending_swap();
        throw;
    }
    if (!host_call_->blocked_on) {
        host_call_.reset();
        return finish_swap();
    }
    if (arm64_perf_detail)
        ++arm64_perf_detail->swap_waits;
    return 0; // Dispatch leaves the SVC and the issuer's registers intact.
}

void Arm64HostGles::cancel_pending_swap()
{
    if (!pending_swap_)
        return;
    auto& swap = *pending_swap_;
    const auto [service, token, layer] = swap.words;
    record_gpu_failure(swap.context);
    {
        const std::lock_guard lock(swap.kernel.mach_mutex);
        kernel_iokit::display::fail_arm64_swap_locked(swap.kernel, service, token, layer);
    }
    pending_swap_.reset();
}

std::uint32_t Arm64HostGles::finish_swap()
try {
    auto& swap = *pending_swap_;
    const auto [service, token, layer] = swap.words;
    auto& kernel = swap.kernel;
    // No Mach lock spans FIFO work or scatter. Keep writers excluded until
    // the compositor has consumed the published image under the Mach lock.
    reap_private(sharegroups_.at(swap.context.sharegroup));
    if (!swap.publication.publish(swap.context)) {
        // Returning a GLI error alone leaves an unsignaled layer at the
        // front of the compositor queue, blocking every later frame.
        cancel_pending_swap();
        return bad_renderer;
    }
    std::uint32_t status;
    {
        const std::lock_guard lock(kernel.mach_mutex);
        status = kernel_iokit::display::signal_arm64_swap_locked(
            kernel, service, token, layer) == 0 ? 0U : bad_value;
    }
    pending_swap_.reset();
    return status;
} catch (const std::exception&) {
    cancel_pending_swap();
    return bad_renderer;
}

void Arm64HostGles::finish_swap_on_teardown()
{
    if (!pending_swap_)
        return;
    host_call_.reset();
    static_cast<void>(finish_swap());
}

std::uint32_t Arm64HostGles::set_integer(AddressSpace64& memory, Context& context,
    std::uint32_t parameter, std::uint64_t values, std::uint32_t pid,
    Arm64DisplayResources& display, KernelSharedState* kernel)
{
    if (parameter == 701) {
        const auto value = memory.read32(values);
        if (!value)
            return bad_address;
        context.parameters.insert_or_assign(parameter, *value);
        return 0;
    }
    if (parameter == eagl_gli::shared_es3_objects) {
        if (!memory.read32(values))
            return bad_address;
        // GLEngine enables this flag only when the context has ES3 support.
        // Host contexts currently implement ES2, so the flag stays clear.
        context.parameters.insert_or_assign(parameter, 0);
        return 0;
    }
    if (parameter == eagl_gli::context_priority) {
        const auto priority = memory.read32(values);
        if (!priority)
            return bad_address;
        if (*priority > 2)
            return bad_value;
        // High priority without the entitlement succeeds without changing the
        // context. The host executes this context's render work in FIFO order.
        if (*priority != 0 || allows_high_priority(kernel, pid))
            context.parameters.insert_or_assign(parameter, *priority);
        return 0;
    }
    if (parameter == eagl_gli::iosurface_orientation) {
        const auto target = memory.read32(values);
        if (!target)
            return bad_address;
        // The native selector resolves the bound image before reading the
        // flag. Texture views can use either the 2D or rectangle binding.
        if (!texture_binding(*target) && *target != gles_abi::renderbuffer)
            return 0;
        auto* image = bound_image(context, *target);
        if (!image || !*image)
            return 0;
        const auto invert = memory.read32(values + sizeof(std::uint32_t));
        if (!invert)
            return bad_address;
        // A zero invert flag puts the GL lower edge on the first surface row.
        const auto inverted_vertical = *invert == 0;
        if (!set_image_orientation(*image, inverted_vertical)) {
            record_gpu_failure(context);
            return bad_renderer;
        }
        return 0;
    }
    if (parameter != iosurface_attachment)
        return bad_attribute;
    std::array<std::uint32_t, 9> words;
    if (!memory.copy_out(values, std::as_writable_bytes(std::span { words })))
        return bad_address;
    return attach_surface(context, pid, display, words);
}

std::uint32_t Arm64HostGles::attach_surface(Context& context, std::uint32_t pid,
    Arm64DisplayResources& display, const std::array<std::uint32_t, 9>& words)
{
    if (words[7] != 0 || words[8] != 0)
        return bad_value;
    auto* image = bound_image(context, words[1]);
    if (!image)
        return bad_value;
    auto pages = display.retain_surface_pages(pid, words[0]);
    if (!pages)
        return bad_value;
    const auto& info = pages->mapping.metadata;
    const auto mask_bytes = surface_mask_bytes(info.pixel_format);
    if (words[3] != info.width || words[4] != info.height ||
        (mask_bytes ? words[1] == gles_abi::renderbuffer : !SurfaceStore::valid_shared_argb(*pages)) ||
        std::ranges::any_of(pages->pages, [](const auto& page) { return !page; }))
        return bad_value;
    // Rebinding replaces the view, not the backing. Any pending producer
    // retains its old Storage and publication callback until observation.
    const auto format = info.pixel_format;
    auto storage = make_storage(words[3], words[4], format, {}, std::move(pages));
    if (!storage)
        return bad_renderer;
    if (*image && !retire_image_view(*image))
        return bad_renderer;
    storage->deferred = display.deferred_surface(*storage->iosurface);
    if (mask_bytes)
        storage->internal_format =
            mask_bytes == 1 ? gles_abi::alpha : gles_abi::luminance_alpha;
    if (words[1] == gles_abi::renderbuffer) {
        auto& buffers = sharegroups_.at(context.sharegroup).renderbuffers;
        buffers.at(context.renderbuffer)->replace_storage(std::move(storage));
    } else {
        *image = std::move(storage);
    }
    return 0;
}

std::uint64_t Arm64HostGles::get_string(
    AddressSpace64& memory, Context& context, std::uint32_t name)
{
    // QuartzCore queries GLI's private extension list alongside GL_EXTENSIONS.
    // Expose an empty list until private extensions are implemented.
    constexpr auto private_extensions = 0x8a1eU;
    constexpr std::array names { 0x1f00U, 0x1f01U, 0x1f02U, 0x1f03U,
        shading_language_version, private_extensions };
    const auto found = std::ranges::find(names, name);
    if (found == names.end()) {
        set_error(context, gles_abi::invalid_enum);
        return 0;
    }
    const auto index = static_cast<std::size_t>(found - names.begin());
    const auto& limits = sharegroups_.at(context.sharegroup).limits;
    const bool shader_language = (name == shading_language_version || name == 0x1f03) && limits.has_value();
    auto& addresses = string_addresses_[shader_language];
    if (addresses[index] != 0)
        return addresses[index];

    const auto& guest = open_gles_guest_capabilities(OpenGlesGuestCapabilitySet::PowerVrG6430);
    std::string extensions;
    if (renderer_->supports_depth24())
        extensions = "GL_OES_depth24";
    if (renderer_->supports_depth24_stencil8()) {
        if (!extensions.empty())
            extensions += ' ';
        extensions += "GL_OES_packed_depth_stencil";
    }
    const auto supports = [&](Gl first, Gl last) {
        for (auto slot = static_cast<unsigned>(first); slot <= static_cast<unsigned>(last); ++slot)
            if (std::ranges::find(operations_, static_cast<Gl>(slot)) == operations_.end())
                return false;
        return true;
    };
    extensions += " GL_APPLE_texture_format_BGRA8888 GL_EXT_texture_rg GL_EXT_unpack_subimage";
    if (supports(Gl::BindVertexArrayOES, Gl::IsVertexArrayOES))
        extensions += " GL_OES_vertex_array_object";
    if (supports(Gl::DiscardFramebufferEXT, Gl::DiscardFramebufferEXT))
        extensions += " GL_EXT_discard_framebuffer";
    if (supports(Gl::ResolveMultisampleFramebufferAPPLE, Gl::ResolveMultisampleFramebufferAPPLE))
        extensions += " GL_APPLE_framebuffer_multisample";
    if (supports(Gl::PushGroupMarkerEXT, Gl::InsertEventMarkerEXT))
        extensions += " GL_EXT_debug_marker";
    if (supports(Gl::LabelObjectEXT, Gl::GetObjectLabelEXT))
        extensions += " GL_EXT_debug_label";
    if (limits) {
        if (supports(Gl::ProgramUniform1iEXT, Gl::ProgramUniformMatrix4fvEXT))
            extensions += " GL_EXT_separate_shader_objects";
        if (supports(Gl::CompressedTexImage2D, Gl::CompressedTexImage2D))
            extensions += " GL_IMG_texture_compression_pvrtc";
        if (limits->framebuffer_fetch)
            extensions += " GL_EXT_shader_framebuffer_fetch";
        if (limits->occlusion_query && supports(Gl::GenQueriesEXT, Gl::GetQueryivEXT))
            extensions += " GL_EXT_occlusion_query_boolean";
        if (limits->max_anisotropy > 1 && supports(Gl::TexParameterf, Gl::TexParameterf))
            extensions += " GL_EXT_texture_filter_anisotropic";
    }
    if (extensions.starts_with(' '))
        extensions.erase(0, 1);
    const std::array<std::string_view, names.size()> values {
        guest.vendor, guest.renderer, "OpenGL ES 2.0 iLEmu", extensions,
        shader_language ? "OpenGL ES GLSL ES 1.00 iLEmu" : "", ""
    };
    std::array<std::uint64_t, values.size()> offsets;
    std::string contents;
    for (std::size_t i = 0; i < values.size(); ++i) {
        offsets[i] = contents.size();
        contents.append(values[i]);
        contents += '\0';
    }

    constexpr auto page_size = AddressSpace64::user_page_size;
    constexpr auto read = MemoryPermission::Read;
    const auto address = memory.allocate(page_size, read, 0, page_size,
        { .maximum_permissions = read, .inheritance = VmInheritance::Copy });
    if (!address) {
        set_error(context, gles_abi::out_of_memory);
        return 0;
    }
    try {
        if (memory.copy_in(*address, std::as_bytes(std::span { contents }))) {
            for (std::size_t i = 0; i < offsets.size(); ++i)
                addresses[i] = *address + offsets[i];
            return addresses[index];
        }
    } catch (const std::bad_alloc&) {
        // Release the unpublished mapping on failure to populate it.
    }
    static_cast<void>(memory.unmap(*address, page_size));
    set_error(context, gles_abi::out_of_memory);
    return 0;
}

std::optional<std::size_t> Arm64HostGles::texture_binding(std::uint32_t target)
{
    if (target == gles_abi::texture_2d)
        return 0;
    if (target == gles_abi::texture_rectangle_apple)
        return 1;
    return std::nullopt;
}

void Arm64HostGles::set_texture_parameter(Context& context, Texture& texture,
    std::uint32_t parameter, std::uint32_t value)
{
    using namespace gles_abi;
    const bool rectangle = texture.target == texture_rectangle_apple;
    switch (parameter) {
    case texture_min_filter:
        if (value != nearest && value != linear && (rectangle ||
                value < nearest_mipmap_nearest || value > linear_mipmap_linear))
            return set_error(context, invalid_enum);
        texture.sampler.min_filter = value;
        return;
    case texture_mag_filter:
        if (value != nearest && value != linear)
            return set_error(context, invalid_enum);
        texture.sampler.mag_filter = value;
        return;
    case texture_wrap_s:
    case texture_wrap_t:
        if (value != clamp_to_edge && (rectangle || (value != repeat && value != mirrored_repeat)))
            return set_error(context, invalid_enum);
        (parameter == texture_wrap_s ? texture.sampler.wrap_s : texture.sampler.wrap_t) = value;
        return;
    case texture_max_anisotropy: {
        const auto level = std::bit_cast<std::int32_t>(value);
        if (level < 1)
            return set_error(context, invalid_value);
        texture.sampler.max_anisotropy = static_cast<float>(level);
        return;
    }
    default:
        return set_error(context, invalid_enum);
    }
}

void Arm64HostGles::get_integerv(AddressSpace64& memory, Context& context,
    std::uint32_t name, std::uint64_t output, Gl kind)
{
    using namespace gles_abi;
    constexpr std::uint32_t blend_destination_rgb = 0x80c8;
    constexpr std::uint32_t blend_source_rgb = 0x80c9;
    constexpr std::uint32_t blend_destination_alpha = 0x80ca;
    constexpr std::uint32_t blend_source_alpha = 0x80cb;
    constexpr std::uint32_t stencil_back_write_mask = 0x8ca5;
    constexpr std::uint32_t implementation_color_read_type = 0x8b9a;
    constexpr std::uint32_t implementation_color_read_format = 0x8b9b;
    std::array<std::uint32_t, 4> values { };
    std::size_t count = 1;
    const auto& state = context.raster;
    const auto& limits = sharegroups_.at(context.sharegroup).limits;
    const auto fb = context.framebuffers.find(context.framebuffer);
    const auto* frame = fb == context.framebuffers.end() ? nullptr : &fb->second;
    std::array<float, 4> floats {};
    bool real = false;
    switch (name) {
    case 0x0d50:
        values[0] = 4;
        break; // GL_SUBPIXEL_BITS
    case 0x0d56:
        if (frame && frame->depth && frame->depth->storage)
            values[0] = frame->depth->storage->internal_format == depth_component16 ? 16 : 24;
        break;
    case 0x0d57: values[0] = frame && frame->stencil && frame->stencil->storage ? 8 : 0; break;
    case max_samples_apple: values[0] = 4; break;
    case samples:
    case sample_buffers:
        if (frame && frame->color)
            values[0] = name == samples ? frame->color->samples : unsigned(frame->color->samples != 0);
        break;
    case maximum_vertex_attributes_query:
        values[0] = limits ? std::min<std::uint32_t>(limits->vertex_attributes, maximum_vertex_attributes) : 0;
        break;
    case maximum_varying_vectors: values[0] = limits ? limits->varying_vectors : 0; break;
    case maximum_fragment_uniform_vectors: values[0] = limits ? limits->fragment_uniform_vectors : 0; break;
    case maximum_vertex_uniform_vectors: values[0] = limits ? limits->vertex_uniform_vectors : 0; break;
    case maximum_cube_map_texture_size: values[0] = maximum_target_dimension; break;
    case maximum_texture_anisotropy: real = true; floats[0] = limits ? limits->max_anisotropy : 1; break;
    case array_buffer_binding: values[0] = context.array ? context.array->name : 0; break;
    case element_array_buffer_binding: values[0] = context.vao().elements ? context.vao().elements->name : 0; break;
    case vertex_array_binding_oes: values[0] = context.vao_name; break;
    case read_framebuffer_binding_apple: values[0] = context.read_framebuffer; break;
    case blend_equation_rgb: values[0] = state.blend_equation_rgb; break;
    case blend_equation_alpha: values[0] = state.blend_equation_alpha; break;
    case 0x8005: real = true; floats = context.blend_constant; count = 4; break;
    case 0x0c22:
        real = true;
        count = 4;
        for (unsigned j = 0; j < 4; ++j)
            floats[j] = float((context.color >> ((2U - j) % 4 * 8)) & 255) / 255;
        break;
    case line_width_query: real = true; floats[0] = state.line_width; break;
    case 0x8038: real = true; floats[0] = state.polygon_factor; break;
    case 0x2a00: real = true; floats[0] = state.polygon_units; break;
    case cull_face_mode: values[0] = state.cull_mode; break;
    case front_face_query: values[0] = state.front_face; break;
    case depth_range: real = true; count = 2; floats[1] = state.depth.range_far; break;
    case 0xb73: real = true; floats[0] = context.clear_depth; break;
    case 0xb74: values[0] = state.depth.function; break;
    case 0xb91: values[0] = context.clear_stencil; break;
    case 0xb92: values[0] = state.stencil_func_front; break;
    case 0xb93: values[0] = state.stencil_value_mask_front; break;
    case 0xb94: values[0] = state.stencil_fail_front; break;
    case 0xb95: values[0] = state.stencil_zfail_front; break;
    case 0xb96: values[0] = state.stencil_zpass_front; break;
    case 0xb97: values[0] = static_cast<std::uint32_t>(state.stencil_ref_front); break;
    case 0x8800: values[0] = state.stencil_func_back; break;
    case 0x8801: values[0] = state.stencil_fail_back; break;
    case 0x8802: values[0] = state.stencil_zfail_back; break;
    case 0x8803: values[0] = state.stencil_zpass_back; break;
    case 0x8ca3: values[0] = static_cast<std::uint32_t>(state.stencil_ref_back); break;
    case 0x8ca4: values[0] = state.stencil_value_mask_back; break;
    case pack_alignment: values[0] = context.pack_alignment; break;
    case unpack_alignment: values[0] = context.unpack.alignment; break;
    case unpack_row_length: values[0] = context.unpack.row_length; break;
    case unpack_skip_rows: values[0] = context.unpack.skip_rows; break;
    case unpack_skip_pixels: values[0] = context.unpack.skip_pixels; break;
    case unpack_row_bytes_apple: values[0] = context.unpack.row_bytes; break;
    case framebuffer_binding:
        values[0] = context.framebuffer;
        break;
    case renderbuffer_binding:
        values[0] = context.renderbuffer;
        break;
    case texture_binding_2d:
    case texture_binding_rectangle_apple: {
        const auto& bound = context.bindings()[name == texture_binding_2d ? 0 : 1];
        values[0] = bound ? bound->name : 0U;
        break;
    }
    case active_texture:
        values[0] = texture0 + static_cast<std::uint32_t>(context.active_unit);
        break;
    case maximum_texture_image_units:
    case maximum_combined_texture_image_units:
        values[0] = sharegroups_.at(context.sharegroup).programmable()
            ? static_cast<std::uint32_t>(programmable_texture_unit_count) : 1U;
        break;
    case maximum_vertex_texture_image_units:
        // The programmable bridge stages two-dimensional fragment samplers.
        values[0] = 0;
        break;
    case viewport_query:
    case scissor_box: {
        const auto& box =
            name == scissor_box ? context.scissor_rectangle : context.viewport;
        count = box.size();
        std::ranges::transform(box, values.begin(), [](auto component) {
            return std::bit_cast<std::uint32_t>(component);
        });
        break;
    }
    case color_write_mask:
        count = context.color_mask.size();
        std::ranges::copy(context.color_mask, values.begin());
        break;
    case scissor_test:
        values[0] = context.scissor;
        break;
    case dither:
        values[0] = context.dither_enabled;
        break;
    case blend:
        values[0] = context.blend_enabled;
        break;
    case blend_source_rgb:
    case blend_source_alpha:
        values[0] = name == blend_source_alpha && state.blend_alpha ? (*state.blend_alpha)[0] : context.blend_source;
        break;
    case blend_destination_rgb:
    case blend_destination_alpha:
        values[0] = name == blend_destination_alpha && state.blend_alpha ? (*state.blend_alpha)[1] : context.blend_destination;
        break;
    case depth_write_mask:
        values[0] = context.depth_mask;
        break;
    case stencil_write_mask:
        values[0] = context.stencil_front_mask;
        break;
    case stencil_back_write_mask:
        values[0] = context.stencil_back_mask;
        break;
    case maximum_texture_size:
    case maximum_renderbuffer_size:
    case maximum_rectangle_texture_size_apple:
        values[0] = maximum_target_dimension;
        break;
    case maximum_viewport_dimensions:
        count = 2;
        values[0] = values[1] = maximum_target_dimension;
        break;
    case implementation_color_read_type:
        values[0] = unsigned_byte;
        break;
    case implementation_color_read_format:
        values[0] = rgba;
        break;
    case current_program:
        values[0] = context.program;
        break;
    case shader_compiler:
        values[0] = sharegroups_.at(context.sharegroup).programmable();
        break;
    default:
        if (const auto enabled = context.enabled(name))
            values[0] = *enabled;
        else
            return set_error(context, invalid_enum);
    }
    if (kind == Gl::GetBooleanv) {
        std::array<std::uint8_t, 4> flags {};
        for (std::size_t j = 0; j < count; ++j)
            flags[j] = real ? floats[j] != 0 : values[j] != 0;
        if (!memory.write(output, std::as_bytes(std::span { flags }.first(count))))
            set_error(context, invalid_value);
        return;
    }
    for (std::size_t j = 0; j < count; ++j) {
        if (kind == Gl::GetFloatv)
            values[j] = std::bit_cast<std::uint32_t>(real ? floats[j] : float(std::bit_cast<std::int32_t>(values[j])));
        else if (real) {
            const double scale = name == 0x8005 || name == 0xc22 || name == 0xb73 || name == depth_range ? INT32_MAX : 1;
            const auto value = std::isnan(floats[j]) ? 0.0 : std::round(floats[j] * scale);
            values[j] = static_cast<std::uint32_t>(static_cast<std::int32_t>(
                std::clamp(value, double(INT32_MIN), double(INT32_MAX))));
        }
    }
    // GLint remains a 32-bit user value in the LP64 ABI.
    if (output == 0 || !memory.write(output, std::as_bytes(std::span { values }.first(count))))
        set_error(context, invalid_value);
}

void Arm64HostGles::ErrorState::record(std::uint64_t order, std::uint32_t value, bool gpu_failure)
{
    const std::lock_guard lock { mutex };
    failed |= gpu_failure;
    if (!code || order < sequence) {
        sequence = order;
        code = value;
    }
}

std::uint32_t Arm64HostGles::ErrorState::take()
{
    const std::lock_guard lock { mutex };
    sequence = 0;
    failed = false;
    return std::exchange(code, 0);
}

bool Arm64HostGles::ErrorState::failed_work() const
{
    const std::lock_guard lock { mutex };
    return failed;
}

std::uint32_t Arm64HostGles::ErrorState::load() const
{
    const std::lock_guard lock { mutex };
    return code;
}

void Arm64HostGles::set_error(Context& context, std::uint32_t error)
{
    context.error->record(context.next_error_sequence++, error);
}

void Arm64HostGles::record_gpu_failure(Context& context, std::uint32_t error)
{
    context.error->record_gpu_failure(context.next_error_sequence++, error);
}

bool Arm64HostGles::wait_before_cpu_access(Context& context, std::uint32_t thread)
{
    if (!context.server_wait)
        return false;
    if (context.server_wait->ready()) {
        context.server_wait.reset();
        // The private ledger owns error ordering, including failed waits.
        reap_private(sharegroups_.at(context.sharegroup));
        return false;
    }
    wait_for_program(thread, context, [&context] {
        if (!context.server_wait->ready())
            return false;
        context.server_wait.reset();
        return true;
    });
    host_call_->blocked_on = context.server_wait;
    host_call_->retry_instruction = true;
    return true;
}

void Arm64HostGles::report_slot(std::uint32_t pid, std::size_t slot)
{
    if (output_ && !reported_slots_.test(slot)) {
        reported_slots_.set(slot);
        output_->marker("[gles] ARM64 host unimplemented slot=" + std::to_string(slot) +
                        " pid=" + std::to_string(pid));
    }
}

void Arm64HostGles::report_entry(std::uint32_t pid, Entry entry,
    std::uint64_t result, std::uint32_t parameter)
{
    if (!output_)
        return;
    if (entry == Entry::Choose || entry == Entry::Create || entry == Entry::CreateWithShared) {
        const auto index = (entry == Entry::Choose ? 0U : 2U) + (result == 0 ? 0U : 1U);
        if (!reported_context_results_.test(index)) {
            reported_context_results_.set(index);
            output_->marker(std::string { "[gles] ARM64 host " } +
                (entry == Entry::Choose ? "choose_pixel_format" : "create_context") +
                " result=" + std::to_string(result) + " pid=" + std::to_string(pid));
        }
    } else if ((entry == Entry::GetInteger || entry == Entry::SetInteger) &&
               result == bad_attribute && reported_parameters_.size() < 32 &&
               reported_parameters_.emplace(entry, parameter).second) {
        output_->marker(std::string { "[gles] ARM64 host unimplemented " } +
            (entry == Entry::GetInteger ? "get" : "set") + " parameter=" +
            std::to_string(parameter) + " pid=" + std::to_string(pid));
    }
}

void Arm64HostGles::gl(AddressSpace64& memory, Arm64State& cpu,
    Context& context, Gl operation, std::uint32_t thread, Arm64DisplayResources& display)
{
    using namespace gles_abi;
    const auto arg = [&](std::size_t index) { return static_cast<std::uint32_t>(cpu.x[index]); };
    const auto integer = [&](std::size_t index) { return std::bit_cast<std::int32_t>(arg(index)); };
    auto& group = sharegroups_.at(context.sharegroup);
    if (operation >= Gl::BindBuffer && operation < Gl::GenerateMipmap && operation != Gl::BlendFuncSeparate)
        return state_gl(memory, cpu, context, operation, thread, display);
    if (operation >= Gl::ActiveTexture && operation < Gl::Count && operation != Gl::BlendFuncSeparate &&
        operation != Gl::DrawArrays && operation != Gl::DrawElements &&
        operation != Gl::BlendFunc && operation != Gl::BlendColor &&
        operation != Gl::PixelStore)
        return program_gl(memory, cpu, context, operation, thread, display);
    switch (operation) {
    case Gl::GenTextures:
    case Gl::DeleteTextures: {
        const auto count = integer(1);
        if (count < 0)
            return set_error(context, invalid_value);
        if (count == 0)
            return;
        const auto pointer = cpu.x[2];
        const bool generate = operation == Gl::GenTextures;
        if (!pointer || !memory.accessible(pointer, std::uint64_t { arg(1) } * 4U,
                generate ? MemoryPermission::Write : MemoryPermission::Read))
            return set_error(context, invalid_value);
        for (std::int32_t i = 0; i < count; ++i) {
            const auto entry = pointer + static_cast<std::uint64_t>(i) * 4U;
            if (generate) {
                while (!group.next_texture || group.textures.contains(group.next_texture))
                    ++group.next_texture;
                const auto name = group.next_texture++;
                group.textures.try_emplace(name);
                if (!memory.write32(entry, name)) {
                    group.textures.erase(name);
                    return set_error(context, invalid_value);
                }
                continue;
            }
            const auto name = memory.read32(entry);
            if (!name)
                return set_error(context, invalid_value);
            if (const auto it = group.textures.find(*name); it != group.textures.end() &&
                it->second && !retire_image_view(it->second->storage))
                return record_gpu_failure(context);
            const auto texture = group.textures.extract(*name);
            if (texture.empty() || !texture.mapped())
                continue;
            for (auto& unit : context.texture_units) {
                for (auto& bound : unit) {
                    if (bound == texture.mapped())
                        bound.reset();
                }
            }
            group.sampled_textures.erase_texture(*name);
            if (auto fb = context.framebuffers.find(context.framebuffer);
                fb != context.framebuffers.end() && fb->second.color_texture == texture.mapped())
                fb->second.color_texture.reset();
        }
        return;
    }
    case Gl::BindTexture: {
        const auto binding = texture_binding(arg(1));
        if (!binding)
            return set_error(context, invalid_enum);
        if (arg(2) == 0) {
            context.bindings()[*binding].reset();
            return;
        }
        if (const auto found = group.textures.find(arg(2));
            found != group.textures.end() && found->second) {
            if (found->second->target != arg(1))
                return set_error(context, invalid_operation);
            context.bindings()[*binding] = found->second;
        } else {
            auto texture = std::make_shared<Texture>(Texture { arg(2), arg(1),
                GlesSamplerState::from_parameters({}, *binding == 1), {} });
            group.textures.insert_or_assign(arg(2), texture);
            context.bindings()[*binding] = std::move(texture);
        }
        return;
    }
    case Gl::PixelStore: {
        const auto name = arg(1);
        const auto value = arg(2);
        std::uint32_t* destination;
        switch (name) {
        case pack_alignment: destination = &context.pack_alignment; break;
        case unpack_alignment: destination = &context.unpack.alignment; break;
        case unpack_row_length: destination = &context.unpack.row_length; break;
        case unpack_skip_rows: destination = &context.unpack.skip_rows; break;
        case unpack_skip_pixels: destination = &context.unpack.skip_pixels; break;
        case unpack_row_bytes_apple: destination = &context.unpack.row_bytes; break;
        default: return set_error(context, invalid_enum);
        }
        if (integer(2) < 0 || ((name == pack_alignment || name == unpack_alignment) &&
                                  !valid_gles_pixel_alignment(value)))
            return set_error(context, invalid_value);
        *destination = value;
        return;
    }
    case Gl::TexParameter: {
        const auto binding = texture_binding(arg(1));
        if (!binding)
            return set_error(context, invalid_enum);
        const auto& texture = context.bindings()[*binding];
        if (!texture)
            return set_error(context, invalid_operation);
        return set_texture_parameter(context, *texture, arg(2), arg(3));
    }
    case Gl::BindFramebuffer:
        if (arg(1) != framebuffer && arg(1) != read_framebuffer_apple && arg(1) != draw_framebuffer_apple)
            return set_error(context, invalid_enum);
        if (arg(2))
            context.framebuffers.try_emplace(arg(2));
        if (arg(1) != read_framebuffer_apple)
            context.framebuffer = arg(2);
        if (arg(1) != draw_framebuffer_apple)
            context.read_framebuffer = arg(2);
        return;
    case Gl::BindRenderbuffer:
        if (arg(1) != renderbuffer)
            return set_error(context, invalid_enum);
        if (arg(2) && !group.renderbuffers.contains(arg(2)))
            group.renderbuffers.emplace(arg(2), std::make_shared<Renderbuffer>());
        context.renderbuffer = arg(2);
        return;
    case Gl::GenFramebuffers:
    case Gl::GenRenderbuffers: {
        const auto count = integer(1);
        if (count < 0)
            return set_error(context, invalid_value);
        if (count == 0)
            return;
        if (!memory.accessible(cpu.x[2], std::uint64_t { arg(1) } * 4U,
                MemoryPermission::Write))
            return set_error(context, invalid_operation);
        const auto allocate_names = [&](auto& objects, std::uint32_t& next, auto make) {
            for (std::uint32_t i = 0; i < arg(1); ++i) {
                while (next && objects.contains(next))
                    ++next;
                if (!next) {
                    set_error(context, out_of_memory);
                    return;
                }
                objects.emplace(next, make());
                if (!memory.write32(cpu.x[2] + std::uint64_t { i } * 4U, next++)) {
                    set_error(context, invalid_operation);
                    return;
                }
            }
        };
        if (operation == Gl::GenFramebuffers)
            allocate_names(context.framebuffers, context.next_framebuffer, [] { return Framebuffer { }; });
        else
            allocate_names(group.renderbuffers, group.next_renderbuffer,
                [] { return std::make_shared<Renderbuffer>(); });
        return;
    }
    case Gl::DeleteFramebuffers:
    case Gl::DeleteRenderbuffers: {
        if (integer(1) < 0)
            return set_error(context, invalid_value);
        for (std::uint32_t i = 0; i < arg(1); ++i) {
            const auto name = memory.read32(cpu.x[2] + std::uint64_t { i } * 4U);
            if (!name)
                return set_error(context, invalid_operation);
            if (operation == Gl::DeleteFramebuffers) {
                // Pending draws retain their storage independently of FBO
                // membership, including after detach or framebuffer deletion.
                context.framebuffers.erase(*name);
                if (context.read_framebuffer == *name)
                    context.read_framebuffer = 0;
                if (context.framebuffer == *name)
                    context.framebuffer = 0;
            } else if (const auto found = group.renderbuffers.find(*name);
                       found != group.renderbuffers.end()) {
                if (found->second->window && (wait_for_image(context, thread, found->second->storage) ||
                        release_window(memory, cpu, thread, found->second)))
                    return;
                if (!retire_image_view(found->second->storage))
                    return record_gpu_failure(context);
                if (context.renderbuffer == *name)
                    context.renderbuffer = 0;
                if (auto fb = context.framebuffers.find(context.framebuffer);
                    fb != context.framebuffers.end()) {
                    if (fb->second.color == found->second)
                        fb->second.color.reset();
                    if (fb->second.depth == found->second)
                        fb->second.depth.reset();
                    if (fb->second.stencil == found->second)
                        fb->second.stencil.reset();
                }
                group.renderbuffers.erase(found);
            }
        }
        return;
    }
    case Gl::FramebufferRenderbuffer: {
        if ((arg(1) != framebuffer && arg(1) != read_framebuffer_apple && arg(1) != draw_framebuffer_apple) ||
            (arg(2) != color_attachment0 && arg(2) != depth_attachment &&
                arg(2) != stencil_attachment) ||
            arg(3) != renderbuffer)
            return set_error(context, invalid_enum);
        const auto fb = context.framebuffers.find(arg(1) == read_framebuffer_apple ? context.read_framebuffer : context.framebuffer);
        if (fb == context.framebuffers.end())
            return set_error(context, invalid_operation);
        auto& attachment = arg(2) == depth_attachment ? fb->second.depth
            : arg(2) == stencil_attachment ? fb->second.stencil : fb->second.color;
        if (arg(4) == 0)
            attachment.reset();
        else if (const auto rb = group.renderbuffers.find(arg(4)); rb != group.renderbuffers.end())
            attachment = rb->second;
        else
            return set_error(context, invalid_operation);
        if (arg(2) == color_attachment0)
            fb->second.color_texture.reset();
        return;
    }
    case Gl::FramebufferTexture: {
        if ((arg(1) != framebuffer && arg(1) != read_framebuffer_apple && arg(1) != draw_framebuffer_apple) || arg(2) != color_attachment0)
            return set_error(context, invalid_enum);
        const auto fb = context.framebuffers.find(arg(1) == read_framebuffer_apple ? context.read_framebuffer : context.framebuffer);
        if (fb == context.framebuffers.end())
            return set_error(context, invalid_operation);
        std::shared_ptr<Texture> texture;
        if (arg(4) != 0) {
            if (!texture_binding(arg(3)))
                return set_error(context, invalid_enum);
            if (arg(5) != 0)
                return set_error(context, invalid_value);
            const auto found = group.textures.find(arg(4));
            if (found == group.textures.end() || !found->second || found->second->target != arg(3))
                return set_error(context, invalid_operation);
            texture = found->second;
        }
        fb->second.color.reset();
        fb->second.color_texture = std::move(texture);
        return;
    }
    case Gl::RenderbufferStorage:
    case Gl::RenderbufferStorageMultisample: {
        const bool multi = operation == Gl::RenderbufferStorageMultisample;
        const auto count = multi ? arg(2) : 0U;
        if (count > 4)
            return set_error(context, invalid_value);
        const auto format = arg(multi ? 3 : 2);
        const auto width = arg(multi ? 4 : 3), height = arg(multi ? 5 : 4);
        const bool color = format == rgba8 || format == 0x8d62 || format == 0x8056 || format == 0x8057;
        const bool depth_only = format == depth_component24 || format == depth_component16;
        if (arg(1) != renderbuffer || (!color && !depth_only &&
                format != stencil_index8 && format != depth24_stencil8))
            return set_error(context, invalid_enum);
        const auto rb = group.renderbuffers.find(context.renderbuffer);
        if (rb == group.renderbuffers.end())
            return set_error(context, invalid_operation);
        if (width > maximum_target_dimension ||
            height > maximum_target_dimension)
            return set_error(context, invalid_value);
        if ((depth_only && !renderer_->supports_depth24()) ||
            (format == stencil_index8 && !renderer_->supports_stencil8()) ||
            (format == depth24_stencil8 && !renderer_->supports_depth24_stencil8()))
            return set_error(context, invalid_enum);
        if (rb->second->window && (wait_for_image(context, thread, rb->second->storage) ||
                release_window(memory, cpu, thread, rb->second)))
            return;
        if (!retire_image_view(rb->second->storage))
            return record_gpu_failure(context);
        std::shared_ptr<Storage> storage;
        if (width && height && !color) {
            storage = std::make_shared<Storage>();
            if (depth_only) {
                storage->depth = renderer_->create_depth24(width, height);
            } else if (format == stencil_index8) {
                storage->stencil = renderer_->create_stencil8(width, height);
            } else {
                auto packed = renderer_->create_depth24_stencil8(width, height);
                storage->depth = std::move(packed.depth);
                storage->stencil = std::move(packed.stencil);
            }
            if ((format != stencil_index8 && !storage->depth) ||
                (!depth_only && !storage->stencil))
                return set_error(context, out_of_memory);
            storage->width = width;
            storage->height = height;
        } else if (width && height) {
            storage = make_storage(width, height, surface_pixel_format_bgra);
            if (!storage)
                return set_error(context, out_of_memory);
        }
        if (storage)
            storage->internal_format = format;
        rb->second->replace_storage(std::move(storage));
        rb->second->samples = count;
        rb->second->depth_clears.reset();
        rb->second->stencil_clears.reset();
        return;
    }
    case Gl::RenderbufferParameter: {
        if (arg(1) != renderbuffer)
            return set_error(context, invalid_enum);
        const auto rb = group.renderbuffers.find(context.renderbuffer);
        if (rb == group.renderbuffers.end())
            return set_error(context, invalid_operation);
        const auto& storage = rb->second->storage;
        std::uint32_t value;
        switch (arg(2)) {
        case renderbuffer_samples_apple: value = rb->second->samples; break;
        case 0x8d42: value = storage ? storage->width : 0; break;
        case 0x8d43: value = storage ? storage->height : 0; break;
        case 0x8d44: value = storage ? storage->internal_format : rgba8; break;
        case 0x8d50: value = storage && storage->depth ? (storage->internal_format == depth_component16 ? 16 : 24) : 0; break;
        case 0x8d51: value = storage && storage->stencil ? 8 : 0; break;
        default: return set_error(context, invalid_enum);
        }
        if (!memory.write32(cpu.x[3], value))
            set_error(context, invalid_operation);
        return;
    }
    case Gl::ClearColor:
        context.color = (channel(cpu.v[3][0]) << 24U) | (channel(cpu.v[0][0]) << 16U) |
                        (channel(cpu.v[1][0]) << 8U) | channel(cpu.v[2][0]);
        return;
    case Gl::ClearDepth: {
        const auto value = std::bit_cast<float>(static_cast<std::uint32_t>(cpu.v[0][0]));
        context.clear_depth = std::isnan(value) ? 0.0F : std::clamp(value, 0.0F, 1.0F);
        return;
    }
    case Gl::DepthMask:
        context.depth_mask = static_cast<std::uint8_t>(arg(1)) != 0;
        return;
    case Gl::ClearStencil:
        context.clear_stencil = static_cast<std::uint8_t>(arg(1));
        return;
    case Gl::StencilMask:
        context.stencil_front_mask = context.stencil_back_mask = arg(1);
        return;
    case Gl::StencilMaskSeparate: {
        constexpr std::uint32_t front = 0x0404;
        constexpr std::uint32_t back = 0x0405;
        constexpr std::uint32_t front_and_back = 0x0408;
        const auto face = arg(1);
        if (face != front && face != back && face != front_and_back)
            return set_error(context, invalid_enum);
        if (face != back)
            context.stencil_front_mask = arg(2);
        if (face != front)
            context.stencil_back_mask = arg(2);
        return;
    }
    case Gl::Enable:
    case Gl::Disable:
        switch (arg(1)) {
        case 0xb71: context.raster.depth.test = operation == Gl::Enable; return;
        case 0xb90: context.raster.stencil_test = operation == Gl::Enable; return;
        case cull_face: context.raster.cull_enabled = operation == Gl::Enable; return;
        case polygon_offset_fill: context.polygon_offset = operation == Gl::Enable; return;
        case dither:
            context.dither_enabled = operation == Gl::Enable;
            return;
        case blend:
            context.blend_enabled = operation == Gl::Enable;
            return;
        case scissor_test:
            context.scissor = operation == Gl::Enable;
            return;
        default:
            return set_error(context, invalid_enum);
        }
    case Gl::BlendColor:
        for (std::size_t i = 0; i < context.blend_constant.size(); ++i)
            context.blend_constant[i] = clamped_channel(cpu.v[i][0]);
        return;
    case Gl::BlendFuncSeparate:
    case Gl::BlendFunc: {
        const auto source = arg(1);
        const auto destination = arg(2);
        if (!valid_blend_factor(source, true) || !valid_blend_factor(destination, false))
            return set_error(context, invalid_enum);
        const auto color = [](auto v) { return v == 0x8001 || v == 0x8002; };
        const auto alpha_factor = [](auto v) { return v == 0x8003 || v == 0x8004; };
        if ((color(source) && alpha_factor(destination)) || (color(destination) && alpha_factor(source)))
            return set_error(context, invalid_operation);
        if (operation == Gl::BlendFuncSeparate) {
            if (!valid_blend_factor(arg(3), true) || !valid_blend_factor(arg(4), false))
                return set_error(context, invalid_enum);
            context.raster.blend_alpha = std::array { arg(3), arg(4) };
        } else {
            context.raster.blend_alpha.reset();
        }
        context.blend_source = source;
        context.blend_destination = destination;
        return;
    }
    case Gl::ColorMask:
        std::ranges::transform(std::span { cpu.x }.subspan(1, context.color_mask.size()),
            context.color_mask.begin(),
            [](auto word) { return static_cast<std::uint8_t>(word) != 0; });
        return;
    case Gl::GetError:
        if (!publish_context(context, true))
            record_gpu_failure(context);
        cpu.x[0] = context.error->take();
        return;
    case Gl::GetString: {
        const auto name = arg(1);
        cpu.x[0] = 0;
        cpu.x[0] = get_string(memory, context, name);
        return;
    }
    case Gl::GetIntegerv:
        return get_integerv(memory, context, arg(1), cpu.x[2]);
    case Gl::Scissor:
        if (integer(3) < 0 || integer(4) < 0)
            return set_error(context, invalid_value);
        context.scissor_rectangle = { integer(1), integer(2), integer(3),
            integer(4) };
        return;
    case Gl::Viewport:
        if (integer(3) < 0 || integer(4) < 0)
            return set_error(context, invalid_value);
        context.viewport = { integer(1), integer(2),
            std::min(integer(3), static_cast<std::int32_t>(maximum_target_dimension)),
            std::min(integer(4), static_cast<std::int32_t>(maximum_target_dimension)) };
        return;
    case Gl::Count:
        return set_error(context, invalid_operation);
    default:
        break;
    }

    if (operation == Gl::Flush) {
        auto& worker = group.worker;
        if (worker && worker->needs_flush()) {
            if (auto ticket = worker->enqueue_flush()) {
                pipeline_tail_ = ticket->completion();
                context.program_flushes.emplace_back(ticket->completion(), context.next_error_sequence++);
                prefetch_cpu_image(context);
            } else {
                record_gpu_failure(context);
            }
        }
        // FD imports and exports submit their own Vulkan commands, as do
        // private clear encoders. No fixed command stream is left to flush
        // on the guest thread, even if the FIFO is still issuing those jobs.
        if (group.fd_targets)
            return;
        const auto fb = context.framebuffers.find(context.framebuffer);
        const auto target = fb == context.framebuffers.end() ? nullptr : fb->second.color_storage();
        if (target && !target->iosurface && target->target && !renderer_->flush(target->key))
            record_gpu_failure(context);
        return;
    }
    const bool use_read_framebuffer = operation == Gl::ReadPixels ||
        (operation == Gl::FramebufferStatus && arg(1) == read_framebuffer_apple);
    const auto buffer = context.framebuffers.find(use_read_framebuffer ? context.read_framebuffer : context.framebuffer);
    const auto* attachments = buffer == context.framebuffers.end() ? nullptr : &buffer->second;
    const bool has_color = attachments && (attachments->color || attachments->color_texture);
    const auto target = attachments ? attachments->color_storage() : nullptr;
    const auto depth = attachments && attachments->depth ? attachments->depth->storage : nullptr;
    const auto stencil = attachments && attachments->stencil ? attachments->stencil->storage : nullptr;
    const bool non_color_texture = target && attachments->color_texture &&
        (target->internal_format == alpha || target->internal_format == luminance ||
            target->internal_format == luminance_alpha);
    constexpr std::uint32_t missing_attachment = 0x8cd7;
    constexpr std::uint32_t incomplete_dimensions = 0x8cd9;
    auto status = framebuffer_complete;
    if (!attachments || (!has_color && !attachments->depth && !attachments->stencil)) {
        status = missing_attachment;
    } else if ((has_color && (!target || !target->has_color())) || non_color_texture ||
               (attachments->depth && (!depth || !depth->depth)) ||
               (attachments->stencil && (!stencil || !stencil->stencil))) {
        status = framebuffer_incomplete_attachment;
    } else {
        const auto& base = target ? target : depth ? depth : stencil;
        const auto mismatched = [&](const auto& storage) {
            return storage && (base->width != storage->width || base->height != storage->height);
        };
        const auto count = attachments->color ? attachments->color->samples
            : attachments->color_texture ? 0U
            : attachments->depth ? attachments->depth->samples : attachments->stencil->samples;
        if (mismatched(depth) || mismatched(stencil))
            status = incomplete_dimensions;
        else if ((depth && attachments->depth->samples != count) ||
                 (stencil && attachments->stencil->samples != count))
            status = 0x8d56; // GL_FRAMEBUFFER_INCOMPLETE_MULTISAMPLE_APPLE
    }
    if (operation == Gl::FramebufferStatus) {
        if (arg(1) != framebuffer && arg(1) != draw_framebuffer_apple && arg(1) != read_framebuffer_apple) {
            cpu.x[0] = 0;
            return set_error(context, invalid_enum);
        }
        cpu.x[0] = status;
        return;
    }
    constexpr std::uint32_t invalid_framebuffer_operation = 0x0506;
    if (status != framebuffer_complete)
        return set_error(context, invalid_framebuffer_operation);
    if (operation == Gl::DrawArrays || operation == Gl::DrawElements) {
        if (!target)
            return set_error(context, invalid_operation);
        if (target->iosurface && wait_before_surface_write(context, thread, target))
            return;
        return draw_program(memory, cpu, context, thread, display, target,
            operation == Gl::DrawElements);
    }
    try {
        DisplayFrame frame;
        const auto read_color_frame = [&] {
            const Arm64Timer read { Arm64Phase::Readback, operation != Gl::ReadPixels };
            if (!target->iosurface)
                return renderer_->read_surface(*target->target, frame);
            // Both tiled and linear IOSurfaces expose canonical guest rows.
            auto shared = SurfaceStore::read_shared_argb(*target->iosurface);
            if (!shared)
                return false;
            frame.width = target->width;
            frame.height = target->height;
            frame.pixels = std::move(*shared);
            return true;
        };
        if (operation == Gl::Clear) {
            const auto mask = arg(1);
            const bool clear_color = target && (mask & color_buffer_bit) != 0 &&
                                     std::ranges::any_of(context.color_mask,
                                         [](bool bit) { return bit; });
            const bool clear_depth = depth && context.depth_mask && (mask & depth_buffer_bit) != 0;
            const auto stencil_mask = static_cast<std::uint8_t>(context.stencil_front_mask);
            const bool clear_stencil = stencil && stencil_mask &&
                (mask & stencil_buffer_bit) != 0;
            if ((mask & ~(color_buffer_bit | depth_buffer_bit | stencil_buffer_bit)) != 0)
                return set_error(context, invalid_value);
            if (!clear_color && !clear_depth && !clear_stencil)
                return;
            const auto& extent = target ? target : depth ? depth : stencil;
            const HostRectangle full { 0, 0, extent->width, extent->height };
            const auto area =
                context.scissor
                    ? clip_scissor(context.scissor_rectangle, full.width,
                          full.height, extent->inverted_vertical)
                    : full;
            if (!area.width || !area.height)
                return;
            if (clear_color && target->iosurface && wait_before_surface_write(context, thread, target))
                return;
            // EGL replays only clears newer than the target's attachment generation.
            // Keep snapshots immutable for packets already admitted to the FIFO.
            std::optional<std::array<std::int32_t, 4>> clear_box;
            if (context.scissor)
                clear_box = context.scissor_rectangle;
            const auto remember = [&](auto& history, auto clear, bool full_mask) {
                using List = typename std::remove_reference_t<decltype(history)>::element_type;
                clear.generation = history && !history->empty() ? history->back().generation + 1 : 1;
                if (!history)
                    history = std::make_shared<List>();
                else if (!history.unique())
                    history = std::make_shared<List>(*history);
                if (!clear_box && full_mask)
                    history->clear();
                history->push_back(clear);
            };
            if (clear_depth)
                remember(attachments->depth->depth_clears, GlesDepthClear { 0, context.clear_depth, clear_box }, true);
            if (clear_stencil)
                remember(attachments->stencil->stencil_clears,
                    GlesStencilClear { 0, context.clear_stencil, stencil_mask, clear_box }, stencil_mask == 255);
            GlesAttachmentClear planes;
            if (clear_depth) {
                planes.depth = depth->depth;
                planes.depth_value = context.clear_depth;
            }
            if (clear_stencil) {
                planes.stencil = stencil->stencil;
                planes.stencil_value = context.clear_stencil;
                planes.stencil_mask = stencil_mask;
            }
            if (area != full)
                planes.region = area;
            if (!clear_color || !target->iosurface)
                return clear_private(context, thread, clear_color ? target : nullptr, area, planes);
            if (defer_clear(context, thread, display, target, area, planes))
                return;
            if (wait_before_cpu_access(context, thread) || wait_for_image(context, thread, target))
                return;
            // Even a wrapped color buffer can share planes with queued
            // private or deferred clears. All plane writes use one FIFO.
            if (planes.depth || planes.stencil)
                clear_private(context, thread, nullptr, area, planes);
            if (std::ranges::all_of(
                    context.color_mask, [](bool bit) { return bit; })) {
                if (!target->ensure_publication_target())
                    return record_gpu_failure(context, out_of_memory);
                const auto& shared = *target->iosurface;
                SurfaceCpuAccessSet access;
                if (!SurfaceStore::pin_shared_argb_access(shared, access))
                    return record_gpu_failure(context);
                auto* tracker = SurfaceStore::shared_page_tracker(shared);
                auto generation = tracker ? tracker->generation() : std::nullopt;
                // ClearColor already packed the rounded channels as ARGB.
                // The store handles guest channel order, pitch and offset.
                auto baseline = area != full && generation &&
                        generation == target->resident_surface_generation
                    ? target->resident_cpu_frame.lock() : nullptr;
                std::optional<std::uint64_t> published_generation;
                const auto publish = [&] {
                    return display.fill_retained_surface_argb(shared, context.color,
                        area, &published_generation);
                };
                if (baseline) {
                    auto retained = target->target->replace_cpu_retained_region(
                        area, {}, std::move(baseline), publish, context.color);
                    if (!retained)
                        return record_gpu_failure(context);
                    target->resident_cpu_frame = retained;
                } else {
                    if (!publish())
                        return record_gpu_failure(context);
                    std::vector<std::uint32_t> pixels;
                    if (area == full) {
                        pixels.assign(std::size_t { area.width } * area.height, context.color);
                    } else {
                        // An alias may have changed the untouched rows.
                        if (!read_color_frame())
                            return record_gpu_failure(context);
                        pixels = std::move(frame.pixels);
                    }
                    target->resident_cpu_frame =
                        target->target->replace_cpu_retained(std::move(pixels));
                }
                if (published_generation)
                    SurfaceStore::cache_published_argb_frame(shared, *published_generation,
                        target->resident_cpu_frame.lock());
                // Count only our publication. Any racing write invalidates
                // this baseline, and EGL must upload the new clear.
                if (generation)
                    ++*generation;
                target->resident_surface_generation = generation;
                target->resident_page_generations.clear();
                target->resident_draw_sequence = 0;
                return;
            } else {
                if (!read_color_frame())
                    return record_gpu_failure(context);
                // The box has already been transformed to host row coordinates.
                const std::array box { area.x, area.y,
                    static_cast<std::int32_t>(area.width),
                    static_cast<std::int32_t>(area.height) };
                clear_gles_frame(
                    frame, context.color, context.color_mask, box, true);
            }
            if (!display.write_retained_surface_argb(
                    *target->iosurface, frame.pixels, area))
                return record_gpu_failure(context);
            return;
        }
        if (!target)
            return set_error(context, invalid_operation);
        if (arg(5) != rgba || arg(6) != unsigned_byte)
            return set_error(context, invalid_enum);
        if (integer(3) < 0 || integer(4) < 0 || integer(1) < 0 || integer(2) < 0 ||
            std::uint64_t { arg(1) } + arg(3) > target->width ||
            std::uint64_t { arg(2) } + arg(4) > target->height)
            return set_error(context, invalid_value);
        if (!arg(3) || !arg(4))
            return;
        if (wait_for_image(context, thread, target))
            return;
        if (!read_color_frame())
            return record_gpu_failure(context);
        const auto row_bytes = std::size_t { arg(3) } * 4U;
        const auto alignment = std::size_t { context.pack_alignment };
        const auto stride = (row_bytes + alignment - 1U) & ~(alignment - 1U);
        const auto output = cpu.x[7];
        if (!memory.accessible(output, stride * (arg(4) - 1U) + row_bytes,
                MemoryPermission::Write))
            return set_error(context, invalid_operation);
        std::vector<std::byte> pixels(row_bytes * arg(4));
        for (std::uint32_t y = 0; y < arg(4); ++y) {
            const auto gl_y = arg(2) + y;
            const auto host_y = target->inverted_vertical ? gl_y : target->height - 1U - gl_y;
            const auto source = std::size_t { host_y } * target->width + arg(1);
            for (std::uint32_t x = 0; x < arg(3); ++x) {
                const auto value = frame.pixels[source + x];
                const auto destination = (std::size_t { y } * arg(3) + x) * 4U;
                pixels[destination] = static_cast<std::byte>((value >> 16U) & 255U);
                pixels[destination + 1U] = static_cast<std::byte>((value >> 8U) & 255U);
                pixels[destination + 2U] = static_cast<std::byte>(value & 255U);
                pixels[destination + 3U] = static_cast<std::byte>(value >> 24U);
            }
        }
        if (stride == row_bytes) {
            if (!memory.write(output, pixels))
                set_error(context, invalid_operation);
        } else {
            for (std::uint32_t y = 0; y < arg(4); ++y) {
                if (!memory.write(output + y * stride,
                        std::span { pixels }.subspan(y * row_bytes, row_bytes)))
                    return set_error(context, invalid_operation);
            }
        }
    } catch (const std::bad_alloc&) {
        record_gpu_failure(context, out_of_memory);
    } catch (const std::length_error&) {
        record_gpu_failure(context, out_of_memory);
    } catch (const std::exception&) {
        record_gpu_failure(context);
    }
}

} // namespace ilemu::runtime_detail
