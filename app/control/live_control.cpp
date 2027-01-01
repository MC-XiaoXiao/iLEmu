// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Parse interactive control commands and monitor their input channel.

#include "app/live_control.hpp"
#include <fcntl.h>
#include <stdexcept>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include <poll.h>
#include <unistd.h>

namespace ilemu {
namespace {

    constexpr std::size_t read_buffer_size = 4096;
    constexpr std::size_t maximum_buffered_input = 64 * 1024;
    constexpr std::int64_t default_drag_duration_ms = 300;
    constexpr std::size_t default_drag_steps = 18;
    constexpr std::int64_t maximum_drag_duration_ms = 5'000;
    constexpr std::size_t maximum_drag_steps = 64;
    constexpr std::int64_t default_tap_duration_ms = 80;
    constexpr std::int64_t maximum_button_hold_ms = 60'000;
    constexpr auto drag_release_delay = std::chrono::milliseconds { 16 };
    LiveControlCommand error_command(std::string message)
    {
        LiveControlCommand result;
        result.kind = LiveControlCommandKind::Error;
        result.message = std::move(message);
        return result;
    }

    LiveControlCommand simple_command(LiveControlCommandKind kind)
    {
        LiveControlCommand result;
        result.kind = kind;
        return result;
    }

    std::string trim(std::string value)
    {
        const auto first = value.find_first_not_of(" \t\r");
        if (first == std::string::npos)
            return { };
        const auto last = value.find_last_not_of(" \t\r");
        return value.substr(first, last - first + 1U);
    }

    bool valid_touch_position(float x, float y, DisplayGeometry geometry)
    {
        return std::isfinite(x) && std::isfinite(y) && x >= 0.0F && y >= 0.0F &&
               x < static_cast<float>(geometry.width) &&
               y < static_cast<float>(geometry.height);
    }

    LiveControlCommand make_drag_command(float start_x, float start_y,
        float end_x, float end_y, std::int64_t duration_ms, std::size_t steps,
        std::string gesture_name,
        std::chrono::milliseconds release_delay = drag_release_delay,
        std::chrono::milliseconds start_delay = std::chrono::milliseconds { 0 })
    {
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::Gesture;
        command.message = std::move(gesture_name);
        command.gesture.reserve(steps + 2U);
        command.gesture.push_back(LiveTouchEvent {
            start_delay, TouchInput { TouchPhase::Down, start_x, start_y } });
        const auto duration = std::chrono::milliseconds { duration_ms };
        for (std::size_t step = 1; step <= steps; ++step) {
            const auto fraction =
                static_cast<float>(step) / static_cast<float>(steps);
            command.gesture.push_back(
                LiveTouchEvent { start_delay + duration * step / steps,
                    TouchInput { TouchPhase::Move,
                        start_x + (end_x - start_x) * fraction,
                        start_y + (end_y - start_y) * fraction } });
        }
        command.gesture.push_back(
            LiveTouchEvent { start_delay + duration + release_delay,
                TouchInput { TouchPhase::Up, end_x, end_y } });
        return command;
    }

    std::optional<TouchPhase> parse_phase(std::string_view value)
    {
        if (value == "down")
            return TouchPhase::Down;
        if (value == "move")
            return TouchPhase::Move;
        if (value == "up")
            return TouchPhase::Up;
        if (value == "cancel")
            return TouchPhase::Cancel;
        return std::nullopt;
    }

    std::optional<SystemButton> parse_system_button(std::string_view value)
    {
        if (value == "home")
            return SystemButton::Home;
        if (value == "lock")
            return SystemButton::Lock;
        if (value == "volume-up")
            return SystemButton::VolumeUp;
        if (value == "volume-down")
            return SystemButton::VolumeDown;
        return std::nullopt;
    }

