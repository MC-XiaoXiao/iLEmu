// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/security/extensions.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "iokit/graphics/device_client.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/kevent_notifications.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/support.hpp"
#include "mach/task/spawn_watchports.hpp"
#include "mach/transport/port_copyin.hpp"
#include "mach/xnu_scheduler.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ilemu {

namespace {
    namespace error = darwin::error;
    using FileAction = Arm64SpawnFileAction::Kind;

    ProcessResourceUsage task_resource_usage(const AddressSpace64& memory,
        const XnuTaskStatistics& statistics, std::uint32_t voluntary_switches)
    {
        const auto resident = std::min<std::uint64_t>(
            memory.peak_resident_page_count() * AddressSpace64::page_size,
            std::numeric_limits<std::int32_t>::max());
        auto usage = ProcessResourceUsage::from_task(
            statistics, static_cast<std::uint32_t>(resident));
        usage.set_context_switches(voluntary_switches, statistics.context_switches);
        usage.set_vm_events(memory.task_vm_events().snapshot());
        return usage;
    }

    void reset_credentials(
        ProcessContext& process, const Arm64SpawnAttributes& attributes,
        DarwinVersion version)
    {
        if ((attributes.flags & Arm64SpawnAttributes::reset_ids) != 0U) {
            process.effective_uid = process.uid;
            process.groups.change_effective(
                process.effective_gid, process.gid, version);
            process.effective_gid = process.gid;
        }
        process.saved_uid = process.effective_uid;
        process.saved_gid = process.effective_gid;
        process.credentials_changed = false;
    }

    std::uint32_t capture_spawn_ports(
        const std::shared_ptr<KernelSharedState>& state, std::uint32_t caller,
        const Arm64SpawnAttributes& attributes, bool replacing,
        std::shared_ptr<task_mig::SpawnWatchports>& watchports)
    {
        if (!attributes.mac_extensions.empty())
            return error::not_supported;
        if (attributes.port_actions.empty())
            return 0;

        try {
            // Darwin 13 copies every supplied send right, but only binds
            // importance watch ports when this spawn selects adaptive policy.
            auto held = attributes.process_type == DarwinProcessType::AdaptiveDaemon
                ? std::make_shared<task_mig::SpawnWatchports>(state)
                : nullptr;
            const std::lock_guard lock { state->mach_mutex };
            const mach_transport::PortCopyin copyin { *state, caller };
            for (const auto& action : attributes.port_actions) {
                if (replacing && action.kind == Arm64SpawnPortAction::Kind::Special &&
                    action.which == 4) { // TASK_BOOTSTRAP_PORT
                    const auto object = action.port_name == xnu::ipc::null_name
                        ? std::optional { xnu::ipc::null_name }
                        : mach_support::resolve_name_with_right(*state, caller,
                              action.port_name, xnu::ipc::Right::Send);
                    if (!object)
                        return error::invalid_argument;
                    if (!held)
                        held = std::make_shared<task_mig::SpawnWatchports>(state);
                    held->set_bootstrap_locked(action.port_name, *object);
                    continue;
                }
                if (action.kind != Arm64SpawnPortAction::Kind::Watch)
                    return error::not_supported;
                if (action.port_name == xnu::ipc::null_name ||
                    action.port_name == xnu::ipc::dead_name)
                    continue;
                const auto right = copyin.capture(action.port_name,
                    darwin::mig_wire::disposition_copy_send, 0);
                if (!right)
                    return error::invalid_argument;
                if (held && right->right == xnu::ipc::Right::Send)
                    held->append_locked(right->object);
            }
            watchports = std::move(held);
            return 0;
        } catch (const std::bad_alloc&) {
            return error::no_memory;
        }
    }
}

void Arm64DarwinKernel::PreparedFiles::exchange_with(
    Arm64DarwinKernel& kernel) noexcept
{
    files.swap(kernel.files_);
    console.swap(kernel.console_fds_);
    sockets.swap(kernel.sockets_);
    kernel.invalidate_wait_summary();
    kqueues.swap(kernel.kqueues_);
    guards.swap(kernel.descriptor_guards_);
    extra_descriptor_flags.swap(kernel.extra_descriptor_flags_);
}

