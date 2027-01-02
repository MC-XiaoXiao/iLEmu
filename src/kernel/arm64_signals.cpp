// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, you can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_signals.hpp"

#include "arm64_signal_context.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/security/sandbox.hpp"
#include "kernel/arm64_process_request.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"
#include "kernel/kevent_notifications.hpp"

#include <algorithm>
#include <bit>
#include <span>
#include <utility>

namespace ilemu {
namespace {

    namespace error = darwin::error;
    namespace signal = darwin::signal;

    // XNU 2422 bsd/sys/signal.h and bsd/kern/kern_sig.c.
    constexpr std::uint32_t on_stack = 0x0001U;
    constexpr std::uint32_t reset_action = 0x0004U;
    constexpr std::uint32_t no_defer = 0x0010U;
    constexpr std::uint32_t with_info = 0x0040U;
    constexpr std::uint32_t user_action_flags = 0x007fU;
    constexpr std::uint32_t queried_action_flags =
        on_stack | signal::restart_action_flag | no_defer | with_info;

    std::uint64_t read_word(std::span<const std::byte, 8> bytes)
    {
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < bytes.size(); ++index)
            value |= std::to_integer<std::uint64_t>(bytes[index])
                     << (index * 8U);
        return value;
    }

    void write_word(std::uint64_t value, std::span<std::byte, 8> bytes)
    {
        for (auto& byte : bytes) {
            byte = static_cast<std::byte>(value & 0xffU);
            value >>= 8U;
        }
    }

    bool ignored_by_default(std::uint32_t signum)
    {
        return signum == signal::urgent || signum == signal::child ||
               signum == signal::io || signum == signal::window_change ||
               signum == signal::information || signum == signal::resume;
    }

    bool stops_by_default(std::uint32_t signum)
    {
        return signum == signal::stop || signum == signal::terminal_stop ||
               signum == signal::terminal_input ||
               signum == signal::terminal_output;
    }

    bool can_signal(const ProcessContext& caller, std::uint32_t pid,
        const KernelSharedState::ProcessRecord& target, std::uint32_t signum)
    {
        const auto matches = [&](std::uint32_t uid) {
            return uid == target.uid || uid == target.effective_uid;
        };
        return caller.pid == pid || caller.effective_uid == 0 ||
               (signum == signal::resume &&
                   caller.membership->session == target.membership->session) ||
               matches(caller.uid) || matches(caller.effective_uid);
    }

} // namespace

Arm64SignalState::Arm64SignalState(DarwinVersion version)
    : masks_ { version }
{
    masks_.initialize(0, 0);
}

std::uint32_t Arm64SignalState::sigaction(AddressSpace64& memory,
    std::uint64_t raw_signum, std::uint64_t input, std::uint64_t output)
{
    const auto signum = static_cast<std::uint32_t>(raw_signum);
    if (signum == 0 || signum >= actions_.size() || signum == signal::kill ||
        signum == signal::stop)
        return error::invalid_argument;
    auto& action = actions_[signum];
    if (output != 0) {
        // user64_sigaction omits the trampoline. XNU copies it out before
        // reading __user64_sigaction, including when the pointers alias.
        auto flags = action.flags & queried_action_flags;
        if (signum == signal::child) {
            flags |= action.flags &
                     (signal::no_child_stop_flag | signal::no_child_wait_flag);
            if (action.handler == signal::ignore_action)
                flags |= signal::no_child_wait_flag;
        }
        std::array<std::byte, 16> raw;
        const auto bytes = std::span { raw };
        write_word(action.handler, bytes.first<8>());
        write_word((static_cast<std::uint64_t>(flags) << 32U) | action.mask,
            bytes.last<8>());
        if (!memory.copy_to_user(output, bytes))
            return error::bad_address;
    }
    if (input != 0) {
        std::array<std::byte, 24> raw;
        const auto bytes = std::span { raw };
        if (!memory.copy_out(input, bytes))
            return error::bad_address;
        const auto mask_and_flags = read_word(bytes.last<8>());
        action = {
            .handler = read_word(bytes.first<8>()),
            .trampoline = read_word(bytes.subspan<8, 8>()),
            .mask = static_cast<std::uint32_t>(mask_and_flags) &
                    ~DarwinSignalState::unmaskable,
            .flags = static_cast<std::uint32_t>(mask_and_flags >> 32U) &
                     user_action_flags,
        };
        discard_ignored(signum);
    }
    return 0;
}

