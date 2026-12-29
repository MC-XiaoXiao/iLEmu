// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Execute guest ARM code through Dynarmic and coordinate translation
// and CPU callbacks.

#pragma once
#include "foundation/file_page_fault.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include "foundation/address_space.hpp"
#include "execution/arm_state.hpp"
#include "execution/cooperation.hpp"
#include "execution/factory.hpp"
#include "foundation/arm_cpu_model.hpp"
#include "foundation/guest_exclusive_address_resolver.hpp"
#include "foundation/jit_work_signal.hpp"
#include "foundation/jit_compilation_mode.hpp"

namespace ilemu {

// Offline work is ordered by observed lifecycle usefulness. Entries still
// remain advisory: an executor compiles them only after their exact file
// generation is mapped executable in that process. These are generic runtime
// roles, not executable, App, page, device or firmware identities.
enum class JitPrecompilePhase : std::uint8_t {
    Bootstrap,
    Scanout,
    PriorStartup,
    InteractiveActivation,
    Opportunistic,
};

inline constexpr std::size_t jit_precompile_phase_count =
    static_cast<std::size_t>(JitPrecompilePhase::Opportunistic) + 1U;

enum class JitPrecompileTarget : std::uint8_t {
    NativeCode,
    PortableIr,
};

inline constexpr std::size_t jit_precompile_target_count =
    static_cast<std::size_t>(JitPrecompileTarget::PortableIr) + 1U;

enum class JitPrecompileSource : std::uint8_t {
    DemandProfile,
    ExecutableCatalog,
    Other,
    ExecutionDemand,
    HotOptimization,
};

inline constexpr std::size_t jit_precompile_source_count =
    static_cast<std::size_t>(JitPrecompileSource::HotOptimization) + 1U;

struct JitPrecompileBatchResult {
    std::uint64_t elapsed_nanoseconds { };
    std::uint64_t attempted { };
    std::uint64_t native_compiled { };
    std::uint64_t portable_generated { };
    std::uint64_t portable_artifact_hits { };
    std::uint64_t artifact_imported { };
    std::uint64_t artifact_probe_hits { };
    std::uint64_t shared_slab_hits { };
    std::uint64_t deferred { };
    std::uint64_t unstable { };
    std::uint64_t cache_full { };
    std::uint64_t failed { };
    std::uint64_t cancelled { };
    std::uint64_t deadline_stops { };
};

// Queue memory is attributed to the source carried by each entry.  The
// container estimates are explanatory working-set estimates, not allocator
// or OS RSS measurements.  The *_peak fields are lifecycle peaks for this
// CpuExecutionPool, not a sum across runtimes.
struct JitPrecompileSourceMemoryStats {
    std::size_t queued_entries { };
    std::size_t pending_entries { };
    std::size_t inflight_entries { };
    std::size_t deferred_entries { };
    std::size_t completed_entries { };
    std::size_t estimated_queue_entry_bytes { };
    std::size_t queue_bucket_bytes { };
    std::size_t queue_node_bytes { };
    std::size_t queue_block_bytes { };
    std::size_t queued_entries_peak { };
    std::size_t pending_entries_peak { };
    std::size_t inflight_entries_peak { };
    std::size_t deferred_entries_peak { };
    std::size_t completed_entries_peak { };
    std::size_t estimated_queue_entry_bytes_peak { };
    std::size_t queue_bucket_bytes_peak { };
    std::size_t queue_node_bytes_peak { };
    std::size_t queue_block_bytes_peak { };
};

struct JitPrecompileMemoryStats {
    // One record for each JitPrecompileSource.  Index with the enum's
    // underlying value; profile_queue_entries below is retained as a
    // DemandProfile-only compatibility alias.
    std::array<JitPrecompileSourceMemoryStats, jit_precompile_source_count>
        by_source { };
    std::size_t profile_queue_entries { };
    std::size_t profile_queue_capacity_entries { };
    std::size_t catalog_queue_entries { };
    std::size_t generic_queue_entries { };
    std::size_t pending_entries { };
    std::size_t inflight_entries { };
    std::size_t deferred_entries { };
    std::size_t completed_entries { };
    // These are estimates of the owning containers, not allocator or OS RSS
    // measurements.  Bucket, node, and deque-block overhead are kept
    // separate so profile and catalog queues cannot be mistaken for native
    // code or for one another.
    std::size_t estimated_queue_entry_bytes { };
    std::size_t queue_bucket_bytes { };
    std::size_t queue_node_bytes { };
    std::size_t queue_block_bytes { };
    std::size_t profile_recorder_bytes { };
    // Frozen prior-image descriptors are retained so a shared code-cache
    // generation change can replay prediction without consulting a profile
    // that the current process is concurrently training.
    std::size_t native_profile_prediction_bytes { };
    std::size_t native_preimport_tracker_bytes { };
    std::size_t profile_queue_entries_peak { };
    std::size_t catalog_queue_entries_peak { };
    std::size_t generic_queue_entries_peak { };
    std::size_t pending_entries_peak { };
    std::size_t inflight_entries_peak { };
    std::size_t deferred_entries_peak { };
    std::size_t completed_entries_peak { };
    std::size_t estimated_queue_entry_bytes_peak { };
    std::size_t queue_bucket_bytes_peak { };
    std::size_t queue_node_bytes_peak { };
    std::size_t queue_block_bytes_peak { };
    std::size_t profile_recorder_bytes_peak { };
    std::size_t native_profile_prediction_bytes_peak { };
    std::size_t native_preimport_tracker_bytes_peak { };
};

class JitTranslationProfile;
class JitArtifactStore;
struct SharedImmutableCodeCache;
class JitTieredExecution;
enum class JitArtifactRetention : std::uint8_t;

// Guest architectural exceptions are distinct from JIT implementation failures.
// CPU-model-defined unpredictable behavior is resolved before publishing one.
struct CpuException {
    enum class Kind { UndefinedInstruction, UnpredictableInstruction, Breakpoint };
    Kind kind;
    std::uint32_t pc;
};

struct CpuRunResult {
    Dynarmic::HaltReason reason { };
    std::uint64_t ticks_consumed { };
    std::optional<std::uint32_t> svc;
    std::uint64_t svc_calls { };
    std::optional<MemoryFault> fault;
    std::optional<std::uint32_t> debug_breakpoint;
    std::string exception;
    // Host-only cooperative boundary marker. UserDefined2 remains the
    // Dynarmic halt bit for compatibility, but this flag distinguishes a
    // host slice boundary from a guest AST/deferred-SVC stop.
    bool host_yielded { };
    std::uint64_t host_yield_checks { };
    // The JIT body alone, excluding scheduler and kernel dispatch overhead.
    std::uint64_t host_execution_ns { };
    // Compilation cost is not a sample of steady-state Guest throughput.
    bool translated_code { };
    std::optional<CpuException> architectural_exception;
    bool backend_switch { };
    std::optional<FilePageFault> file_page_fault;
    std::uint64_t low_address_assisted_instructions { };
};

enum class SvcDispatchMode : std::uint8_t {
    Immediate,
    Deferred,
};


class CpuExecutionPool;
class JitExecutor;
class JitCallbacks;
class IndependentCpuExecutor;

class Cpu {
public:
    using SvcHandler = std::function<void(Cpu&, std::uint32_t)>;
    struct ParallelSvcCallback {
        bool (*fn)(void*, Cpu&, std::uint32_t) {};
        void* ctx {};
    };
    using MemoryWriteHandler =
        std::function<void(Cpu&, std::uint32_t, std::size_t, std::uint64_t)>;