std::unique_ptr<Arm64DarwinKernel::PreparedFiles>
Arm64DarwinKernel::duplicate_process_files(bool replacing) const
{
    auto prepared = std::make_unique<PreparedFiles>();
    const auto keep = [&](int fd) {
        return replacing ||
               (descriptor_flags(fd) & DarwinFileGuard::descriptor_close_on_fork) == 0U;
    };
    for (const auto& [number, stream] : console_fds_) {
        if (keep(number))
            prepared->console.emplace(number, stream);
    }
    for (const auto& [number, socket] : sockets_) {
        if (keep(number))
            prepared->sockets.emplace(number, socket);
    }
    for (const auto& [number, file] : files_) {
        if (keep(number))
            prepared->files.emplace(number, file);
    }
    // XNU's fdcopy drops all kqueue descriptors for a new process.
    // A same-task exec keeps the live queue until descriptor actions and
    // close-on-exec commit.
    if (replacing)
        prepared->kqueues = kqueues_;
    const auto prepared_descriptor = [&](int fd) {
        return prepared->console.contains(fd) || prepared->sockets.contains(fd) ||
               prepared->files.contains(fd) || prepared->kqueues.contains(fd);
    };
    for (const auto& [number, flags] : extra_descriptor_flags_) {
        if (prepared_descriptor(number))
            prepared->extra_descriptor_flags.emplace(number, flags);
    }
    // Fork constructs simple fileprocs. An exec snapshot retains the caller's
    // guards until actions and close-on-exec have been processed.
    if (replacing) {
        for (const auto& [number, guard] : descriptor_guards_) {
            if (prepared_descriptor(number))
                prepared->guards.emplace(number, guard);
        }
    }
    return prepared;
}

Arm64DarwinKernel::ProcessPreparation Arm64DarwinKernel::prepare_process_files(
    const Arm64SpawnAttributes& attributes, bool replacing)
{
    auto prepared = duplicate_process_files(replacing);
    if (const auto status = capture_spawn_ports(
            shared_state_, pid(), attributes, replacing, prepared->watchports))
        return { nullptr, status };

    // File actions use the same descriptor operations as a running kernel.
    // Stage them on duplicates so failures preserve the original exec table.
    prepared->exchange_with(*this);
    struct Restore {
        PreparedFiles& files;
        Arm64DarwinKernel& kernel;
        ~Restore() { files.exchange_with(kernel); }
    } restore { *prepared, *this };

    const auto close_by_default =
        (attributes.flags & Arm64SpawnAttributes::close_on_exec_default) != 0U;
    if (close_by_default) {
        for (auto& [number, file] : files_)
            file.close_on_exec = true;
        for (auto& [number, socket] : sockets_)
            socket.close_on_exec = true;
        for (const auto& [number, queue] : kqueues_)
            set_descriptor_flags(number,
                descriptor_flags(number) | DarwinFileGuard::descriptor_close_on_exec);
    }
    std::set<int> inherited_console;
    const auto stage_lock_release = [&](int fd) {
        if (const auto file = files_.find(fd); file != files_.end())
            prepared->record_lock_releases.push_back(
                file->second.description->permanent_file_id());
    };
    for (const auto& action : attributes.file_actions) {
        if (replacing) {
            if (action.kind == FileAction::Open || action.kind == FileAction::Close)
                stage_lock_release(action.descriptor);
            if (action.kind == FileAction::Duplicate &&
                action.open_flags_or_destination != static_cast<std::uint32_t>(action.descriptor))
                stage_lock_release(static_cast<int>(action.open_flags_or_destination));
        }
        if (const auto status = apply_spawn_file_action(action, false))
            return { nullptr, status };

        if (action.kind == FileAction::Inherit)
            inherited_console.insert(action.descriptor);
        else if (action.kind == FileAction::Duplicate)
            inherited_console.insert(
                static_cast<int>(action.open_flags_or_destination));
    }
    std::erase_if(files_, [&](const auto& entry) {
        if (replacing && entry.second.close_on_exec)
            prepared->record_lock_releases.push_back(
                entry.second.description->permanent_file_id());
        return entry.second.close_on_exec;
    });
    std::erase_if(
        sockets_, [](const auto& entry) { return entry.second.close_on_exec; });
    std::erase_if(kqueues_, [&](const auto& entry) {
        return (descriptor_flags(entry.first) & DarwinFileGuard::descriptor_close_on_exec) != 0U;
    });
    std::erase_if(console_fds_, [&](const auto& entry) {
        return (descriptor_flags(entry.first) &
                   DarwinFileGuard::descriptor_close_on_exec) != 0U ||
               (close_by_default && !inherited_console.contains(entry.first));
    });
    const auto closed = [&](const auto& entry) {
        return !valid_descriptor(entry.first);
    };
    std::erase_if(descriptor_guards_, closed);
    std::erase_if(extra_descriptor_flags_, closed);
    return { std::move(prepared), 0 };
}

