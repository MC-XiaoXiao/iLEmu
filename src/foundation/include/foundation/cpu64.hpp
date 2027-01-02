/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/memory_permission.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include <dynarmic/interface/halt_reason.h>

namespace ilemu {

class AddressSpace64;

class SharedA64CodeCache {
public:
    struct Stats {
        std::uint64_t hits, misses, blocks_emitted, bytes_emitted;
        std::uint64_t domains_registered, excluded_pcs, clears;
    };

    explicit SharedA64CodeCache(std::size_t capacity = 384 * 1024 * 1024);
    ~SharedA64CodeCache();
    [[nodiscard]] Stats stats() const;
    void exclude_address(std::uint64_t pc);

private:
    friend class Cpu64;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    [[maybe_unused]] std::uint64_t prior_slice_ticks_ {}; // Preserve the cache object layout.
};

// The N51 A7 architecture counter has a fixed 24 MHz clock.
inline constexpr std::uint32_t arm64_counter_frequency = 24'000'000;

struct Arm64State {
    std::array<std::uint64_t, 31> x { };
    std::array<std::array<std::uint64_t, 2>, 32> v { };
    std::uint64_t sp { };
    std::uint64_t pc { };
    std::uint32_t pstate { }; // User-visible NZCV bits.
    std::uint32_t fpcr { };
    std::uint32_t fpsr { };
    std::uint64_t tpidr_el0 { };
    std::uint64_t tpidrro_el0 { };
};

struct Cpu64MemoryFault {
    std::uint64_t address;
    std::size_t size;
    MemoryPermission access;
};

struct Cpu64Exception {
    enum class Kind {
        UndefinedInstruction,
        UnpredictableInstruction,
        Breakpoint,
        UnsupportedInstruction,
    };

    Kind kind;
    std::uint64_t pc;
};

struct Cpu64RunResult {
    Dynarmic::HaltReason reason { };
    std::uint64_t ticks_consumed { };
    std::optional<std::uint32_t> svc;
    std::optional<Cpu64MemoryFault> fault;
    std::optional<Cpu64Exception> exception;
};

// One serial execution context. SVC returns to the caller with PC advanced,
// so Darwin can dispatch the trap using the saved registers between runs.
class Cpu64 {
public:
    explicit Cpu64(AddressSpace64& memory,
        std::uint32_t counter_frequency = arm64_counter_frequency,
        std::shared_ptr<SharedA64CodeCache> shared_code_cache = nullptr);
    Cpu64(AddressSpace64& memory, std::uint32_t counter_frequency,
        std::uint32_t execution_frequency,
        std::shared_ptr<SharedA64CodeCache> shared_code_cache = nullptr);
    ~Cpu64();
    Cpu64(const Cpu64&) = delete;
    Cpu64& operator=(const Cpu64&) = delete;

    [[nodiscard]] Arm64State& state() noexcept;
    [[nodiscard]] const Arm64State& state() const noexcept;
    // A session can supply one monotonic hardware counter for all CPUs.
    // An empty source derives the counter from deterministic execution time.
    void set_counter_source(std::function<std::uint64_t()> source);
    [[nodiscard]] std::uint64_t counter_ticks() const noexcept;
    [[nodiscard]] std::uint64_t last_run_guest_ticks() const noexcept;
    // Uncharged execution visible to resource queries during this slice.
    [[nodiscard]] std::uint64_t pending_slice_ticks() const noexcept;
    [[nodiscard]] std::uint32_t counter_frequency() const noexcept;
    [[nodiscard]] std::uint32_t execution_frequency() const noexcept;
    [[nodiscard]] std::uint64_t execution_clock_ticks() const noexcept;
    void advance_execution_clock_to(std::uint64_t ticks) noexcept;
    void advance_counter_to(std::uint64_t ticks) noexcept;
    [[nodiscard]] Cpu64RunResult run(std::uint64_t ticks);
    // Logical CPUs in a scheduling round share its start time. Execution
    // adds ticks to that origin, while the exposed clock stays monotonic.
    [[nodiscard]] Cpu64RunResult run_at(
        std::uint64_t ticks, std::uint64_t execution_origin, std::uint64_t prior_slice_ticks = 0);
    // Scheduler-only entry. Reacquire state() after every run: the JIT may
    // retain the live registers until inspection or a context switch. Use
    // Concurrent whenever another guest VM can access shared backing.
    enum class Execution { Serial, Concurrent };
    [[nodiscard]] Cpu64RunResult run_scheduled(std::uint64_t ticks,
        std::uint64_t execution_origin, std::uint64_t prior_slice_ticks, Execution execution);
    // JIT slab affinity is fixed for the lifetime of an image. Only change
    // it at exec, after retiring old gates and before loading new registers.
    [[nodiscard]] const std::shared_ptr<SharedA64CodeCache>& code_cache() const noexcept;
    void select_code_cache_for_exec(const std::shared_ptr<SharedA64CodeCache>& cache);
    [[nodiscard]] Cpu64RunResult step();
    void clear_cache();
    void invalidate_cache_range(std::uint64_t address, std::size_t length);
    void clear_exclusive_state();
    // Process-local high-level call gates affect instruction fetch only.
    // Data reads and the original executable bytes remain unchanged.
    [[nodiscard]] bool set_instruction_fetch_override(
        std::uint64_t address, std::uint32_t instruction);
    void remove_instruction_fetch_override(std::uint64_t address);
    // Run the original first instruction once before restoring its gate. The
    // runtime selects this with the owning thread, before its next run.
    void set_instruction_fetch_bypass(std::optional<std::uint64_t> address);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
    std::uint64_t prior_slice_ticks_ {};
};

} // namespace ilemu