    Cpu(std::size_t processor_id, AddressSpace& memory,
        Dynarmic::ExclusiveMonitor& monitor);
    ~Cpu();
    [[nodiscard]] ArmArchitectureVersion architecture() const noexcept;
    Cpu(const Cpu&) = delete;
    Cpu& operator=(const Cpu&) = delete;

    CpuRunResult run(std::uint64_t ticks, std::size_t execution_slot = 0);
    // The guest scheduler uses a bounded host slice so a non-preemptible JIT
    // run returns often enough to service other runnable threads and display
    // deadlines. Direct callers retain the ordinary run-to-budget contract.
    CpuRunResult run_cooperatively(
        std::uint64_t ticks, std::size_t execution_slot = 0);
    CpuRunResult run_cooperatively(std::uint64_t ticks,
        std::chrono::nanoseconds host_slice_budget,
        std::size_t execution_slot = 0);
    // Only for a singleton on the frontend control owner, with neither
    // coordinator completion nor parallel commit signals installed.
    struct SerialInput {
        const execution::GuestCooperationSignal* signal;
        std::uint64_t observed;
    };
    inline static thread_local const SerialInput* serial_input { };
    CpuRunResult step(std::size_t execution_slot = 0);
    void reset();
    void clear_cache();
    struct CacheInvalidationRange {
        std::uint32_t address { };
        std::size_t length { };
    };
    void invalidate_cache_range(std::uint32_t address, std::size_t length);
    void invalidate_cache_ranges(
        std::span<const CacheInvalidationRange> ranges);
    void complete_file_page_fault(const FilePageFault& fault);
    // Kernel-side traps that touch an invalid guest range use the same
    // Dynarmic memory-abort result as an ordinary load/store fault. When the
    // trap is dispatched outside a running executor, this also records the
    // fatal halt boundary for the scheduler's deferred-SVC path.
    void raise_memory_fault(
        std::uint32_t address, std::size_t size, MemoryPermission access);
    void clear_halt();
    void halt(Dynarmic::HaltReason reason = Dynarmic::HaltReason::UserDefined1);
    // Record and request an XNU AST/preemption boundary. This remains
    // separate from host cooperative yielding and deferred SVC halts.
    void request_guest_preemption();
    // An immediate SVC on an independent backend can end its host execution
    // window without changing the Guest thread's halt or wait state.
    void request_host_checkpoint() noexcept;
    [[nodiscard]] std::uint64_t active_ticks_consumed() const noexcept;
    [[nodiscard]] Dynarmic::HaltReason consume_requested_halt_reason();