std::uint32_t Arm64DarwinKernel::apply_spawn_file_action(
    const Arm64SpawnFileAction& action, bool release_locks)
{
    const auto fd = action.descriptor;
    const auto limit =
        process_->resource_limits[darwin::resource::open_files].current;
    if (fd < 0 || static_cast<std::uint64_t>(fd) >= limit)
        return error::bad_file_descriptor;

    if ((action.kind == FileAction::Open || action.kind == FileAction::Close) &&
        descriptor_has_guard(fd, DarwinFileGuard::close))
        return error::operation_not_permitted;
    if (action.kind == FileAction::Open)
        return open_path(
            action.path, action.open_flags_or_destination, action.mode, fd)
            .error;
    if (action.kind == FileAction::Close)
        return close(fd, release_locks).error;

    const auto file = files_.find(fd);
    const auto console = console_fds_.find(fd);
    const auto socket = sockets_.find(fd);
    const auto queue = kqueues_.find(fd);
    if (file == files_.end() && console == console_fds_.end() &&
        socket == sockets_.end() && queue == kqueues_.end())
        return error::bad_file_descriptor;
    if (descriptor_has_guard(fd, DarwinFileGuard::duplicate))
        return error::operation_not_permitted;
    if (action.kind == FileAction::Inherit) {
        set_descriptor_flags(
            fd, descriptor_flags(fd) & ~DarwinFileGuard::descriptor_close_on_exec);
        return 0;
    }

    const auto raw_target = action.open_flags_or_destination;
    if (raw_target >= limit ||
        raw_target >
            static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
        return error::bad_file_descriptor;
    const auto target = static_cast<int>(raw_target);
    if (target != fd && descriptor_has_guard(target, DarwinFileGuard::close))
        return error::operation_not_permitted;
    if (target == fd) {
        if (file != files_.end())
            file->second.close_on_exec = false;
        if (socket != sockets_.end())
            socket->second.close_on_exec = false;
        if (queue != kqueues_.end())
            set_descriptor_flags(fd, descriptor_flags(fd) & ~DarwinFileGuard::descriptor_close_on_exec);
        return 0;
    }
    if (queue != kqueues_.end()) {
        const auto description = queue->second;
        static_cast<void>(close(target, release_locks));
        kqueues_.emplace(target, description);
        set_descriptor_flags(target, 0);
        return 0;
    }
    if (socket != sockets_.end()) {
        const auto description = socket->second.socket;
        static_cast<void>(close(target, release_locks));
        sockets_.emplace(target, OpenSocket { description, false });
        return 0;
    }
    if (file == files_.end()) {
        const auto stream = console->second;
        static_cast<void>(close(target, release_locks));
        console_fds_.emplace(target, stream);
        return 0;
    }

    auto copy = file->second;
    copy.close_on_exec = false;
    static_cast<void>(close(target, release_locks));
    files_.emplace(target, std::move(copy));
    return 0;
}

std::uint32_t Arm64DarwinKernel::prepare_exec(
    const Arm64ProcessRequest& request)
{
    prepared_exec_files_.reset();
    if (!request.replace)
        return error::invalid_argument;

    auto prepared = prepare_process_files(request.attributes, true);
    prepared_exec_files_ = std::move(prepared.descriptors);
    return prepared.error;
}

void Arm64DarwinKernel::finish_exec(const Arm64ProcessRequest& request)
{
    if (!prepared_exec_files_)
        throw std::logic_error("no prepared ARM64 exec descriptor table");

    auto watchports = std::move(prepared_exec_files_->watchports);
    for (const auto file : prepared_exec_files_->record_lock_releases)
        release_record_locks(file);
    if (!prepared_exec_files_->record_lock_releases.empty())
        shared_state_->note_io_event_transition();
    prepared_exec_files_->exchange_with(*this);
    for (const auto& action : request.attributes.file_actions) {
        if (action.kind == FileAction::Open || action.kind == FileAction::Close)
            forget_kevent_descriptor(action.descriptor);
        if (action.kind == FileAction::Duplicate &&
            action.open_flags_or_destination != static_cast<std::uint32_t>(action.descriptor))
            forget_kevent_descriptor(static_cast<int>(action.open_flags_or_destination));
    }
    const auto retire_closed_descriptors = [&](const auto& previous) {
        for (const auto& [number, description] : previous) {
            if (!valid_descriptor(number))
                forget_kevent_descriptor(number);
        }
    };
    retire_closed_descriptors(prepared_exec_files_->files);
    retire_closed_descriptors(prepared_exec_files_->sockets);
    retire_closed_descriptors(prepared_exec_files_->console);
    retire_closed_descriptors(prepared_exec_files_->kqueues);
    prepared_exec_files_.reset();
    invalidate_wait_summary();
    kevent_waits_.clear();
    workqueue_kqueue_.reset();
    workqueue_idle_threads_.clear();
    for (auto& [address, lock] : user_locks_)
        drop_ulock_owner(lock);
    user_locks_.clear();
    shared_region_.reset();
    clear_semaphore_waits();
    clear_mach_waits();
    clear_psynch_waits();
    invalidate_wait_sources();
    child_waits_.clear();
    pthread_runtime_.prepare_exec();
    assumed_thread_ids_.clear();
    started_thread_.reset();
    user_stack_top_ = 0;
    std::erase_if(thread_names_,
        [&](const auto& entry) { return entry.first != current_thread_slot_; });
    thread_terminated_ = false;
    invalidate_wait_sources();
    signal_suspends_.clear();
    signal_sources_.clear();
    inherit_signals_for_image(*this, true, request.attributes);
    // The replaced image cannot complete its old userspace tokens. Queued
    // port boosts are still owned by their messages and survive exec.
    if (shared_state_->darwin_version == DarwinGeneration::Ios7)
        process_->execution_policy->importance()->reset_legacy();
    reset_credentials(*process_, request.attributes, shared_state_->darwin_version);
    update_process_image(request);

    std::lock_guard lock { shared_state_->mach_mutex };
    clear_thread_vouchers_locked();
    kernel_iokit::graphics::retire_arm64_devices_locked(*shared_state_, pid());
    if (watchports) {
        watchports->apply_bootstrap_locked(*process_);
        watchports->apply_locked(pid());
    }
    std::vector<std::uint32_t> obsolete;
    const auto& registry = shared_state_->task_thread_port_objects;
    if (const auto task = registry.find(process_->pid);
        task != registry.end()) {
        for (const auto& [slot, object] : task->second) {
            if (slot != current_thread_slot_)
                obsolete.push_back(object);
        }
    }
    for (const auto object : obsolete) {
        process_->thread_disk_io_policies.erase(object);
        mach_support::remove_port_object_locked(*shared_state_, object);
    }
}

Arm64SpawnResult Arm64DarwinKernel::spawn_process(AddressSpace64& child_memory,
    std::uint32_t child_pid, const Arm64ProcessRequest& request)
{
    if (request.replace || child_pid < 2U || child_pid == process_->pid)
        return { nullptr, error::invalid_argument };

    auto prepared = prepare_process_files(request.attributes, false);
    if (prepared.error != 0)
        return { nullptr, prepared.error };

    auto result = create_child(
        child_memory, child_pid, *prepared.descriptors, &request.attributes);
    if (result.kernel) {
        result.kernel->inherit_signals_for_image(*this, false, request.attributes);
        result.kernel->update_process_image(request);
        const std::lock_guard lock { shared_state_->mach_mutex };
        ++shared_state_->process_kevent_states[process_->pid].fork_generation;
        shared_state_->note_process_kevent_change_locked();
        if (prepared.descriptors->watchports)
            prepared.descriptors->watchports->apply_locked(child_pid);
    }
    return result;
}

Arm64SpawnResult Arm64DarwinKernel::create_child(AddressSpace64& child_memory,
    std::uint32_t child_pid, PreparedFiles& files,
    const Arm64SpawnAttributes* attributes)
{
    ProcessContext child = *process_;
    child.pid = child_pid;
    child.parent_pid = process_->pid;
    child.membership =
        std::make_shared<ProcessMembership>(*process_->membership);
    child.execution_policy = std::make_shared<ProcessExecutionPolicy>();
    const auto& parent_policy = execution_policy();
    child.execution_policy->inherit_darwin_background(parent_policy);
    if (!attributes) {
        // A fork inherits the current class, not the parent's live IPC
        // assertions or watchports (XNU task_policy_task_create).
        auto type = parent_policy.type();
        if (type == DarwinProcessType::AdaptiveDaemon)
            type = parent_policy.importance()->boosted()
                ? DarwinProcessType::InteractiveDaemon : DarwinProcessType::BackgroundDaemon;
        child.execution_policy->set_spawn_policy(type, parent_policy.qos_policy().clamp,
            shared_state_->darwin_version);
        child.execution_policy->importance()->inherit_traits_from(*parent_policy.importance());
    }
    child.waiting_for_events = false;
    child.exited = false;
    child.exit_status = 0;
    child.termination_signal = 0;
    child.thread_disk_io_policies.clear();
    if (attributes)
        reset_credentials(child, *attributes, shared_state_->darwin_version);
    std::uint64_t coalition = 0;
    const auto rollback = [&] {
        if (coalition)
            shared_state_->coalitions.leave(coalition, shared_state_->clock.now());
        const auto parent_entries = namespace_.entries(process_->pid);
        for (const auto& entry : parent_entries) {
            const auto task =
                shared_state_->task_port_pids.find(entry.entry.object);
            if (task != shared_state_->task_port_pids.end() &&
                task->second == child_pid)
                static_cast<void>(mach_support::destroy_port_name_locked(
                    *shared_state_, process_->pid, entry.name));
        }
        mach_support::terminate_task_ipc_space_locked(*shared_state_, child_pid);
        shared_state_->processes.erase(child_pid);
    };
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        child.nice_value = shared_state_->processes.at(process_->pid).nice_value;
        auto process_count = shared_state_->processes.size();
        // A task can have an IPC space before its process record is installed.
        for (const auto& [object, pid] : shared_state_->task_port_pids) {
            if (!shared_state_->processes.contains(pid))
                ++process_count;
        }
        const auto limit = maximum_process_count - (process_->uid != 0U);
        if (process_count >= limit)
            return { nullptr, error::would_block };
        if (namespace_.contains_task(child_pid))
            return { nullptr, error::would_block };
        if (shared_state_->darwin_version >= DarwinGeneration::Ios8) {
            coalition = attributes && attributes->resource_coalition
                ? attributes->resource_coalition
                : shared_state_->processes.at(pid()).resource_coalition;
            if (!shared_state_->coalitions.join(coalition, shared_state_->clock.now()))
                return { nullptr, error::no_such_process };
        }
        try {
            if (!mach_task_identity::inherit_child(
                    *shared_state_, *process_, child, true, attributes != nullptr)) {
                rollback();
                return { nullptr, error::no_memory };
            }
        } catch (...) {
            rollback();
            throw;
        }
    }

    try {
        auto kernel = std::make_unique<Arm64DarwinKernel>(child_memory, output_,
            rootfs_, shared_state_, std::move(child), device_, &hfs_volumes_, network_policy_);
        {
            const std::lock_guard lock { shared_state_->mach_mutex };
            const auto& parent = shared_state_->processes.at(process_->pid);
            auto& record = shared_state_->processes.at(child_pid);
            record.seatbelt_profile = parent.seatbelt_profile;
            record.resource_coalition = coalition;
        }
        files.exchange_with(*kernel);
        return { std::move(kernel), 0 };
    } catch (...) {
        std::lock_guard lock { shared_state_->mach_mutex };
        rollback();
        throw;
    }
}