std::uint32_t Arm64SignalState::sigmask(AddressSpace64& memory,
    std::size_t thread, bool thread_only, std::uint64_t how,
    std::uint64_t input, std::uint64_t output)
{
    const auto previous = masks_.mask(thread);
    if (input != 0) {
        const auto mask = memory.read32(input);
        if (!mask)
            return error::bad_address;
        const auto scope = thread_only ? DarwinSignalState::Scope::Thread
                                       : DarwinSignalState::Scope::Process;
        if (!masks_.update(
                thread, static_cast<std::uint32_t>(how), *mask, scope))
            return error::invalid_argument;
    }
    // kern_sig.c ignores copyout failure for both mask syscalls.
    if (output != 0)
        static_cast<void>(memory.write32(output, previous));
    return 0;
}

void Arm64SignalState::initialize_thread(std::size_t thread, std::size_t parent)
{
    masks_.initialize(thread, masks_.inherited_mask(parent));
}

void Arm64SignalState::disable_thread_signals(std::size_t thread)
{
    masks_.disable_thread_signals(thread);
}

bool Arm64SignalState::thread_signals_enabled(std::size_t thread) const
{
    return masks_.thread_signals_enabled(thread);
}

void Arm64SignalState::reset_workqueue_thread(std::size_t thread)
{
    static_cast<void>(masks_.update(thread, 3,
        DarwinSignalState::workqueue_mask, DarwinSignalState::Scope::Thread));
}

bool Arm64SignalState::suppress_child_exit_signal() const
{
    const auto& action = actions_[signal::child];
    return action.handler == signal::ignore_action ||
           (action.flags & signal::no_child_wait_flag) != 0;
}

void Arm64SignalState::retire_thread(std::size_t thread)
{
    masks_.retire(thread);
}

std::uint32_t Arm64SignalState::pending(std::size_t thread) const
{
    return masks_.pending(thread);
}

std::optional<std::size_t> Arm64SignalState::post(
    std::uint32_t signum, std::optional<std::size_t> target)
{
    if (signum == 0 || signum >= actions_.size())
        return std::nullopt;
    const auto handler = actions_[signum].handler;
    const auto ignored =
        handler == signal::ignore_action ||
        (handler == signal::default_action && ignored_by_default(signum));
    if (ignored && signum != signal::resume)
        return std::nullopt;
    const auto bit = 1U << (signum - 1U);
    if (!target) {
        target = masks_.select(bit, [&](std::size_t slot) {
            return masks_.thread_signals_enabled(slot);
        });
    }
    if (target) {
        masks_.queue(*target, bit);
        if (ignored)
            masks_.consume(*target, bit);
    }
    return ignored ? std::nullopt : target;
}

std::optional<std::uint32_t> Arm64SignalState::caught_signal(
    std::size_t thread) const
{
    auto ready = masks_.ready(thread);
    while (ready) {
        const auto signum = static_cast<std::uint32_t>(std::countr_zero(ready)) + 1U;
        ready &= ready - 1U;
        const auto handler = actions_[signum].handler;
        if (handler != signal::default_action && handler != signal::ignore_action)
            return signum;
    }
    return std::nullopt;
}

