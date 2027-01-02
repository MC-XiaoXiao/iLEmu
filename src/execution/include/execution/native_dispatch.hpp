/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/arm_state.hpp"
#include "execution/kernel_entry.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <cstdint>
#include <span>
#include <memory>
#include <mutex>
#include <utility>

namespace ilemu::execution {

// One address-space owner can lend additional runnable register contexts to
// its native helper. Each peer stops before the owner publishes guest memory.
// Only the runtime may publish mutable kernel state.
struct NativePeer {
    CpuThreadState state;
    bool background = false;
    std::uint32_t slot = 0;
    KernelEntry* entry = nullptr;
    enum class Stop { NotEntered, RetryInstruction, Svc, Timeout, Breakpoint, Undefined };
    Stop stop = Stop::NotEntered;
    std::uint32_t svc = 0;
    std::uint32_t exception_pc = 0;
};

// Count native Darwin trap exits separately from local runner fast paths.
// The display window owner consumes these only after all lanes have joined.
struct NativeTrapCounts {
    std::atomic_bool active {};
    std::array<std::atomic_uint32_t, 640> bins {};
    struct LaneCounts {
        std::atomic_uint32_t serviced {}, rejected {};
    };
    std::array<LaneCounts, 640> lanes {};
    void record_lane(std::uint32_t ip, bool handled) noexcept
    {
        if (!active.load(std::memory_order_relaxed) || (ip >= 512U && ip < 0xffffff80U))
            return;
        auto& counts = lanes[ip < 512U ? ip : ip + 640U];
        (handled ? counts.serviced : counts.rejected).fetch_add(1, std::memory_order_relaxed);
    }
    void record(std::uint32_t immediate, std::uint32_t ip)
    {
        if (immediate == 0x80U && active.load(std::memory_order_relaxed) && (ip < 512U || ip >= 0xffffff80U))
            bins[ip < 512U ? ip : ip + 640U].fetch_add(1, std::memory_order_relaxed);
    }
    std::string consume()
    {
        // With the lanes joined, an empty bin needs no write ownership.
        const auto take = [](std::atomic_uint32_t& counter) {
            return counter.load(std::memory_order_relaxed)
                ? counter.exchange(0, std::memory_order_relaxed) : 0U;
        };
        std::string result = " runner-traps=";
        for (unsigned i = 0; i < bins.size(); ++i)
            if (auto n = take(bins[i]))
                result += std::to_string(i < 512 ? int(i) : int(i) - 640) + ":" + std::to_string(n) + ",";
        result += " lane-serviced/rejected=";
        for (unsigned i = 0; i < lanes.size(); ++i) {
            const auto ok = take(lanes[i].serviced);
            const auto miss = take(lanes[i].rejected);
            if (ok || miss)
                result += std::to_string(i < 512 ? int(i) : int(i) - 640) + ":" +
                    std::to_string(ok) + "/" + std::to_string(miss) + ",";
        }
        return result;
    }
};
inline NativeTrapCounts native_traps;

// Per execution owner. Read by the scheduler only after all lanes join.
struct NativeTurnTiming {
    std::chrono::nanoseconds wall {}, startup {}, refresh {}, run_ipc {}, publish {};
    std::uint32_t pc {};
    std::uint64_t assist_insns {};
    std::size_t mirrors {};
};

struct NativeInterrupt {
    std::mutex mutex;
    void (*callback)(void*) noexcept = nullptr;
    void* context = nullptr;

    void interrupt() noexcept
    {
        std::lock_guard lock(mutex);
        if (callback)
            callback(context);
    }
};

struct NativeDispatch {
    bool same_vm = false;
    bool direct_owner = false;
    std::shared_ptr<NativeInterrupt> interrupt_callback;
    // Slot numbers are local to one address space. Scheduling order and
    // the number of virtual CPUs never select the host thread.
    static constexpr unsigned capacity = 576;
    static constexpr std::chrono::milliseconds max_watchdog { 12 };
    bool background = false;
    std::uint32_t slot = 0;
    std::span<NativePeer> peers {};
    unsigned peers_run = 0;
    unsigned concurrent_slots = 0;
    unsigned runs = 0;
    unsigned svc_exits = 0;
    unsigned register_calls = 0;
    bool watchdog_expired = false;
    bool needs_runner = false;
    NativeTurnTiming* timing = nullptr;
    KernelEntry entry;
};

// Confined to the executing channel. The normal Cpu / JIT interfaces have
// no ownership of a helper or of another thread's architectural state.
class NativeDispatchScope {
public:
    explicit NativeDispatchScope(NativeDispatch& dispatch) noexcept
        : entry_(&dispatch.entry), previous_(std::exchange(current_, &dispatch)) {}
    ~NativeDispatchScope() { current_ = previous_; }
    NativeDispatchScope(const NativeDispatchScope&) = delete;
    NativeDispatchScope& operator=(const NativeDispatchScope&) = delete;
    static NativeDispatch* current() noexcept { return current_; }

private:
    KernelEntryScope entry_;
    NativeDispatch* previous_;
    static inline thread_local NativeDispatch* current_ = nullptr;
};

} // namespace ilemu::execution