Arm64SpawnResult Arm64DarwinKernel::fork_process(AddressSpace64& child_memory,
    std::uint32_t child_pid, Arm64ForkKind kind)
{
    if (child_pid < 2U || child_pid == process_->pid)
        return { nullptr, error::invalid_argument };
    auto prepared = duplicate_process_files(false);

    const auto name = thread_names_.find(current_thread_slot_);
    std::map<std::uint32_t, std::string> names;
    if (name != thread_names_.end())
        names.emplace(0, name->second);
    auto directory = working_directory();
    KernelSharedState::ProcessRecord parent;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        parent = shared_state_->processes.at(process_->pid);
    }
    auto result =
        create_child(child_memory, child_pid, *prepared, nullptr);
    if (!result.kernel)
        return result;
    auto& child = *result.kernel;
    child.working_directory_.swap(directory);
    child.thread_names_.swap(names);
    child.signals_.inherit_for_fork(signals_, current_thread_slot_);
    child.pthread_runtime_.inherit_from(pthread_runtime_, true);
    child.shared_region_.inherit_from(shared_region_);
    child.user_stack_top_ = user_stack_top_;
    const std::lock_guard lock { shared_state_->mach_mutex };
    auto& record = shared_state_->processes.at(child_pid);
    record.parent_incarnation = parent.incarnation;
    record.in_vfork = kind == Arm64ForkKind::Vfork;
    record.suppress_child_exit_signal = child.signals_.suppress_child_exit_signal();
    record.audit_session_id = parent.audit_session_id;
    record.nice_value = parent.nice_value;
    record.command = std::move(parent.command);
    record.executable_path = std::move(parent.executable_path);
    record.arguments = std::move(parent.arguments);
    record.environment = std::move(parent.environment);
    record.executable_uuid = parent.executable_uuid;
    record.code_signature_entitlements =
        std::move(parent.code_signature_entitlements);
    record.code_signing_flags = parent.code_signing_flags;
    record.code_signing_identity = std::move(parent.code_signing_identity);
    ++shared_state_->process_kevent_states[process_->pid].fork_generation;
    shared_state_->note_process_kevent_change_locked();
    return result;
}

