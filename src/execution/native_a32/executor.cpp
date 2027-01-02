/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "native_a32/executor.hpp"
#include "arm_interpreter/interpreter.hpp"
#include "execution/cooperation.hpp"
#include "execution/factory.hpp"
#include "execution/native_a32_error.hpp"
#include "execution/native_dispatch.hpp"
#include "execution/native_memory.hpp"

#include <bit>
#include <cstring>
#include <stdexcept>
#include <utility>

#if defined(__linux__)
#include "runner_startup.hpp"
#include "exchange_scope.hpp"
#include "arm/a32_decode.hpp"
#include "arm/integer_semantics.hpp"
#include "arm/t32_decode.hpp"
#include "arm_memory/exclusive.hpp"
#include "arm_memory/multiple.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <sstream>
#include <string>
#include <type_traits>
#include <unistd.h>
#include <variant>
#endif

namespace ilemu::execution {

NativeA32Executor::NativeA32Executor(std::filesystem::path runner)
    : NativeA32Executor(std::move(runner), nullptr)
{
}

NativeA32Executor::NativeA32Executor(std::filesystem::path runner,
    std::shared_ptr<native_a32::RunnerPool> runner_pool)
    : runner_(std::move(runner))
    , runner_pool_(std::move(runner_pool))
{
}

NativeA32Executor::~NativeA32Executor() = default;

void NativeA32Executor::prepare(InstructionSource& source, const std::function<bool()>& cancelled)
{
#if defined(__linux__)
    auto* native = source.native_memory();
    if (!native || !runner_pool_)
        return;
    auto lease = native->acquire_native_memory();
    if (!lease || lease->session() || lease->hibernated())
        return;
    const auto image = lease->image_probe_address();
    const bool retry = lease->allows_initial_image_retry();
    // Never hold the VM gate or shared-backing admission across a fork/probe.
    lease.reset();
    const native_a32::RunnerStartupControl startup {
        std::chrono::steady_clock::now() + native_a32::initial_runner_timeout,
        [&] {
            if (cancelled && cancelled())
                throw native_a32::InitialRunnerInterrupted { StopReason::HostDeadline };
        }
    };
    auto candidate = native_a32::open_initial_runner(runner_, image, retry, startup, runner_pool_.get()).session;
    if (!candidate)
        return; // Speculative preparation must not displace a live VM.
    if (candidate->host_image_loads().empty()) {
        candidate->runner.set_startup_control(&startup);
        candidate->load_private_layout();
        candidate->runner.set_startup_control(nullptr);
    }
    lease = native->acquire_native_memory();
    startup.checkpoint();
    if (lease && !lease->session() && !lease->hibernated() && lease->image_probe_address() == image &&
        !lease->host_image_overlap(candidate->host_image_loads()))
        lease->attach_session(std::move(candidate));
#else
    (void)source;
    (void)cancelled;
#endif
}

ArmInterpreter& NativeA32Executor::begin_assist()
{
    if (!low_address_assist_)
        low_address_assist_ = std::make_unique<ArmInterpreter>();
    // Publish before entering any instruction, including a faulting LDREX
    // or an assist that returns before retiring its first instruction.
    mark_assist();
    return *low_address_assist_;
}

void NativeA32Executor::clear_exclusive_state()
{
    if (!assist_may_have_monitor_)
        return;
    low_address_assist_->clear_exclusive_state();
    acknowledge_clear();
}

bool NativeA32Executor::available() noexcept
{
#if defined(__linux__) && defined(__aarch64__)
    return std::endian::native == std::endian::little;
#else
    return false;
#endif
}

#if defined(__linux__)
namespace {

using Clock = std::chrono::steady_clock;
using native_a32::RunnerSession;
using native_a32::WriteGuard;
using native_a32::low_address_limit;
using native_a32::native_quantum;
using native_a32::page_base;

// A wake must admit the entire already published VM, including guards,
// anonymous ranges and lazy file mappings.
// The immutable plan outlives the launching lease. No gate covers IPC.
std::unique_ptr<RunnerSession> open_wake_runner(const std::filesystem::path& path,
    NativeWakePlan& memory, const native_a32::RunnerStartupControl& startup,
    native_a32::RunnerPool* pool)
{
    constexpr unsigned attempts = 8;
    for (unsigned i = 0;; ++i) {
        startup.checkpoint();
        if (Clock::now() >= startup.deadline)
            throw std::runtime_error("native-a32 runner wake timed out");
        // Never recycle a rejected layout or draw a second cached candidate.
        auto candidate = pool && !i ? pool->take_for_wake() : nullptr;
        if (!candidate)
            candidate = std::make_unique<RunnerSession>(path, nullptr, &startup,
                pool ? pool->reaper : nullptr);
        candidate->runner.set_startup_control(&startup);
        try {
            if (candidate->host_image_loads().empty())
                candidate->load_private_layout();
            if (const auto conflict = memory.overlap(*candidate)) {
                std::ostringstream message;
                message << "native-a32 wake overlaps live guest VM at 0x" << std::hex << *conflict;
                throw native_a32::InitialImageCollision(message.str());
            }
            candidate->probe_image(memory.image_probe_address(), true);
        } catch (const native_a32::InitialImageCollision& error) {
            native_memory_census.hibernate_reattach_collisions.fetch_add(1, std::memory_order_relaxed);
            if (i + 1 == attempts)
                throw std::runtime_error(std::string(error.what()) + " after " +
                    std::to_string(attempts) + " worker starts");
            continue;
        }
        startup.checkpoint();
        candidate->runner.set_startup_control(nullptr);
        if (pool)
            candidate->pool = pool->weak_from_this();
        return candidate;
    }
}

// Allow one retry for a straddling instruction fetch and two for its data
// pages. The page containing the entry PC is prepared before the first RUN.
constexpr unsigned initial_instruction_attempts = 4;

void import_state(CpuThreadState& thread, const IlemuA32State& state)
{
    static_assert(sizeof(state.regs) == sizeof(thread.registers));
    std::memcpy(thread.registers.data(), state.regs, sizeof(state.regs));
    thread.cpsr = state.cpsr;
    thread.fpscr = state.fpscr;
    thread.thread_pointer_user_rw = state.thread_pointer_user_rw;
    static_assert(sizeof(state.d) == sizeof(thread.extension_registers));
    std::memcpy(thread.extension_registers.data(), state.d, sizeof(state.d));
}

RunResult stopped(StopReason reason, std::uint32_t pc)
{
    RunResult result;
    result.reason = reason;
    result.pc = pc;
    return result;
}

RunResult memory_fault(std::uint32_t pc, NativeAccess access, MemoryFault fault)
{
    auto result = stopped(access == NativeAccess::Execute
        ? StopReason::FetchFault : StopReason::DataFault, pc);
    result.memory_fault = fault;
    return result;
}

NativeAccess fault_access(const IlemuA32RunResult& result)
{
    if (result.fault_access == ILEMU_A32_ACCESS_EXEC ||
        (result.fault_access == ILEMU_A32_ACCESS_UNKNOWN &&
            result.fault_address == result.exception_pc))
        return NativeAccess::Execute;
    if (result.fault_access == ILEMU_A32_ACCESS_WRITE)
        return NativeAccess::Write;
    return NativeAccess::Read;
}

struct LowAddressTrap {
    std::optional<std::uint32_t> fetch_page;
    std::uint64_t blocked_low_pages_mask;
    std::optional<InstructionRegion> exclusive_load {};

