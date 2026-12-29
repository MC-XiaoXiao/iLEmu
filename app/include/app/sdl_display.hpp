// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Present guest frames in an SDL window and coordinate native
// presentation.

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "graphics/display_presenter.hpp"
#include "graphics/gles_renderer.hpp"
#include "foundation/system_button_input.hpp"
#include "foundation/touch_input.hpp"

namespace ilemu {

struct DisplayFrame;

class SdlDisplay final : public DisplayPresenter {
public:
    SdlDisplay(DisplayGeometry frame_geometry, DisplayGeometry input_geometry);
    ~SdlDisplay() override;
    SdlDisplay(const SdlDisplay&) = delete;
    SdlDisplay& operator=(const SdlDisplay&) = delete;

    [[nodiscard]] static bool available();
#if defined(__ANDROID__)
    static void set_android_surface_available(bool available);
#endif
    [[nodiscard]] std::optional<VulkanPresenterConfiguration>
    vulkan_presenter_configuration() const override;
    void set_host_graphics(
        std::shared_ptr<HostGraphicsDevice> graphics) override;
    void set_measured_display_period(std::chrono::nanoseconds period) override;
    void set_source_paced(bool paced) override;
    void present(DisplayFrame frame) override;
    [[nodiscard]] bool needs_event_pump_after_present() const override;
    void flush_presentation() override;
    // A Guest submission can arrive just before the scheduler enters its
    // interactive idle wait.  The scheduler must poll again before sleeping
    // when the ordered display mailbox already owns a frame.
    [[nodiscard]] bool has_pending_presentation() override;
    // Counts frames accepted by the native swapchain, or completed by the SDL
    // software presenter.
    [[nodiscard]] std::uint64_t presented_frames() const override;
    // Returns false after the user closes the window.
    [[nodiscard]] bool poll_events() override;
    [[nodiscard]] bool supports_completion_wake() const noexcept override
    { return available(); }
    void wake_event_wait() noexcept override;
    // Blocks on the SDL event queue until an event or the supplied deadline.
    // The caller remains responsible for processing Guest deadlines.
    [[nodiscard]] bool wait_for_event(
        std::chrono::nanoseconds timeout) override;
    [[nodiscard]] std::vector<TextInput> take_text_events() override;
    [[nodiscard]] std::vector<TouchInput> take_touch_events() override;
    [[nodiscard]] std::vector<SystemButtonInput> take_button_events() override;
    [[nodiscard]] std::vector<RingerSwitchInput>
    take_ringer_switch_events() override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ilemu
