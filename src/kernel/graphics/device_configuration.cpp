// SPDX-License-Identifier: GPL-3.0-or-later

#include "kernel/kernel_display_configuration.hpp"

#include "device_state/graphics_services_capabilities.hpp"
#include "foundation/device_model.hpp"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu {

void configure_kernel_display(KernelSharedState& state,
    const std::filesystem::path& rootfs, const DeviceModel& device)
{
    state.display_console.configure(state.darwin_version);
    const auto& screen = device.screen;
    state.graphics_services_capability_memory =
        make_graphics_services_capability_memory(rootfs, device);
    state.graphics_accelerator = screen.accelerator;
    state.graphics_driver_bundle = screen.resolve_driver_bundle(rootfs);
    state.framebuffer_service_class =
        state.darwin_version >= DarwinGeneration::Ios7
            ? "AppleCLCD"
            : std::string { screen.framebuffer_service_class };
    state.external_framebuffer = screen.external_framebuffer;
    state.display_geometry = screen.panel;
    state.user_interface_geometry = screen.user_interface;
}

} // namespace ilemu
