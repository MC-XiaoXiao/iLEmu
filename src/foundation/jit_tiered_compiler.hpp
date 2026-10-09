// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>
#include <dynarmic/ir/basic_block.h>
#include "foundation/jit_tiered_compilation.hpp"

namespace ilemu {
class ExecutionContext;

// Samples native slice entries rather than instrumenting every guest block.
// Only those entries retain portable IR, under a per-process byte/count cap.
// Existing host workers perform the pure IR passes; publication revalidates
// the original native entry and generation under the slab's quiescence lock.
class JitTieredCompiler final {
public:
    enum class Completion { Installed, Stale, Unchanged, Failed };
    struct Job {
        std::uint64_t descriptor { };
        std::uint64_t generation { };
        const void* entrypoint { };
        std::vector<std::byte> bytes;
        std::optional<Dynarmic::IR::Block> optimized;
        bool unchanged { };
    };

    explicit JitTieredCompiler(std::shared_ptr<ExecutionContext> context);
    void capture(const Dynarmic::IR::Block& block) noexcept;
    [[nodiscard]] bool observe(std::uint64_t descriptor) noexcept;
    [[nodiscard]] bool pending() const noexcept;
    [[nodiscard]] std::optional<Job> take();
    [[nodiscard]] bool optimize(Job& job) noexcept;
    void defer(Job job);
    void reset() noexcept;
    void complete(const Job& job, Completion completion,
        std::uint64_t publication_nanoseconds) noexcept;
    [[nodiscard]] JitTieredCompilationStats stats() const noexcept;

private:
    struct Candidate {
        Job job;
        std::uint32_t samples { };
        bool queued { };
    };
    static constexpr std::size_t maximum_candidates = 128;
    static constexpr std::size_t maximum_jobs = 16;
    static constexpr std::size_t maximum_block_bytes = 16U * 1024U;
    static constexpr std::size_t maximum_retained_bytes = 256U * 1024U;
    static constexpr std::uint32_t hot_samples = 32;

    std::shared_ptr<ExecutionContext> context_;
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, Candidate> candidates_;
    std::deque<std::uint64_t> capture_order_;
    std::deque<Job> jobs_;
    JitTieredCompilationStats stats_;
};
} // namespace ilemu
