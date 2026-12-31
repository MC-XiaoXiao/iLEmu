// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_gles_bridge.hpp"
#include "arm64_host_gles.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "graphics/gles_abi.hpp"
#include "graphics/gles_renderer.hpp"
#include "kernel/arm64_display_resources.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <exception>
#include <utility>

namespace ilemu::runtime_detail {
namespace {
    using Profile = EaglContextFirstArm64Profile;
    constexpr std::uint32_t graphics_svc = 0xa7;
    constexpr std::uint32_t trap = 0xd4000001U | (graphics_svc << 5U);
    constexpr std::uint32_t iosurface_texture = 0x38e;
    constexpr std::uint64_t instruction_size = 4;
    constexpr std::uint64_t veneer_size = 2 * instruction_size;
    constexpr std::uint64_t veneers_offset = 64;
    constexpr auto read_execute =
        MemoryPermission::Read | MemoryPermission::Execute;

    // Only replay straight-line instructions. In particular, literals,
    // ADR/ADRP, control transfers and system instructions depend on the
    // original PC or execution context. NOP is safe at either address.
    constexpr bool replayable(std::uint32_t word)
    {
        if (word == 0xd503201fU)
            return true;
        switch ((word >> 25U) & 15U) {
        case 8: case 9: // Data processing (immediate), except ADR/ADRP.
            return (word & 0x1f000000U) != 0x10000000U;
        case 5: case 13: // Data processing (register).
            return true;
        case 7: case 15: // SIMD and floating point.
            return (word & 0xe0000000U) != 0xe0000000U;
        case 4: case 6: case 12: case 14: // Loads/stores, except literals and exclusives.
            return (word & 0x3b000000U) != 0x18000000U &&
                   (word & 0x3f000000U) != 0x08000000U;
        default:
            return false;
        }
    }

    bool clear_surface(AddressSpace64& memory, Arm64DisplayResources& display,
        std::uint32_t pid, std::uint32_t id, std::uint32_t argb)
    {
        const auto pages = display.retain_surface_pages(pid, id);
        if (!pages)
            return false;
        const auto& info = pages->mapping.metadata;
        try {
            const auto renderer = shared_gles_renderer();
            const HostSurfaceKey key { allocate_gles_renderer_owner(), id };
            const auto surface = renderer->create_surface(
                key, { info.width, info.height, info.width * 4U,
                         info.pixel_format });
            if (!surface)
                return false;
            auto encoder = renderer->create_command_encoder();
            DisplayFrame frame;
            const auto completed =
                encoder &&
                encoder->fill(
                    surface, { 0, 0, info.width, info.height }, argb) &&
                encoder->finish() && renderer->read_surface(*surface, frame);
            static_cast<void>(renderer->release(std::span { &key, 1 }));
            return completed &&
                   display.write_surface_argb(memory, pid, id, frame.pixels);
        } catch (const std::exception&) {
            return false;
        }
    }

    std::uint32_t channel(std::uint64_t register_value)
    {
        const auto value =
            std::bit_cast<float>(static_cast<std::uint32_t>(register_value));
        return std::isnan(value) ? 0
                                 : static_cast<std::uint32_t>(std::lround(
                                       std::clamp(value, 0.0F, 1.0F) * 255.0F));
    }
} // namespace

std::optional<Arm64GlesBridge::Functions> Arm64GlesBridge::resolve(
    const DyldSharedCache& cache, bool use_host_contexts)
{
    constexpr auto& names = Arm64HostGles::base_gl_symbols;
    static_assert(names.size() == gl_count);
    const auto profile = Profile::from_dispatch_bytes(Profile::dispatch_bytes);
    const auto host_symbols = use_host_contexts
        ? std::span<const std::string_view> { Arm64HostGles::additional_gl_symbols }
        : std::span<const std::string_view> { };
    const auto programmable_symbols = use_host_contexts
        ? std::span<const std::string_view> { Arm64HostGles::programmable_gl_symbols }
        : std::span<const std::string_view> { };
    const auto extension_symbols = use_host_contexts
        ? std::span<const std::string_view> { Arm64HostGles::extension_gl_symbols }
        : std::span<const std::string_view> { };
    return profile->resolve_functions(cache, names, host_symbols, programmable_symbols, extension_symbols);
}

void Arm64GlesBridge::install(
    AddressSpace64& memory, const Functions& functions, std::uint32_t slide,
    bool use_host_contexts, Output* output, Cpu64* cpu)
{
    if (gateway_ != 0 || host_ || functions.slots.size() != gl_count)
        return;
    if (use_host_contexts) {
        auto host = std::make_shared<Arm64HostGles>();
        if (host->install(memory, functions, slide, output, cpu))
            host_ = std::move(host);
        return;
    }
    const std::array entries { functions.create_context_with_shared + slide,
        functions.set_integer + slide, functions.destroy_context + slide };
    std::array<std::uint32_t, native_count> originals;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto entry = entries[i];
        if (entry <= slide || entry % instruction_size != 0 ||
            std::find(entries.begin(), entries.begin() + i, entry) != entries.begin() + i)
            return;
        const auto word = memory.read32(entry, MemoryPermission::Execute);
        if (!word || !replayable(*word))
            return;
        originals[i] = *word;
    }
    const auto page = memory.allocate(AddressSpace64::user_page_size,
        read_execute, 0, AddressSpace64::user_page_size);
    if (!page)
        return;