    std::optional<std::chrono::milliseconds> parse_button_hold(
        std::string_view value)
    {
        std::istringstream parser { std::string { value } };
        std::int64_t duration_ms = 0;
        std::string trailing;
        if (!(parser >> duration_ms) || (parser >> trailing) ||
            duration_ms <= 0 || duration_ms > maximum_button_hold_ms) {
            return std::nullopt;
        }
        return std::chrono::milliseconds { duration_ms };
    }

} // namespace

LiveControl::LiveControl(int descriptor, DisplayGeometry geometry,
    SystemGestures system_gestures)
    : descriptor_ { descriptor }
    , geometry_ { geometry.valid() ? geometry : default_display_geometry }
    , system_gestures_ { system_gestures }
{
    int descriptors[2];
    if (::pipe(descriptors) != 0)
        throw std::runtime_error { "cannot create control wake pipe" };
    wake_read_ = descriptors[0];
    wake_write_ = descriptors[1];
    for (const auto fd : descriptors) {
        const auto flags = ::fcntl(fd, F_GETFL);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
            ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
            ::close(wake_read_);
            ::close(wake_write_);
            throw std::runtime_error { "cannot configure control wake pipe" };
        }
    }
    if (descriptor_ < 0)
        closed_ = true;
}

std::vector<LiveControlCommand> LiveControl::poll()
{
    std::vector<LiveControlCommand> commands;
    if (closed_)
        return commands;

    pollfd descriptor { descriptor_, POLLIN | POLLHUP, 0 };
    const auto ready = ::poll(&descriptor, 1, 0);
    if (ready < 0) {
        if (errno != EINTR) {
            closed_ = true;
            commands.push_back(error_command("stdin polling failed"));
        }
        return commands;
    }
    if (ready == 0)
        return commands;

    if ((descriptor.revents & POLLIN) != 0) {
        char bytes[read_buffer_size];
        const auto received = ::read(descriptor_, bytes, sizeof(bytes));
        if (received > 0) {
            buffered_input_.append(bytes, static_cast<std::size_t>(received));
        } else if (received == 0) {
            closed_ = true;
        } else if (errno != EINTR && errno != EAGAIN) {
            closed_ = true;
            commands.push_back(error_command("stdin read failed"));
        }
    }
    if ((descriptor.revents & POLLHUP) != 0 &&
        (descriptor.revents & POLLIN) == 0) {
        closed_ = true;
    }

    if (buffered_input_.size() > maximum_buffered_input) {
        buffered_input_.clear();
        commands.push_back(error_command("control input exceeded 64 KiB"));
        return commands;
    }

    std::size_t newline = 0;
    while ((newline = buffered_input_.find('\n')) != std::string::npos) {
        auto parsed = parse_line(buffered_input_.substr(0, newline));
        buffered_input_.erase(0, newline + 1U);
        commands.insert(commands.end(), std::make_move_iterator(parsed.begin()),
            std::make_move_iterator(parsed.end()));
    }
    return commands;
}

LiveControl::~LiveControl()
{
    if (wake_read_ >= 0)
        ::close(wake_read_);
    if (wake_write_ >= 0)
        ::close(wake_write_);
}

void LiveControl::wake_event_wait() noexcept
{
    const char byte = 1;
    if (wake_write_ >= 0)
        while (::write(wake_write_, &byte, 1) < 0 && errno == EINTR) { }
}