XnuTaskStatistics Arm64DarwinKernel::process_task_statistics(
    const Cpu64& cpu, std::uint32_t target) const
{
    if (!scheduler_)
        return { };
    const XnuThreadId caller { pid(), current_thread_slot_ };
    // The runtime charges the current slice after this syscall returns.
    return scheduler_->task_statistics(target, true, [&](XnuThreadId thread) {
        return thread == caller ? cpu.pending_slice_ticks() : 0U;
    }).value_or(XnuTaskStatistics { });
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::getrusage(
    const Cpu64& cpu, const Arguments& args)
{
    const auto selector = static_cast<std::uint32_t>(args[0]);
    ProcessResourceUsage usage;
    if (selector == darwin::resource::rusage_self) {
        const auto statistics = process_task_statistics(cpu, pid());
        const std::scoped_lock lock { shared_state_->mach_mutex };
        usage = task_resource_usage(memory_, statistics,
            shared_state_->processes.at(pid()).voluntary_context_switches);
    } else if (selector == darwin::resource::rusage_children) {
        const std::scoped_lock lock { shared_state_->mach_mutex };
        usage = shared_state_->processes.at(pid()).children_resource_usage;
    } else {
        return ReturnValue::failure(error::invalid_argument);
    }
    return usage.copyout(memory_, args[1])
        ? ReturnValue { } : ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::wait4(const Arguments& args)
{
    auto target = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[0]));
    if (target == 0)
        target = std::bit_cast<std::int32_t>(0U - process_->membership->group());
    ChildWait wait { target, static_cast<std::uint32_t>(args[2]), args[1],
        args[3], std::nullopt };
    const std::lock_guard lock { shared_state_->mach_mutex };
    if (const auto result = try_wait4_locked(wait))
        return *result;
    invalidate_wait_sources();
    child_waits_.insert_or_assign(current_thread_slot_, wait);
    thread_blocked_ = true;
    return { };
}