    InstructionRegion blocked_region(std::uint32_t page) const
    {
        // Host mapping policy can leave holes. Never extend assistance to a
        // neighbor until its own exact-address mapping has been refused.
        auto begin = page;
        auto end = page + ILEMU_A32_PAGE_SIZE;
        while (begin && (blocked_low_pages_mask & native_a32::low_page_bit(begin - ILEMU_A32_PAGE_SIZE)))
            begin -= ILEMU_A32_PAGE_SIZE;
        while (blocked_low_pages_mask & native_a32::low_page_bit(end))
            end += ILEMU_A32_PAGE_SIZE;
        return { begin, end };
    }
};
enum class ArmAssist { LegacySwap, UnalignedMultiple };
struct ArmInstructionTrap {
    std::uint32_t pc;
    std::optional<std::uint32_t> instruction;
    ArmAssist assist;
};

// Read only the halfwords that executed. A narrow Thumb instruction at
// the end of an executable page needs no mapping on the following page.
std::optional<std::uint32_t> thumb_instruction_at(RunnerSession& session, std::uint32_t pc)
{
    if (pc & 1U)
        return {};
    const auto word = session.arm_instruction_at(pc & ~3U);
    if (!word)
        return {};
    const auto first = static_cast<std::uint16_t>(*word >> ((pc & 2U) * 8U));
    if (!arm::thumb_is_wide(first))
        return first;
    if (!(pc & 2U))
        return word;
    const auto next = session.arm_instruction_at(pc + 2U);
    if (!next)
        return {};
    return first | (*next << 16U);
}

arm::Instruction decode_assist(std::uint32_t bits, std::uint32_t cpsr)
{
    if ((cpsr & 0x20U) == 0)
        return arm::decode_a32(bits);
    return arm::decode_t32(static_cast<std::uint16_t>(bits),
        static_cast<std::uint16_t>(bits >> 16U), arm::it_state(cpsr));
}

using GuestExit = std::variant<RunResult, LowAddressTrap, ArmInstructionTrap>;

// A Linux time slice can end and resume without crossing the helper
// boundary. The timer only bounds latency to a host event or cancellation.
std::uint32_t watchdog_ms(Clock::time_point deadline, Clock::time_point now)
{
    using namespace std::chrono;
    const auto remaining = deadline - now;
    return static_cast<std::uint32_t>(std::clamp(ceil<milliseconds>(remaining),
        milliseconds { 1 }, NativeDispatch::max_watchdog).count());
}

std::optional<native_a32::RunnerClient::RunOutcome> run_peers(
    RunnerSession& session, const CpuThreadState& leader, NativeDispatch& dispatch,
    std::uint32_t timeout_ms)
{
    static_assert(NativeDispatch::capacity == ILEMU_A32_MAX_THREAD_SLOTS);
    if (!session.runner.supports_threads() || dispatch.peers_run ||
        dispatch.peers.empty() || dispatch.peers.size() >= NativeDispatch::capacity)
        return {};

    std::array<native_a32::RunnerClient::ThreadRun, NativeDispatch::capacity> threads;
    std::array<NativePeer*, NativeDispatch::capacity> participants;
    const auto view = [](const KernelEntry& entry) {
        return entry.view ? &*entry.view : nullptr;
    };
    threads[0] = { &leader, view(dispatch.entry), dispatch.slot, dispatch.background };
    unsigned count = 1;
    for (auto& peer : dispatch.peers) {
        // Demand-paging and low-address assists belong to the faulting
        // Cpu's own file-fault scope. Never prepare its fetch on the leader.
        if (!session.permits(peer.state.registers[15], NativeAccess::Execute))
            continue;
        participants[count] = &peer;
        threads[count++] = { &peer.state, view(*peer.entry), peer.slot, peer.background };
    }
    if (count == 1)
        return {};
    auto& results = session.thread_results;
    if (results.size() < count)
        results.resize(count);
    auto outcome = session.runner.run_threads(std::span(threads).first(count),
        timeout_ms, std::span(results).first(count));
    if (!outcome)
        return {};
    dispatch.runs += count - 1; // The common path counts the leader.
    for (const auto& result : std::span(results).first(count))
        dispatch.concurrent_slots = std::max<unsigned>(
            dispatch.concurrent_slots, result.concurrent_slots);
    for (std::size_t i = 1; i < count; ++i) {
        const auto& result = results[i];
        auto& peer = *participants[i];
        if (peer.entry)
            peer.entry->retire(result.unix_calls, result.fast_traps);
        import_state(peer.state, result.state);
        peer.exception_pc = result.exception_pc;
        if (result.reason == ILEMU_A32_SVC) {
            ++dispatch.svc_exits;
            native_traps.record(result.svc_immediate, peer.state.registers[12]);
            peer.stop = NativePeer::Stop::Svc;
            peer.svc = result.svc_immediate;
        } else if (result.reason == ILEMU_A32_TIMEOUT) {
            peer.stop = NativePeer::Stop::Timeout;
        } else if (result.reason == ILEMU_A32_FAULT) {
            // Interrupted memory operations and legacy ARM SWP have not
            // retired. Resolve these with the owning Cpu's pager and assist.
            if (result.signal_number == SIGTRAP)
                peer.stop = NativePeer::Stop::Breakpoint;
            else if (result.signal_number == SIGSEGV || result.signal_number == SIGBUS ||
                     result.signal_number == SIGILL)
                peer.stop = NativePeer::Stop::RetryInstruction;
            else
                peer.stop = NativePeer::Stop::Undefined;
        } else {
            throw std::runtime_error("native-a32 runner returned an invalid peer stop");
        }
    }
    dispatch.peers_run = count - 1;
    return outcome;
}

// The untimed specialization has no per-phase probes or clock reads.
template<class Timing, class Work>
decltype(auto) measure(Timing timing, std::chrono::nanoseconds NativeTurnTiming::*phase, Work&& work)
{
    if constexpr (std::is_same_v<Timing, std::nullptr_t>) {
        return work();
    } else {
        struct Accumulate {
            std::chrono::nanoseconds& total;
            Clock::time_point start = Clock::now();
            ~Accumulate() { total += Clock::now() - start; }
        } elapsed { timing->*phase };
        return work();
    }
}

// The VM metadata transaction protects channel ownership and session
// lifetime. Only the independent request/reply wait runs outside it.
struct CarrierTurn {
    RunnerSession& session;
    NativeMemoryLease& memory;
    NativeDispatch* dispatch;
    native_a32::RunnerClient::AsyncChannel* channel {};
    std::unique_lock<std::mutex> metadata;