    std::array<std::uint32_t, gl_count + 1> gateways;
    gateways.fill(trap);
    if (!memory.copy_in(*page, std::as_bytes(std::span { gateways }))) {
        static_cast<void>(memory.unmap(*page, AddressSpace64::user_page_size));
        return;
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        // A second trap resumes at entry + 4 without clobbering any
        // register (including x16 if the first instruction produced it).
        const std::array veneer { originals[i], trap };
        if (!memory.copy_in(*page + veneers_offset + i * veneer_size,
                std::as_bytes(std::span { veneer }))) {
            static_cast<void>(
                memory.unmap(*page, AddressSpace64::user_page_size));
            return;
        }
    }
    if (cpu) {
        if (!install_gles_overrides(*cpu, entries, trap)) {
            static_cast<void>(memory.unmap(*page, AddressSpace64::user_page_size));
            return;
        }
    } else {
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (!memory.copy_in(entries[i], std::as_bytes(std::span { &trap, 1 }))) {
                for (std::size_t previous = 0; previous < i; ++previous)
                    static_cast<void>(memory.copy_in(entries[previous],
                        std::as_bytes(std::span { &originals[previous], 1 })));
                static_cast<void>(memory.unmap(*page, AddressSpace64::user_page_size));
                return;
            }
        }
    }
    gateway_ = *page;
    native_entries_ = entries;
    std::ranges::copy(functions.slots, slots_.begin());
}

Arm64HostGles::SliceLocalResult Arm64GlesBridge::dispatch_slice_local(AddressSpace64& memory,
    Arm64State& state, std::uint32_t svc, std::uint32_t thread,
    Arm64DisplayResources& display, bool gpu_denied, bool* check_time_next)
{
    using Result = Arm64HostGles::SliceLocalResult;
    if (!host_)
        return Result::Declined;
    const auto result = host_->dispatch_slice_local(memory, state, svc, thread, display, gpu_denied, check_time_next);
    // An accepted command completes in its continuation. Only a barrier
    // or initialization wait should execute the guest instruction again.
    if (result == Result::Blocked && !host_->host_call_->retry_instruction)
        state.pc = state.x[30];
    return result;
}

bool Arm64GlesBridge::dispatch(AddressSpace64& memory, Arm64State& state,
    std::uint32_t svc, std::uint32_t pid, std::uint32_t thread,
    Arm64DisplayResources& display, bool gpu_denied, KernelSharedState* kernel)
{
    if (host_)
        return host_->dispatch(memory, state, svc, pid, thread, display, gpu_denied, kernel);
    if (gateway_ == 0 || svc != graphics_svc)
        return false;
    const Arm64Timer dispatch_timer { Arm64Phase::OtherGl, true };
    const auto pc = state.pc - instruction_size;
    if (pc == gateway_) {
        if (!calls_.contains(thread))
            return false;
        finish(memory, state, thread);
        return true;
    }
    const auto resume = pc - (gateway_ + veneers_offset + instruction_size);
    if (resume < native_count * veneer_size && resume % veneer_size == 0) {
        state.pc = native_entries_[resume / veneer_size] + instruction_size;
        return true;
    }
    const auto entry = std::ranges::find(native_entries_, pc);
    if (entry != native_entries_.end()) {
        invoke(memory, state, pid, thread, display,
            static_cast<Native>(entry - native_entries_.begin()));
        return true;
    }
    if (pc <= gateway_ || pc > gateway_ + gl_count * instruction_size ||
        !contexts_.contains(state.x[0]))
        return false;
    const auto command = static_cast<Gl>((pc - gateway_) / instruction_size - 1U);
    if (gpu_denied && command == Gl::Clear) {
        state.pc = contexts_.at(state.x[0]).original[static_cast<std::size_t>(command)];
    } else {
        issue(memory, state, pid, thread, display, command);
    }
    return true;
}

