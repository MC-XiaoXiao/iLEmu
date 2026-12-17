// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "wire.hpp"

#include "foundation/address_space.hpp"
#include "graphics/surface_store.hpp"

#include <array>

namespace ilemu::kernel_iokit::camera {

inline constexpr std::uint32_t h4_metadata_bytes = 4096;

inline bool write_h4_metadata(AddressSpace& memory,
    const SurfaceStore::Backing& surface, std::uint32_t timestamp,
    std::uint32_t sequence, std::uint32_t sensor_id, std::uint32_t mode,
    std::uint32_t width, std::uint32_t height, std::uint32_t focus,
    bool scanning, bool still, std::uint32_t rate)
{
    if (surface.allocation_size < h4_metadata_bytes || !width || !height ||
        width > 0xffffU || height > 0xffffU)
        return false;

    // H4ISPFrameMetadata uses a directory of byte offsets from the base.
    // The count includes absent entries, whose offsets must stay zero.
    constexpr std::uint32_t sensor = 0x40, exposure = 0x200, lens = 0x240;
    constexpr std::uint32_t ae = 0x300, af = 0xa00, awb = 0xc00;
    std::array<std::byte, h4_metadata_bytes> data { };
    put(data, 4, timestamp);
    put(data, 8, sequence);
    put(data, 12, 10);
    put(data, 0x10, sensor);
    put(data, 0x18, exposure);
    put(data, 0x1c, lens);
    put(data, 0x2c, ae);
    put(data, 0x30, af);
    put(data, 0x34, awb);

    const auto dimensions = width | (height << 16);
    put(data, sensor, sensor_id);
    put(data, sensor + 0x18, dimensions);
    // GlobalShutterFlag identifies the requested exposure. The low
    // halfword is the independent flash state.
    put(data, sensor + 0x28, still ? 1U << 16 : 0U);
    put(data, sensor + 0x30, rate);
    put(data, sensor + 0x38, dimensions); // Full sensor crop, origin (0, 0).
    put(data, sensor + 0x154, mode);

    // Host frames already have exposure and white balance applied. Supply
    // nominal values for the virtual sensor until host statistics are
    // available.
    constexpr std::uint32_t unity = 1U << 8;
    put(data, exposure, 16'667); // Microseconds.
    put(data, exposure + 4, unity | (unity << 16)); // AGC and ISP gain.
    put(data, exposure + 8, unity); // Sensor digital gain.
    put(data, ae, 1); // AEStable
    put(data, ae + 0xc, 128); // Average luma
    put(data, ae + 0x10, 128); // Target luma
    put(data, ae + 0x234, 1); // FullyExposed
    put(data, awb + 4, 1); // AWBStable
    put(data, awb + 8, 5'000); // Correlated color temperature, kelvin.

    // A falling edge of the 16-bit scanning flag delivers the autofocus
    // completion notification. The following halfword is AFStable.
    put(data, lens, focus & 0xffffU);
    // The host has already focused the image. Each sampled lens
    // position is settled, including samples taken during a search.
    constexpr std::uint32_t focus_score = 1U << 16;
    put(data, af, focus_score);
    for (unsigned i = 0; i < 16; ++i)
        put(data, af + 0x1c + i * 8, focus_score);
    put(data, af + 0x14, scanning ? 1U << 16 : 0U);
    put(data, af + 0x18, 1);
    put(data, af + 0x9c, 0xffffU); // No tracked face.
    return memory.copy_in(surface.base, data);
}

} // namespace ilemu::kernel_iokit::camera
