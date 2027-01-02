// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "foundation/device_display_profile.hpp"
#include "foundation/device_identity.hpp"
#include "foundation/device_input_profile.hpp"
#include "foundation/device_memory_profile.hpp"
#include "foundation/device_peripheral_profiles.hpp"
#include "foundation/device_processor_profile.hpp"
#include "foundation/device_security_profile.hpp"
#include <span>
#include <string_view>

namespace ilemu {

// Guest hardware contract, composed from independent capability profiles.
// Host renderer, windowing and execution resources belong to the session host.
struct DeviceModel {
    DeviceIdentity identity;
    DeviceProcessorProfile processor;
    DeviceMemoryProfile memory;
    DeviceDisplayProfile screen;
    DeviceInputProfile input;
    KeyBagCapabilities keybag;
    BasebandProfile baseband;
    AudioHardwareProfile audio { AudioHardwareProfile::CodecBaseband };
    AmbientLightSensorProfile ambient_light_sensor;

    CameraHardwareProfile camera { };

    static const DeviceModel& default_model();
    [[nodiscard]] static std::span<const DeviceModel> available_models();
    [[nodiscard]] static const DeviceModel* find(std::string_view product_type);
};

} // namespace ilemu
