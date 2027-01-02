// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "arm64_perf.hpp"
#include "arm64_slice_continuation.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/userland_hle64.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <thread>

namespace ilemu::runtime_detail {

// One synchronous batch per coordinator turn. No worker owns a scheduler,
// process or kernel reference. Workers may continue CPU and VM leaves only.
// All jobs return before ordered commit, peer VM access or CPU destruction.
class Arm64AsyncLanes {
public:
    // The x64 Dynarmic RunLease holds the slab's recursive mutex throughout
    // Run/Step, including block patching. Keep a bounded number of independent
    // slabs and share each across processes, never across simultaneous runs.
    static constexpr std::size_t maximum = 4;

    explicit Arm64AsyncLanes(std::size_t processors)
        : width_(std::clamp<std::size_t>(std::min<std::size_t>(processors,
              std::thread::hardware_concurrency()), 1, maximum))
        , workers_(std::make_unique<Worker[]>(width_ - 1))
    {
    }

    std::size_t size() const { return width_; }
    std::uint64_t parallel_batches() const { return batches_; }
    std::uint64_t parallel_slices() const { return slices_; }
    auto profiled_join_time() const { return join_time_; }
    struct Placement {
        std::shared_ptr<SharedA64CodeCache> cache;
        bool ui;
    };

    Placement placement(std::string_view path)
    {
        // Keep the compositor independent of both clients and services.
        // Apps inherit SpringBoard's warm framework translations, and
        // launchd can still overlap the services it starts.
        const auto name = path.substr(path.rfind('/') + 1);
        const bool board = name == "SpringBoard";
        const bool display = name == "backboardd";
        const bool app = path.find(".app/") != std::string_view::npos &&
            (path.starts_with("/Applications/") ||
                path.starts_with("/var/mobile/Applications/") ||
                path.starts_with("/private/var/mobile/Applications/") ||
                path.starts_with("/var/mobile/Containers/Bundle/Application/") ||
                path.starts_with("/private/var/mobile/Containers/Bundle/Application/"));
        std::size_t group = 0;
        if (width_ > 1) {
            if (display)
                group = 2;
            else if (board || app || name == "launchd")
                group = 1;
            else if (width_ > 2 && (std::hash<std::string_view> {}(path) & 3U) == 0)
                group = 3; // Extra service parallelism on wider hosts only.
        }
        auto& cache = caches_[group];
        if (!cache)
            cache = std::make_shared<SharedA64CodeCache>();
        return { cache, board || display || app };
    }

    SharedA64CodeCache::Stats stats() const
    {
        SharedA64CodeCache::Stats total {};
        for (const auto& cache : caches_) {
            if (!cache)
                continue;
            const auto s = cache->stats();
            total.hits += s.hits;
            total.misses += s.misses;
            total.blocks_emitted += s.blocks_emitted;
            total.bytes_emitted += s.bytes_emitted;
            total.domains_registered += s.domains_registered;
            total.excluded_pcs += s.excluded_pcs;
            total.clears += s.clears;
        }
        return total;
    }

    struct Job {
        Cpu64* cpu {};
        std::uint64_t budget {}, origin {};
        Arm64SliceRun result {};
        std::exception_ptr failure;

        UserlandHleRegistry64* leaves {};
        std::chrono::steady_clock::time_point deadline {};
        bool realtime {};
        bool continue_budget {};

        // Keep per-PC telemetry off the coordinator's hot stack. No worker
        // reads or writes its caller's thread-local profiling window.
        struct Counts {
            std::array<std::uint64_t, maximum_slice_local_calls> pcs;
            unsigned hle {}, budgets {}, time {}, tls {};
        };

        void run(const std::atomic_bool& coordinator_done, Counts* counts = nullptr) noexcept
        {
            try {
                if (!cpu)
                    return;
                std::uint64_t prior = 0;
                unsigned calls = 0;
                bool declined = false;
                const auto in_time = [&] {
                    return deadline != std::chrono::steady_clock::time_point {} &&
                        !coordinator_done.load(std::memory_order_relaxed) &&
                        std::chrono::steady_clock::now() < deadline;
                };
                result = run_arm64_slice(budget, origin,
                    [&](std::uint64_t remaining, std::uint64_t start) {
                        auto stop = cpu->run_scheduled(remaining, start, prior, Cpu64::Execution::Concurrent);
                        prior += stop.ticks_consumed;
                        return stop;
                    }, [&](std::uint32_t svc) {
                        if (calls >= maximum_slice_local_calls)
                            return false;
                        // Only memory routines register leaves. Their code
                        // identity is per registry and shared backings use
                        // the same VM locks and publication gates as the CPU.
                        if (svc == UserlandHleRegistry64::call_svc && leaves) {
                            if (!in_time())
                                return false;
                            const auto pc = cpu->state().pc - 4U;
                            if (!leaves->try_dispatch_leaf(svc)) {
                                declined = true;
                                return false;
                            }
                            if (counts)
                                counts->pcs[counts->hle++] = pc;
                        } else if (svc == 0x80U) {
                            auto& state = cpu->state();
                            const auto number = static_cast<std::int32_t>(state.x[16]);
                            if (number == -3 && in_time()) { // mach_absolute_time
                                state.x[0] = cpu->counter_ticks();
                                if (counts)
                                    ++counts->time;
                            } else if (number == INT32_MIN &&
                                static_cast<std::uint32_t>(state.x[3]) == 3U && in_time()) {
                                state.x[0] = state.tpidrro_el0 & ~std::uint64_t { 7 };
                                if (counts)
                                    ++counts->tls;
                            } else {
                                return false;
                            }
                        } else {
                            return false;
                        }
                        ++calls;
                        return true;
                    }, [&] {
                        if (!continue_budget || !in_time())
                            return false;
                        if (counts)
                            ++counts->budgets;
                        return true;
                    }, realtime ? &coordinator_done : nullptr);
                result.tried_leaf = declined;
            } catch (...) {
                failure = std::current_exception();
            }
        }
    };