    [[nodiscard]] std::size_t processor_id() const { return processor_id_; }
    [[nodiscard]] std::array<std::uint32_t, 16>& registers();
    [[nodiscard]] const std::array<std::uint32_t, 16>& registers() const;
    [[nodiscard]] std::uint32_t cpsr() const;
    void set_cpsr(std::uint32_t value);
    [[nodiscard]] std::array<std::uint32_t, 64>& extension_registers();
    [[nodiscard]] const std::array<std::uint32_t, 64>&
    extension_registers() const;
    [[nodiscard]] std::uint32_t fpscr() const;
    void set_fpscr(std::uint32_t value);
    [[nodiscard]] const CpuAbortState& abort_state() const { return state_.abort_state; }
    void set_abort_state(CpuAbortState state) { state_.abort_state = state; }
    [[nodiscard]] std::optional<std::uint32_t> cthread_self() const;
    void set_cthread_self(std::optional<std::uint32_t> value);
    // Owner-only snapshots, including live backend register views at SVC
    // boundaries and all guest-thread system/abort state.
    [[nodiscard]] CpuThreadState capture_thread_state() const;
    void restore_thread_state(CpuThreadState state);
    void set_svc_handler(SvcHandler handler);
    // Called inside a deferred JIT lane. A miss must leave the guest untouched.
    void set_parallel_svc_handler(ParallelSvcCallback handler) noexcept;
    void set_svc_dispatch_mode(SvcDispatchMode mode);
    // Valid only inside the immediate SVC callback. Charge completions
    // before the next kernel entry, including on a fault or preemption.
    [[nodiscard]] bool accepts_svc_offers() const { return svc_offer_ != nullptr; }
    void offer_register_calls(execution::RegisterCallBatch& calls,
        std::function<void(std::uint32_t)> replay);
    void offer_svc_results(execution::SvcBatch::Results results,
        std::function<void(std::uint32_t)> charge);
    void offer_svc_copyout(std::uint32_t value,
        std::function<void(std::uint32_t)> charge);
    void set_parallel_memory_allowed(bool enabled) { parallel_memory_allowed_ = enabled; }
    void set_memory_write_watchpoint(
        std::uint32_t address, MemoryWriteHandler handler);
    void set_debug_breakpoints_enabled(bool enabled);
    [[nodiscard]] bool guest_debugging_enabled() const
    {
        return debug_breakpoints_enabled_ || memory_write_watch_address_.has_value();
    }
    void set_translation_profile(std::shared_ptr<JitTranslationProfile> profile,
        bool record = true, bool precompile = true);
    // The scheduler calls this when a different guest thread is dispatched on
    // the same serialized virtual processor.
    void clear_exclusive_state(std::size_t execution_slot = 0);
    [[nodiscard]] std::uint64_t execution_incarnation() const noexcept { return execution_incarnation_; }
    [[nodiscard]] std::optional<std::size_t> last_scheduled_processor() const noexcept { return last_scheduled_processor_; }
    void set_last_scheduled_processor(std::size_t processor) noexcept { last_scheduled_processor_ = processor; }
    void invalidate_exclusive_reservation() noexcept { last_native_execution_slot_.reset(); }

private:
    friend class GuestExecutionCoordinator;
    friend class CpuCluster;
    friend class JitExecutor;
    friend class JitCallbacks;
    friend class IndependentCpuExecutor;
    Cpu(std::size_t processor_id,
        std::shared_ptr<CpuExecutionPool> execution_pool);

