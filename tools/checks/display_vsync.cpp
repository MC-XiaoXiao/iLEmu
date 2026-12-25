// SPDX-License-Identifier: MPL-2.0
#include "app/sdl_display.hpp"
#include "foundation/cpu64.hpp"
#include "graphics/display.hpp"
#include "graphics/framebuffer_composition.hpp"
#include <thread>
#include "kernel/darwin_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/mig_wire_abi.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using namespace ilemu;
namespace display = kernel_iokit::display;
namespace vsync = iokit_abi::display_vsync;
namespace wire = darwin::mig_wire;

namespace {
constexpr std::uint32_t pid = 99;
constexpr std::uint32_t service = 20;
constexpr std::uint32_t narrow = 41;
constexpr std::uint32_t wide = 42;
constexpr std::uint32_t port = 50;
constexpr std::uint32_t replacement_port = 51;
constexpr std::uint64_t pulse = vsync::period_absolute_time;
constexpr std::array<std::uint64_t, 2> narrow_ref { 0x1199, 0x2211 };
constexpr std::array<std::uint64_t, 2> wide_ref { 0x1aabbcc99, 0x112345678 };

void check(bool yes, const char* why)
{
    if (!yes) {
        std::fprintf(stderr, "%s\n", why);
        std::exit(1);
    }
}

using Message = KernelSharedState::MachMessage;
using Waiters = KernelSharedState::MachReceiveWaiters;

std::uint32_t word(const Message& msg, std::size_t offset)
{
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < sizeof(value); ++i)
        value |= std::to_integer<std::uint32_t>(msg.bytes.at(offset + i)) << (8U * i);
    return value;
}

std::uint64_t double_word(const Message& msg, std::size_t low, std::size_t step)
{
    return word(msg, low) | (static_cast<std::uint64_t>(word(msg, low + step)) << 32U);
}

unsigned slot_size(bool wide_slots) { return wide_slots ? 8 : 4; }

unsigned sample_offset(bool wide_slots) { return 36U + 10U * slot_size(wide_slots); }

std::uint64_t wire_time(std::uint64_t stamp, bool wide_slots)
{
    if (!wide_slots)
        return stamp;
    // All fixture stamps fit in this product. The ABI rounds to the first
    // hardware tick at or after the synthetic nanosecond pulse.
    constexpr auto second = VirtualClock::nanoseconds_per_second;
    return (stamp * arm64_counter_frequency + second - 1) / second;
}

std::uint64_t time(const Message& msg, bool wide_slots)
{
    return double_word(msg, sample_offset(wide_slots), slot_size(wide_slots));
}

void pulse_at(KernelSharedState& state, std::uint64_t deadline)
{
    state.clock.advance_to(deadline);
    display::deliver_due_vsync_locked(state, state.clock.now());
}

void attach(KernelSharedState& state, ProcessContext& process, std::uint32_t conn,
    std::uint32_t wake_port, bool wide_slots)
{
    state.iokit_connections.try_emplace(conn, KernelSharedState::IOKitConnection { service, process.pid, 0, {} });
    check(display::register_notification_port_locked(state, process, conn, wake_port, 0, 0, wide_slots),
        "register framebuffer notification");
}

void arm(KernelSharedState& state, const ProcessContext& process, std::uint32_t conn,
    const std::array<std::uint64_t, 2>& refs)
{
    const auto result = display::dispatch_connect_method_locked(state, process, conn,
        static_cast<std::uint32_t>(iokit_abi::MobileFramebufferSelector::SetVSyncNotifications),
        refs, {}, 0, 0);
    check(result && result->return_code == iokit_abi::success, "framebuffer selector");
}

