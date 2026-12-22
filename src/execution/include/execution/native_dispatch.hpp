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

// Per execution owner. Read by the scheduler only after all lanes join.
struct NativeTurnTiming {
    std::chrono::nanoseconds wall {}, startup {}, refresh {}, run_ipc {}, publish {};
    std::uint32_t pc {};
    std::uint64_t assist_insns {};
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
    unsigned runs = 0;
    unsigned svc_exits = 0;
    bool watchdog_expired = false;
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
