// SPDX-License-Identifier: MPL-2.0
#include "foundation/vm_map.hpp"
#include <cassert>

int main()
{
    using namespace ilemu;
    constexpr auto read = MemoryPermission::Read;
    constexpr auto write = MemoryPermission::Write;
    constexpr auto rw = read | write;
    constexpr std::uint32_t base = 0xffff0000U;
    constexpr std::uint64_t limit = 1ULL << 32;
    constexpr std::uint32_t page = 0x1000;
    VmMap map;
    map.map_or(base, base + page, read);
    map.map_or(base + 2 * page, base + 4 * page, read);
    map.map_or(base + 5 * page, limit, read);
    map.map_or(base + page, base + 5 * page, read);
    assert(map.region_count() == 1 && map.region_at_or_after(base)->end == limit);

    const auto first = base + page;
    const auto last = base + 5 * page;
    assert(map.protect(first, last, rw).error == VmMap::ProtectionError::None);
    assert(map.region_count() == 3);
    assert(map.inherit(first, last, VmInheritance::Share));
    assert(map.protect(first, last, read).error == VmMap::ProtectionError::None);
    assert(map.region_count() == 3);
    assert(map.inherit(first, last, VmInheritance::Copy));
    assert(map.region_count() == 1);

    map.unmap(first, last);
    assert(map.region_count() == 2 && map.region_at_or_after(first)->address == last);
    assert(map.region_at_or_after(0xffffffffU)->end == limit);
    assert(map.protect(base, limit, rw).error == VmMap::ProtectionError::Unmapped);
    map.map_or(first, last, read, { read, VmInheritance::Copy });
    assert(map.region_count() == 3);
    assert(map.protect(base, limit, rw).error == VmMap::ProtectionError::ProtectionFailure);
    assert(!map.accessible(base, base + page, write));
    assert(map.protect(first, last, rw, false, true).error == VmMap::ProtectionError::None);
    assert(map.region_at_or_after(first)->maximum_permissions == rw);
    map.unmap(0, limit);
    assert(!map.region_at_or_after(0));
}
