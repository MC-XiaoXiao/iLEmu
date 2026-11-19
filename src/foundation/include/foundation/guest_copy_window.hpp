// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "foundation/address_space.hpp"

namespace ilemu {

// A bounded user-memory copy scope. The checked page copies reuse this gate,
// preserving faults, COW, permissions and write accounting. Kernel callers
// acquire the gate before short source locks; no guest pointer escapes it.
class GuestCopyWindow {
public:
    explicit GuestCopyWindow(AddressSpace& memory)
        : memory_ { memory }, access_ { memory }
    {
    }

    [[nodiscard]] bool read(
        std::uint32_t address, std::span<std::byte> bytes) const
    {
        return memory_.copy_out(address, bytes);
    }

    [[nodiscard]] bool write(std::uint32_t address,
        std::span<const std::byte> bytes,
        std::size_t* transferred = nullptr) const
    {
        return memory_.copy_to_user(address, bytes, transferred);
    }

private:
    AddressSpace& memory_;
    AddressSpace::ExclusiveAccess access_;
};

} // namespace ilemu