std::optional<Arm64SignalState::CaughtSignal> Arm64SignalState::take_caught_signal(
    std::size_t thread)
{
    const auto signum = caught_signal(thread);
    if (!signum)
        return std::nullopt;
    auto& action = actions_[*signum];
    const auto return_mask = masks_.inherited_mask(thread);
    const auto bit = 1U << (*signum - 1U);
    const auto mask = masks_.mask(thread) | action.mask |
                      ((action.flags & no_defer) == 0 ? bit : 0U);
    const CaughtSignal caught { *signum, return_mask, action.handler,
        action.trampoline, (action.flags & with_info) != 0 };
    masks_.consume(thread, bit);
    restore_mask(thread, mask);
    if ((action.flags & reset_action) != 0)
        action = { };
    return caught;
}

void Arm64SignalState::suspend(std::size_t thread, std::uint32_t mask)
{
    masks_.suspend(thread, mask);
}

void Arm64SignalState::restore_mask(std::size_t thread, std::uint32_t mask)
{
    masks_.resume(thread);
    static_cast<void>(masks_.update(thread, 3U, mask, DarwinSignalState::Scope::Thread));
}

std::optional<std::uint32_t> Arm64SignalState::take_default_action()
{
    std::optional<std::uint32_t> selected;
    masks_.for_each_ready([&](std::size_t thread) {
        if (selected)
            return;
        auto ready = masks_.ready(thread);
        while (ready) {
            const auto index =
                static_cast<std::uint32_t>(std::countr_zero(ready));
            ready &= ready - 1U;
            const auto signum = index + 1U;
            if (actions_[signum].handler != signal::default_action)
                continue;
            masks_.consume(thread, 1U << index);
            if (!ignored_by_default(signum)) {
                selected = signum;
                return;
            }
        }
    });
    return selected;
}

void Arm64SignalState::discard_ignored(std::uint32_t signum) noexcept
{
    const auto handler = actions_[signum].handler;
    if (handler == signal::ignore_action ||
        (handler == signal::default_action && ignored_by_default(signum)))
        masks_.discard(1U << (signum - 1U));
}

void Arm64SignalState::inherit_for_image(const Arm64SignalState& parent,
    std::size_t thread, bool replace, const Arm64SpawnAttributes& attributes)
{
    const auto inherited_mask = replace ? parent.masks_.mask(thread)
                                        : parent.masks_.inherited_mask(thread);
    if (replace && this == &parent) {
        masks_.exec(thread);
        if (attributes.signal_mask)
            static_cast<void>(masks_.update(thread, 3U, *attributes.signal_mask,
                DarwinSignalState::Scope::Thread));
    } else {
        masks_.reset(0, attributes.signal_mask.value_or(inherited_mask));
    }
    if (this != &parent)
        actions_ = parent.actions_;

    for (std::uint32_t signum = 1; signum < actions_.size(); ++signum) {
        auto& action = actions_[signum];
        if (attributes.signal_defaults & (1U << (signum - 1U))) {
            action = { .flags = 0 };
        } else {
            // execsigs preserves ignored dispositions and resets caught ones.
            if (action.handler != signal::ignore_action)
                action.handler = signal::default_action;
            action.flags &= ~on_stack;
        }
        discard_ignored(signum);
    }
}

void Arm64DarwinKernel::inherit_signals_for_image(
    const Arm64DarwinKernel& caller, bool replace,
    const Arm64SpawnAttributes& attributes)
{
    signals_.inherit_for_image(
        caller.signals_, caller.current_thread_slot_, replace, attributes);
}

