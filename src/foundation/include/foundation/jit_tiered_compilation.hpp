// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <cstdint>

namespace ilemu {

struct JitTieredCompilationStats {
    std::uint64_t samples { };
    std::uint64_t captured { };
    std::uint64_t hot { };
    std::uint64_t optimized { };
    std::uint64_t installed { };
    std::uint64_t unchanged { };
    std::uint64_t ir_instructions_before { };
    std::uint64_t ir_instructions_after { };
    std::uint64_t busy { };
    std::uint64_t stale { };
    std::uint64_t failed { };
    std::uint64_t optimization_nanoseconds { };
    std::uint64_t publication_nanoseconds { };
    std::uint64_t retained_bytes { };
    std::uint64_t peak_retained_bytes { };
};

} // namespace ilemu