std::optional<Arm64DarwinKernel::ReturnValue>
Arm64DarwinKernel::try_wait4_locked(ChildWait& wait)
{
    auto& processes = shared_state_->processes;
    auto& parent = processes.at(process_->pid);
    if (wait.generation == parent.child_wait_generation)
        return std::nullopt;
    wait.generation = parent.child_wait_generation;
    const PendingWait selection { .target_pid = wait.target,
        .wake_generation = std::nullopt,
        .information_selector = std::nullopt };
    bool found = false;
    for (auto child = processes.begin(); child != processes.end(); ++child) {
        const auto pid = child->first;
        auto& record = child->second;
        if (record.parent_pid != process_->pid ||
            !selection.matches(pid, record.membership->group()))
            continue;
        found = true;
        const auto status = record.exited
            ? std::optional { record.termination_signal != 0
                      ? record.termination_signal & 0x7fU
                      : (record.exit_status & 0xffU) << 8U }
            : record.child_wait_status.take(record.signal_stopped, wait.options);
        if (!status)
            continue;
        if (wait.status != 0 && !memory_.write32(wait.status, *status))
            return ReturnValue::failure(error::bad_address);
        if (record.exited) {
            if (wait.resource_usage != 0 &&
                !record.exit_resource_usage.copyout(
                    memory_, wait.resource_usage))
                return ReturnValue::failure(error::bad_address);
            parent.children_resource_usage.add(record.exit_resource_usage);
            parent.arm64_pid_rusage.reap(record.arm64_pid_rusage);
            processes.erase(child);
            ++parent.child_wait_generation;
        }
        return ReturnValue { pid };
    }
    if (!found)
        return ReturnValue::failure(error::no_child_process);
    if ((wait.options & 1U) != 0) // WNOHANG
        return ReturnValue { };
    ++parent.voluntary_context_switches;
    return std::nullopt;
}

