/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "cpu_independent_executor.hpp"
#include "execution/cooperation.hpp"
#include "execution/kernel_entry.hpp"
#include "foundation/performance.hpp"
#include <algorithm>
#include <atomic>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace ilemu {
namespace {
    class TranslationMetrics final : public execution::TranslationObserver {
    public:
        explicit TranslationMetrics(std::uint32_t process_id)
            : process_id_(process_id) { }
        void translation_completed(std::uint64_t nanoseconds) noexcept override
        {
            try {
                performance_counters().record_translation_block();
                performance_counters().record_jit_demand_translation(
                    process_id_, nanoseconds);
            } catch (...) {
                // Optional diagnostic allocation must not abort the guest.
            }
        }
    private:
        std::uint32_t process_id_;
    };
}
using execution::StopReason;

struct Cpu::SvcOffer {
    execution::SvcBatch batch {};
    execution::RegisterCallBatch* calls = nullptr;
    std::function<void(std::uint32_t)> complete;
    bool used_results = false;
    std::uint32_t previous_syscall = 0;
};

void Cpu::offer_register_calls(execution::RegisterCallBatch& calls,
    std::function<void(std::uint32_t)> replay)
{
    if (!svc_offer_ || !replay)
        return;
    calls.completed = 0;
    svc_offer_->calls = &calls;
    svc_offer_->complete = std::move(replay);
}

void Cpu::offer_svc_results(execution::SvcBatch::Results results,
    std::function<void(std::uint32_t)> charge)
{
    // A more specific offer from the syscall handler takes precedence.
    if (!svc_offer_ || svc_offer_->complete || !charge)
        return;
    // A local clock needs no host sampling handshake. Offer it on the
    // first eligible trap too. Host-sampled reads still require repetition.
    const auto number = state_.registers[12];
    const bool repeated = number == svc_offer_->previous_syscall &&
        results.sample.read && results.sample.number == number;
    if (!svc_offer_->used_results && !repeated &&
        !(results.sample.clock && results.sample.number == number) &&
        std::ranges::none_of(results.fixed,
            [number](const auto& result) { return result.number == number; }))
        return;
    svc_offer_->batch = { std::move(results) };
    svc_offer_->complete = std::move(charge);
}

void Cpu::offer_svc_copyout(std::uint32_t value,
    std::function<void(std::uint32_t)> charge)
{
    if (!svc_offer_ || !charge)
        return;
    const auto& regs = state_.registers;
    svc_offer_->batch = { execution::SvcBatch::Copyout {
        regs[15], regs[12], regs[2], value, (state_.cpsr & 0x20U) != 0 } };
    svc_offer_->complete = std::move(charge);
}

