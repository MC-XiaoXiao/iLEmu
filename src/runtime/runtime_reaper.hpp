// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "process.hpp"
#include "foundation/native_canonical_storage.hpp"
#include "runtime/physical_input.hpp"

#include <atomic>
#include <utility>

#if defined(__ANDROID__) || defined(__GLIBC__)
#include <malloc.h>
#endif

namespace ilemu::runtime_detail {

// Runtime owners already occupy memory in the session. Moving them here adds
// no resource lifetime; it removes dead tasks from coordinator scans promptly.
// Repeated exec can create additional old mappings, so those retain their own
// two-owner limit, including the one being destroyed.
class RuntimeReaper {
public:
    struct Statistics {
        std::size_t runtimes {};
        std::size_t mappings {};
        std::size_t synchronous_clears {};
        std::size_t peak_runtimes {};
        std::uint64_t drain_nanoseconds {};
    };

    RuntimeReaper() : worker_ { [this] { worker_loop(); } } {}
    RuntimeReaper(const RuntimeReaper&) = delete;
    RuntimeReaper& operator=(const RuntimeReaper&) = delete;
    ~RuntimeReaper() { finish(); }

    void retire(std::unique_ptr<Runtime> runtime)
    {
        std::unique_lock lock { mutex_ };
        runtimes_.push_back(std::move(runtime));
        ++statistics_.runtimes;
        statistics_.peak_runtimes =
            std::max(statistics_.peak_runtimes, runtimes_.size());
        const bool wake = runtimes_.size() == 1;
        lock.unlock();
        if (wake)
            work_available_.notify_one();
    }

    void request_purge(std::size_t released)
    {
        {
            std::lock_guard lock { mutex_ };
            released_since_purge_ += released;
            if (purge_pending_ || released_since_purge_ < 4 * 1024 * 1024)
                return;
            purge_pending_ = true;
        }
        work_available_.notify_one();
    }

    void request_idle_purge(const PhysicalInput* input, std::uint64_t observed)
    {
        if (idle_purge_.load(std::memory_order_relaxed) != IdlePurge::Available)
            return;
        {
            std::lock_guard lock { mutex_ };
            if (stopping_ || idle_purge_ != IdlePurge::Available)
                return;
            idle_purge_ = IdlePurge::Pending;
            // Cover input published since the frontend poll, including a
            // cancellation that arrived before the request became visible.
            if (input && input->generation.generation() != observed) {
                idle_purge_ = IdlePurge::Available;
                return;
            }
        }
        work_available_.notify_one();
    }

    void cancel_idle_purge()
    {
        // Keep frequent input and frame notifications off the queue lock.
        if (idle_purge_.load(std::memory_order_relaxed) != IdlePurge::Pending)
            return;
        std::lock_guard lock { mutex_ };
        if (idle_purge_ == IdlePurge::Pending)
            idle_purge_ = IdlePurge::Available;
    }

    void retire_exec_image(AddressSpace& memory)
    {
        // Detaching the old VM can flush files and reset a native runner.
        // Let the worker finish earlier images while the owner does that.
        auto retired = memory.retire_mappings(AddressSpace::Retirement::Exec);
        std::unique_lock lock { mutex_ };
        if (mapping_count_ >= 2U) {
            ++statistics_.synchronous_clears;
            return; // Destroy retired after releasing the queue lock.
        }
        mappings_.push_back(std::move(retired));
        ++mapping_count_;
        ++statistics_.mappings;
        const bool wake = mappings_.size() == 1;
        lock.unlock();
        if (wake)
            work_available_.notify_one();
    }

    [[nodiscard]] std::optional<std::uint64_t> pending_jit_code_bytes()
    {
        const std::lock_guard lock { mutex_ };
        return retired_jit_code_bytes_;
    }

    // The coordinator submits at most one cold slab at a time, including the
    // one being destroyed. Keep its live-byte charge until the mapping is gone.
    void retire_jit_code_cache(
        std::shared_ptr<Dynarmic::A32::NativeCodeSlab> cache,
        std::uint64_t bytes)
    {
        {
            const std::lock_guard lock { mutex_ };
            // Exec and promotion can coincide with a pressure retirement.
            // Destroy overflow synchronously after unlocking, preserving the
            // outstanding charge even while the worker is outside the lock.
            if (retired_jit_code_bytes_)
                return;
            retired_jit_code_ = std::move(cache);
            retired_jit_code_bytes_ = bytes;
        }
        work_available_.notify_one();
    }

