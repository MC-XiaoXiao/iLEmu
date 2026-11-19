// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"

#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <unistd.h>
#include <utility>

namespace ilemu {

namespace {
    namespace error = darwin::error;
    using FileAction = Arm64SpawnFileAction::Kind;

    std::uint32_t duplicate_error()
    {
        return errno == EBADF                       ? error::bad_file_descriptor
               : errno == EMFILE || errno == ENFILE ? error::too_many_open_files
                                                    : error::io;
    }

    void reset_credentials(
        ProcessContext& process, const Arm64SpawnAttributes& attributes)
    {
        if ((attributes.flags & Arm64SpawnAttributes::reset_ids) != 0U) {
            process.effective_uid = process.uid;
            process.effective_gid = process.gid;
        }
    }
}

Arm64DarwinKernel::PreparedFiles::~PreparedFiles()
{
    for (const auto& [number, file] : files) {
        if (file.descriptor >= 0)
            ::close(file.descriptor);
    }
}

void Arm64DarwinKernel::PreparedFiles::exchange_with(
    Arm64DarwinKernel& kernel) noexcept
{
    files.swap(kernel.files_);
    console.swap(kernel.console_fds_);
    sockets.swap(kernel.sockets_);
    kqueues.swap(kernel.kqueues_);
}

Arm64DarwinKernel::ProcessPreparation Arm64DarwinKernel::prepare_process_files(
    const Arm64SpawnAttributes& attributes)
{
    auto prepared = std::make_unique<PreparedFiles>();
    prepared->console = console_fds_;
    prepared->sockets = sockets_;
    for (const auto& [number, file] : files_) {
        auto& copy =
            prepared->files
                .emplace(number, OpenFile { -1, file.path, file.guest_path,
                                     file.status_flags, file.close_on_exec })
                .first->second;
        copy.descriptor = ::fcntl(file.descriptor, F_DUPFD_CLOEXEC, 0);
        if (copy.descriptor < 0)
            return { nullptr, duplicate_error() };
    }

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
    }
    std::set<int> inherited_console;
    for (const auto& action : attributes.file_actions) {
        if (const auto status = apply_spawn_file_action(action))
            return { nullptr, status };

        if (action.kind == FileAction::Inherit)
            inherited_console.insert(action.descriptor);
        else if (action.kind == FileAction::Duplicate)
            inherited_console.insert(
                static_cast<int>(action.open_flags_or_destination));
    }
    for (auto entry = files_.begin(); entry != files_.end();) {
        if (entry->second.close_on_exec) {
            ::close(entry->second.descriptor);
            entry = files_.erase(entry);
        } else {
            ++entry;
        }
    }
    std::erase_if(
        sockets_, [](const auto& entry) { return entry.second.close_on_exec; });
    if (close_by_default) {
        std::erase_if(console_fds_, [&](const auto& entry) {
            return !inherited_console.contains(entry.first);
        });
    }
    return { std::move(prepared), 0 };
}