void Arm64GlesBridge::invoke(AddressSpace64& memory, Arm64State& state,
    std::uint32_t pid, std::uint32_t thread, Arm64DisplayResources& display,
    Native entry)
{
    auto& x = state.x;
    std::optional<Continuation> next;
    if (entry == Native::Create && (x[5] & 0x78U) == 0x20U &&
        x[3] == x[0] + sizeof(std::uint64_t) &&
        x[4] == x[3] + Profile::dispatch_bytes) {
        next =
            Continuation { Continuation::Kind::Create, x[30], x[0], x[3], 0 };
    } else if (entry == Native::SetInteger && x[1] == iosurface_texture &&
               contexts_.contains(x[0]) &&
               memory.read32(x[2] + 4U) == gles_abi::renderbuffer) {
        auto& context = contexts_.at(x[0]);
        context.renderbuffers.erase(context.renderbuffer);
        context.complete = false;
        if (const auto id = memory.read32(x[2]);
            id && *id != 0 && memory.read32(x[2] + 28U) == 0U) {
            const auto pages = display.retain_surface_pages(pid, *id);
            if (pages &&
                memory.read32(x[2] + 12U) == pages->mapping.metadata.width &&
                memory.read32(x[2] + 16U) == pages->mapping.metadata.height)
                next = Continuation { Continuation::Kind::Attach, x[30], x[0],
                    0, *id };
        }
    } else if (entry == Native::Destroy) {
        const auto removed = contexts_.extract(x[0]);
        if (!removed.empty()) {
            const auto& context = removed.mapped();
            for (std::size_t i = 0; i < slots_.size(); ++i)
                static_cast<void>(memory.write64(
                    context.table + slots_[i] * sizeof(std::uint64_t),
                    context.original[i]));
        }
    }
    if (next) {
        calls_[thread].push_back(*next);
        x[30] = gateway_;
    }
    state.pc = gateway_ + veneers_offset +
               static_cast<std::size_t>(entry) * veneer_size;
}

void Arm64GlesBridge::finish(
    AddressSpace64& memory, Arm64State& state, std::uint32_t thread)
{
    auto& calls = calls_.at(thread);
    const auto call = calls.back();
    calls.pop_back();
    if (calls.empty())
        calls_.erase(thread);
    const auto result = static_cast<std::uint32_t>(state.x[0]);
    if (call.kind == Continuation::Kind::Create && result == 0) {
        const auto context = memory.read64(call.context);
        if (context && *context != 0)
            install_context(memory, *context, call.table);
    }
    if (const auto found = contexts_.find(call.context);
        found != contexts_.end()) {
        auto& context = found->second;
        if (call.kind == Continuation::Kind::Attach && result == 0 &&
            context.renderbuffer != 0) {
            context.renderbuffers[context.renderbuffer] = call.surface;
            context.complete = false;
        }
        if (call.kind == Continuation::Kind::FramebufferStatus)
            context.complete = result == gles_abi::framebuffer_complete;
    }
    state.pc = call.return_address;
    state.x[30] = call.return_address;
}

void Arm64GlesBridge::install_context(
    AddressSpace64& memory, std::uint64_t context, std::uint64_t table)
{
    if (!memory.accessible(
            table, Profile::dispatch_bytes, MemoryPermission::Write))
        return;
    Context entry;
    entry.table = table;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        const auto original =
            memory.read64(table + slots_[i] * sizeof(std::uint64_t));
        if (!original || !memory.read32(*original, MemoryPermission::Execute))
            return;
        entry.original[i] = *original;
    }
    contexts_.insert_or_assign(context, entry);
    for (std::size_t i = 0; i < slots_.size(); ++i)
        static_cast<void>(
            memory.write64(table + slots_[i] * sizeof(std::uint64_t),
                gateway_ + (i + 1U) * instruction_size));
}