void Arm64SignalState::inherit_for_fork(
    const Arm64SignalState& parent, std::size_t thread)
{
    masks_.reset(0, parent.masks_.inherited_mask(thread));
    actions_ = parent.actions_;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::signal_processes(
    const Arguments& args, bool terminate_with_payload)
{
    const auto pid =
        std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[0]));
    // XNU attaches exit-reason metadata to a normal SIGKILL. The target
    // must be a single, live process other than the caller.
    if (terminate_with_payload) {
        constexpr std::uint32_t aggregated_reason_namespace = 14;
        const auto reason = static_cast<std::uint32_t>(args[1]);
        if (pid <= 0 || static_cast<std::uint32_t>(pid) == process_->pid ||
            reason == 0 || reason > aggregated_reason_namespace)
            return ReturnValue::failure(error::invalid_argument);
    }
    const auto signum = terminate_with_payload
                            ? signal::kill
                            : static_cast<std::uint32_t>(args[1]);
    if (signum >= signal::count)
        return ReturnValue::failure(error::invalid_argument);
    Arm64ProcessSignal request { signum, { }, std::nullopt };
    const auto posix = static_cast<std::uint32_t>(args[2]) != 0;

    const std::lock_guard lock { shared_state_->mach_mutex };
    const auto& processes = shared_state_->processes;
    const auto sandbox_permits_target = [&](std::uint32_t target) {
        return bsd::sandbox::enforce_locked(*shared_state_, process_->pid,
            { .operation = "signal", .signal_self = target == process_->pid }) == 0;
    };
    if (pid > 0) {
        const auto target_pid = static_cast<std::uint32_t>(pid);
        const auto target = processes.find(target_pid);
        if (target == processes.end() ||
            (terminate_with_payload && target->second.exited))
            return ReturnValue::failure(error::no_such_process);
        if (target->second.exited)
            return { };
        if (!can_signal(*process_, target_pid, target->second, signum) ||
            !sandbox_permits_target(target_pid))
            return ReturnValue::failure(error::operation_not_permitted);
        if (signum != 0)
            request.targets.push_back(target_pid);
    } else {
        const auto broadcast = pid == -1;
        const auto group =
            pid == 0 ? process_->membership->group()
                     : static_cast<std::uint32_t>(-std::int64_t { pid });
        bool group_exists = pid == 0 || broadcast;
        bool permitted = false;
        for (const auto& [target_pid, process] : processes) {
            if (!broadcast && process.membership->group() != group)
                continue;
            group_exists = true;
            if (target_pid <= 1 || (!broadcast && process.exited) ||
                (broadcast && !posix && target_pid == process_->pid) ||
                !can_signal(*process_, target_pid, process, signum) ||
                !sandbox_permits_target(target_pid))
                continue;
            permitted = true;
            if (signum != 0 && !process.exited)
                request.targets.push_back(target_pid);
        }
        if (!permitted)
            return ReturnValue::failure(posix && group_exists
                                            ? error::operation_not_permitted
                                            : error::no_such_process);
    }
    if (!request.targets.empty())
        pending_process_signal_ = std::move(request);
    return { };
}

bool Arm64DarwinKernel::accepts_thread_signal(std::uint32_t slot) const
{
    return !exited() && signals_.thread_signals_enabled(slot);
}

