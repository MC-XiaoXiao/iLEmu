// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define host-independent live commands for emulator control and
// input injection.

#pragma once

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "foundation/display_geometry.hpp"
#include "foundation/system_button_input.hpp"
#include "foundation/touch_input.hpp"

namespace ilemu {

struct ApplicationInstallRequest;

enum class LiveControlCommandKind {
    Text,
    Touch,
    Gesture,
    Button,
    ButtonHold,
    ButtonClicks,
    UnlockHome,
    Home,
    Lock,
    VolumeUp,
    VolumeDown,
    RingerRing,
    RingerSilent,
    InstallApplication,
    Snapshot,
    SnapshotSequence,
    PerfBegin,
    PerfEnd,
    Status,
    Camera,
    Sensor,
    Processes,
    Threads,
    Help,
    Quit,
    Error,
};

struct LiveTouchEvent {
    std::chrono::milliseconds delay { };
    TouchInput input;
};

struct LiveControlCommand {
    LiveControlCommandKind kind { LiveControlCommandKind::Error };
    TouchInput touch;
    std::vector<LiveTouchEvent> gesture;
    SystemButtonInput system_button;
    std::chrono::milliseconds button_hold { };
    std::size_t button_click_count { };
    std::chrono::milliseconds button_delay { };
    bool wake_display { };
    std::filesystem::path path;
    std::chrono::milliseconds snapshot_interval { };
    std::size_t snapshot_count { };
    std::string message;
    std::shared_ptr<ApplicationInstallRequest> installation;
};

class ControlChannel {
public:
    virtual ~ControlChannel() = default;
    [[nodiscard]] virtual std::vector<LiveControlCommand> poll() = 0;
    // An implemented wake must also interrupt a wait that is about to start.
    [[nodiscard]] virtual bool supports_completion_wake() const noexcept
    { return false; }
    virtual void wake_event_wait() noexcept { }
    virtual void wait_for(std::chrono::nanoseconds timeout) = 0;
    [[nodiscard]] virtual bool closed() const = 0;
};

} // namespace ilemu
