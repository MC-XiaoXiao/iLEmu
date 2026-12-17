// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define the session-facing window, presentation and native input
// boundary.

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "foundation/display_geometry.hpp"
#include "foundation/system_button_input.hpp"
#include "foundation/text_input.hpp"
#include "foundation/touch_input.hpp"
#include "graphics/gles_renderer.hpp"

namespace ilemu {

struct DisplayFrame;

// Host window and input contract consumed by an emulator session. Concrete
// presenters own window-system resources and translate native events.
class DisplayPresenter {
public:
    virtual ~DisplayPresenter() = default;
    [[nodiscard]] virtual std::optional<VulkanPresenterConfiguration>
    vulkan_presenter_configuration() const = 0;
    virtual void set_host_graphics(
        std::shared_ptr<HostGraphicsDevice> graphics) = 0;
    // Zero restores the frontend's nominal refresh interval.
    virtual void set_measured_display_period(std::chrono::nanoseconds) { }
    // A panel-synchronized source already paces its own submissions.
    virtual void set_source_paced(bool) { }
    virtual void present(DisplayFrame frame) = 0;
    // Direct admission can hand a frame to the presenter without an owner poll.
    [[nodiscard]] virtual bool needs_event_pump_after_present() const { return true; }
    virtual void flush_presentation() = 0;
    // A Guest submission can arrive just before the scheduler enters its
    // interactive idle wait.  The scheduler must poll again before sleeping
    // when the ordered display mailbox already owns a frame.
    [[nodiscard]] virtual bool has_pending_presentation() = 0;
    // Counts frames accepted by the native swapchain or software presenter.
    [[nodiscard]] virtual std::uint64_t presented_frames() const = 0;
    // Returns false after the user closes the window.
    [[nodiscard]] virtual bool poll_events() = 0;
    // An implemented wake must also interrupt a wait that is about to start.
    [[nodiscard]] virtual bool supports_completion_wake() const noexcept
    { return false; }
    virtual void wake_event_wait() noexcept { }
    // Blocks on the host event queue until an event or the supplied deadline.
    // The caller remains responsible for processing Guest deadlines.
    [[nodiscard]] virtual bool wait_for_event(
        std::chrono::nanoseconds timeout) = 0;
    [[nodiscard]] virtual std::vector<TextInput> take_text_events()
    {
        return { };
    }
    [[nodiscard]] virtual std::vector<TouchInput> take_touch_events() = 0;
    [[nodiscard]] virtual std::vector<SystemButtonInput>
    take_button_events() = 0;
    [[nodiscard]] virtual std::vector<RingerSwitchInput>
    take_ringer_switch_events() = 0;
};

} // namespace ilemu
