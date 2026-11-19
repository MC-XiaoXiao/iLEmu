// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "../support.hpp"
#include "filesystem/host_file_rename.hpp"
#include "kernel/kernel.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "filesystem/hfs_metadata.hpp"
#include <algorithm>
#include <mutex>
#include <utility>

namespace ilemu {
void CompatibilityKernel::service_completed_file_renames()
{
    if (shared_state_->filesystem_renames_pending.load(
            std::memory_order_acquire) == 0 &&
        file_rename_effects_.empty())
        return;
    std::vector<std::shared_ptr<PendingFileRename>> completed;
    if (shared_state_->file_rename_host_completions->pending()) {
        std::lock_guard lock { shared_state_->filesystem_mutex };
        std::lock_guard completions_lock { shared_state_->file_rename_completions_mutex };
        for (const auto token : shared_state_->file_rename_host_completions->take()) {
            static_cast<void>(token);
            const auto& operation = shared_state_->file_rename_completions.front();
            const auto result = operation->request->result();
            assert(result);
            if (result->renamed && result->replaced_identity) {
                shared_state_->hfs_metadata_overrides.erase(*result->replaced_identity);
                shared_state_->hfs_named_attribute_overrides.erase(*result->replaced_identity);
            }
            completed.push_back(operation);
            shared_state_->file_rename_completions.pop_front();
        }
    }
    for (const auto& operation : completed) {
        const auto result = operation->request->result();
        if (result->renamed) {
            if (result->directory) {
                shared_state_->guest_file_generation_registry
                    ->publish_subtree_rename(
                        operation->source, operation->destination);
            } else {
                shared_state_->guest_file_generation_registry->publish_rename(
                    operation->source, operation->destination);
            }
        }
        operation->published.store(true, std::memory_order_release);
        shared_state_->filesystem_renames_pending.fetch_sub(
            1, std::memory_order_release);
        operation->error = result->error
            ? bsd_support::darwin_filesystem_error(result->error) : 0U;
        operation->completion.complete();
    }
    for (auto it = file_rename_effects_.begin();
        it != file_rename_effects_.end();) {
        const auto& operation = **it;
        if (!operation.published.load(std::memory_order_acquire)) {
            ++it;
            continue;
        }
        const auto result = operation.request->result();
        assert(result);
        if (result->renamed)
            directory_entries_cache_.clear();
        if (result->renamed && !result->error) {
            for (auto& [descriptor, path] : files_.entries<&VnodeBackend::path>()) {
                static_cast<void>(descriptor);
                const auto normalized = path.lexically_normal();
                if (normalized == operation.source.lexically_normal()) {
                    path = operation.destination;
                    continue;
                }
                const auto relative =
                    normalized.lexically_relative(operation.source);
                if (!relative.empty() && relative != "." &&
                    *relative.begin() != "..")
                    path = operation.destination / relative;
            }
        }
        it = file_rename_effects_.erase(it);
    }
}

bool CompatibilityKernel::filesystem_dispatch_conflicts_with_rename(
    Cpu& cpu, std::uint32_t number) const
{
    bool follow_final_symlink;
    switch (number) {
    case 153: // pread
    case 154: // pwrite
    case darwin::syscall::synchronize_file:
    case 6: // close releases an existing open description, not a pathname.
        // A legacy descriptor without an open description may still resolve
        // its path while releasing advisory locks; keep that fallback ordered.
        return files_.has<&VnodeBackend::path>(cpu.registers()[0]) &&
               !files_.has<&VnodeBackend::description>(cpu.registers()[0]);
    case 188: // stat
    case 338: // stat64
    case 341: // stat64_extended
        follow_final_symlink = true;
        break;
    case 190: // lstat
    case 340: // lstat64
    case 342: // lstat64_extended
        follow_final_symlink = false;
        break;
    default:
        return true;
    }
    const auto guest_path = memory_.read_c_string(cpu.registers()[0]);
    if (!guest_path)
        return false; // Let the normal dispatcher report EFAULT.
    std::vector<std::filesystem::path> traversed;
    const auto resolved = RootfsPathResolver { rootfs_ }.resolve(
        *guest_path, working_directory(cpu.processor_id()), follow_final_symlink, &traversed);
    const auto within = [](const auto& path, const auto& subtree) {
        const auto relative = path.lexically_normal().lexically_relative(
            subtree.lexically_normal());
        return !relative.empty() && *relative.begin() != "..";
    };
    std::lock_guard lock { shared_state_->file_rename_completions_mutex };
    for (const auto& operation : shared_state_->file_rename_completions) {
        // Include sidecars and every traversed symlink, not just the resolved
        // target. A parent directory counts its direct entries, not its subtree.
        for (const auto& affected : { operation->source, operation->destination,
                 hfs::MetadataProvider::resource_sidecar(operation->source),
                 hfs::MetadataProvider::resource_sidecar(operation->destination) }) {
            if (within(resolved, affected) ||
                affected.parent_path().lexically_normal() ==
                    resolved.lexically_normal() ||
                std::any_of(traversed.begin(), traversed.end(),
                    [&](const auto& path) { return within(path, affected); }))
                return true;
        }
    }
    return false;
}

bool CompatibilityKernel::defer_filesystem_dispatch(
    Cpu& cpu, std::uint32_t number)
{
    auto& record = thread_wait_record(cpu.processor_id());
    record.continuation = PendingFilesystemDispatch { number, cpu.registers() };
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::FilesystemDispatch,
        { WaitKind::FilesystemDispatch, reinterpret_cast<std::uintptr_t>(shared_state_.get()) });
    if (!subscribe_filesystem_dispatch(record))
        shared_state_->waitq.clear_wait(record, WaitResult::Awakened);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
    return true;
}