std::uint32_t Arm64DarwinKernel::apply_spawn_file_action(
    const Arm64SpawnFileAction& action)
{
    const auto fd = action.descriptor;
    const auto limit =
        process_->resource_limits[darwin::resource::open_files].current;
    if (fd < 0 || static_cast<std::uint64_t>(fd) >= limit)
        return error::bad_file_descriptor;

    if (action.kind == FileAction::Open)
        return open_path(
            action.path, action.open_flags_or_destination, action.mode, fd)
            .error;
    if (action.kind == FileAction::Close)
        return close(fd).error;

    const auto file = files_.find(fd);
    const auto console = console_fds_.find(fd);
    const auto socket = sockets_.find(fd);
    if (file == files_.end() && console == console_fds_.end() &&
        socket == sockets_.end())
        return error::bad_file_descriptor;
    if (action.kind == FileAction::Inherit) {
        if (file != files_.end())
            file->second.close_on_exec = false;
        if (socket != sockets_.end())
            socket->second.close_on_exec = false;
        return 0;
    }

    const auto raw_target = action.open_flags_or_destination;
    if (raw_target >= limit ||
        raw_target >
            static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
        return error::bad_file_descriptor;
    const auto target = static_cast<int>(raw_target);
    if (target == fd) {
        if (file != files_.end())
            file->second.close_on_exec = false;
        if (socket != sockets_.end())
            socket->second.close_on_exec = false;
        return 0;
    }
    if (socket != sockets_.end()) {
        const auto description = socket->second.socket;
        static_cast<void>(close(target));
        sockets_.emplace(target, OpenSocket { description, false });
        return 0;
    }
    if (file == files_.end()) {
        const auto stream = console->second;
        static_cast<void>(close(target));
        console_fds_.emplace(target, stream);
        return 0;
    }

    OpenFile copy { -1, file->second.path, file->second.guest_path,
        file->second.status_flags, false };
    copy.descriptor = ::fcntl(file->second.descriptor, F_DUPFD_CLOEXEC, 0);
    if (copy.descriptor < 0)
        return duplicate_error();
    static_cast<void>(close(target));
    try {
        files_.emplace(target, std::move(copy));
    } catch (...) {
        ::close(copy.descriptor);
        throw;
    }
    return 0;
}

std::uint32_t Arm64DarwinKernel::prepare_exec(
    const Arm64ProcessRequest& request)
{
    prepared_exec_files_.reset();
    if (!request.replace)
        return error::invalid_argument;
    if (!request.attributes.port_actions.empty() ||
        !request.attributes.mac_extensions.empty())
        return error::not_supported;

    auto prepared = prepare_process_files(request.attributes);
    prepared_exec_files_ = std::move(prepared.descriptors);
    return prepared.error;
}

void Arm64DarwinKernel::finish_exec(const Arm64ProcessRequest& request)
{
    if (!prepared_exec_files_)
        throw std::logic_error("no prepared ARM64 exec descriptor table");

    prepared_exec_files_->exchange_with(*this);
    prepared_exec_files_.reset();
    kevent_waits_.clear();
    shared_region_.reset();
    clear_semaphore_waits();
    clear_mach_waits();
    pthread_registration_.reset();
    started_thread_.reset();
    user_stack_top_ = 0;
    std::erase_if(thread_names_,
        [&](const auto& entry) { return entry.first != current_thread_slot_; });
    thread_terminated_ = false;
    inherit_signals_for_image(*this, true, request.attributes);
    reset_credentials(*process_, request.attributes);
    update_process_image(request);

    std::lock_guard lock { shared_state_->mach_mutex };
    std::vector<std::uint32_t> obsolete;
    const auto& registry = shared_state_->task_thread_port_objects;
    if (const auto task = registry.find(process_->pid);
        task != registry.end()) {
        for (const auto& [slot, object] : task->second) {
            if (slot != current_thread_slot_)
                obsolete.push_back(object);
        }
    }
    for (const auto object : obsolete)
        mach_support::remove_port_object_locked(*shared_state_, object);
}

Arm64SpawnResult Arm64DarwinKernel::spawn_process(AddressSpace64& child_memory,
    std::uint32_t child_pid, const Arm64ProcessRequest& request)
{
    if (request.replace || child_pid < 2U || child_pid == process_->pid)
        return { nullptr, error::invalid_argument };
    if (!request.attributes.port_actions.empty() ||
        !request.attributes.mac_extensions.empty())
        return { nullptr, error::not_supported };

    auto prepared = prepare_process_files(request.attributes);
    if (prepared.error != 0)
        return { nullptr, prepared.error };

    ProcessContext child = *process_;
    child.pid = child_pid;
    child.parent_pid = process_->pid;
    child.membership =
        std::make_shared<ProcessMembership>(*process_->membership);
    child.execution_policy = std::make_shared<ProcessExecutionPolicy>();
    child.waiting_for_events = false;
    child.exited = false;
    child.exit_status = 0;
    child.termination_signal = 0;
    reset_credentials(child, request.attributes);
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        if (namespace_.contains_task(child_pid))
            return { nullptr, error::would_block };
        if (!mach_task_identity::inherit_child(
                *shared_state_, *process_, child, true))
            return { nullptr, error::no_memory };
    }

    auto kernel = std::make_unique<Arm64DarwinKernel>(child_memory, output_,
        rootfs_, shared_state_, std::move(child), device_);
    kernel->set_host_network_policy(network_policy_);
    prepared.descriptors->exchange_with(*kernel);
    kernel->inherit_signals_for_image(*this, false, request.attributes);
    kernel->update_process_image(request);
    return { std::move(kernel), 0 };
}

void Arm64DarwinKernel::update_process_image(const Arm64ProcessRequest& request)
{
    working_directory_ = request.image.working_directory;
    process_->execution_policy->set_spawn_policy(
        request.attributes.process_type, XnuQosTier::Unspecified);
    std::lock_guard lock { shared_state_->mach_mutex };
    if (request.attributes.process_group) {
        const auto group =
            static_cast<std::uint32_t>(*request.attributes.process_group);
        process_->membership->join(group == 0 ? process_->pid : group);
    }

    auto& record = shared_state_->processes.at(process_->pid);
    if (request.start_suspended) {
        ++record.task_user_stop_count;
        ++record.task_legacy_stop_count;
    }
    record.command =
        std::filesystem::path(request.image.path).filename().string();
    record.executable_path = request.image.path;
    record.arguments = request.image.arguments;
    record.environment = request.image.environment;
    record.effective_uid = process_->effective_uid;
    record.effective_gid = process_->effective_gid;
    record.has_executed = true;
}

} // namespace ilemu
