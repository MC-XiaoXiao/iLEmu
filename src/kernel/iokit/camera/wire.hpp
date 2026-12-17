// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ilemu::kernel_iokit::camera {

// Camera user clients use packed little-endian fields. The caller validates
// the complete record size before reading or writing any of its fields.
inline std::uint32_t word(std::span<const std::byte> bytes, std::size_t offset)
{
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<std::uint32_t>(bytes[offset + i]) << (8U * i);
    return value;
}

inline void put(
    std::span<std::byte> bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<std::byte>(value >> (8U * i));
}

} // namespace ilemu::kernel_iokit::camera