bool CompatibilityKernel::subscribe_filesystem_dispatch(WaitRecord& record)
{
    const HostCompletionToken token { record.processor, record.generation };
    if (shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) != 0) {
        std::lock_guard lock { shared_state_->file_rename_completions_mutex };
        shared_state_->file_rename_completions.front()->completion.subscribe(host_completions_, token);
        return true;
    }
    if (shared_state_->file_io.subscribe_pending(host_completions_, token))
        return true;
    return shared_state_->shared_file_writer->subscribe_pending(host_completions_, token);
}

void CompatibilityKernel::dispatch_bsd_filesystem_rename(Cpu& cpu)
{
    const auto source_path = memory_.read_c_string(cpu.registers()[0]);
    const auto destination_path = memory_.read_c_string(cpu.registers()[1]);
    if (!source_path || !destination_path) {
        bsd_error(cpu, bsd_support::bad_address);
        return;
    }
    auto source = resolve_guest_path(cpu, *source_path, false);
    auto destination = resolve_guest_path(cpu, *destination_path, false);
    if (source.lexically_normal() == rootfs_.lexically_normal()) {
        bsd_error(cpu, 16U); // EBUSY
        return;
    }
    std::shared_ptr<HostFileRenamer> renamer;
    {
        std::lock_guard lock { shared_state_->filesystem_mutex };
        if (shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) != 0) {
            static_cast<void>(defer_filesystem_dispatch(cpu, 128));
            return;
        }
        if (!shared_state_->file_renamer)
            shared_state_->file_renamer = std::make_shared<HostFileRenamer>();
        renamer = shared_state_->file_renamer;
        shared_state_->filesystem_renames_pending.fetch_add(
            1, std::memory_order_release);
    }
    auto request = renamer->rename(
        rootfs_, source, destination);
    auto operation = std::make_shared<PendingFileRename>();
    operation->source = std::move(source);
    operation->destination = std::move(destination);
    operation->request = std::move(request);
    {
        std::lock_guard lock { shared_state_->file_rename_completions_mutex };
        shared_state_->file_rename_completions.push_back(operation);
    }
    operation->request->subscribe(shared_state_->file_rename_host_completions, { 0, 0 });
    file_rename_effects_.push_back(operation);
    auto& record = thread_wait_record(cpu.processor_id());
    record.continuation = operation;
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::FileRename,
        { WaitKind::FileRename, reinterpret_cast<std::uintptr_t>(operation.get()) });
    operation->completion.subscribe(host_completions_, { record.processor, record.generation });
    bsd_success(cpu, 0);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

} // namespace ilemu
