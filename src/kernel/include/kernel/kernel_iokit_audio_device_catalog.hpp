// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Describe the virtual audio devices exposed through the IOKit
// registry.

#pragma once

#include "foundation/device_peripheral_profiles.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace ilemu::kernel_iokit::audio {

enum class IOAudio2StreamDirection { Input, Output };

struct IOAudio2StreamFormatDescription {
    std::uint32_t sample_rate;
    std::uint32_t format_id;
    std::uint32_t format_flags;
    std::uint32_t bytes_per_packet;
    std::uint32_t frames_per_packet;
    std::uint32_t bytes_per_frame;
    std::uint32_t channels_per_frame;
    std::uint32_t bits_per_channel;
};

struct IOAudio2StreamDescription {
    std::uint32_t identifier;
    IOAudio2StreamDirection direction;
    std::uint32_t starting_channel;
    std::uint32_t buffer_mapping_options;
    std::uint32_t buffer_size;
    IOAudio2StreamFormatDescription format;
    std::span<const IOAudio2StreamFormatDescription> available_formats;
};

struct IOAudio2SelectorItemDescription {
    std::uint32_t value;
    std::string_view name;
    bool built_in_microphone { };
};

struct IOAudio2ControlRangeDescription {
    std::uint64_t start_db_value;
    std::uint32_t integer_steps;
    std::uint32_t start_integer_value;
    std::uint64_t db_per_step;
};

struct IOAudio2ControlDescription {
    std::uint32_t identifier;
    std::uint32_t base_class;
    std::uint32_t control_class;
    std::uint32_t scope;
    std::uint32_t element;
    std::uint32_t value;
    bool read_only;
    std::optional<IOAudio2ControlRangeDescription> range;
    std::span<const IOAudio2SelectorItemDescription> items;
    // Engaged for multi-select controls, including an empty selection.
    std::optional<std::span<const std::uint32_t>> selected_items { };
};

struct IOAudio2DeviceDescription {
    std::string_view name;
    std::string_view manufacturer;
    std::string_view uid;
    // AudioHardware transport four-character code (for example, 'bltn' for a
    // device integrated into the platform).  It is part of the firmware-facing
    // registry contract, independent of the host audio backend.
    std::uint32_t transport_type;
    std::uint32_t io_buffer_frame_size;
    std::span<const IOAudio2StreamDescription> streams;
    std::span<const IOAudio2ControlDescription> controls;
    bool built_in_microphone { };
};

// A device catalog models hardware endpoints. Firmware-facing ABI details
// remain in IOKitAudioAbi so device differences never leak into MIG
// dispatch or host audio backends.
class IOAudio2DeviceCatalog final {
public:
    [[nodiscard]] static std::span<const IOAudio2DeviceDescription> devices(
        AudioHardwareProfile profile = AudioHardwareProfile::CodecBaseband);
    [[nodiscard]] static const IOAudio2DeviceDescription* find(
        std::string_view uid,
        AudioHardwareProfile profile = AudioHardwareProfile::CodecBaseband);
};

} // namespace ilemu::kernel_iokit::audio