void Arm64DarwinKernel::set_thread_signal_query(
    std::function<bool(XnuThreadId)> query)
{
    thread_signal_query_ = std::move(query);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::signal_thread(
    const Arguments& args)
{
    const auto name = static_cast<std::uint32_t>(args[0]);
    const auto signum = static_cast<std::uint32_t>(args[1]);
    std::optional<std::pair<std::uint32_t, std::uint32_t>> thread;
    {
        const std::scoped_lock lock { shared_state_->mach_mutex };
        const auto object = mach_support::resolve_name_with_right(
            *shared_state_, pid(), name, xnu::ipc::Right::Send);
        if (object)
            thread = mach_support::find_thread_owner(*shared_state_, *object);
    }
    if (!thread)
        return ReturnValue::failure(error::no_such_process);
    if (signum >= signal::count)
        return ReturnValue::failure(error::invalid_argument);
    const auto [target, slot] = *thread;
    if (const auto error = bsd::sandbox::enforce(*shared_state_, pid(),
            { .operation = "signal", .signal_self = target == pid() }))
        return ReturnValue::failure(error);
    const auto available = target == pid() ? accepts_thread_signal(slot)
        : thread_signal_query_ && thread_signal_query_({ target, slot });
    if (!available)
        return ReturnValue::failure(error::no_such_process);
    if (signum != 0)
        pending_process_signal_ = Arm64ProcessSignal { signum, { target }, slot };
    return { };
}

std::optional<Arm64ProcessSignal> Arm64DarwinKernel::take_process_signal()
{
    return std::exchange(pending_process_signal_, std::nullopt);
}

void Arm64DarwinKernel::post_process_signal(
    std::uint32_t signum, std::uint32_t sender,
    std::optional<std::uint32_t> target_thread)
{
    if (exited() || (target_thread && !signals_.thread_signals_enabled(*target_thread)))
        return;
    bool stopped = false;
    std::uint32_t uid = 0;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (const auto& notes = shared_state_->kevent_notifications;
            notes && !target_thread)
            notes->post_signal(process_->pid, signum);
        stopped = target_thread && signum != signal::kill &&
                  signum != signal::resume &&
                  shared_state_->processes.at(pid()).signal_stopped;
        if (const auto origin = shared_state_->processes.find(sender);
            origin != shared_state_->processes.end())
            uid = origin->second.uid;
        shared_state_->note_io_event_transition();
    }
    if (signum == signal::resume)
        transition_signal_stop(false, signum, sender);
    if (const auto slot = signals_.post(signum, target_thread)) {
        signal_sources_.insert_or_assign(
            { static_cast<std::uint32_t>(*slot), signum }, SignalSource { sender, uid });
    }
    if (!stopped)
        apply_default_signal_actions();
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::suspend_for_signal(
    const Arguments& args)
{
    signals_.suspend(current_thread_slot_, static_cast<std::uint32_t>(args[0]));
    apply_default_signal_actions();
    if (!exited()) {
        invalidate_wait_sources();
        signal_suspends_.insert(current_thread_slot_);
        thread_blocked_ = true;
    }
    return ReturnValue::failure(error::interrupted);
}

void Arm64DarwinKernel::collect_ready_signal_suspends(
    std::vector<Arm64ThreadWake>& ready)
{
    for (auto wait = signal_suspends_.begin(); wait != signal_suspends_.end();) {
        if (!signals_.caught_signal(*wait)) {
            ++wait;
            continue;
        }
        ready.push_back({ *wait, error::interrupted, true });
        invalidate_wait_sources();
        wait = signal_suspends_.erase(wait);
    }
}

void Arm64DarwinKernel::retire_thread_signals(std::uint32_t slot)
{
    signals_.retire_thread(slot);
    sandbox_audit_senders_.erase(slot);
    invalidate_wait_sources();
    signal_suspends_.erase(slot);
    std::erase_if(signal_sources_,
        [slot](const auto& pending) { return pending.first.first == slot; });
}

void Arm64DarwinKernel::prepare_signal_delivery(Cpu64& cpu)
{
    using namespace darwin::arm64_signal_context;
    if (!signals_.pending(current_thread_slot_))
        return;
    const auto caught = signals_.take_caught_signal(current_thread_slot_);
    if (!caught)
        return;
    const TaskVmEvents::Scope user_access { &memory_.task_vm_events() };
    auto& state = cpu.state();
    if (state.sp < sizeof(Frame) + red_zone) {
        terminate_process(0, 4); // SIGILL on invalid sendsig stack
        return;
    }
    const auto frame_address =
        (state.sp - sizeof(Frame) - red_zone) & ~std::uint64_t { 15U };
    const auto user_address = frame_address + offsetof(Frame, user);
    const auto source = signal_sources_.extract({ current_thread_slot_, caught->number });

    Frame frame { };
    frame.information.signal = caught->number;
    frame.information.status = caught->number;
    frame.information.address = state.pc;
    if (source) {
        frame.information.pid = source.mapped().pid;
        frame.information.uid = source.mapped().uid;
    }
    frame.user.signal_mask = caught->return_mask;
    frame.user.stack_address = frame_address;
    frame.user.machine_size = sizeof(MachineContext);
    frame.user.machine_address = frame_address + offsetof(Frame, machine);
    frame.machine.general = { state.x, state.sp, state.pc, state.pstate, 0U };
    frame.machine.neon = { state.v, state.fpsr, state.fpcr };
    if (!memory_.copy_to_user(frame_address, std::as_bytes(std::span { &frame, 1 }))) {
        terminate_process(0, 4);
        return;
    }
    state.x[0] = caught->handler;
    state.x[1] = caught->with_information ? with_information : traditional;
    state.x[2] = caught->number;
    state.x[3] = frame_address;
    state.x[4] = user_address;
    state.sp = frame_address;
    state.pc = caught->trampoline;
    state.pstate = 0;
    cpu.clear_exclusive_state();
}

std::uint32_t Arm64DarwinKernel::restore_signal_context(
    Cpu64& cpu, std::uint64_t user_address)
{
    using namespace darwin::arm64_signal_context;
    UserContext user { };
    if (!memory_.copy_out(user_address, std::as_writable_bytes(std::span { &user, 1 })))
        return error::bad_address;
    if (user.machine_size != sizeof(MachineContext))
        return error::invalid_argument;
    MachineContext machine { };
    if (!memory_.copy_out(user.machine_address,
            std::as_writable_bytes(std::span { &machine, 1 })))
        return error::bad_address;
    auto& state = cpu.state();
    state.x = machine.general.registers;
    state.sp = machine.general.sp;
    state.pc = machine.general.pc;
    state.pstate = machine.general.cpsr & nzcv;
    state.v = machine.neon.registers;
    state.fpsr = machine.neon.fpsr;
    state.fpcr = machine.neon.fpcr;
    signals_.restore_mask(current_thread_slot_, user.signal_mask);
    cpu.clear_exclusive_state();
    apply_default_signal_actions();
    return 0;
}

void Arm64DarwinKernel::apply_default_signal_actions()
{
    while (const auto signum = signals_.take_default_action()) {
        if (process_->parent_pid == 0)
            continue;
        if (stops_by_default(*signum)) {
            transition_signal_stop(true, *signum, process_->pid);
        } else {
            terminate_process(0, *signum);
            return;
        }
    }
}

void Arm64DarwinKernel::transition_signal_stop(
    bool stopped, std::uint32_t signum, std::uint32_t sender)
{
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        auto& processes = shared_state_->processes;
        auto& record = processes.at(process_->pid);
        if (record.signal_stopped == stopped)
            return;
        if (stopped && signum != signal::stop) {
            // Terminal stops are ignored for an orphaned group.
            const auto& membership = *record.membership;
            const auto connected =
                std::ranges::any_of(processes, [&](const auto& entry) {
                    const auto& child = entry.second;
                    if (child.exited ||
                        child.membership->group() != membership.group())
                        return false;
                    const auto parent = processes.find(child.parent_pid);
                    return parent != processes.end() &&
                           !parent->second.exited &&
                           parent->second.membership->session ==
                               membership.session &&
                           parent->second.membership->group() !=
                               membership.group();
                });
            if (!connected)
                return;
        }
        record.signal_stopped = stopped;
        if (stopped) {
            record.child_wait_status.stopped(signum);
            if (const auto parent = processes.find(record.parent_pid);
                parent != processes.end())
                ++parent->second.child_wait_generation;
        } else {
            record.child_wait_status.continued(sender);
        }
        shared_state_->note_io_event_transition();
    }
    if (shared_state_->task_runnable_handler)
        shared_state_->task_runnable_handler(process_->pid, !stopped);
}

} // namespace ilemu