void check_wire(const Message& msg, std::uint32_t conn, bool wide_slots,
    std::uint32_t sequence, std::uint64_t stamp, const std::array<std::uint64_t, 2>& refs)
{
    const auto step = slot_size(wide_slots);
    check(msg.bytes.size() == (wide_slots ? 148U : 92U), "packed ABI lengths");
    check(word(msg, wire::header_size_offset) == msg.bytes.size() &&
          word(msg, wire::header_remote_port_offset) == msg.destination &&
          word(msg, wire::header_identifier_offset) == 53 &&
          word(msg, 24) == 4 + 6 * step && word(msg, 28) == 150,
        "Mach and OS async-completion headers");
    check(msg.display_vsync_connection_object == conn && msg.display_vsync_sequence == sequence &&
          word(msg, 36 + 8 * step) == sequence && word(msg, 36 + 9 * step) == 0,
        "notification identity and argument sequence");
    check(word(msg, 32 + 8 * step) == 0, "completion status");
    check((wide_slots ? double_word(msg, 32 + step, 4) : word(msg, 32 + step)) == refs[0] &&
          (wide_slots ? double_word(msg, 32 + 2 * step, 4) : word(msg, 32 + 2 * step)) == refs[1],
        "callout and refcon");
    check(time(msg, wide_slots) == wire_time(stamp, wide_slots), "VSync sample time");
    check(double_word(msg, 36 + 12 * step, step) ==
          (wide_slots ? arm64_counter_frequency / vsync::refresh_rate_hz : pulse), "VSync period");
    if (wide_slots) {
        for (unsigned i = 0; i < 6; ++i)
            check(word(msg, 36 + (8 + i) * step + 4) == 0, "LP64 upper half of each argument slot");
    }
}

void check_only_sample(const Message& before, const Message& now, bool wide_slots)
{
    check(before.bytes.size() == now.bytes.size() &&
          before.destination == now.destination && before.sender_pid == now.sender_pid &&
          before.display_vsync_connection_object == now.display_vsync_connection_object &&
          before.display_vsync_registration_generation == now.display_vsync_registration_generation &&
          before.display_vsync_sequence == now.display_vsync_sequence, "message identity was stable");
    const auto low = sample_offset(wide_slots);
    const auto high = low + slot_size(wide_slots);
    for (std::size_t i = 0; i < before.bytes.size(); ++i) {
        if ((i < low || i >= low + 4) && (i < high || i >= high + 4))
            check(before.bytes[i] == now.bytes[i], "bytes outside sample words must be identical");
    }
}

void wait_for(KernelSharedState& state, std::uint64_t ticket, bool too_small = false)
{
    PendingMachReceive receive;
    receive.receive_object = port;
    receive.wait_queue_sequence = ticket;
    receive.receive_size = too_small ? 1 : 4096;
    receive.options = too_small ? darwin::mach_message::option_receive_large : 0;
    state.mach_receive_waiters.wait(pid, receive);
}

void check_sdl_retirement()
{
#if defined(__linux__) && !defined(__ANDROID__)
    if (!SdlDisplay::available())
        return;
    check(setenv("SDL_VIDEODRIVER", "dummy", 1) == 0, "select dummy SDL video");
    std::atomic<unsigned> retired {};
    {
        SdlDisplay display({ 8, 8 }, { 8, 8 });
        const auto submit = [&](unsigned sequence, unsigned owner) {
            DisplayFrame frame { 8, 8, sequence, {} };
            frame.owner_process_id = owner;
            frame.nominal_period = std::chrono::milliseconds(16);
            frame.shared_pixels = DisplayFrame::SharedPixels(
                new std::vector<std::uint32_t>(64, 0xffabcdefU), [&](const auto* pixels) {
                    static_cast<void>(display.has_pending_presentation());
                    static_cast<void>(display.needs_event_pump_after_present());
                    ++retired;
                    delete pixels;
                });
            display.present(std::move(frame));
        };
        submit(1, 1);
        submit(2, 1);
        check(retired == 1, "SDL mailbox did not retire superseded frame");
        for (unsigned i = 3; i <= 10; ++i)
            submit(i, i);
        check(retired == 2, "SDL mailbox did not evict oldest frame");
        display.flush_presentation();
        check(display.presented_frames() == 8, "dummy SDL presentation failed");
    }
    check(retired == 10, "SDL shutdown retained shared frames");
#endif
}