void LiveControl::wait_for(std::chrono::nanoseconds timeout)
{
    if (closed_ || timeout <= std::chrono::nanoseconds::zero())
        return;
    const auto nanoseconds = timeout.count();
    pollfd descriptors[] { { descriptor_, POLLIN | POLLHUP, 0 },
        { wake_read_, POLLIN, 0 } };
#if defined(__linux__)
    // File I/O and realtime pacing can request a sub-millisecond deadline.
    // Keep that precision instead of extending every such wait to a full ms.
    const timespec poll_timeout {
        static_cast<time_t>(nanoseconds / 1'000'000'000),
        static_cast<long>(nanoseconds % 1'000'000'000)
    };
    while (::ppoll(descriptors, 2, &poll_timeout, nullptr) < 0 && errno == EINTR) { }
#else
    const auto whole_milliseconds = nanoseconds / 1'000'000;
    const auto milliseconds =
        whole_milliseconds + (nanoseconds % 1'000'000 != 0 ? 1 : 0);
    const auto poll_timeout =
        milliseconds >= INT_MAX ? INT_MAX : static_cast<int>(milliseconds);
    while (::poll(descriptors, 2, poll_timeout) < 0 && errno == EINTR) { }
#endif
    if ((descriptors[1].revents & POLLIN) != 0) {
        char bytes[128];
        while (::read(wake_read_, bytes, sizeof(bytes)) > 0) { }
    }
}

std::vector<LiveControlCommand> LiveControl::parse_line(std::string line)
{
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    // Preserve leading/trailing spaces in committed text. The first space
    // after the command is the delimiter; everything after it is payload.
    if (line.starts_with("text ")) {
        auto command = simple_command(LiveControlCommandKind::Text);
        command.message = line.substr(5);
        return { std::move(command) };
    }
    line = trim(std::move(line));
    if (line.empty() || line.front() == '#')
        return { };

    std::istringstream parser { line };
    std::string operation;
    parser >> operation;
    if (operation == "sensor" || operation == "camera") {
        auto command = simple_command(operation == "camera"
            ? LiveControlCommandKind::Camera : LiveControlCommandKind::Sensor);
        std::getline(parser, command.message);
        return { std::move(command) };
    }
    if (operation == "key") {
        std::string key, trailing;
        parser >> key;
        if (parser >> trailing)
            return { error_command("key requires backspace, return or tab") };
        auto command = simple_command(LiveControlCommandKind::Text);
        if (key == "backspace")
            command.message = "\b";
        else if (key == "return")
            command.message = "\n";
        else if (key == "tab")
            command.message = "\t";
        else
            return { error_command("key requires backspace, return or tab") };
        return { std::move(command) };
    }
    if (operation == "quit")
        return { simple_command(LiveControlCommandKind::Quit) };
    if (operation == "status")
        return { simple_command(LiveControlCommandKind::Status) };
    if (operation == "help")
        return { simple_command(LiveControlCommandKind::Help) };
    if (operation == "ps" || operation == "processes" ||
        operation == "threads") {
        std::string filter;
        std::string trailing;
        parser >> filter;
        if ((parser >> trailing) ||
            (operation == "threads" && filter.empty())) {
            return { error_command(operation == "threads"
                    ? "threads requires one PID or name"
                    : "ps accepts at most one PID or name") };
        }
        auto command = simple_command(operation == "threads"
                ? LiveControlCommandKind::Threads
                : LiveControlCommandKind::Processes);
        command.message = std::move(filter);
        return { std::move(command) };
    }
    if (operation == "perf-begin") {
        std::string label;
        std::string trailing;
        if (!(parser >> label))
            label = "default";
        if (parser >> trailing) {
            return { error_command("perf-begin accepts at most one label") };
        }
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::PerfBegin;
        command.message = std::move(label);
        return { std::move(command) };
    }
    if (operation == "perf-end") {
        std::string trailing;
        if (parser >> trailing)
            return { error_command("perf-end does not accept arguments") };
        return { simple_command(LiveControlCommandKind::PerfEnd) };
    }
    if (operation == "button") {
        std::string button_name;
        std::string phase_name;
        std::string trailing;
        if (!(parser >> button_name >> phase_name) || (parser >> trailing)) {
            return { error_command(
                "button requires BUTTON down|up; BUTTON is home, lock, "
                "volume-up, or volume-down") };
        }
        const auto button = parse_system_button(button_name);
        const auto phase =
            phase_name == "down"
                ? std::optional<SystemButtonPhase> { SystemButtonPhase::Down }
            : phase_name == "up"
                ? std::optional<SystemButtonPhase> { SystemButtonPhase::Up }
                : std::nullopt;
        if (!button || !phase) {
            return { error_command(
                "button requires BUTTON down|up; BUTTON is home, lock, "
                "volume-up, or volume-down") };
        }
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::Button;
        command.system_button = SystemButtonInput { *button, *phase };
        return { std::move(command) };
    }
    if (operation == "click") {
        std::string button_name;
        std::size_t count = 0;
        std::string trailing;
        constexpr std::size_t maximum_button_clicks = 64;
        if (!(parser >> button_name >> count) || (parser >> trailing) ||
            count == 0 || count > maximum_button_clicks) {
            return { error_command("click requires BUTTON COUNT (1..64)") };
        }
        const auto button = parse_system_button(button_name);
        if (!button)
            return { error_command("click requires a supported BUTTON") };
        auto command = simple_command(LiveControlCommandKind::ButtonClicks);
        command.system_button = { *button, SystemButtonPhase::Down };
        command.button_click_count = count;
        return { std::move(command) };
    }
    if (operation == "hold") {
        std::string button_name;
        std::string duration_token;
        std::string trailing;
        if (!(parser >> button_name >> duration_token) ||
            (parser >> trailing)) {
            return { error_command("hold requires BUTTON DURATION-MS") };
        }
        const auto button = parse_system_button(button_name);
        const auto duration = parse_button_hold(duration_token);
        if (!button || !duration) {
            return { error_command(
                "hold requires a supported BUTTON and duration 1..60000 ms") };
        }
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::ButtonHold;
        command.system_button =
            SystemButtonInput { *button, SystemButtonPhase::Down };
        command.button_hold = *duration;
        return { std::move(command) };
    }
    // `home` is the public command: it injects the physical Home/Menu button,
    // whose effect is context-sensitive firmware behavior (wake while asleep,
    // App exit while awake). Keep the old spelling as an undocumented input
    // alias so existing control scripts do not break.
    if (operation == "home" || operation == "wake") {
        std::string trailing;
        if (parser >> trailing)
            return { error_command(operation + " does not accept arguments") };
        return { simple_command(LiveControlCommandKind::Home) };
    }
    if (operation == "lock") {
        std::string duration_token;
        if (!(parser >> duration_token))
            return { simple_command(LiveControlCommandKind::Lock) };
        std::string trailing;
        if (parser >> trailing)
            return { error_command("lock accepts at most one hold duration") };
        const auto duration = parse_button_hold(duration_token);
        if (!duration) {
            return { error_command(
                "lock hold duration must be between 1 and 60000 ms") };
        }
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::ButtonHold;
        command.system_button =
            SystemButtonInput { SystemButton::Lock, SystemButtonPhase::Down };
        command.button_hold = *duration;
        return { std::move(command) };
    }
    if (operation == "volume-up" || operation == "volume-down") {
        std::string trailing;
        if (parser >> trailing) {
            return { error_command(operation + " does not accept arguments") };
        }
        return { simple_command(operation == "volume-up"
                                    ? LiveControlCommandKind::VolumeUp
                                    : LiveControlCommandKind::VolumeDown) };
    }
    if (operation == "ringer") {
        std::string state;
        std::string trailing;
        if (!(parser >> state) || (parser >> trailing) ||
            (state != "ring" && state != "silent")) {
            return { error_command("ringer requires exactly ring or silent") };
        }
        return { simple_command(state == "ring"
                                    ? LiveControlCommandKind::RingerRing
                                    : LiveControlCommandKind::RingerSilent) };
    }
    if (operation == "snapshot") {
        std::string path;
        std::getline(parser, path);
        path = trim(std::move(path));
        if (path.empty())
            return { error_command("snapshot requires an output path") };
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::Snapshot;
        command.path = std::move(path);
        return { std::move(command) };
    }
    if (operation == "snapshot-sequence") {
        std::string path_prefix;
        std::int64_t interval_ms = 0;
        std::size_t count = 0;
        if (!(parser >> path_prefix >> interval_ms >> count)) {
            return { error_command(
                "snapshot-sequence requires PATH-PREFIX INTERVAL-MS COUNT") };
        }
        std::string trailing;
        if (parser >> trailing) {
            return { error_command(
                "snapshot-sequence accepts exactly 3 arguments") };
        }
        constexpr std::int64_t maximum_interval_ms = 60'000;
        constexpr std::size_t maximum_snapshot_count = 1'000;
        if (interval_ms < 0 || interval_ms > maximum_interval_ms) {
            return { error_command(
                "snapshot-sequence interval must be between 0 and 60000 ms") };
        }
        if (count == 0 || count > maximum_snapshot_count) {
            return { error_command(
                "snapshot-sequence count must be between 1 and 1000") };
        }
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::SnapshotSequence;
        command.path = std::move(path_prefix);
        command.snapshot_interval = std::chrono::milliseconds { interval_ms };
        command.snapshot_count = count;
        return { std::move(command) };
    }
    if (operation == "unlock") {
        std::string trailing;
        if (parser >> trailing)
            return { error_command("unlock does not accept arguments") };
        if (system_gestures_.unlock_interaction == UnlockInteraction::PressHome) {
            auto command = simple_command(LiveControlCommandKind::UnlockHome);
            command.button_delay = std::chrono::milliseconds {
                system_gestures_.unlock.wake_settle_delay_ms };
            command.button_hold = std::chrono::milliseconds { default_tap_duration_ms };
            return { std::move(command) };
        }
        const auto width = static_cast<float>(geometry_.width);
        const auto height = static_cast<float>(geometry_.height);
        const auto& unlock = system_gestures_.unlock;
        auto command = make_drag_command(width * unlock.start_x_fraction,
            height * unlock.start_y_fraction, width * unlock.end_x_fraction,
            height * unlock.end_y_fraction, unlock.duration_ms, unlock.steps,
            "unlock", std::chrono::milliseconds { unlock.release_delay_ms },
            std::chrono::milliseconds { unlock.wake_settle_delay_ms });
        command.wake_display = true;
        return { std::move(command) };
    }
    if (operation == "drag" || operation == "swipe") {
        float start_x = 0.0F;
        float start_y = 0.0F;
        float end_x = 0.0F;
        float end_y = 0.0F;
        std::int64_t duration_ms = default_drag_duration_ms;
        std::size_t steps = default_drag_steps;
        if (!(parser >> start_x >> start_y >> end_x >> end_y)) {
            return { error_command(
                "drag requires x1 y1 x2 y2 [duration-ms] [steps]") };
        }
        parser >> std::ws;
        if (!parser.eof()) {
            if (!(parser >> duration_ms)) {
                return { error_command("drag duration must be an integer") };
            }
            parser >> std::ws;
            if (!parser.eof()) {
                if (!(parser >> steps)) {
                    return { error_command("drag steps must be an integer") };
                }
                parser >> std::ws;
            } else if (duration_ms > 0) {
                // Short, duration-only gestures still need a millisecond per move.
                steps = std::min(steps, static_cast<std::size_t>(duration_ms));
            }
        }
        if (!parser.eof() ||
            !valid_touch_position(start_x, start_y, geometry_) ||
            !valid_touch_position(end_x, end_y, geometry_) ||
            duration_ms <= 0 || duration_ms > maximum_drag_duration_ms ||
            steps == 0 || steps > maximum_drag_steps ||
            duration_ms < static_cast<std::int64_t>(steps)) {
            return { error_command(
                "drag coordinates must be inside " +
                std::to_string(geometry_.width) + "x" +
                std::to_string(geometry_.height) +
                "; duration must be "
                "1..5000 ms and at least steps; steps must be 1..64") };
        }

        return { make_drag_command(
            start_x, start_y, end_x, end_y, duration_ms, steps, "drag") };
    }

    std::string phase_name;
    if (operation == "touch") {
        parser >> phase_name;
    } else {
        phase_name = operation;
    }
    if (operation == "tap") {
        float x = 0.0F;
        float y = 0.0F;
        std::int64_t duration_ms = default_tap_duration_ms;
        if (!(parser >> x >> y)) {
            return { error_command("tap requires x y [hold-ms]") };
        }
        parser >> std::ws;
        if (!parser.eof()) {
            if (!(parser >> duration_ms))
                return { error_command(
                    "tap hold duration must be an integer") };
            parser >> std::ws;
        }
        if (!parser.eof() || !valid_touch_position(x, y, geometry_) ||
            duration_ms <= 0 || duration_ms > maximum_drag_duration_ms) {
            return { error_command("tap coordinates must be inside " +
                                   std::to_string(geometry_.width) + "x" +
                                   std::to_string(geometry_.height) +
                                   " and hold duration must be "
                                   "1..5000 ms") };
        }
        LiveControlCommand command;
        command.kind = LiveControlCommandKind::Gesture;
        command.message = "tap";
        command.gesture = {
            LiveTouchEvent { std::chrono::milliseconds { 0 },
                TouchInput { TouchPhase::Down, x, y } },
            LiveTouchEvent { std::chrono::milliseconds { duration_ms },
                TouchInput { TouchPhase::Up, x, y } },
        };
        return { std::move(command) };
    }

    const auto phase = parse_phase(phase_name);
    float x = 0.0F;
    float y = 0.0F;
    if (!phase || !(parser >> x >> y) || !valid_touch_position(x, y, geometry_)) {
        return { error_command(
            "expected touch <down|move|up|cancel> x y [contact-id] inside " +
            std::to_string(geometry_.width) + "x" +
            std::to_string(geometry_.height)) };
    }
    LiveControlCommand command;
    command.kind = LiveControlCommandKind::Touch;
    command.touch = TouchInput { *phase, x, y };
    parser >> std::ws;
    if (!parser.eof()) {
        if (parser.peek() == '-' || !(parser >> command.touch.contact_id) ||
            !(parser >> std::ws).eof())
            return { error_command("expected one unsigned touch contact ID") };
    }
    return { std::move(command) };
}

} // namespace ilemu
