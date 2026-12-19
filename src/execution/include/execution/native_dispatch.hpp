/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "execution/arm_state.hpp"
#include "execution/kernel_entry.hpp"

#include <chrono>
#include <cstdint>
#include <span>
#include <utility>

namespace ilemu::execution {

// One address-space owner can lend additional runnable register contexts to
// its native helper. Each peer stops before the owner publishes guest memory.
// Only the runtime may publish mutable kernel state.
struct NativeDispatch;
struct NativePeer {
    CpuThreadState state;
    NativeDispatch* lane;
    enum class Stop { NotEntered, RetryInstruction, Svc, Timeout, Breakpoint, Undefined };
    Stop stop = Stop::NotEntered;
    std::uint32_t svc = 0;
    std::uint32_t exception_pc = 0;
};

// Per execution owner. Read by the scheduler only after all lanes join.
struct NativeTurnTiming {
    std::chrono::nanoseconds wall {}, startup {}, refresh {}, run_ipc {}, publish {};
    std::uint32_t pc {};
    std::uint64_t assist_insns {};
    std::uint64_t guest_ns {}, inline_pages {}, promoted_pages {};
    std::uint64_t runnable_ns {}, entered_ns {};
    std::uint64_t push_bytes {}, pull_bytes {}, repair_bytes {};
    std::uint32_t call_batches {}, inline_call_batches {};
    std::uint32_t commands {}, timeouts {}, read_faults {}, write_faults {}, fetch_faults {};
    std::size_t mirrors {};
};

struct NativeDispatch {
    // Slot numbers are local to one address space. Scheduling order and
    // the number of virtual CPUs never select the host thread.
    static constexpr unsigned capacity = 576;
    static constexpr std::chrono::milliseconds max_watchdog { 8 };
    bool background = false;
    std::uint32_t slot = 0;
    std::span<NativePeer> peers {};
    unsigned peers_run = 0;
    unsigned concurrent_slots = 0;
    unsigned svc_exits = 0;
    unsigned runs = 0;
    bool measure_run = false;
    std::uint32_t longest_us = 0;
    bool watchdog_expired = false;
    bool interrupted = false;
    std::uint64_t window_ns = 0;
    // Aggregates on the VM owner, set only for a negotiated group.
    std::uint64_t overlap_ns = 0;
    unsigned parked = 0;
    bool svc_barrier = false;
    bool fault_barrier = false;
    NativeTurnTiming* timing = nullptr;
    KernelEntry entry;
};

// Confined to the executing channel. The normal Cpu / JIT interfaces have
// no ownership of a helper or of another thread's architectural state.
class NativeDispatchScope {
public:
    explicit NativeDispatchScope(NativeDispatch& dispatch) noexcept
        : previous_(std::exchange(current_, &dispatch)) {}
    ~NativeDispatchScope() { current_ = previous_; }
    NativeDispatchScope(const NativeDispatchScope&) = delete;
    NativeDispatchScope& operator=(const NativeDispatchScope&) = delete;
    static NativeDispatch* current() noexcept { return current_; }

private:
    NativeDispatch* previous_;
    static inline thread_local NativeDispatch* current_ = nullptr;
};

} // namespace ilemu::execution
