// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "jit_tiered_compiler.hpp"

#include <algorithm>
#include <chrono>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/ir/opt/passes.h>
#include "dynarmic_ir_artifact.hpp"
#include "jit_backend_capabilities.hpp"
#include "foundation/jit_artifact.hpp"

namespace ilemu {

JitTieredCompiler::JitTieredCompiler(std::shared_ptr<ExecutionContext> context)
    : context_ { std::move(context) }
{
}

void JitTieredCompiler::capture(const Dynarmic::IR::Block& block) noexcept
{
    if constexpr (JitBackendCapabilities::shared_native_cache) {
        try {
            auto* slab = context_->native_code_slab();
            if (!slab)
                return;
            const auto generation = slab->generation_snapshot();
            Dynarmic::A32::NativeCodeSlab::BlockDescriptor native;
            if (!slab->find_block(block.Location().Value(), generation, native))
                return;
            auto bytes = serialize_dynarmic_ir(block);
            if (!bytes || bytes->size() > maximum_block_bytes)
                return;
            const std::lock_guard lock { mutex_ };
            const auto descriptor = block.Location().Value();
            if (const auto it = candidates_.find(descriptor); it != candidates_.end()) {
                if (it->second.job.generation == generation &&
                    it->second.job.entrypoint == native.entrypoint)
                    return;
                stats_.retained_bytes -= it->second.job.bytes.size();
                candidates_.erase(it);
                std::erase(capture_order_, descriptor);
            }
            while (!capture_order_.empty() &&
                (candidates_.size() >= maximum_candidates ||
                    stats_.retained_bytes + bytes->size() > maximum_retained_bytes)) {
                const auto oldest = capture_order_.front();
                capture_order_.pop_front();
                if (const auto it = candidates_.find(oldest); it != candidates_.end()) {
                    stats_.retained_bytes -= it->second.job.bytes.size();
                    candidates_.erase(it);
                }
            }
            if (stats_.retained_bytes + bytes->size() > maximum_retained_bytes)
                return;
            stats_.retained_bytes += bytes->size();
            stats_.peak_retained_bytes =
                std::max(stats_.peak_retained_bytes, stats_.retained_bytes);
            candidates_.emplace(descriptor, Candidate {
                Job { descriptor, generation, native.entrypoint, std::move(*bytes), {} },
                0, false });
            capture_order_.push_back(descriptor);
            ++stats_.captured;
        } catch (...) {
            // Optional optimization must not fail demand execution.
        }
    }
}

bool JitTieredCompiler::observe(std::uint64_t descriptor) noexcept
{
    try {
        const std::lock_guard lock { mutex_ };
        ++stats_.samples;
        const auto it = candidates_.find(descriptor);
        if (it == candidates_.end() || it->second.queued)
            return false;
        auto& candidate = it->second;
        if (candidate.samples < hot_samples)
            ++candidate.samples;
        if (candidate.samples != hot_samples || jobs_.size() >= maximum_jobs)
            return false;
        jobs_.push_back(std::move(candidate.job));
        candidate.job = {};
        candidate.queued = true;
        ++stats_.hot;
        return true;
    } catch (...) {
        return false;
    }
}

bool JitTieredCompiler::pending() const noexcept
{
    const std::lock_guard lock { mutex_ };
    return !jobs_.empty();
}

std::optional<JitTieredCompiler::Job> JitTieredCompiler::take()
{
    const std::lock_guard lock { mutex_ };
    if (jobs_.empty())
        return std::nullopt;
    auto job = std::move(jobs_.front());
    jobs_.pop_front();
    return job;
}

bool JitTieredCompiler::optimize(Job& job) noexcept
{
    if (job.optimized)
        return true;
    const auto started = std::chrono::steady_clock::now();
    try {
        auto block = deserialize_dynarmic_ir(job.bytes);
        if (!block || block->Location().Value() != job.descriptor)
            return false;
        // No guest reads or callbacks on this worker. In particular, do not
        // specialize read-only data whose dependency could change meanwhile.
        const auto original_size = block->size();
        Dynarmic::Optimization::ConstantPropagation(*block);
        Dynarmic::Optimization::DeadCodeElimination(*block);
        Dynarmic::Optimization::IdentityRemovalPass(*block);
        Dynarmic::Optimization::NamingPass(*block);
        Dynarmic::Optimization::VerificationPass(*block);
        const auto encoded = serialize_dynarmic_ir(*block);
        job.unchanged = encoded && *encoded == job.bytes;
        const auto optimized_size = block->size();
        job.optimized = std::move(*block);
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started).count();
        const std::lock_guard lock { mutex_ };
        ++stats_.optimized;
        stats_.ir_instructions_before += original_size;
        stats_.ir_instructions_after += optimized_size;
        stats_.optimization_nanoseconds += static_cast<std::uint64_t>(elapsed);
        return true;
    } catch (...) {
        return false;
    }
}

void JitTieredCompiler::defer(Job job)
{
    const std::lock_guard lock { mutex_ };
    ++stats_.busy;
    jobs_.push_front(std::move(job));
}

void JitTieredCompiler::complete(const Job& job, Completion completion,
    std::uint64_t publication_nanoseconds) noexcept
{
    const std::lock_guard lock { mutex_ };
    stats_.retained_bytes -= job.bytes.size();
    stats_.publication_nanoseconds += publication_nanoseconds;
    switch (completion) {
    case Completion::Installed: ++stats_.installed; break;
    case Completion::Stale: ++stats_.stale; break;
    case Completion::Unchanged: ++stats_.unchanged; break;
    case Completion::Failed: ++stats_.failed; break;
    }
}

void JitTieredCompiler::reset() noexcept
{
    const std::lock_guard lock { mutex_ };
    candidates_.clear();
    capture_order_.clear();
    jobs_.clear();
    stats_.retained_bytes = 0;
}

JitTieredCompilationStats JitTieredCompiler::stats() const noexcept
{
    const std::lock_guard lock { mutex_ };
    return stats_;
}

} // namespace ilemu