void Arm64DarwinKernel::collect_ready_child_waits_locked(
    std::vector<Arm64ThreadWake>& ready)
{
    for (auto waiter = child_waits_.begin(); waiter != child_waits_.end();) {
        const auto result = try_wait4_locked(waiter->second);
        if (!result) {
            ++waiter;
            continue;
        }
        const auto error = result->error;
        ready.push_back(
            { waiter->first, error ? error : result->first, error != 0 });
        invalidate_wait_sources();
        waiter = child_waits_.erase(waiter);
    }
}

void Arm64DarwinKernel::finalize_exit(const XnuTaskStatistics& statistics)
{
    shared_state_->advisory_file_locks->release_process_record_locks(process_->pid);
    process_->execution_policy->importance()->retire();
    clear_semaphore_waits();
    clear_mach_waits();
    clear_psynch_waits();
    invalidate_wait_sources();
    child_waits_.clear();
    const std::lock_guard lock { shared_state_->mach_mutex };
    auto& record = shared_state_->processes.at(process_->pid);
    auto usage = task_resource_usage(memory_, statistics, record.voluntary_context_switches);
    usage.add(record.children_resource_usage);
    record.exit_resource_usage = usage;
    record.arm64_pid_rusage.exit_task = Arm64PidRusage::collect(memory_, statistics);
    record.arm64_pid_rusage.exit_nanoseconds = shared_state_->clock.now();
    record.in_vfork = false;
    if (record.resource_coalition && !record.exited)
        shared_state_->coalitions.leave(record.resource_coalition, shared_state_->clock.now());
    record.exited = true;
    record.exit_status = process_->exit_status;
    record.termination_signal = process_->termination_signal;
    if (const auto parent = shared_state_->processes.find(record.parent_pid);
        parent != shared_state_->processes.end()) {
        ++parent->second.child_wait_generation;
        if (const auto& notes = shared_state_->kevent_notifications;
            notes && !parent->second.exited &&
            !parent->second.suppress_child_exit_signal) {
            notes->post_signal(parent->first, darwin::signal::child);
        }
    }
    auto& events = shared_state_->process_kevent_states[process_->pid];
    if (++events.exit_generation == 0)
        events.exit_generation = 1;
    events.wait_status = record.termination_signal
        ? record.termination_signal & 0x7fU
        : record.exit_status << 8U;
    shared_state_->note_process_kevent_change_locked();
    if (shared_state_->sandbox_extensions)
        shared_state_->sandbox_extensions->exit_process(process_->pid);
    kernel_iokit::graphics::retire_arm64_devices_locked(*shared_state_, pid());
    shared_state_->cancel_mach_sends_locked(process_->pid);
    clear_thread_vouchers_locked();
    mach_support::terminate_task_ipc_space_locked(*shared_state_, process_->pid);
    shared_state_->note_io_event_transition();
}