    std::size_t processor_id_ { };
    std::shared_ptr<CpuExecutionPool> execution_pool_;
    CpuThreadState state_;
    std::uint64_t independent_thread_incarnation_ { };
    // Execution binding only: ARM local exclusive state is not saved in the
    // thread register context and cannot follow a thread between native slots.
    std::optional<std::size_t> last_native_execution_slot_;
    std::optional<std::size_t> last_scheduled_processor_;
    std::uint64_t execution_incarnation_ { };
    JitExecutor* active_executor_ { };
    IndependentCpuExecutor* active_independent_executor_ { };
    struct SvcOffer;
    SvcOffer* svc_offer_ { };
    SvcHandler svc_handler_;
    ParallelSvcCallback parallel_svc_handler_;
    MemoryWriteHandler memory_write_handler_;
    SvcDispatchMode svc_dispatch_mode_ { SvcDispatchMode::Immediate };
    std::optional<std::uint32_t> memory_write_watch_address_;
    bool debug_breakpoints_enabled_ { };
    bool parallel_memory_allowed_ { };
    Dynarmic::HaltReason requested_halt_reason_ { };
};

struct CpuNativeCodeSnapshot {
    std::uint64_t context_id { };
    std::uint32_t process_id { };
    Dynarmic::A32::NativeCodeSlab::CodeRangeSnapshot code;
};

class CpuCluster {
public:
    using PrecompileStopCondition = std::function<bool()>;

    ~CpuCluster();

    // Preparation must produce code reusable by the execution slots. Local
    // native caches therefore prepare portable IR rather than lane-local code.
    [[nodiscard]] static JitPrecompileTarget reusable_precompile_target() noexcept;

    CpuCluster(std::size_t processor_count, AddressSpace& memory);
    CpuCluster(std::size_t initial_processor_count,
        std::size_t maximum_processor_count, AddressSpace& memory);
    // A serial guest scheduler can host many thread register contexts on one
    // emulated processor. Keeping those counts separate avoids making every
    // exclusive store scan all possible thread slots.
    CpuCluster(std::size_t initial_processor_count,
        std::size_t maximum_processor_count, AddressSpace& memory,
        bool serialized_execution);
    CpuCluster(std::size_t initial_processor_count,
        std::size_t maximum_processor_count, AddressSpace& memory,
        bool serialized_execution, const ArmCpuModel& cpu_model);
    CpuCluster(std::size_t initial_processor_count,
        std::size_t maximum_processor_count, AddressSpace& memory,
        std::size_t execution_slot_count, const ArmCpuModel& cpu_model);
    // Boot-created processes can share a Dynarmic monitor so LDREX/STREX
    // reservations at the same Guest address observe cross-process writes.
    // Each cluster receives a disjoint processor-id range in that monitor.
    CpuCluster(std::size_t initial_processor_count,
        std::size_t maximum_processor_count, AddressSpace& memory,
        std::size_t execution_slot_count, const ArmCpuModel& cpu_model,
        Dynarmic::ExclusiveMonitor& monitor, std::size_t monitor_processor_base,
        std::shared_ptr<JitArtifactStore> artifact_store = { },
        std::shared_ptr<GuestExclusiveAddressResolver> address_resolver = { },
        std::size_t precompile_lane_count = 1U,
        JitCompilationMode compilation_mode = JitCompilationMode::Optimized);

