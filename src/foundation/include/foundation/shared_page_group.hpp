/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/file_page_cache.hpp"

namespace ilemu {

// One ID per allocation or export. Concurrent imports and overlapping
// re-exports must never move an existing alias to a different stripe.
class SharedPageGroup {
public:
    void attach(GuestPageBacking& backing)
    {
        if (backing.file_backed() || backing.shared_group_id.load(std::memory_order_relaxed))
            return;
        if (!id_)
            id_ = next_.fetch_add(1, std::memory_order_relaxed);
        std::uint64_t unset = 0;
        backing.shared_group_id.compare_exchange_strong(unset, id_, std::memory_order_relaxed);
    }

private:
    static inline std::atomic<std::uint64_t> next_ { 1 };
    std::uint64_t id_ {};
};

} // namespace ilemu
