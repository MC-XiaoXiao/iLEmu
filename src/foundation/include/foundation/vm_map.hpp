// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest virtual-memory intervals, protections and mapping
// operations.

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>

#include "foundation/memory_permission.hpp"

namespace ilemu {

enum class VmInheritance : std::uint8_t {
    Share = 0,
    Copy = 1,
    None = 2,
};

// Creation attributes are independent of current access permissions. In
// particular, initializing a maximum must not grant or trim current access.
struct VmMappingAttributes {
    MemoryPermission maximum_permissions { MemoryPermission::Read |
        MemoryPermission::Write | MemoryPermission::Execute };
    VmInheritance inheritance { VmInheritance::Copy };
};

// Compact, non-overlapping vm_map-style metadata. Callers retain their own
// synchronization; this class only owns mapping, protection, and fork
// inheritance intervals.
class VmMap {
public:
    struct MappingRegion {
        std::uint32_t address { };
        std::uint64_t end { };
        MemoryPermission permissions { MemoryPermission::None };
        VmInheritance inheritance { VmInheritance::Copy };
        MemoryPermission maximum_permissions { MemoryPermission::Read |
            MemoryPermission::Write | MemoryPermission::Execute };
    };

    void map_or(std::uint32_t start, std::uint64_t end,
        MemoryPermission permissions,
        VmMappingAttributes attributes = {});
    void unmap(std::uint32_t start, std::uint64_t end);
    enum class ProtectionError { None, Unmapped, ProtectionFailure };
    struct ProtectionResult {
        ProtectionError error { ProtectionError::None };
        bool executable_permissions_changed { };
    };
    [[nodiscard]] ProtectionResult protect(std::uint32_t start, std::uint64_t end,
        MemoryPermission permissions, bool set_maximum = false, bool copy = false);
    [[nodiscard]] bool inherit(std::uint32_t start, std::uint64_t end,
        VmInheritance inheritance);

    [[nodiscard]] bool accessible(
        std::uint32_t start, std::uint64_t end, MemoryPermission access) const;
    [[nodiscard]] bool overlaps(std::uint32_t start, std::uint64_t end) const;
    [[nodiscard]] std::optional<MappingRegion> region_at_or_after(
        std::uint32_t address) const;
    [[nodiscard]] std::size_t page_count(std::uint32_t page_size) const;
    [[nodiscard]] std::size_t region_count() const { return regions_.size(); }
    std::uint64_t mapped_bytes() const { return mapped_bytes_; }
    void clear() { regions_.clear(); mapped_bytes_ = 0; }

private:
    struct Region {
        std::uint64_t end { };
        MemoryPermission permissions { MemoryPermission::None };
        VmInheritance inheritance { VmInheritance::Copy };
        MemoryPermission maximum_permissions { MemoryPermission::Read |
            MemoryPermission::Write | MemoryPermission::Execute };
    };

    void split_at(std::uint64_t point);
    void coalesce(std::uint32_t start, std::uint64_t end);

    std::uint64_t mapped_bytes_ {};
    std::map<std::uint32_t, Region> regions_;
};

} // namespace ilemu