IndependentCpuExecutor::IndependentCpuExecutor(AddressSpace& memory,
    const ArmCpuModel& model, execution::ExecutorFactory factory,
    std::size_t cache_bytes)
    : source_(memory, model)
    , factory_(std::move(factory))
    , cache_bytes_(cache_bytes)
{
    if (!factory_)
        throw std::invalid_argument("independent executor factory is empty");
}
void IndependentCpuExecutor::ensure_executor()
{
    if (!executor_) {
        auto executor = factory_(cache_bytes_);
        if (!executor)
            throw std::runtime_error("executor factory returned no backend");
        has_code_cache_.store(executor->has_code_cache(), std::memory_order_release);
        executor_ = std::move(executor);
    }
}
void IndependentCpuExecutor::prepare(const std::function<bool()>& cancelled)
{
    const std::lock_guard lock { mutex_ };
    ensure_executor();
    executor_->prepare(source_, cancelled);
}
void IndependentCpuExecutor::clear_cache()
{
    if (!has_code_cache_.load(std::memory_order_acquire))
        return;
    const std::lock_guard lock { mutex_ };
    if (executor_)
        executor_->clear_cache();
}
void IndependentCpuExecutor::release_code_cache()
{
    const std::lock_guard lock { mutex_ };
    has_code_cache_.store(false, std::memory_order_release);
    executor_.reset();
}
void IndependentCpuExecutor::invalidate_cache_range(
    std::uint32_t address, std::size_t size)
{
    if (size == 0 || !has_code_cache_.load(std::memory_order_acquire))
        return;
    const std::lock_guard lock { mutex_ };
    if (executor_)
        executor_->invalidate_cache_range(address, size);
}
void IndependentCpuExecutor::clear_exclusive_state()
{
    const std::lock_guard lock { mutex_ };
    if (executor_)
        executor_->clear_exclusive_state();
}
void IndependentCpuExecutor::set_cache_size(std::size_t bytes)
{
    const std::lock_guard lock { mutex_ };
    if (owner_)
        throw std::logic_error("cannot resize an active executor");
    if (cache_bytes_ != bytes) {
        has_code_cache_.store(false, std::memory_order_release);
        executor_.reset();
        cache_bytes_ = bytes;
    }
}
std::uint64_t IndependentCpuExecutor::code_cache_used()
{
    const std::lock_guard lock { mutex_ };
    return executor_ ? executor_->retained_code_bytes() : 0;
}
void IndependentCpuExecutor::halt(Dynarmic::HaltReason reason) noexcept
{
    if (executor_)
        executor_->request_stop(
            Dynarmic::Has(reason, Dynarmic::HaltReason::UserDefined2)
                ? StopReason::GuestPreemption
                : StopReason::Cancelled);
}
void IndependentCpuExecutor::request_guest_preemption() noexcept
{
    if (!preemption_started_ &&
        performance_counters().cpu_source_diagnostics_enabled())
        preemption_started_ = std::chrono::steady_clock::now();
    halt(Dynarmic::HaltReason::UserDefined2);
}
void IndependentCpuExecutor::clear_halt() noexcept
{
    preemption_started_.reset();
    if (executor_)
        executor_->clear_stop();
}
void IndependentCpuExecutor::raise_memory_fault(
    std::uint32_t address, std::size_t size, MemoryPermission access)
{
    callback_fault_ = MemoryFault { address, size, access,
        "unmapped address or protection failure" };
    halt(Dynarmic::HaltReason::MemoryAbort);
}
CpuRunResult IndependentCpuExecutor::run(Cpu& cpu, std::uint64_t ticks,
    bool single_step, bool cooperative, std::chrono::nanoseconds host_budget,
    std::uint32_t process_id)
{
    std::unique_lock lock { mutex_ };
    if (owner_)
        throw std::logic_error("recursive CPU execution is not supported");
    ensure_executor();
    if (cpu.independent_thread_incarnation_ == 0) {
        static std::atomic_uint64_t next_incarnation { 1 };
        cpu.independent_thread_incarnation_ =
            next_incarnation.fetch_add(1, std::memory_order_relaxed);
    }
    owner_ = &cpu;
    cpu.active_independent_executor_ = this;
    struct Detach {
        Cpu& cpu;
        Cpu*& owner;
        ~Detach()
        {
            cpu.svc_offer_ = nullptr;
            cpu.active_independent_executor_ = nullptr;
            owner = nullptr;
        }
    } detach { cpu, owner_ };
    executor_->clear_stop();
    host_checkpoint_requested_ = false;
    callback_fault_.reset();
    static_cast<void>(source_.take_fault());
    // Each slot owns its source. Bind the callback to the current owner
    // only when observation changes, so normal turns leave direct stores alone.
    const bool observe_writes = backend_write_observer_ ||
        (cpu.memory_write_watch_address_ && cpu.memory_write_handler_);
    if (observe_writes != observing_writes_) {
        if (observe_writes) {
            source_.set_write_observer([this](std::uint32_t address, unsigned size, std::uint32_t value) {
                if (backend_write_observer_)
                    backend_write_observer_(address, size, value);
                auto* current = owner_;
                if (!current || !current->memory_write_watch_address_ || !current->memory_write_handler_)
                    return;
                const auto watched = *current->memory_write_watch_address_;
                if (watched >= address && std::uint64_t { watched } < std::uint64_t { address } + size)
                    current->memory_write_handler_(*current, address, size, value);
            });
        } else {
            source_.set_write_observer({});
        }
        observing_writes_ = observe_writes;
    }
    CpuRunResult result;
    const auto execution_started = std::chrono::steady_clock::now();
    const auto max_deadline = std::chrono::steady_clock::time_point::max();
    const bool timed = cooperative && !single_step;
    const auto budget = std::max(host_budget, std::chrono::nanoseconds::zero());
    const auto deadline =
        timed
            ? (budget >= max_deadline - execution_started ? max_deadline
                                                          : execution_started + budget)
            : max_deadline;
    // Native A32 has no translator. The slot mutex already protects the
    // backend and its cache capability for this turn.
    const bool track_translations = has_code_cache_.load(std::memory_order_relaxed);
    const auto translations = track_translations ? executor_->translation_count() : 0;
    TranslationMetrics metrics { process_id };
    auto& counters = performance_counters();
    // Only the remaining ticks, sample and single-use offers vary on a
    // serviced SVC. Keep the absolute deadline fixed across all reentries.
    execution::RunRequest request {
        .tick_budget = ticks,
        .mode = single_step ? execution::ExecutionMode::SingleStep : execution::ExecutionMode::Run,
        .deadline = deadline,
        .translation_observer = counters.enabled() ? &metrics : nullptr,
        .block_end_pc = std::nullopt,
        .guest_thread_incarnation = cpu.independent_thread_incarnation_,
        .sampled_at = execution_started,
    };
    std::uint64_t execution_ns = 0;
    // Deferred exits and kernel-view fast traps never install an offer.
    // Build the variant and callback only on the first serial slow path.
    std::optional<Cpu::SvcOffer> offer;
    std::uint32_t previous_syscall = 0;
    const bool allow_offers = !single_step && !cpu.guest_debugging_enabled() &&
        !backend_write_observer_ && !counters.cpu_source_diagnostics_enabled();
    auto* entry = execution::KernelEntryScope::current();
    // The lane installs its callback for the complete turn. A service can
    // invalidate the view, so check that part again on each trap.
    const bool has_service = allow_offers && entry && entry->service;
    if (!allow_offers && entry) {
        entry->view.reset();
        entry->file_service_only = false;
    }
    result.reason = cpu.requested_halt_reason_;
    while (!result.reason) {
        auto* pending = offer && offer->complete ? &*offer : nullptr;
        if (pending) {
            request.register_calls = pending->calls;
            request.svc_batch = pending->calls ? nullptr : &pending->batch;
        }
        const auto run = executor_->run(cpu.state_, source_, request);
        execution_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - request.sampled_at)
                .count());
        bool replayed = false;
        bool used_results = false;
        if (pending) {
            if (const auto count = pending->calls ? pending->calls->completed : pending->batch.completed) {
                replayed = pending->calls != nullptr;
                used_results = !replayed &&
                    std::holds_alternative<execution::SvcBatch::Results>(pending->batch.request);
                pending->complete(count);
                result.svc_calls += count;
                counters.record_svc(count);
            }
            pending->complete = nullptr;
            pending->calls = nullptr;
            request.svc_batch = nullptr;
            request.register_calls = nullptr;
        }
        if (run.ticks_consumed > UINT64_MAX - result.ticks_consumed)
            throw std::overflow_error("CPU execution tick count overflow");
        result.ticks_consumed += run.ticks_consumed;
        result.low_address_assisted_instructions += run.low_address_assisted_instructions;
        const auto has = [&](StopReason reason) {
            return execution::has_reason(run.reason, reason);
        };
        // Cpu::step reports the attempted step even when its fetch/access
        // faults. Backends separately report SingleStep only on retirement.
        if (single_step || has(StopReason::SingleStep))
            result.reason = result.reason | Dynarmic::HaltReason::Step;
        if (has(StopReason::FetchFault | StopReason::DataFault)) [[unlikely]] {
            result.fault = source_.take_fault();
            if (!result.fault) {
                auto access = MemoryPermission::Read;
                if (has(StopReason::FetchFault))
                    access = MemoryPermission::Execute;
                else if (run.memory_fault && (run.memory_fault->status & (1U << 11U)))
                    access = MemoryPermission::Write;
                result.fault = MemoryFault {
                    run.memory_fault ? run.memory_fault->address : run.pc,
                    (cpu.state_.cpsr & 0x20U) != 0 ? 2U : 4U, access,
                    "instruction or memory access fault" };
            }
            result.reason = result.reason | Dynarmic::HaltReason::MemoryAbort;
            counters.record_page_fault();
        }
        if (has(StopReason::Breakpoint)) [[unlikely]] {
            if (cpu.debug_breakpoints_enabled_) {
                result.debug_breakpoint = run.pc;
                result.reason =
                    result.reason | Dynarmic::HaltReason::UserDefined7;
            } else {
                result.architectural_exception =
                    CpuException { CpuException::Kind::Breakpoint, run.pc };
                result.reason =
                    result.reason | Dynarmic::HaltReason::UserDefined3;
            }
        }
        if (has(StopReason::UnsupportedInstruction | StopReason::InvalidTiming)) [[unlikely]] {
            std::ostringstream message;
            message << "independent executor stopped at 0x" << std::hex
                    << run.pc;
            if (run.instruction)
                message << " instruction=0x" << *run.instruction;
            message << (has(StopReason::InvalidTiming)
                            ? " invalid timing"
                            : " unsupported instruction or CPU state");
            result.exception = std::move(message).str();
            result.reason = result.reason | Dynarmic::HaltReason::UserDefined3;
        }
        if (has(StopReason::GuestPreemption))
            result.reason = result.reason | Dynarmic::HaltReason::UserDefined2;
        if (has(StopReason::Cancelled))
            result.reason =
                result.reason |
                (cpu.requested_halt_reason_ != Dynarmic::HaltReason { }
                        ? cpu.requested_halt_reason_
                        : Dynarmic::HaltReason::UserDefined1);
        if (has(StopReason::HostDeadline)) {
            result.host_yielded = true;
            ++result.host_yield_checks;
        }
        if (run.svc) {
            result.svc = run.svc;
            ++result.svc_calls;
            counters.record_svc();
            struct UnlockGuard {
                std::unique_lock<std::recursive_mutex>& guard;
                UnlockGuard(std::unique_lock<std::recursive_mutex>& lock) : guard(lock) { guard.unlock(); }
                ~UnlockGuard() { guard.lock(); }
            };
            const bool try_service = has_service && (entry->view || entry->file_service_only);
            if (!try_service && (cpu.svc_dispatch_mode_ == SvcDispatchMode::Deferred || !cpu.svc_handler_)) {
                result.reason = result.reason | Dynarmic::HaltReason::UserDefined2;
                break;
            }
            {
                // Both handlers run outside the executor mutex. A declined
                // fast trap can fall through without a lock/unlock round trip.
                const UnlockGuard unlocked { lock };
                if (try_service && entry->service(*run.svc)) {
                    ++entry->serviced;
                    result.svc.reset(); // Retired here. Never replay at the join.
                } else {
                    if (cpu.svc_dispatch_mode_ == SvcDispatchMode::Deferred || !cpu.svc_handler_) {
                        result.reason = result.reason | Dynarmic::HaltReason::UserDefined2;
                        break;
                    }
                    if (allow_offers) {
                        if (!offer)
                            offer.emplace();
                        offer->previous_syscall = previous_syscall;
                        offer->used_results = used_results;
                        cpu.svc_offer_ = &*offer;
                    }
                    cpu.svc_handler_(cpu, *run.svc);
                    cpu.svc_offer_ = nullptr;
                }
            }
            previous_syscall = *run.svc == 0x80U ? cpu.state_.registers[12] : 0;
            // The post-service deadline check is also the next backend's
            // entry sample. Never include the unlocked handler in CPU time.
            if (!result.host_yielded && timed &&
                cpu.requested_halt_reason_ == Dynarmic::HaltReason { } &&
                !callback_fault_ &&
                (host_checkpoint_requested_ ||
                    execution::GuestCooperationScope::requested() ||
                    (request.sampled_at = std::chrono::steady_clock::now()) >= deadline)) {
                result.host_yielded = true;
                ++result.host_yield_checks;
            }
        }
        if (has(StopReason::BackendSwitch)) {
            result.backend_switch = true;
            break;
        }
        if (callback_fault_) [[unlikely]] {
            result.fault = std::move(callback_fault_);
            result.reason |= Dynarmic::HaltReason::MemoryAbort;
            break;
        }
        result.reason |= cpu.requested_halt_reason_;
        if (result.reason != Dynarmic::HaltReason { } ||
            result.host_yielded || has(StopReason::TickBudget) ||
            result.ticks_consumed >= ticks)
            break;
        if (!run.svc && !replayed)
            throw std::logic_error(
                "independent executor returned without a boundary");
        // Cooperative SVC continuations already sampled after the handler.
        if (!run.svc || !timed)
            request.sampled_at = std::chrono::steady_clock::now();
        request.tick_budget = ticks - result.ticks_consumed;
    }
    result.translated_code = track_translations && executor_->translation_count() != translations;
    result.host_execution_ns = execution_ns;
    if (Dynarmic::Has(result.reason, Dynarmic::HaltReason::UserDefined2) &&
        Dynarmic::Has(
            cpu.requested_halt_reason_, Dynarmic::HaltReason::UserDefined2)) {
        counters.record_scheduler_preemption_return();
        if (preemption_started_) {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - *preemption_started_)
                    .count();
            counters.record_latency(
                PerfLatencyKind::SchedulerPreemptionRequestToReturn,
                static_cast<std::uint64_t>(std::max<std::int64_t>(0, elapsed)));
        }
    }
    preemption_started_.reset();
    counters.record_cpu_execution(result.ticks_consumed);
    if (result.host_yield_checks || result.host_yielded)
        counters.record_jit_host_yield(result.host_yield_checks, result.host_yielded);
    return result;
}
}
