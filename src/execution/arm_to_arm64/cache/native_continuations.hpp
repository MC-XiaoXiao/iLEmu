/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/code_memory.hpp"
#include "compilation_key.hpp"
#include "runtime/native_abi.hpp"
#include <array>
#include <cstdint>
namespace ilemu::execution::arm64 {
class NativeContinuations {
public:
    // Independent of table capacity: every edge polls stops, and paid guest
    // ticks bound the whole invocation even when its fragments are tiny.
    static constexpr std::uint64_t maximum_ticks = 32768;
    // Tiny fragments must not exhaust hops before the paid-tick bound.
    static constexpr unsigned maximum_hops = static_cast<unsigned>(maximum_ticks);
    struct Table {
        const void* domain = nullptr;
        std::uint64_t revision = 0, begin = 0, end = 0;
        TranslationKey profile;
        struct View {
            const void* domain = nullptr;
            std::uint64_t begin = 0, end = 0, cookie = 0;
        };
        // Validation belongs to a region as well as its opaque identity: a
        // custom source may use one identity for many separately pinned views.
        std::array<View, 6> views;
        // Keep the primary lookup unchanged. The second way uses a distinct
        // address index without increasing the fixed descriptor capacity.
        std::array<NativeContinuation, NativeContinuation::set_count *
            NativeContinuation::ways> entries;
        std::uint32_t replacement_mask = 0;
        NativeContinuation& select(std::uint32_t pc, std::uint32_t status)
        {
            const auto first = NativeContinuation::slot(pc, status);
            for (unsigned way = 0; way < NativeContinuation::ways; ++way) {
                auto& entry = entries[NativeContinuation::slot(pc, status, way) +
                    way * NativeContinuation::set_count];
                if (entry.entry && entry.pc == pc && entry.status == status)
                    return entry;
            }
            for (unsigned way = 0; way < NativeContinuation::ways; ++way) {
                auto& entry = entries[NativeContinuation::slot(pc, status, way) +
                    way * NativeContinuation::set_count];
                if (!entry.entry)
                    return entry;
            }
            const auto way = (replacement_mask >> first) & 1U;
            replacement_mask ^= 1U << first;
            return entries[NativeContinuation::slot(pc, status, way) +
                way * NativeContinuation::set_count];
        }
    };
    explicit NativeContinuations(CodeAllocator&);
    std::size_t retained_bytes() const { return sizeof(*this) + dispatcher_->capacity(); }
    const void* dispatcher() const { return dispatcher_->entry(); }
    std::array<Table, 2> tables;
    unsigned replacement = 0;
private:
    std::unique_ptr<ExecutableCode> dispatcher_;
};
}
