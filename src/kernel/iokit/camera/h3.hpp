// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/kernel_iokit_camera.hpp"

#include <array>
#include <deque>
#include <map>

namespace ilemu::kernel_iokit::camera {

// H2 and H3 share the surface callback ABI. H3 adds a second sensor and
// keeps independent color, exposure and focus settings for each one.
struct H3Client {
    struct Sensor {
        std::uint32_t frame_size { };
        std::uint32_t frame_rate { 30 };
        std::uint32_t color_space { };
        std::array<std::vector<std::byte>, 8> parameters;
    };
    std::array<Sensor, 2> sensors;
    std::uint32_t frame_format { };
    std::uint32_t sensor_type { };
    std::uint32_t active_sensor { };
    bool powered { };
    struct Frame {
        std::uint32_t surface;
        std::uint64_t publication, time;
        std::uint32_t sensor_id;
        bool scanning, still;
        std::uint8_t focus;
    };
    std::deque<Frame> frames;
    unsigned focus_frames { };
    std::uint8_t focus { 128 }, target { 128 };
    std::array<std::byte, 36> red_eye { };
    static constexpr std::uint32_t sensor_id(bool front)
    {
        return front ? 0x7738U : 0x5650U;
    }
    std::map<std::array<std::uint32_t, 3>, std::uint32_t> registers;
};

MethodResult h3_method_locked(KernelSharedState&, AddressSpace&,
    std::uint32_t connection, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_capacity, std::uint32_t output_capacity, Output*);

} // namespace ilemu::kernel_iokit::camera
