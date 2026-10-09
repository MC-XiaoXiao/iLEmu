// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "jit_tiered_work.hpp"
#include "process.hpp"
#include "foundation/output.hpp"

namespace ilemu::runtime_detail {

void JitTieredWorkScheduler::schedule(
    std::span<const std::unique_ptr<Runtime>> runtimes,
    HostResourceController& host, const JitWorkObservation& observation,
    std::optional<HostResourceController::Clock::time_point> deadline,
    const std::shared_ptr<JitWorkObservationSignal>& signal)
{
    const auto decision = JitWorkPolicy {}.decide(
        JitWorkClass::InteractiveNative, observation);
    if (!decision || runtimes.empty())
        return;
    for (std::size_t checked = 0; checked < runtimes.size(); ++checked) {
        cursor_ %= runtimes.size();
        auto* runtime = runtimes[cursor_++].get();
        std::erase_if(runtime->precompile_tasks,
            [](const auto& task) { return task.finished(); });
        if (runtime->kernel->process().exited || runtime->image_activation_pending ||
            !runtime->precompile_tasks.empty() || !runtime->cpus->hot_compilation_pending())
            continue;
        const auto epoch = runtime->work_epoch.current();
        auto token = host.submit_cancellable(HostWorkKind::BackgroundCompile, deadline,
            [runtime, epoch, decision, signal](const HostWorkToken& token) {
                runtime->cpus->optimize_hot_blocks(decision.maximum_blocks,
                    decision.budget_nanoseconds, [runtime, epoch, &token] {
                        return token.cancelled() || runtime->precompile_stop_requested(epoch);
                    });
                signal->notify_work();
            }, std::chrono::nanoseconds {
                static_cast<std::chrono::nanoseconds::rep>(decision.budget_nanoseconds) });
        if (token) {
            runtime->precompile_tasks.push_back(RuntimePrecompileTask {
                std::move(token), JitPrecompileTarget::NativeCode,
                signal->track(JitWorkActivityKind::Worker) });
        }
        // Round-robin admission shares the existing finite host worker pool.
        // A busy slab is retried at a later observation, without spinning or
        // requesting a guest-visible halt solely for code promotion.
        return;
    }
}

void JitTieredWorkScheduler::report(Output& output,
    std::span<const std::unique_ptr<Runtime>> runtimes)
{
    for (const auto& runtime : runtimes)
        report(output, *runtime);
}

void JitTieredWorkScheduler::report(Output& output, const Runtime& runtime)
{
    const auto stats = runtime.cpus->tiered_compilation_stats();
    if (stats.samples == 0)
        return;
    output.marker("[jit-tier] pid=" + std::to_string(runtime.kernel->process().pid) +
        " samples=" + std::to_string(stats.samples) +
        " captured=" + std::to_string(stats.captured) +
        " hot=" + std::to_string(stats.hot) +
        " optimized=" + std::to_string(stats.optimized) +
        " installed=" + std::to_string(stats.installed) +
        " unchanged=" + std::to_string(stats.unchanged) +
        " ir-before=" + std::to_string(stats.ir_instructions_before) +
        " ir-after=" + std::to_string(stats.ir_instructions_after) +
        " busy=" + std::to_string(stats.busy) +
        " stale=" + std::to_string(stats.stale) +
        " failed=" + std::to_string(stats.failed) +
        " optimize-ns=" + std::to_string(stats.optimization_nanoseconds) +
        " publish-ns=" + std::to_string(stats.publication_nanoseconds) +
        " portable-payload-bytes=" + std::to_string(stats.retained_bytes) +
        " peak-portable-payload-bytes=" + std::to_string(stats.peak_retained_bytes));
}
} // namespace ilemu::runtime_detail