void check_overlap()
{
    using Pixels = std::vector<std::uint32_t>;
    constexpr DisplayGeometry panel { 32, 4 };
    const auto compare = [&](std::size_t offset, DisplayGeometry input,
                             FramebufferRectangle from, FramebufferRectangle to,
                             bool translucent, bool vector_source) {
        Pixels pixels(panel.pixel_count());
        for (unsigned i = 0; i < pixels.size(); ++i)
            pixels[i] = (translucent ? 0x80000000U : 0xff000000U) | (i * 0x010101U);
        auto expected = pixels;
        auto view = std::span<const std::uint32_t>(pixels).subspan(offset, input.pixel_count());
        const Pixels saved(view.begin(), view.end());
        blend_framebuffer_layer(expected, panel, std::span<const std::uint32_t>(saved), input, from, to);
        if (vector_source)
            blend_framebuffer_layer(pixels, panel, pixels, input, from, to);
        else
            blend_framebuffer_layer(pixels, panel, view, input, from, to);
        check(pixels == expected, "overlapping framebuffer read modified a later source sample");
    };
    compare(1, { 30, 1 }, { 0, 0, 30, 1 }, { 2, 0, 30, 1 }, false, false);
    compare(2, { 30, 1 }, { 0, 0, 30, 1 }, { 1, 0, 30, 1 }, false, false);
    compare(32, { 32, 2 }, { 0, 0, 32, 2 }, { 0, 2, 32, 2 }, false, false);
    compare(0, panel, { 0, 0, 31, 4 }, { 1, 0, 31, 4 }, true, true);
    compare(0, panel, { 0, 0, 16, 2 }, { 0, 0, 32, 4 }, true, true);
    for (bool translucent : { false, true })
        compare(0, panel, { 0, 0, 32, 4 }, { 0, 0, 32, 4 }, translucent, true);
}

void check_shared_frames()
{
    using Pixels = std::vector<std::uint32_t>;
    DisplayState display({ 8, 8 });
    DisplayFrame presented;
    display.set_presenter([&](DisplayFrame frame) { presented = std::move(frame); });
    const auto pixels = std::make_shared<const Pixels>(64, 0xff010203U);
    display.replace_shared_pixels(pixels, 42);
    display.present();
    check(presented.pixel_span().data() == pixels->data(), "presentation copied scanout");
    const auto revision = display.content_revision();
    display.replace_shared_pixels(pixels, 42);
    display.replace_pixels(*pixels, 42);
    check(display.content_revision() == revision, "equal scanout advanced revision");
    auto changed = *pixels;
    changed[60] ^= 1;
    display.replace_pixels(changed, 42);
    check(display.content_revision() == revision + 1 && presented.pixel_span()[60] == (*pixels)[60],
        "unprobed bottom row or retained frame changed");
    check(display.snapshot().pixels == changed && display.capture_frame().pixels == changed,
        "capture lost owned pixels");
    display.set_powered_on(false);
    check(presented.pixel_span()[0] == 0xff000000U && display.snapshot().pixels[0] == 0xff000000U,
        "dark scanout exposed content");
    const auto black = presented.shared_pixels;
    display.present();
    check(black && black == presented.shared_pixels, "black scanout was reallocated");
    display.set_powered_on(true);
    check(presented.pixel_span()[60] == changed[60], "dark commit missing on wake");

    bool retired = false;
    display.replace_shared_pixels(DisplayFrame::SharedPixels(new Pixels(changed),
        [&](const Pixels* storage) {
            retired = display.content_owner_process_id() == 43;
            delete storage;
        }), 42);
    display.replace_shared_pixels(pixels, 43);
    check(retired, "retired shared owner saw a partial display update");
    const auto committed = display.content_revision();
    display.replace_shared_pixels({}, 44);
    display.replace_shared_pixels(std::make_shared<const Pixels>(63), 44);
    check(display.content_revision() == committed && display.content_owner_process_id() == 43,
        "invalid shared publication changed state");

    constexpr FramebufferRectangle full { 0, 0, 256, 1 };
    for (unsigned alpha = 0; alpha < 256; ++alpha) {
        Pixels src(256), dst(256);
        for (unsigned i = 0; i < 256; ++i) {
            src[i] = (alpha << 24) | (255 - i) * 0x010101U;
            dst[i] = i * 0x01010101U;
        }
        blend_framebuffer_layer(dst, { 256, 1 }, std::span<const std::uint32_t>(src),
            { 256, 1 }, full, full);
        for (unsigned i = 0; i < 256; ++i) {
            const auto scaled = (i * (255 - alpha) + 127) / 255;
            check(dst[i] == (((alpha + scaled) << 24) |
                std::min(255U, 255 - i + scaled) * 0x010101U), "source-over rounding");
        }
    }
    const FramebufferRectangle panel { 0, 0, 32, 32 };
    Pixels translucent(1024, 0xff001234);
    translucent[900] = 0x77001234;
    check(!framebuffer_opaque(translucent), "opaque scan missed transparent pixel");
    Pixels composed;
    blend_framebuffer_layer(composed, { 32, 32 }, std::span<const std::uint32_t>(translucent),
        { 32, 32 }, panel, panel, 0xff000000U);
    check(framebuffer_opaque(composed) && composed[900] == 0xff001234 &&
        translucent[900] == 0x77001234, "black composite modified published source");
    Pixels buffer(8192, 123);
    const auto* storage = buffer.data();
    std::thread retire([owned = DisplayFrame { 128, 64, 0, std::move(buffer) }] {});
    retire.join();
    auto recycled = acquire_pixel_buffer(8192);
    check(recycled.data() == storage && recycled.back() == 123, "cross-thread frame recycling");
    recycle_pixel_buffer(std::move(recycled));
}

} // namespace