    CarrierTurn(RunnerSession& owner, NativeMemoryLease& lease, NativeDispatch* request)
        : session(owner), memory(lease), dispatch(request), metadata(owner.session_mutex_)
    {
        if (owner.retired)
            throw std::runtime_error("native-a32 session was retired");
        // The synchronous RUN transport cannot cancel a published request.
        // A worker with a coordinator hook needs a generation-tagged carrier
        // even when it is the only thread admitted from this VM.
        if (dispatch && (dispatch->same_vm || dispatch->interrupt_callback) &&
            owner.runner.supports_async_channels()) {
            channel = &owner.runner.acquire_channel(dispatch->slot, dispatch->direct_owner,
                dispatch->background, dispatch->entry.view ? &*dispatch->entry.view : nullptr);
            ++owner.active_carriers;
        }
    }

    ~CarrierTurn()
    {
        session.clear_scratch();
        if (!channel)
            return;
        session.runner.release_channel(*channel);
        --session.active_carriers;
    }

    static void interrupt(void* context) noexcept
    {
        auto& turn = *static_cast<CarrierTurn*>(context);
        turn.session.runner.interrupt_channel(*turn.channel);
    }

    auto run(const CpuThreadState& thread, std::uint32_t timeout)
    {
        std::shared_lock running(session.vm_quiesce_mutex_);
        memory.begin_carrier(interrupt, this);
        auto& hook = dispatch->interrupt_callback;
        if (hook) {
            std::lock_guard lock(hook->mutex);
            hook->context = this;
            hook->callback = interrupt;
            if (GuestCooperationScope::requested())
                interrupt(this);
        }
        metadata.unlock();
        const auto rejoin = [&] {
            // Drain coordinator callbacks before a sibling can retire the VM.
            // Gate callbacks may outlive this point and use the client's lock.
            if (hook) {
                std::lock_guard lock(hook->mutex);
                hook->callback = nullptr;
                hook->context = nullptr;
            }
            running.unlock();
            memory.end_carrier();
            metadata.lock();
        };
        auto outcome = [&] {
            try {
                return session.runner.run_async(*channel, thread, timeout, dispatch->background,
                    dispatch->entry.view ? &*dispatch->entry.view : nullptr);
            } catch (...) {
                rejoin();
                throw;
            }
        }();
        rejoin();
        if (session.retired)
            throw std::runtime_error("native-a32 sibling failed during execution");
        dispatch->concurrent_slots = std::max<unsigned>(dispatch->concurrent_slots,
            outcome.result.concurrent_slots);
        return outcome;
    }
};

GuestExit run_guest(CpuThreadState& thread,
    NativeMemoryLease& memory, RunnerSession& session, CarrierTurn& turn, NativeA32Executor& executor,
    InstructionSource& source, std::uint64_t thread_incarnation,
    bool allow_setup_overrun, Clock::time_point deadline, SvcBatch* svc_batch, RegisterCallBatch* calls,
    const auto& checkpoint, auto timing)
{
    const auto entry = thread.registers[15];
    if (session.requires_assist(entry)) {
        if (const auto reason = checkpoint(allow_setup_overrun); reason != StopReason::None)
            return stopped(reason, entry);
        return LowAddressTrap { page_base(entry), session.blocked_low_pages_mask() };
    }
    // A software exclusive window above can itself change the mirrors.
    // Revalidate after its stores, under the same lease, before any RUN.
    const auto refreshed = measure(timing, &NativeTurnTiming::refresh, [&] {
        if (memory.has_running_peer())
            return StopReason::None;
        // A clean refresh only reads stamps. Check before the first VM
        // operation, or at the RUN checkpoint if the entry is ready.
        return session.refresh(memory, checkpoint, [&] { return checkpoint(allow_setup_overrun); });
    });
    if (refreshed != StopReason::None)
        return stopped(refreshed, entry);
    // Async mappings are installed under metadata before releasing the lease.
    auto* pending_repair = turn.channel ? nullptr : &session.scratch().repair;
    auto* const dispatch = turn.dispatch;
    if (const auto entry_page = session.lookup_page(entry, NativeAccess::Execute);
        !entry_page.permits(NativeAccess::Execute)) {
        if (const auto reason = checkpoint(allow_setup_overrun); reason != StopReason::None)
            return stopped(reason, entry);
        ++session.mapping_epoch;
        // A plain singleton can install its entry page in the first RUN.
        // Groups need the mapping before admission, and call batches have
        // their own request body that cannot be nested inside a repair.
        auto* fetch_repair = !svc_batch && !calls && (!dispatch || dispatch->peers.empty())
            ? pending_repair : nullptr;
        const auto loaded = measure(timing, &NativeTurnTiming::refresh,
            [&] { return session.load(memory, entry, NativeAccess::Execute, entry_page, fetch_repair); });
        if (loaded.restored && turn.channel)
            session.runner.flush_restores();
        if (loaded.fault)
            return memory_fault(entry, NativeAccess::Execute, *loaded.fault);
        if (session.requires_assist(entry))
            return LowAddressTrap { page_base(entry), session.blocked_low_pages_mask() };
    }
    if (turn.channel) {
        svc_batch = nullptr;
        calls = nullptr;
    }
    auto* const kernel_entry = KernelEntryScope::current();
    for (unsigned attempts = 0;;) {
        // Copying mirrors can exhaust the wall deadline before the first guest
        // instruction runs. Its fetch or data pages can then need individual
        // fault-driven setup. Bound these retries while keeping the runner's
        // watchdog and explicit/cooperative stops in effect for each entry.
        const bool allow_overrun = allow_setup_overrun &&
            thread.registers[15] == entry && attempts < initial_instruction_attempts;
        Clock::time_point checked_at;
        if (const auto reason = checkpoint(allow_overrun, &checked_at); reason != StopReason::None)
            return stopped(reason, thread.registers[15]);
        if (attempts < initial_instruction_attempts)
            ++attempts;

        // Internal hardware fault retries cannot arm the interpreter.
        if (attempts == 1)
            executor.clear_exclusive_state();
        // Honor the remaining direct slice on every retry, capped below
        // the longer worker compute watchdog.
        const auto timeout_ms = dispatch && dispatch->direct_owner
            ? std::clamp(watchdog_ms(deadline, checked_at), 1U, 4U)
            : watchdog_ms(deadline, checked_at);
        const auto* journal = calls;
        const auto mapping_epoch = session.mapping_epoch;
        const auto outcome = measure(timing, &NativeTurnTiming::run_ipc, [&] {
            if (turn.channel)
                return turn.run(thread, timeout_ms);
            if (attempts == 1 && dispatch && !dispatch->peers.empty() && !svc_batch && !calls) {
                if (auto group = run_peers(session, thread, *dispatch, timeout_ms))
                    return *group;
            }
            return session.run(thread, timeout_ms, *pending_repair,
                std::exchange(svc_batch, nullptr), std::exchange(calls, nullptr), checked_at);
        });
        // Every continuation of this loop follows an internal hardware fault.
        if (attempts > 1)
            native_memory_census.fault_repair_entries.fetch_add(1, std::memory_order_relaxed);
        if (dispatch) {
            ++dispatch->runs;
            if (journal)
                dispatch->register_calls += journal->completed;
        }
        if (outcome.dirty_count)
            session.accept_promoted_pages(outcome.promoted_pages());
        if (turn.channel && session.journal_full() && memory.has_running_peer())
            session.runner.interrupt_all();
        const auto& result = outcome.result;
        if (kernel_entry && (result.unix_calls || result.fast_traps))
            kernel_entry->retire(result.unix_calls, result.fast_traps);
        import_state(thread, result.state);
        if (!outcome.inline_pages.empty())
            measure(timing, &NativeTurnTiming::publish,
                [&] { session.publish_inline_pages(memory, outcome.inline_pages); });
        if (result.reason == ILEMU_A32_SVC) {
            if (dispatch) {
                ++dispatch->svc_exits;
                native_traps.record(result.svc_immediate, thread.registers[12]);
            }
            auto boundary = stopped(StopReason::Svc, result.exception_pc);
            boundary.svc = result.svc_immediate;
            return boundary;
        }
        if (result.reason == ILEMU_A32_TIMEOUT) {
            if (dispatch)
                dispatch->watchdog_expired = true;
            const auto reason = checkpoint();
            return stopped(reason == StopReason::None
                    ? StopReason::HostDeadline : reason, thread.registers[15]);
        }
        if (result.reason == ILEMU_A32_JOURNAL_FULL && journal &&
            journal->completed == journal->capacity)
            return stopped(StopReason::None, thread.registers[15]);
        if (result.reason != ILEMU_A32_FAULT)
            throw std::runtime_error("native-a32 runner returned an invalid run result");
        // Publish the ordered journal before resolving or retrying a fault.
        // The interrupted PC is still live. The next run has no offer.
        if (journal && journal->completed && result.signal_number != SIGTRAP)
            return stopped(StopReason::None, thread.registers[15]);
        if (result.signal_number == SIGTRAP)
            return stopped(StopReason::Breakpoint, result.exception_pc);
        // Older ARM64 Linux SWP emulation reports an operand fault as a
        // SIGSEGV at the instruction address. Recover the true operand only
        // when the instruction at that executable address decodes as SWP.
        const bool legacy_swap_fault = result.signal_number == SIGSEGV &&
            result.fault_address == result.exception_pc &&
            result.fault_access == ILEMU_A32_ACCESS_READ;
        // Darwin also encounters packed ARM and Thumb LDM/STM operands on v7.
        // Only assist an exact alignment trap at the decoded first word.
        const bool thumb = (thread.cpsr & 0x20U) != 0;
        bool unaligned_multiple_fault = false;
        if (result.signal_number == SIGBUS && (result.fault_address & 3U) != 0) {
            const auto profile = source.arm_instruction_profile();
            unaligned_multiple_fault = has_armv6t2_extensions(profile) ||
                (!thumb && profile == ArmInstructionProfile::Armv6K);
        }
        if (((!thumb && (result.signal_number == SIGILL || legacy_swap_fault)) ||
                unaligned_multiple_fault) && thread.registers[15] == result.exception_pc) {
            const auto instruction = thumb ? thumb_instruction_at(session, result.exception_pc)
                                           : session.arm_instruction_at(result.exception_pc);
            if (result.signal_number == SIGILL)
                return ArmInstructionTrap { result.exception_pc, instruction,
                    ArmAssist::LegacySwap };
            if (instruction) {
                const auto inst = decode_assist(*instruction, thread.cpsr);
                if (legacy_swap_fault && inst.kind == arm::InstructionKind::Swap) {
                    const auto operand = thread.registers[inst.rn];
                    // Retry only a translated private RW page that our own
                    // dirty-write guard left read-only. An already writable
                    // mirror cannot explain a second trap at this instruction.
                    if (operand >= low_address_limit &&
                        (operand & (inst.access_size - 1U)) == 0 &&
                        arm::condition_passed(inst.condition, thread.cpsr) &&
                        session.permit_write(operand, WriteGuard::PrivateSwap, pending_repair))
                        continue;
                    return ArmInstructionTrap { result.exception_pc, instruction,
                        ArmAssist::LegacySwap };
                }
                if (unaligned_multiple_fault &&
                    inst.kind == arm::InstructionKind::MultipleTransfer &&
                    result.fault_access == (inst.load ? ILEMU_A32_ACCESS_READ
                                                     : ILEMU_A32_ACCESS_WRITE) &&
                    arm_memory::prepare_multiple(thread, inst, 0).address ==
                        result.fault_address)
                    return ArmInstructionTrap { result.exception_pc, instruction,
                        ArmAssist::UnalignedMultiple };
            }
        }
        if (result.signal_number != SIGSEGV && result.signal_number != SIGBUS)
            return stopped(StopReason::UnsupportedInstruction, result.exception_pc);

        const auto access = fault_access(result);
        // A failed load below may add the faulting page to the blocked set.
        const auto low_trap = [&] {
            const auto fetch = access == NativeAccess::Execute &&
                               thread.registers[15] == result.fault_address;
            return LowAddressTrap {
                fetch ? std::optional { page_base(result.fault_address) } : std::nullopt,
                session.blocked_low_pages_mask(),
                access == NativeAccess::Read
                    ? session.low_exclusive_window(memory, thread, result.fault_address)
                    : std::nullopt };
        };
        if (session.requires_assist(result.fault_address)) {
            if (session.prepare_read_shadow(memory, result, thread))
                continue;
            return low_trap();
        }
        const bool write_guard_fault = access == NativeAccess::Write && result.signal_number == SIGSEGV;
        const bool check_exclusive = write_guard_fault &&
            thread.registers[15] == result.exception_pc && session.may_store_exclusive(result.exception_pc, thumb);
        const auto permit_write = [&](auto page) {
            if (!page)
                return false;
            if (check_exclusive)
                session.observe_guarded_exclusive(memory, page, result.fault_address,
                    result.exception_pc, thread_incarnation, thumb);
            return session.permit_write(page, WriteGuard::Writable, pending_repair);
        };
        const auto lookup = session.lookup_page(result.fault_address, access);
        if (write_guard_fault) {
            if (turn.channel && (check_exclusive || mapping_epoch != session.mapping_epoch) &&
                lookup.write_granted())
                continue;
            if (permit_write(lookup.mirror))
                continue;
            // A guarded STREX exits without granting the page. A peer can
            // still promote that same page before the group has parked. The
            // validated journal already covers it, so retry the unretired
            // instruction once with the hardware reservation cleared.
            if (outcome.dirty_count) {
                const auto promoted = outcome.promoted_pages();
                if (std::ranges::find(promoted, page_base(result.fault_address)) != promoted.end())
                    continue;
            }
        }
        const bool permitted = lookup.permits(access);
        if (turn.channel && mapping_epoch != session.mapping_epoch &&
            permitted && result.signal_number == SIGSEGV)
            continue;
        if (!permitted) {
            ++session.mapping_epoch;
            // A guarded exclusive retry needs its data mirror immediately
            // for observe_guarded_exclusive, even before the next RUN.
            const auto loaded = session.load(memory, result.fault_address, access, lookup,
                check_exclusive ? nullptr : pending_repair);
            if (loaded.restored && turn.channel)
                session.runner.flush_restores();
            if (loaded.fault)
                return memory_fault(result.exception_pc, access, *loaded.fault);
            if (session.requires_assist(result.fault_address)) {
                if (session.prepare_read_shadow(memory, result, thread))
                    continue;
                return low_trap();
            }
            // A COW read translation may only now have guest write access.
            if (access == NativeAccess::Write && loaded.mirror)
                permit_write(loaded.mirror);
            continue;
        }
        const auto status = result.signal_number == SIGBUS ? 1U : 0xDU;
        const auto write = access == NativeAccess::Write ? 1U << 11U : 0U;
        return memory_fault(result.exception_pc, access,
            { result.fault_address, status | write });
    }
}

RunResult assist_arm_instruction(CpuThreadState& thread, InstructionSource& source,
    const ArmInstructionTrap& trap)
{
    auto result = stopped(StopReason::UnsupportedInstruction, trap.pc);
    result.instruction = trap.instruction;
    if (!trap.instruction)
        return result;
    const auto inst = decode_assist(*trap.instruction, thread.cpsr);
    const auto expected = trap.assist == ArmAssist::LegacySwap
        ? arm::InstructionKind::Swap : arm::InstructionKind::MultipleTransfer;
    if (inst.kind != expected)
        return result;

    const bool thumb = (thread.cpsr & 0x20U) != 0;
    const auto it = arm::it_state(thread.cpsr);
    auto lease = source.acquire_code_lease(trap.pc, thumb);
    if (const auto fault = source.prepare_instruction_fetch(trap.pc, thumb ? 2U : 4U))
        return memory_fault(trap.pc, NativeAccess::Execute, *fault);
    std::optional<std::uint32_t> current;
    if (thumb) {
        const auto first = source.fetch16(trap.pc);
        if (!first)
            return stopped(StopReason::FetchFault, trap.pc);
        if (*first != static_cast<std::uint16_t>(*trap.instruction))
            return stopped(StopReason::None, trap.pc);
        current = *first;
        if (inst.size == 4U) {
            if (const auto fault = source.prepare_instruction_fetch(trap.pc + 2U, 2U))
                return memory_fault(trap.pc, NativeAccess::Execute, *fault);
            const auto second = source.fetch16(trap.pc + 2U);
            if (!second)
                return stopped(StopReason::FetchFault, trap.pc);
            *current |= std::uint32_t { *second } << 16U;
        }
    } else {
        current = source.fetch32(trap.pc);
    }
    if (!current)
        return stopped(StopReason::FetchFault, trap.pc);
    if (current != trap.instruction)
        return stopped(StopReason::None, trap.pc);
    auto* memory = source.data_memory();
    if (!memory)
        return result;
    std::uint32_t pc_store_offset = 0;
    if (trap.assist == ArmAssist::UnalignedMultiple && !inst.load &&
        (inst.registers & 0x8000U) != 0) {
        pc_store_offset = memory->direct_memory().pc_store_offset;
        if (pc_store_offset != 8 && pc_store_offset != 12)
            return result;
    }
    lease.reset();

    const auto retired = [&] {
        if (thumb && it)
            thread.cpsr = arm::with_it_state(thread.cpsr, arm::advance_it(it));
        return stopped(StopReason::None, thread.registers[15]);
    };
    if (!arm::condition_passed(inst.condition, thread.cpsr)) {
        thread.registers[15] += inst.size;
        return retired();
    }
    const auto completion = trap.assist == ArmAssist::LegacySwap
        ? arm_memory::complete_exchange(thread, memory,
              arm_memory::prepare_exclusive(thread, inst))
        : arm_memory::complete_multiple(thread, *memory,
              arm_memory::prepare_multiple(thread, inst, pc_store_offset),
              arm_memory::MultipleAlignment::CheckedMemory);
    if (completion.reason == StopReason::None) {
        if (trap.assist == ArmAssist::LegacySwap)
            thread.registers[15] += inst.size;
        return retired();
    }
    result.reason = completion.reason;
    result.memory_fault = completion.fault;
    return result;
}

} // namespace
#endif

void NativeA32Executor::validate_runner_path(const std::filesystem::path& path)
{
#if defined(__linux__)
    if (!std::filesystem::is_regular_file(path))
        throw NativeA32Error(
            "native-a32 runner is not a regular executable file: " + path.string());
    if (access(path.c_str(), X_OK) != 0)
        throw std::system_error(errno, std::generic_category(),
            "native-a32 access runner " + path.string());
#else
    static_cast<void>(path);
    throw NativeA32Error("native-a32 runner requires Linux or Android");
#endif
}

ExecutorFactory NativeA32Executor::make_factory(std::filesystem::path runner)
{
    validate_runner_path(runner);
#if defined(__ANDROID__)
    native_a32::RunnerReaper::refresh_child_limit();
#endif
    std::shared_ptr<native_a32::RunnerPool> pool;
#if defined(__linux__)
    try {
        pool = std::make_shared<native_a32::RunnerPool>(runner);
    } catch (const std::system_error&) {
        // Warmup is optional. Keep ordinary runner startup available if a
        // background thread cannot be created.
    }
#endif
    return { [runner = std::move(runner), pool = std::move(pool)](std::size_t) {
        return std::unique_ptr<Executor>(new NativeA32Executor(runner, pool));
    }, {}, nullptr,
#if defined(__ANDROID__)
        native_a32::ExchangeScope::enter
#else
        nullptr
#endif
    };
}

#if defined(__linux__)
template<class Timing>
RunResult NativeA32Executor::run_turn(CpuThreadState& thread, InstructionSource& source,
    const RunRequest& request, Timing timing)
{
    if (request.mode != ExecutionMode::Run || request.block_end_pc ||
        request.stop_at_control_flow)
        throw NativeA32Error(
            "native-a32 does not support single-step or control-flow stops");
    constexpr bool timed = !std::is_same_v<Timing, std::nullptr_t>;
    auto* const dispatch = NativeDispatchScope::current();
    auto assist_deadline = Clock::time_point::max();
    const auto checkpoint = [&](bool allow_setup_overrun = false, Clock::time_point* checked_at = nullptr,
                                Clock::time_point sampled_at = {}) {
        const auto requested = stop_.consume();
        if (requested != StopReason::None)
            return requested;
        if (GuestCooperationScope::requested())
            return StopReason::HostDeadline;
        const auto deadline = std::min(request.deadline, assist_deadline);
        if (!checked_at && deadline == Clock::time_point::max())
            return StopReason::None;
        const auto now = sampled_at == Clock::time_point {} ? Clock::now() : sampled_at;
        if (checked_at)
            *checked_at = now;
        // Give the first instruction a small, finite repair allowance. A
        // refresh uses the original deadline between every pair of chunks.
        return now >= deadline && (!allow_setup_overrun || now - deadline >= native_quantum)
            ? StopReason::HostDeadline : StopReason::None;
    };
    if (const auto reason = checkpoint(false, nullptr, request.sampled_at); reason != StopReason::None)
        return stopped(reason, thread.registers[15]);
    if (request.tick_budget == 0)
        return stopped(StopReason::TickBudget, thread.registers[15]);

    auto* native = source.native_memory();
    if (!native)
        throw NativeA32Error("native-a32 requires a compatible guest address space");
    auto* svc_batch = request.svc_batch;
    auto* calls = request.register_calls;
    const auto defer_for_runner = [&](bool waking) {
        // Never wait for another VM under a lease. Ask the control owner
        // for a victim only if the pool cannot supply a replacement.
        if (!dispatch)
            throw NativeA32Error("native-a32 runner capacity exhausted");
        dispatch->needs_runner |= !runner_pool_ || !runner_pool_->request_replacement(waking);
        return stopped(StopReason::HostDeadline, thread.registers[15]);
    };
    const auto native_attempt = [&](bool allow_setup_overrun, NativeMemoryLease* memory) -> GuestExit {
        auto& session = memory->session();
        // If an earlier sibling skipped publish_writes while this lane held a
        // lease, publish before leaving the last active lane even on early exit.
        const auto publish_if_last_unlocked = [&] {
            auto* active = session ? session->a32_session() : nullptr;
            if (!active || memory->has_running_peer())
                return;
            std::lock_guard meta(active->session_mutex_);
            if (active->retired || !active->has_dirty_pages())
                return;
            std::unique_lock stopped(active->vm_quiesce_mutex_);
            measure(timing, &NativeTurnTiming::publish, [&] { active->publish_writes(*memory); });
        };
        if (const auto reason = checkpoint(allow_setup_overrun); reason != StopReason::None) {
            publish_if_last_unlocked();
            return stopped(reason, thread.registers[15]);
        }
        try {
            if (!session) {
                const native_a32::RunnerStartupControl startup {
                    Clock::now() + native_a32::initial_runner_timeout,
                    [this] {
                        // A cold launch can span several display slices. Keep
                        // it bounded by the startup deadline and explicit stops.
                        if (const auto reason = stop_.consume(); reason != StopReason::None)
                            throw native_a32::InitialRunnerInterrupted { reason };
                    },
                };
                try {
                    auto candidate = measure(timing, &NativeTurnTiming::startup, [&] {
                        return native_a32::open_initial_runner(runner_, memory->image_probe_address(),
                            memory->allows_initial_image_retry(), startup, runner_pool_.get(), memory).session;
                    });
                    if (!candidate)
                        return defer_for_runner(false);
                    memory->attach_session(std::move(candidate));
                } catch (const native_a32::InitialRunnerInterrupted& stopped_startup) {
                    return stopped(stopped_startup.reason, thread.registers[15]);
                }
                if (!session)
                    return stopped(StopReason::HostDeadline, thread.registers[15]);
                if (const auto reason = checkpoint(allow_setup_overrun); reason != StopReason::None)
                    return stopped(reason, thread.registers[15]);
            }
            auto* active = session->a32_session();
            // Most resumptions use the identical spelling. Only parse path
            // components for other spellings (e.g. repeated separators).
            if (!active || (active->path.native() != runner_.native() &&
                               active->path != runner_))
                throw std::runtime_error("native-a32 runner changed for an active address space");

            CarrierTurn turn(*active, *memory, dispatch);
            const auto publish = [&](bool final = true) {
                const bool dirty = active->has_dirty_pages();
                if ((!dirty && (!timed || !final)) || active->retired || memory->has_running_peer())
                    return;
                if (dirty) {
                    std::unique_lock stopped(active->vm_quiesce_mutex_);
                    measure(timing, &NativeTurnTiming::publish, [&] { active->publish_writes(*memory); });
                }
                if constexpr (timed)
                    timing->mirrors = active->mirror_count();
            };
            std::optional<RunnerSession::TurnBuffers> buffers;
            if (!turn.channel) {
                buffers.emplace(*active);
                active->runner.set_thread_slot(dispatch ? dispatch->slot : 0,
                    dispatch && dispatch->background,
                    dispatch && dispatch->entry.view ? &*dispatch->entry.view : nullptr);
            }
            active->probe_image(memory->image_probe_address());
            publish(false);
            if (const auto window = active->take_guarded_exclusive_window(
                    *memory, thread, request.guest_thread_incarnation)) {
                // The stopped helper has no writes pending here. The native
                // lease and standalone software-assist lease hold the same
                // address-space gate, so the code validation and checked
                // execution share one stable mapping view.
                svc_batch = nullptr;
                calls = nullptr;
                clear_exclusive_state();
                auto result = begin_assist().run_page(thread, source,
                    *window, std::min(request.deadline, Clock::now() + native_quantum), stop_);
                clear_exclusive_state();
                result.ticks_consumed = 0;
                if constexpr (timed)
                    timing->assist_insns += result.low_address_assisted_instructions;
                result.low_address_assisted_instructions = 0;
                // An optional interpreter may decline an instruction before
                // executing it. Native resumes at that actual current PC.
                if (result.reason != StopReason::None &&
                    result.reason != StopReason::UnsupportedInstruction)
                    return result;
            }
            GuestExit result;
            try {
                result = run_guest(thread, *memory, *active, turn,
                    *this, source,
                    request.guest_thread_incarnation, allow_setup_overrun,
                    std::min(request.deadline, assist_deadline),
                    std::exchange(svc_batch, nullptr), std::exchange(calls, nullptr), checkpoint, timing);
            } catch (const RunnerSession::RetryAfterPeers&) {
                return stopped(StopReason::HostDeadline, thread.registers[15]);
            } catch (const native_a32::RunnerResponseError&) {
                // A matched error reply leaves the transport synchronized.
                // Publish writes from earlier native slices under this lease.
                publish();
                throw;
            }
            publish();
            return result;
        } catch (...) {
            // A failed exchange may still be executing. Confirm death under
            // the lease before another owner can touch canonical memory.
            if (auto* active = session ? session->a32_session() : nullptr) {
                active->runner.interrupt_all();
                std::unique_lock stopped(active->vm_quiesce_mutex_);
                active->retired = true;
                active->runner.retire();
            }
            // Returning lanes still hold references to their channel storage.
            if (!memory->has_running_peer())
                memory->reset_session();
            throw;
        }
    };
    std::uint64_t assisted = 0;
    const auto finish = [&](RunResult result) {
        if constexpr (timed)
            timing->assist_insns += assisted;
        result.low_address_assisted_instructions = assisted;
        result.reason = result.reason | stop_.consume();
        return result;
    };
    try {
        bool first_attempt = true;
        for (;;) {
            const bool first = std::exchange(first_attempt, false);
            // Only workers can spend an extra repair quantum. A warm
            // singleton returns to dispatch if setup used its entire turn.
            const bool allow_setup_overrun = first && !(dispatch && dispatch->direct_owner);
            // Entry checked the first deadline. Check again after an
            // off-gate wake or software assist before entering the runner.
            if (!first) {
                if (const auto reason = checkpoint(); reason != StopReason::None)
                    return finish(stopped(reason, thread.registers[15]));
            }
            std::optional<GuestExit> exit;
            std::unique_ptr<NativeWakePlan> wake;
            auto attempt = [&](NativeMemoryLease& memory) {
                if (!memory.session() && memory.hibernated()) {
                    wake = memory.begin_wake();
                    if (!wake)
                        exit.emplace(stopped(StopReason::HostDeadline, thread.registers[15]));
                    return;
                }
                exit.emplace(native_attempt(allow_setup_overrun, &memory));
            };
            native->with_native_memory(&attempt, [](void* context, NativeMemoryLease& memory) {
                (*static_cast<decltype(attempt)*>(context))(memory);
            });
            if (wake) {
                const native_a32::RunnerStartupControl startup {
                    Clock::now() + native_a32::initial_runner_timeout,
                    [this] {
                        if (const auto reason = stop_.consume(); reason != StopReason::None)
                            throw native_a32::InitialRunnerInterrupted { reason };
                    }
                };
                try {
                    std::unique_ptr<NativeMemorySession> candidate =
                        measure(timing, &NativeTurnTiming::startup, [&] {
                            return open_wake_runner(runner_, *wake, startup, runner_pool_.get());
                        });
                    if (wake->attach(candidate))
                        continue;
                } catch (const native_a32::RunnerReaper::CapacityReached&) {
                    return finish(defer_for_runner(true));
                } catch (const native_a32::InitialRunnerInterrupted& interrupted) {
                    return finish(stopped(interrupted.reason, thread.registers[15]));
                }
                // A stale candidate is destroyed here, outside the VM gate.
                return finish(stopped(StopReason::HostDeadline, thread.registers[15]));
            }
            if (!exit)
                throw std::runtime_error("native-a32 requires a compatible guest address space");
            const auto& outcome = *exit;
            if (const auto* result = std::get_if<RunResult>(&outcome))
                return finish(*result);

            // The canonical state and writes are complete and no native
            // memory lease is held while the regular instruction source runs.
            Clock::time_point before_assist;
            if (const auto reason = checkpoint(allow_setup_overrun, &before_assist); reason != StopReason::None)
                return finish(stopped(reason, thread.registers[15]));
            if (assist_deadline == Clock::time_point::max())
                assist_deadline = before_assist + native_quantum;
            const auto software_lease = native->acquire_native_software_assist();
            Clock::time_point before_step;
            if (const auto reason = checkpoint(allow_setup_overrun, &before_step); reason != StopReason::None)
                return finish(stopped(reason, thread.registers[15]));
            if (const auto* trap = std::get_if<ArmInstructionTrap>(&outcome)) {
                auto boundary = assist_arm_instruction(thread, source, *trap);
                if constexpr (timed)
                    timing->assist_insns += boundary.reason == StopReason::None;
                if (boundary.reason != StopReason::None)
                    return finish(boundary);
                continue;
            }
            auto step_deadline = std::min(request.deadline, assist_deadline);
            const bool single_step_overrun =
                allow_setup_overrun && before_step >= step_deadline;
            if (single_step_overrun)
                step_deadline = before_step + native_quantum;
            const auto& trap = std::get<LowAddressTrap>(outcome);
            if (software_lease && trap.exclusive_load) {
                // Returning to hardware after a single assisted LDREX would
                // discard its monitor before every low-address STREX.
                clear_exclusive_state();
                auto result = begin_assist().run_page(
                    thread, source, *trap.exclusive_load, step_deadline, stop_);
                clear_exclusive_state();
                assisted += result.low_address_assisted_instructions;
                result.ticks_consumed = 0;
                if (result.reason == StopReason::None ||
                    (result.reason == StopReason::UnsupportedInstruction &&
                        result.low_address_assisted_instructions != 0))
                    continue;
                return finish(result);
            }
            if (software_lease && trap.fetch_page && !single_step_overrun) {
                auto region = trap.blocked_region(*trap.fetch_page);
                for (;;) {
                    auto result = begin_assist().run_page(
                        thread, source, region, step_deadline, stop_);
                    assisted += result.low_address_assisted_instructions;
                    result.ticks_consumed = 0;
                    if (result.reason != StopReason::None)
                        return finish(result);
                    const auto next_page = page_base(thread.registers[15]);
                    if (next_page < region.begin || next_page >= region.end) {
                        if (!(trap.blocked_low_pages_mask & native_a32::low_page_bit(next_page)))
                            break;
                        region = trap.blocked_region(next_page);
                    }
                    if (const auto reason = checkpoint(allow_setup_overrun);
                        reason != StopReason::None)
                        return finish(stopped(reason, thread.registers[15]));
                }
                continue;
            }
            // A low data operand alone only authorizes the faulted instruction.
            auto step = begin_assist().run(thread, source,
                { .tick_budget = request.tick_budget,
                    .mode = ExecutionMode::SingleStep,
                    .deadline = step_deadline,
                    .block_end_pc = std::nullopt });
            if (step.ticks_consumed != 0)
                ++assisted;
            step.ticks_consumed = 0;
            step.reason = static_cast<StopReason>(
                static_cast<std::uint32_t>(step.reason) &
                ~static_cast<std::uint32_t>(StopReason::SingleStep));
            if (step.reason != StopReason::None)
                return finish(step);
        }
    } catch (const std::exception& error) {
        throw NativeA32Error(error.what());
    }
}
#endif

RunResult NativeA32Executor::run(CpuThreadState& thread, InstructionSource& source,
    const RunRequest& request)
{
#if defined(__linux__)
    if (auto* dispatch = NativeDispatchScope::current(); dispatch && dispatch->timing)
        return run_turn(thread, source, request, dispatch->timing);
    return run_turn(thread, source, request, nullptr);
#else
    static_cast<void>(thread);
    static_cast<void>(source);
    static_cast<void>(request);
    throw NativeA32Error("native-a32 runner requires Linux or Android");
#endif
}

}
