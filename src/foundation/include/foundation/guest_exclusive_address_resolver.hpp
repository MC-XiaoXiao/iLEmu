// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve shared exclusive-monitor addresses across guest address
// spaces.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <vector>

#include <dynarmic/interface/exclusive_monitor.h>

#include "foundation/address_space.hpp"

namespace ilemu {

// Maps Dynarmic's globally unique processor slots back to the AddressSpace
// that owns the Guest virtual address. The resolver is shared by all runtime
// clusters that use one process-wide ExclusiveMonitor.
class GuestExclusiveAddressResolver {
public:
    void bind(std::size_t processor_base, std::size_t processor_count,
        AddressSpace& memory);
    void unbind(std::size_t processor_base, std::size_t processor_count,
        AddressSpace& memory) noexcept;

    [[nodiscard]] Dynarmic::VAddr resolve(
        std::size_t processor_id, Dynarmic::VAddr address) const noexcept;

    static Dynarmic::VAddr resolve_callback(void* context,
        std::size_t processor_id, Dynarmic::VAddr address) noexcept;

private:
    // Writers serialize on mutex_. A reader pins the pointer until the
    // AddressSpace call returns, even when unbind races cluster teardown.
    struct Slot {
        static constexpr unsigned closed = 1U << 31;
        mutable std::atomic<unsigned> state { closed };
        AddressSpace* memory { };
    };
    std::array<Slot, 256> slots_;

    struct Binding {
        std::size_t begin { };
        std::size_t end { };
        AddressSpace* memory { };
    };

    mutable std::shared_mutex mutex_;
    std::vector<Binding> bindings_;
};

} // namespace ilemu