void Arm64DarwinKernel::update_process_image(const Arm64ProcessRequest& request)
{
    working_directory_ = request.image.working_directory;
    thread_working_directories_.clear();
    auto type = request.attributes.process_type;
    // Some launchers supply no apptype. Keep an explicit guest policy
    // authoritative, including an adaptive job with watchports.
    if (type == DarwinProcessType::Unspecified &&
        execution_policy().type() == DarwinProcessType::Unspecified) {
        const auto& path = request.image.path;
        const auto name = std::string_view { path }.substr(path.rfind('/') + 1);
        if (name == "backboardd")
            type = DarwinProcessType::InteractiveDaemon;
        else if (name == "SpringBoard" || path.find(".app/") != std::string::npos)
            type = DarwinProcessType::App;
    }
    process_->execution_policy->set_spawn_policy(
        type, request.attributes.qos_clamp, shared_state_->darwin_version);
    if (shared_state_->darwin_version == DarwinGeneration::Ios7 &&
        (type == DarwinProcessType::App || type == DarwinProcessType::TalApp ||
            type == DarwinProcessType::InteractiveDaemon)) {
        process_->execution_policy->importance()->set_traits(
            { .donor = true, .receiver = true });
    }
    std::lock_guard lock { shared_state_->mach_mutex };
    if (request.attributes.process_group) {
        const auto group =
            static_cast<std::uint32_t>(*request.attributes.process_group);
        process_->membership->join(group == 0 ? process_->pid : group);
    }

    auto& record = shared_state_->processes.at(process_->pid);
    if (request.start_suspended) {
        // Darwin 15 kern_exec starts the image in SSTOP. SIGCONT releases
        // this internal hold independently of any user task_suspend rights.
        if (shared_state_->darwin_version >= DarwinGeneration::Ios9) {
            record.signal_stopped = true;
        } else {
            ++record.task_user_stop_count;
            ++record.task_legacy_stop_count;
        }
    }
    record.command =
        std::filesystem::path(request.image.path).filename().string();
    record.executable_path = request.image.path;
    record.audit_identity_version = shared_state_->next_audit_identity_version++;
    record.arguments = request.image.arguments;
    record.environment = request.image.environment;
    publish_credentials_locked();
    record.in_vfork = false;
    record.has_executed = true;
    record.suppress_child_exit_signal = signals_.suppress_child_exit_signal();
    ++shared_state_->process_kevent_states[process_->pid].exec_generation;
    shared_state_->note_process_kevent_change_locked();
}

} // namespace ilemu