int main()
{
    // Before the first acquisition a return must drop the buffer, without
    // creating a pool and making the old contents available for reuse.
    recycle_pixel_buffer(std::vector<std::uint32_t>(8192, 0xdeadbeefU));
    check(acquire_pixel_buffer(8192).front() == 0, "first retirement initialized the pool");
    check_shared_frames();
    check_overlap();
    check_sdl_retirement();
    KernelSharedState state { DarwinGeneration::Ios7, "13.0.0" };
    std::lock_guard lock { state.mach_mutex };
    ProcessContext process;
    process.pid = pid;
    constexpr auto counter_wrap = ((std::uint64_t { 1 } << 32U) *
        VirtualClock::nanoseconds_per_second) / arm64_counter_frequency;
    state.clock.advance_to(counter_wrap - 2 * pulse);
    state.iokit_services[service].user_client_kind = KernelSharedState::IOKitUserClientKind::Display;
    check(state.mach_port_objects.create(port), "create port");
    check(state.mach_port_objects.create(replacement_port), "create replacement port");
    state.mach_namespaces.create_task(pid);
    check(state.mach_namespaces.install(pid, 4, port, xnu::ipc::type_mask(xnu::ipc::Right::Receive)),
        "install receive right");
    attach(state, process, narrow, port, false);
    attach(state, process, wide, port, true);
    arm(state, process, narrow, narrow_ref);
    arm(state, process, wide, wide_ref);
    const auto first = *display::next_vsync_deadline_locked(state);

    Message leading;
    leading.bytes.resize(24);
    leading.sender_pid = 123;
    state.enqueue_mach_message_locked(port, leading);
    pulse_at(state, first);
    auto& queue = state.mach_queues.at(port);
    auto first_narrow = queue.at(1);
    auto first_wide = queue.at(2);
    // An unrelated queue item can resemble the VSync wire bytes. Only the
    // kernel's origin metadata permits any replacement.
    auto unrelated = first_narrow;
    unrelated.display_vsync_connection_object.reset();
    unrelated.sender_pid = 123;
    state.enqueue_mach_message_locked(port, unrelated);
    check(queue.size() == 4, "initial FIFO");
    check_wire(first_narrow, narrow, false, 1, first, narrow_ref);
    check_wire(first_wide, wide, true, 1, first, wide_ref);

    pulse_at(state, first + pulse - 1);
    check(queue.at(1).bytes == first_narrow.bytes && queue.at(2).bytes == first_wide.bytes,
        "before next due pulse");
    const auto generation = state.mach_queue_generation.snapshot(port);
    pulse_at(state, first + 3 * pulse + 91);
    check(queue.size() == 4 && queue.front().bytes == leading.bytes &&
          queue.back().bytes == unrelated.bytes && state.mach_queue_generation.snapshot(port) == generation,
        "same FIFO and queue generation after coalescing");
    const auto visible = first + 3 * pulse;
    check(wire_time(first, true) >> 32U == 0 && wire_time(visible, true) >> 32U == 1,
        "exercise carry between wide sample words");
    check_wire(queue.at(1), narrow, false, 1, visible, narrow_ref);
    check_wire(queue.at(2), wide, true, 1, visible, wide_ref);
    check_only_sample(first_narrow, queue.at(1), false);
    check_only_sample(first_wide, queue.at(2), true);
    check(display::next_vsync_deadline_locked(state) == first + 4 * pulse, "next fixed-phase deadline");
    check(state.display_vsync_pulse_count == 2, "shared physical pulse accounting");

    arm(state, process, narrow, { narrow_ref[0], 0x8abc });
    pulse_at(state, first + 4 * pulse);
    check_wire(queue.at(1), narrow, false, 1, visible, narrow_ref);
    check_wire(queue.at(2), wide, true, 1, first + 4 * pulse, wide_ref);
    arm(state, process, narrow, { 0, 0 });
    check(queue.size() == 3 && queue.at(1).display_vsync_connection_object == wide,
        "disable discards exactly that registration");
    check(!display::register_notification_port_locked(state, process, wide, 999, 0, 0, true),
        "bad notification port must fail");
    check(queue.size() == 3 && queue.at(1).display_vsync_connection_object == wide,
        "failed registration leaves current queue intact");

    // The first waiter consumes the earlier ordinary message. A receive
    // reporting LARGE without consumption does not claim the next message.
    wait_for(state, 1);
    state.handoff_queued_mach_messages_locked(port);
    check(state.mach_receive_waiters.find(1)->message->bytes == leading.bytes, "FIFO handoff order");
    wait_for(state, 2, true);
    state.handoff_queued_mach_messages_locked(port);
    check(state.mach_receive_waiters.find(2)->state == Waiters::State::TooLarge &&
          queue.front().display_vsync_connection_object == wide, "failed-large receive leaves queued message");
    pulse_at(state, first + 5 * pulse);
    check_wire(queue.front(), wide, true, 1, first + 5 * pulse, wide_ref);
    wait_for(state, 3);
    state.handoff_queued_mach_messages_locked(port);
    auto& claimed = *state.mach_receive_waiters.find(3)->message;
    const auto claimed_bytes = claimed.bytes;
    wait_for(state, 4);
    state.handoff_queued_mach_messages_locked(port);
    check(queue.empty(), "drain all FIFO items");
    wait_for(state, 5);
    pulse_at(state, first + 6 * pulse);
    const auto& direct = *state.mach_receive_waiters.find(5)->message;
    check_wire(direct, wide, true, 2, first + 6 * pulse, wide_ref);
    check(queue.empty(), "direct handoff is outside Mach queue");
    pulse_at(state, first + 7 * pulse);
    check_wire(queue.front(), wide, true, 3, first + 7 * pulse, wide_ref);
    check_wire(direct, wide, true, 2, first + 6 * pulse, wide_ref);
    check(claimed.bytes == claimed_bytes, "previously claimed message never refreshed");

    const auto old_generation = queue.front().display_vsync_registration_generation;
    attach(state, process, wide, replacement_port, true);
    check(queue.empty() && state.iokit_display_vsync.at(wide).registration_generation != old_generation,
        "replacement registration discards queued message and changes generation");
    arm(state, process, wide, wide_ref);
    pulse_at(state, first + 8 * pulse);
    auto& replacement = state.mach_queues.at(replacement_port);
    check_wire(replacement.front(), wide, true, 1, first + 8 * pulse, wide_ref);
    display::close_connection_locked(state, wide);
    check(replacement.empty() && !display::next_vsync_deadline_locked(state), "close cancels queue and deadline");
    arm(state, process, narrow, narrow_ref);
    check(state.mach_port_objects.erase(port), "simulate dead notification port");
    state.mach_queues.erase(port);
    pulse_at(state, first + 9 * pulse);
    check(!state.mach_queues.contains(port) && !state.iokit_display_vsync.contains(narrow),
        "dead port retires registration and never creates a queue");
    std::puts("VSync wire and queue checks passed");
}