void Arm64GlesBridge::issue(AddressSpace64& memory, Arm64State& state,
    std::uint32_t pid, std::uint32_t thread, Arm64DisplayResources& display,
    Gl command)
{
    auto& x = state.x;
    auto& context = contexts_.at(x[0]);
    state.pc = context.original[static_cast<std::size_t>(command)];
    switch (command) {
    case Gl::Clear: {
        const auto layer = context.attachments.find(context.framebuffer);
        if (x[1] != gles_abi::color_buffer_bit || !context.complete ||
            context.scissor || !context.color_mask ||
            layer == context.attachments.end())
            break;
        const auto surface = context.renderbuffers.find(layer->second);
        if (surface != context.renderbuffers.end() &&
            clear_surface(memory, display, pid, surface->second, context.color))
            state.pc = x[30];
        break;
    }
    case Gl::ClearColor:
        // Context uses X0 while the four GLfloat arguments stay in V0-V3.
        context.color = (channel(state.v[3][0]) << 24U) |
                        (channel(state.v[0][0]) << 16U) |
                        (channel(state.v[1][0]) << 8U) | channel(state.v[2][0]);
        break;
    case Gl::BindFramebuffer:
        if (x[1] == gles_abi::framebuffer)
            context.framebuffer = static_cast<std::uint32_t>(x[2]);
        context.complete = false;
        break;
    case Gl::BindRenderbuffer:
        if (x[1] == gles_abi::renderbuffer)
            context.renderbuffer = static_cast<std::uint32_t>(x[2]);
        break;
    case Gl::FramebufferRenderbuffer:
        if (x[1] == gles_abi::framebuffer &&
            x[2] == gles_abi::color_attachment0 &&
            x[3] == gles_abi::renderbuffer && context.framebuffer != 0)
            context.attachments[context.framebuffer] =
                static_cast<std::uint32_t>(x[4]);
        context.complete = false;
        break;
    case Gl::FramebufferTexture:
        if (x[1] == gles_abi::framebuffer &&
            x[2] == gles_abi::color_attachment0)
            context.attachments.erase(context.framebuffer);
        context.complete = false;
        break;
    case Gl::CheckFramebufferStatus:
        if (x[1] == gles_abi::framebuffer) {
            calls_[thread].push_back(
                { Continuation::Kind::FramebufferStatus, x[30], x[0], 0, 0 });
            x[30] = gateway_;
        }
        break;
    case Gl::RenderbufferStorage:
    case Gl::RenderbufferStorageMultisample:
        context.renderbuffers.erase(context.renderbuffer);
        context.complete = false;
        break;
    case Gl::DeleteFramebuffers:
        context.attachments.clear();
        context.complete = false;
        break;
    case Gl::DeleteRenderbuffers:
        context.renderbuffers.clear();
        context.complete = false;
        break;
    case Gl::Enable:
    case Gl::Disable:
        if (x[1] == gles_abi::scissor_test)
            context.scissor = command == Gl::Enable;
        break;
    case Gl::ColorMask:
        context.color_mask = std::ranges::all_of(std::span { x }.subspan(1, 4),
            [](auto word) { return static_cast<std::uint8_t>(word) != 0; });
        break;
    case Gl::Count:
        break;
    }
}

void Arm64GlesBridge::flush_shared_publications() const
{
    // Installing gateways (including on fork) creates no contexts. Every
    // lazy batch has a producer context, and Destroy publishes before erase.
    // Avoid draining other processes' batches on an unused bridge's exit.
    if (host_ && (!host_->contexts_.empty() || host_->pending_swap_)) {
        host_->finish_swap_on_teardown();
        static_cast<void>(Arm64HostGles::drain_lazy_shared());
    }
}

void Arm64GlesBridge::forget_thread(std::uint32_t slot)
{
    calls_.erase(slot);
    if (host_)
        host_->forget_thread(slot);
}

bool Arm64GlesBridge::waiting_for_host(std::uint32_t thread) const
{
    return host_ && host_->waiting_for_host(thread);
}

bool Arm64GlesBridge::has_pipelined_work() const
{
    return host_ && host_->has_pipelined_work();
}

std::chrono::steady_clock::time_point Arm64GlesBridge::host_wait_deadline() const
{
    return host_ ? host_->host_wait_deadline() : std::chrono::steady_clock::time_point::max();
}

bool Arm64GlesBridge::has_pending_host_call() const
{
    return host_ && host_->has_pending_host_call();
}

bool Arm64GlesBridge::host_call_may_progress() const
{
    return host_ && host_->host_call_may_progress();
}

std::vector<std::uint32_t> Arm64GlesBridge::complete_host_calls()
{
    return host_ ? host_->complete_host_calls() : std::vector<std::uint32_t> { };
}

void Arm64GlesBridge::reset(Cpu64& cpu)
{
    if (host_) {
        host_->finish_swap_on_teardown();
        host_->remove_overrides(cpu);
    } else if (gateway_) {
        for (const auto entry : native_entries_)
            cpu.remove_instruction_fetch_override(entry);
    }
    *this = {};
}

void Arm64GlesBridge::inherit_call(std::uint32_t caller, Cpu64* cpu,
    AddressSpace64* private_memory)
{
    // install_gles_overrides rolls back the entries it installed on failure.
    const auto discard = [&](std::uint64_t gateway) {
        if (private_memory && gateway)
            static_cast<void>(private_memory->unmap(gateway, AddressSpace64::user_page_size));
        *this = {};
    };
    if (host_) {
        const auto gateway = host_->gateway();
        host_ = host_->fork_without_contexts(cpu);
        if (!host_)
            discard(gateway);
        return;
    }
    if (cpu && gateway_ && !install_gles_overrides(*cpu, native_entries_, trap)) {
        discard(gateway_);
        return;
    }
    auto call = calls_.extract(caller);
    calls_.clear();
    if (!call.empty()) {
        call.key() = 0;
        calls_.insert(std::move(call));
    }
}

} // namespace ilemu::runtime_detail
