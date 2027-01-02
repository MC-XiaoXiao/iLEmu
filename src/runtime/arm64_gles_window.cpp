// SPDX-License-Identifier: GPL-3.0-or-later
#include "arm64_host_gles.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"

#include <algorithm>
#include <utility>

namespace ilemu::runtime_detail {
namespace {
    // Native property bit 2 exchanges the drawable axes. Keep the physical
    // dimensions and pitch of the IOSurface intact across this conversion.
    std::vector<std::uint32_t> exchange_axes(std::span<const std::uint32_t> source,
        std::uint32_t width, std::uint32_t height)
    {
        std::vector<std::uint32_t> result(source.size());
        for (std::size_t y = 0; y < height; ++y)
            for (std::size_t x = 0; x < width; ++x)
                result[x * height + y] = source[y * width + x];
        return result;
    }
}

bool Arm64HostGles::publish_window(Renderbuffer& buffer, Arm64DisplayResources& display)
{
    const auto& logical = buffer.storage;
    if (!logical)
        return false;
    const auto& physical = buffer.transposed_surface;
    if (!physical)
        return publish_image(logical);
    if (!logical->target || logical->iosurface || !physical->iosurface ||
        physical->width != logical->height || physical->height != logical->width)
        return false;
    DisplayFrame frame;
    if (!renderer_->read_surface(*logical->target, frame) ||
        frame.pixels.size() != std::size_t(logical->width) * logical->height)
        return false;
    const auto pixels = exchange_axes(frame.pixels, logical->width, logical->height);
    return display.write_retained_surface_argb(*physical->iosurface, pixels,
        { 0, 0, physical->width, physical->height });
}

// QuartzCore owns the window and its IOSurfaces. Enter guest code on the
// issuing thread, with the last SVC in the gateway as its return address.
bool Arm64HostGles::window_call(AddressSpace64& memory, Arm64State& cpu,
    WindowCall& call, WindowCall::Step step)
{
    using Step = WindowCall::Step;
    std::uint64_t offset {};
    switch (step) {
    case Step::Release:
    case Step::Fail: offset = 0x10; break;
    case Step::Swap: offset = 0x20; break;
    case Step::Attach: offset = 8; break;
    case Step::Properties: offset = 0x30; break;
    case Step::Acquire: offset = 0x18; break;
    case Step::Identify: break;
    }
    if (!call.window || call.window > AddressSpace64::user_address_end - 0x38)
        return false;
    if (step == Step::Attach) {
        for (const auto required : { 0x10U, 0x18U, 0x20U }) {
            const auto function = memory.read64(call.window + required).value_or(0);
            if (!function || (function & 3) || !memory.read32(function, MemoryPermission::Execute))
                return false;
        }
    }
    const auto destination = offset ? memory.read64(call.window + offset).value_or(0) : surface_id_;
    if (!destination || (destination & 3) || !memory.read32(destination, MemoryPermission::Execute))
        return false;
    call.step = step;
    if (offset)
        cpu.x[0] = call.window;
    if (step == Step::Attach) {
        // NULL callback record requests the native window's own allocation.
        cpu.x[1] = call.format == 0x8d62 ? 0x4c353635U : surface_pixel_format_bgra;
        cpu.x[2] = 0;
    } else if (step == Step::Swap) {
        // publish_window has already made the IOSurface contents visible.
        // Bit 0 requests a later producer signal for a detached scanout
        // layer. There is no outstanding GPU work to signal here.
        cpu.x[1] = 0;
    }
    cpu.pc = destination;
    cpu.x[30] = gateway_ + table_length * 4U;
    return true;
}

bool Arm64HostGles::release_window(AddressSpace64& memory, Arm64State& cpu,
    std::uint32_t thread, const std::shared_ptr<Renderbuffer>& rb)
{
    if (!rb->window)
        return false;
    auto& calls = windows_[thread];
    calls.push_back({ WindowCall::Step::Release, cpu.x[0], cpu.x[30],
        rb->window, rb, false, 0 });
    auto& call = calls.back();
    // The retried command may release another window, e.g. DeleteRenderbuffers.
    call.retry_pc = cpu.pc - 4;
    std::copy_n(cpu.x.begin(), call.arguments.size(), call.arguments.begin());
    rb->window = rb->window_context = 0;
    static_cast<void>(publish_image(rb->storage));
    rb->replace_storage(nullptr);
    if (window_call(memory, cpu, call, call.step))
        return true;
    calls.pop_back();
    if (calls.empty())
        windows_.erase(thread);
    return false;
}

void Arm64HostGles::resume_window(AddressSpace64& memory, Arm64State& cpu,
    std::uint32_t pid, std::uint32_t thread, Arm64DisplayResources& display)
{
    using Step = WindowCall::Step;
    auto& calls = windows_.at(thread);
    auto& call = calls.back();
    const auto finish = [&](bool ok) {
        cpu.x[30] = call.link;
        cpu.pc = call.link;
        cpu.x[0] = ok;
        if (call.retry_pc) {
            std::ranges::copy(call.arguments, cpu.x.begin());
            cpu.pc = call.retry_pc;
        }
        calls.pop_back();
        if (calls.empty())
            windows_.erase(thread);
    };
    if (call.step == Step::Release || call.step == Step::Fail)
        return finish(false);

    const auto it = contexts_.find(call.context);
    const auto matches = [&] {
        if (it == contexts_.end())
            return false;
        const auto& ctx = it->second;
        const auto& buffers = sharegroups_.at(ctx.sharegroup).renderbuffers;
        const auto rb = buffers.find(ctx.renderbuffer);
        return rb != buffers.end() && rb->second == call.buffer;
    };
    auto& rb = *call.buffer;
    // A nested callback may have replaced or detached this drawable.
    if (call.generation != rb.window_generation)
        return finish(false);
    const auto fail = [&] {
        if (rb.window == call.window) {
            rb.window = rb.window_context = 0;
            rb.replace_storage(nullptr);
            if (window_call(memory, cpu, call, Step::Fail))
                return;
        }
        finish(false);
    };
    if (call.step == Step::Attach) {
        if (!static_cast<std::uint32_t>(cpu.x[0]))
            return finish(false);
        rb.window = call.window;
        rb.window_context = call.context;
        rb.retained = call.retained;
        rb.samples = 0;
    }
    if (!matches() || rb.window != call.window)
        return fail();
    try {
        switch (call.step) {
        case Step::Attach:
        case Step::Swap:
            if (!static_cast<std::uint32_t>(cpu.x[0]))
                return fail();
            if (memory.read32(call.window).value_or(0) >= 2 &&
                window_call(memory, cpu, call, Step::Properties))
                return;
            break;
        case Step::Properties:
            call.properties = static_cast<std::uint32_t>(cpu.x[0]) & ~8U;
            break;
        case Step::Acquire:
            // IOSurfaceRef is a guest object, not an IOSurfaceID.
            if (!cpu.x[0] || !window_call(memory, cpu, call, Step::Identify))
                return fail();
            return;
        case Step::Identify: {
            const auto id = static_cast<std::uint32_t>(cpu.x[0]);
            auto pages = display.retain_surface_pages(pid, id);
            if (!pages)
                return fail();
            const auto& info = pages->mapping.metadata;
            const auto& previous = rb.transposed_surface ? rb.transposed_surface : rb.storage;
            const bool preserve = call.retained_pixels && previous &&
                previous->width == info.width && previous->height == info.height;
            const std::array<std::uint32_t, 9> values { id, gles_abi::renderbuffer,
                call.format, info.width, info.height, gles_abi::bgra_apple, 0x8367, 0, 0 };
            if (attach_surface(it->second, pid, display, values) ||
                !rb.storage || !rb.storage->iosurface)
                return fail();
            rb.storage->internal_format = call.format;
            if (!set_image_orientation(rb.storage, false))
                return fail();
            if (preserve &&
                !display.write_retained_surface_argb(*pages, *call.retained_pixels,
                    { 0, 0, info.width, info.height }))
                return fail();
            if (call.properties & 4U) {
                const auto pixels = SurfaceStore::read_shared_argb(*pages);
                if (!pixels || pixels->size() != std::size_t(info.width) * info.height)
                    return fail();
                auto logical = make_storage(info.height, info.width, info.pixel_format,
                    exchange_axes(*pixels, info.width, info.height));
                if (!logical)
                    return fail();
                logical->internal_format = call.format;
                rb.replace_storage(std::move(logical), rb.storage);
            }
            return finish(true);
        }
        default: return fail();
        }
        if (!window_call(memory, cpu, call, Step::Acquire))
            return fail();
    } catch (const std::bad_alloc&) {
        set_error(it->second, gles_abi::out_of_memory);
        fail();
    }
}
} // namespace ilemu::runtime_detail