    // The coordinator executes the first reservation itself. Charge elapsed
    // wall time once, and fold worker-local event counts after acquisition.
    template<class Coordinator>
    void run(std::span<Job> jobs, Coordinator&& coordinator)
    {
        assert(!jobs.empty() && jobs.size() <= size());
        const Arm64Timer timer { Arm64Phase::Cpu };
        ++batches_;
        slices_ += jobs.size();
        // The initial reservation must always execute. Only subsequent
        // continuations are optional, and every worker joins in this scope.
        std::atomic_bool coordinator_done { false };
        for (std::size_t i = 1; i < jobs.size(); ++i)
            workers_[i - 1].submit(jobs[i], coordinator_done);
        try {
            jobs.front().result = coordinator(jobs.front().budget);
        } catch (...) {
            jobs.front().failure = std::current_exception();
        }
        coordinator_done.store(true, std::memory_order_relaxed);
        using Clock = std::chrono::steady_clock;
        const auto join_start = arm64_perf ? Clock::now() : Clock::time_point {};
        for (std::size_t i = 1; i < jobs.size(); ++i)
            workers_[i - 1].join();
        if (arm64_perf)
            join_time_ += Clock::now() - join_start;
        for (const auto& job : jobs)
            if (job.failure)
                std::rethrow_exception(job.failure);
    }

private:
    struct alignas(64) Worker {
        enum class State { Idle, Running, Stop };
        std::atomic<State> state { State::Idle };
        Job* job {};
        const std::atomic_bool* coordinator_done {};
        bool profile {};
        Arm64PerfEvents events {};
        Job::Counts counts;
        std::thread thread { [this] { loop(); } };

        ~Worker()
        {
            publish(State::Stop);
            thread.join();
        }

        void publish(State value) noexcept
        {
            // seq_cst prevents StoreLoad reordering with libstdc++'s internal
            // waiter-count check inside notify_one().
            state.store(value, std::memory_order_seq_cst);
            state.notify_one();
        }

        // Short SVC-heavy turns often finish before a futex round trip.
        // Bound the spin so an idle daemon never occupies a host core.
        void wait_while(State value) noexcept
        {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
            for (unsigned spin = 0; spin < 32; ++spin) {
                if (state.load(std::memory_order_acquire) != value)
                    return;
                __builtin_ia32_pause();
            }
#endif
            while (state.load(std::memory_order_acquire) == value)
                state.wait(value, std::memory_order_seq_cst);
        }

        void loop() noexcept
        {
            for (;;) {
                wait_while(State::Idle);
                if (state.load(std::memory_order_relaxed) == State::Stop)
                    return;
                if (profile) {
                    events = {};
                    counts.hle = counts.budgets = counts.time = counts.tls = 0;
                    arm64_perf_events = &events;
                }
                job->run(*coordinator_done, profile ? &counts : nullptr);
                arm64_perf_events = nullptr;
                publish(State::Idle);
            }
        }

        void submit(Job& request, const std::atomic_bool& done) noexcept
        {
            job = &request;
            coordinator_done = &done;
            profile = arm64_perf_events != nullptr;
            publish(State::Running);
        }

        void join() noexcept
        {
            wait_while(State::Running);
            if (auto* detail = arm64_perf_detail; profile && detail) {
                for (unsigned i = 0; i < counts.hle; ++i)
                    detail->hle_call(counts.pcs[i], true);
                detail->hle_declines += job->result.tried_leaf;
                detail->budget_continuations += counts.budgets;
                detail->mach[3].local += counts.time;
                detail->platform[3].local += counts.tls;
            }
            job = nullptr;
            coordinator_done = nullptr;
            if (auto* sum = arm64_perf_events) {
                sum->cache_clears += events.cache_clears;
                sum->generation_clears += events.generation_clears;
                sum->guest_icache_clears += events.guest_icache_clears;
                sum->private_capacity_clears += events.private_capacity_clears;
                sum->journal_overflows += events.journal_overflows;
                sum->shared_code_syncs += events.shared_code_syncs;
                sum->shared_coverage_clears += events.shared_coverage_clears;
                sum->image_clears += events.image_clears;
                sum->verification_clears += events.verification_clears;
                sum->initial_code_syncs += events.initial_code_syncs;
                sum->range_invalidations += events.range_invalidations;
                sum->fetch_bypasses += events.fetch_bypasses;
                sum->vsync_sent += events.vsync_sent;
            }
        }
    };

    const std::size_t width_;
    std::array<std::shared_ptr<SharedA64CodeCache>, 4> caches_;
    std::unique_ptr<Worker[]> workers_;
    std::uint64_t batches_ {}, slices_ {};
    std::chrono::steady_clock::duration join_time_ {};
};

} // namespace ilemu::runtime_detail