    void finish(std::vector<std::unique_ptr<Runtime>> remaining = {})
    {
        if (!worker_.joinable())
            return;
        const auto started = std::chrono::steady_clock::now();
        {
            std::lock_guard lock { mutex_ };
            // The session has joined every lane and detached these owners.
            // Transfer its storage once, without one enqueue/wake per task.
            statistics_.runtimes += remaining.size();
            statistics_.peak_runtimes = std::max(statistics_.peak_runtimes,
                runtimes_.size() + remaining.size());
            final_runtimes_ = std::move(remaining);
            stopping_ = true;
        }
        work_available_.notify_one();
        worker_.join();
        statistics_.drain_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started).count());
    }

    // Read after finish(), when all resources and worker references are gone.
    [[nodiscard]] const Statistics& statistics() const { return statistics_; }

private:
    void worker_loop()
    {
        // Otherwise Linux/Android profiles attribute this thread's teardown
        // to the control thread name inherited at creation.
        name_runtime_thread("ilemu-reaper");
        using Clock = std::chrono::steady_clock;
        constexpr auto cooldown = std::chrono::seconds { 10 };
        auto next_purge = Clock::now() + cooldown;
        std::unique_lock lock { mutex_ };
        for (;;) {
            // Coalesce exit storms and purge only after destruction, off
            // the control thread. A final idle purge needs no further exit.
            if ((purge_pending_ || idle_purge_ == IdlePurge::Pending) &&
                !stopping_ && runtimes_.empty() && mappings_.empty() &&
                !retired_jit_code_ && Clock::now() >= next_purge) {
                if (idle_purge_ == IdlePurge::Pending)
                    idle_purge_ = IdlePurge::Claimed;
                purge_pending_ = false;
                released_since_purge_ = 0;
                retired_since_purge_ = 0;
                lock.unlock();
                // Revisit scattered holes whose final pins were owned by
                // asynchronous runner reapers during the original trim.
                NativeCanonicalArena::sweep_released();
#if defined(__ANDROID__) && defined(M_PURGE)
                mallopt(M_PURGE, 0);
#elif defined(__GLIBC__)
                malloc_trim(0);
#endif
                next_purge = Clock::now() + cooldown;
                lock.lock();
            }
            if (retired_jit_code_) {
                auto cache = std::move(retired_jit_code_);
                lock.unlock();
                cache.reset();
                lock.lock();
                retired_jit_code_bytes_.reset();
            } else if (!mappings_.empty() &&
                       (mapping_turn_ || runtimes_.empty())) {
                // Interleave detached exec mappings with whole Runtimes.
                auto mappings = std::move(mappings_.front());
                mappings_.pop_front();
                lock.unlock();
                mappings.reset();
                lock.lock();
                --mapping_count_;
                mapping_turn_ = false;
            } else if (!runtimes_.empty()) {
                auto runtime = std::move(runtimes_.front());
                runtimes_.pop_front();
                lock.unlock();
                runtime.reset();
                lock.lock();
                if (++retired_since_purge_ >= 8)
                    purge_pending_ = true;
                mapping_turn_ = true;
            } else if (stopping_) {
                // Preserve admission order after all earlier retirements.
                // No live queue or purge work can intervene in this batch.
                lock.unlock();
                for (auto& runtime : final_runtimes_)
                    runtime.reset();
                NativeCanonicalArena::sweep_released();
                return;
            } else if (purge_pending_ || idle_purge_ == IdlePurge::Pending) {
                work_available_.wait_until(lock, next_purge);
            } else {
                work_available_.wait(lock);
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable work_available_;
    std::deque<std::unique_ptr<Runtime>> runtimes_;
    std::vector<std::unique_ptr<Runtime>> final_runtimes_;
    std::deque<std::shared_ptr<AddressSpace::RetiredMappings>> mappings_;
    std::shared_ptr<Dynarmic::A32::NativeCodeSlab> retired_jit_code_;
    std::optional<std::uint64_t> retired_jit_code_bytes_;
    std::size_t mapping_count_ {};
    bool mapping_turn_ { true };
    std::size_t retired_since_purge_ {};
    bool purge_pending_ {};
    // One post-boot purge per session. All transitions hold mutex_.
    enum class IdlePurge { Available, Pending, Claimed };
    std::atomic<IdlePurge> idle_purge_ { IdlePurge::Available };
    std::size_t released_since_purge_ {};
    bool stopping_ {};
    Statistics statistics_;
    std::thread worker_;
};

} // namespace ilemu::runtime_detail
