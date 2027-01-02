// SPDX-License-Identifier: GPL-3.0-or-later

#include "foundation/firmware_routine.hpp"

#include "foundation/address_space.hpp"
#include "foundation/content_identity.hpp"

#include <algorithm>
#include <span>

namespace ilemu {

bool FirmwareRoutine::matches(std::span<const std::byte> bytes) const
{
    return bytes.size() == size && std::ranges::equal(
        sha256(bytes).digest, std::as_bytes(std::span { digest }));
}

bool FirmwareRoutine::matches(AddressSpace& memory, std::uint32_t entry) const
{
    const auto bytes = memory.read_bytes(entry, size);
    return bytes && matches(*bytes);
}

} // namespace ilemu
