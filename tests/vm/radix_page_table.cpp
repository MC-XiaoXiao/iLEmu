// SPDX-License-Identifier: MPL-2.0
#include "foundation/radix_page_table.hpp"
#include <cassert>
#include <memory>

namespace {
struct Page {
    std::shared_ptr<unsigned> backing;
    bool needs_copy {};
};
struct MetadataCopy {
    inline static unsigned copies {};
    void operator()(Page& page, bool needs_copy) const
    {
        ++copies;
        page.needs_copy |= needs_copy;
    }
};
}

int main()
{
    using Table = ilemu::RadixPageTable<Page, MetadataCopy>;
    Table parent;
    const auto add = [&](std::uint32_t address, unsigned value) {
        assert(parent.try_emplace(address, Page {std::make_shared<unsigned>(value)}).second);
    };
    add(0U, 1U);
    add(0x003ff000U, 2U);
    add(0x00400000U, 3U);
    add(0xfffff000U, 4U);
    parent.mark_copy_range(0U, 0x00400000U);
    parent.mark_copy_range(0xfffff000U, std::uint64_t {1} << 32U);
    Table child = parent;
    assert(MetadataCopy::copies == 0U);
    assert(parent.leaf_count() == 3U && child.size() == 4U);
    assert(child.find(0x123U) == parent.find(0U));
    assert(child.find(0x1000U) == nullptr);
    assert(child.lower_bound(1U)->first == 0x003ff000U);
    assert(child.lower_bound(0xfffff001U) == child.end());
    // Reading retains both metadata and backing identity.
    assert(child.metadata_shared(0U) && MetadataCopy::copies == 0U);
    auto* changed = child.writable(0U);
    assert(changed->needs_copy && MetadataCopy::copies == 2U);
    assert(changed->backing == parent.find(0U)->backing);
    assert(!child.metadata_shared(0U) && child.metadata_shared(0x00400000U));
    changed->backing = std::make_shared<unsigned>(*changed->backing);
    *changed->backing = 9U;
    assert(*parent.find(0U)->backing == 1U);
    assert(!child.writable(0x00400000U)->needs_copy);
    assert(child.writable(0xfffff000U)->needs_copy);
    unsigned removed {};
    child.erase_range(0U, 0x00400000U, [&](const Page&) { ++removed; });
    assert(removed == 2U && child.size() == 2U && parent.size() == 4U);
    child.erase_range(0xfffff000U, std::uint64_t {1} << 32U,
        [&](const Page&) { ++removed; });
    assert(removed == 3U && child.leaf_count() == 1U);
    assert(parent.find(0xfffff000U));
    // A removed slot must not retain its previous range's COW marker.
    child.try_emplace(0xfffff000U, Page {std::make_shared<unsigned>(5U)});
    assert(!child.copy_required(0xfffff000U));
}