    [[nodiscard]] std::size_t size() const { return cpus_.size(); }
    [[nodiscard]] std::size_t capacity() const
    {
        return maximum_processor_count_;
    }
    [[nodiscard]] Cpu& cpu(std::size_t index) { return *cpus_.at(index); }
    [[nodiscard]] const Cpu& cpu(std::size_t index) const
    {
        return *cpus_.at(index);
    }
    [[nodiscard]] std::optional<std::size_t> add_cpu();
    void set_process_id(std::uint32_t process_id);
    void set_immutable_code_cache(std::shared_ptr<SharedImmutableCodeCache> cache);
    void set_jit_code_cache_size(std::size_t bytes);
    void set_tiered_execution(std::shared_ptr<JitTieredExecution> service);
    // Select an independent backend before the first Guest run. Slots retain
    // existing scheduler ownership; factories own host code-allocation policy.
    void set_executor_factory(execution::ExecutorFactory);
    // Construct the primary selected executor without running Guest code.
    // Spawned foreground processes use this from a Host worker while their
    // initial Guest thread remains suspended, keeping the non-preemptible
    // constructor off the interactive scheduler thread.
    void prepare_primary_execution_resource(const std::function<bool()>& cancelled = {});
    [[nodiscard]] std::size_t precompile_lane_count() const noexcept;
    // Publish demand-recorder changes into the simulator-wide O(1) work
    // signal without requiring the frontend to scan runtime executors.
    void set_jit_work_signal(
        std::shared_ptr<JitWorkObservationSignal> signal);
    [[nodiscard]] std::uint64_t jit_code_cache_bytes();
    [[nodiscard]] std::uint64_t jit_recycled_code_bytes() const;
    // Diagnostic copy only; does not construct an executor or a JIT.
    [[nodiscard]] CpuNativeCodeSnapshot native_code_ranges(
        std::size_t maximum_ranges) const;
    void clear_cache();
    // Detach cold native storage without changing saved guest state. Call at
    // a completed scheduler batch after this cluster's profile workers exit.
    // The returned shared slab can be destroyed off the scheduler thread.
    [[nodiscard]] std::shared_ptr<Dynarmic::A32::NativeCodeSlab>
    retire_jit_code_cache();
    [[nodiscard]] std::size_t reclaimable_jit_code_segment_bytes() const;
    // Reclaim an occupied non-current segment at a completed scheduler batch.
    [[nodiscard]] std::size_t reclaim_jit_code_segment();
    void invalidate_cache_range(std::uint32_t address, std::size_t length);
    void set_translation_profile(std::shared_ptr<JitTranslationProfile> profile,
        JitPrecompilePhase phase = JitPrecompilePhase::Opportunistic,
        bool record = true, bool precompile = true);
    // Append descriptors merged by the safe-point recorder since the last
    // profile assignment. This is called only from an idle/precompile
    // scheduler boundary and remains bounded by the profile queue capacity.
    void refresh_translation_profile();
    // A loader has published additional fixed executable mappings. Requeue
    // only profile entries that were deferred for unavailable Guest memory;
    // this safe-point operation does not flush the live demand recorder.
    void retry_deferred_translation_profile();
    [[nodiscard]] JitPrecompileMemoryStats precompile_memory_stats() const;
    // Boot-critical processes mark every executable artifact they actually
    // consume, naturally covering dyld and the mapped dependency closure
    // without putting process paths into artifact identity.
    void set_jit_artifact_retention(JitArtifactRetention retention);
    void add_precompile_entries(
        const std::vector<std::uint64_t>& location_descriptors,
        JitPrecompilePhase phase = JitPrecompilePhase::Opportunistic,
        JitPrecompileSource source = JitPrecompileSource::Other);
    [[nodiscard]] std::optional<JitPrecompilePhase> next_precompile_phase(
        JitPrecompileTarget target = JitPrecompileTarget::NativeCode,
        std::optional<JitPrecompileSource> source = std::nullopt);
    JitPrecompileBatchResult precompile_pending(std::size_t maximum_blocks,
        std::uint64_t budget_nanoseconds,
        JitPrecompileTarget target = JitPrecompileTarget::NativeCode,
        PrecompileStopCondition stop_condition = { },
        std::optional<JitPrecompileSource> source = std::nullopt);
    // Stop queued precompilation and wait only for this cluster's active
    // precompile call to reach a Dynarmic block boundary.
    void quiesce_precompilation();
    // A dead guest task keeps its small register context until the parent
    // reaps the process, but no longer needs executable host code. Detach the
    // shared execution pool so its JIT caches can be destroyed off the
    // scheduler thread while the Cpu objects remain available as a zombie
    // task record.
    [[nodiscard]] std::shared_ptr<CpuExecutionPool>
    release_execution_resources();
    [[nodiscard]] bool has_execution_resources() const
    {
        return execution_pool_ != nullptr;
    }

    std::vector<CpuRunResult> run_parallel(std::uint64_t ticks_per_cpu);

private:
    AddressSpace* memory_ { };
    std::size_t maximum_processor_count_ { };
    bool serialized_execution_ { };
    [[maybe_unused]] const ArmCpuModel* cpu_model_ { };
    Dynarmic::ExclusiveMonitor monitor_;
    Dynarmic::ExclusiveMonitor* execution_monitor_ { };
    std::size_t monitor_processor_base_ { };
    std::size_t monitor_processor_count_ { };
    std::shared_ptr<GuestExclusiveAddressResolver> address_resolver_;
    std::shared_ptr<CpuExecutionPool> execution_pool_;
    std::vector<std::unique_ptr<Cpu>> cpus_;
};

} // namespace ilemu
