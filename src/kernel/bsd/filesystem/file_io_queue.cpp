// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/file_io.hpp"
#include <algorithm>
#include <sys/stat.h>

namespace ilemu {
bool FileIoOperation::ready() const
{
    return cancelled || error ||
           (host_work ? host_work->finished()
            : sync_request ? sync_request->result().has_value()
                         : request && request->ready());
}
void FileIoOperation::identify_mutation()
{
    if (!description || (kind != Kind::Write && kind != Kind::Synchronize))
        return;
    struct stat status {};
    if (::fstat(description->host_descriptor(), &status) == 0)
        mutation_vnode.emplace(status.st_dev, status.st_ino);
}

bool FileIoQueue::admits(std::size_t size) const
{
    const std::lock_guard lock { mutex_ };
    return operations_.size() < maximum_operations &&
           size <= maximum_bytes - bytes_;
}
bool FileIoQueue::only_reads() const
{
    const std::lock_guard lock { mutex_ };
    for (const auto* list : { &operations_, &admissions_ })
        for (const auto& prior : *list)
            if (prior->kind != FileIoOperation::Kind::Read && !prior->read_only_host_call)
                return false;
    return true;
}

bool FileIoQueue::conflicts_with_read(int descriptor,
    std::optional<std::uint64_t> description) const
{
    const std::lock_guard lock { mutex_ };
    struct stat target {};
    // Metadata probes also pin directories and symlinks with O_PATH.
    // Hard links compare equal by device/inode regardless of their paths.
    if (::fstat(descriptor, &target) ||
        !(S_ISREG(target.st_mode) || S_ISDIR(target.st_mode) || S_ISLNK(target.st_mode)))
        return true;
    for (const auto* list : { &operations_, &admissions_ }) {
        for (const auto& prior : *list) {
            // Compare the immutable fileglob ID, including dup/fork aliases.
            // Commit may already have released the operation's description.
            if (description && prior->description_identifier == *description)
                return true;
            if (prior->kind == FileIoOperation::Kind::Read || prior->read_only_host_call)
                continue;
            // Opaque host work may change the namespace. Compare open vnodes
            // for descriptor operations, including aliases after a rename.
            if (!prior->mutation_vnode ||
                (prior->mutation_vnode->first == target.st_dev &&
                    prior->mutation_vnode->second == target.st_ino))
                return true;
        }
    }
    return false;
}

void FileIoQueue::push(std::shared_ptr<FileIoOperation> operation)
{
    const std::lock_guard lock { mutex_ };
    stage(std::move(operation));
    start_ready();
}
void FileIoQueue::stage(std::shared_ptr<FileIoOperation> operation)
{
    const std::lock_guard lock { mutex_ };
    operation->identify_mutation();
    const auto size = operation->size;
    {
        const std::lock_guard owners { owners_mutex_ };
        operations_.push_back(std::move(operation));
        publish_ownership_locked();
    }
    bytes_ += size;
}
std::shared_ptr<FileIoOperation> FileIoQueue::front() const
{
    const std::lock_guard lock { mutex_ };
    return operations_.empty() ? nullptr : operations_.front();
}
bool FileIoQueue::can_progress(const FileIoOperation& operation) const
{
    if (operation.independent_read)
        return true;
    if (shared_file_writer_ && shared_file_writer_->pending())
        return false;
    return &operation == operations_.front().get() || operation.read_only_host_call;
}

bool FileIoQueue::abandoned_head() const
{
    const std::lock_guard lock { mutex_ };
    return (!admissions_.empty() && admissions_.front()->abandoned) ||
        std::ranges::any_of(operations_, [&](const auto& operation) {
            return operation->abandoned && can_progress(*operation);
        });
}

bool FileIoQueue::needs_service(std::uint32_t owner) const
{
    const std::lock_guard lock { mutex_ };
    if (admissible(owner) || completed(owner))
        return true;
    if (operations_.empty())
        return false;
    // A head deferred by writeback has no worker wake left.
    const auto& head = *operations_.front();
    return (head.abandoned || head.owner == owner) &&
        !head.request && !head.sync_request && !head.host_work;
}

std::shared_ptr<FileIoOperation> FileIoQueue::completed(
    std::uint32_t owner) const
{
    const std::lock_guard lock { mutex_ };
    for (const auto& operation : operations_) {
        if ((operation->abandoned || operation->owner == owner) &&
            operation->ready() && can_progress(*operation))
            return operation;
    }
    return {};
}
std::shared_ptr<FileIoOperation> FileIoQueue::admission() const
{
    const std::lock_guard lock { mutex_ };
    return admissions_.empty() ? nullptr : admissions_.front();
}
std::shared_ptr<FileIoOperation> FileIoQueue::admissible(
    std::uint32_t owner) const
{
    const std::lock_guard lock { mutex_ };
    if (admissions_.empty())
        return nullptr;
    const auto& waiting = admissions_.front();
    if (!waiting->abandoned &&
        (waiting->owner != owner || !admits(waiting->size) ||
            (!waiting->independent_read && shared_file_writer_ && shared_file_writer_->pending()))) {
        return nullptr;
    }
    return waiting;
}
void FileIoQueue::pop(const std::shared_ptr<FileIoOperation>& operation)
{
    const std::lock_guard lock { mutex_ };
    retire(operation ? operation : operations_.front());
    start_ready();
}
void FileIoQueue::retire_front()
{
    const std::lock_guard lock { mutex_ };
    retire(operations_.front());
}
void FileIoQueue::retire(const std::shared_ptr<FileIoOperation>& operation)
{
    const auto found = std::find(operations_.begin(), operations_.end(), operation);
    for (auto& reader : readers_)
        if (reader.active == operation.get())
            reader.active = nullptr;
    bytes_ -= operation->size;
    const std::lock_guard owners { owners_mutex_ };
    operations_.erase(found);
    publish_ownership_locked();
}
void FileIoQueue::start(FileIoOperation& operation, std::unique_ptr<HostFileIo>& worker)
{
    if (operation.kind == FileIoOperation::Kind::HostCall) {
        if (!metadata_worker_)
            metadata_worker_ = std::make_unique<HostResourceController>(
                HostResourceBudget { .worker_count = 2 });
        operation.host_work = metadata_worker_->submit(
            HostWorkKind::Maintenance, std::nullopt, operation.host_call,
            std::chrono::nanoseconds::zero(), completion_wake_);
        if (!operation.host_work)
            operation.error = darwin::error::io;
    } else if (operation.kind == FileIoOperation::Kind::Synchronize) {
        if (!synchronizer_)
            synchronizer_ = std::make_unique<HostFileSynchronizer>(completion_wake_);
        operation.sync_request = synchronizer_->synchronize(
            operation.description->host_descriptor());
    } else {
        if (operation.mapping_identity)
            operation.writeback_revision =
                operation.mapping_identity->writeback_revision.load(
                    std::memory_order_acquire);
        if (!worker)
            worker = std::make_unique<HostFileIo>(completion_wake_);
        const auto position = operation.position.value_or(operation.cursor);
        if (operation.admit_write) {
            operation.error = operation.admit_write(position, operation.input.size());
            if (operation.error)
                return;
        }
        operation.request = worker->submit(
            operation.description->host_descriptor(), position,
            std::move(operation.input),
            operation.kind == FileIoOperation::Kind::Write, operation.append);
    }
}
void FileIoQueue::start_ready()
{
    const std::lock_guard lock { mutex_ };
    bool read_prefix = true;
    for (const auto& entry : operations_) {
        auto& operation = *entry;
        // An unresolved getattrlist can only overlap other reads. An opaque
        // mutation stays a barrier even if its first host phase has finished.
        read_prefix &= operation.kind == FileIoOperation::Kind::Read || operation.read_only_host_call;
        if (operation.committed || operation.cancelled || operation.error ||
            operation.request || operation.sync_request || operation.host_work ||
            !can_progress(operation))
            continue;
        if (operation.independent_read) {
            auto slot = std::ranges::find(readers_, nullptr, &Reader::active);
            if (slot == readers_.end())
                continue;
            start(operation, slot->worker);
            slot->active = &operation;
        } else if (entry == operations_.front() || read_prefix) {
            start(operation, io_);
        }
    }
}
void FileIoQueue::repeat_write(FileIoOperation& operation)
{
    const std::lock_guard lock { mutex_ };
    const auto offset = operation.request->offset();
    auto bytes = operation.request->take_bytes();
    operation.writeback_revision =
        operation.mapping_identity->writeback_revision.load(
            std::memory_order_acquire);
    operation.request = io_->submit(operation.description->host_descriptor(),
        offset, std::move(bytes), true, false);
}
void FileIoQueue::cancel(const std::shared_ptr<FileIoOperation>& operation)
{
    const std::lock_guard lock { mutex_ };
    // Issued requests own their host buffers until normal completion.
    if (operation->committed || operation->request || operation->sync_request || operation->host_work)
        return;
    retire(operation);
    operation->error = darwin::error::operation_canceled;
    operation->committed = true;
    operation->description.reset();
    operation->mapping_identity.reset();
    operation->input = std::vector<std::byte> { };
    start_ready();
}
void FileIoQueue::abandon(std::uint32_t owner)
{
    const std::lock_guard lock { mutex_ };
    for (const auto* list : { &operations_, &admissions_ })
        for (const auto& operation : *list)
            if (operation->owner == owner) {
                operation->abandoned = true;
                if (!operation->request && !operation->sync_request &&
                    !operation->host_work)
                    operation->cancelled = true;
            }
}
bool FileIoQueue::owns_multiple(std::uint32_t owner, bool concurrent) const
{
    std::unique_lock lock { owners_mutex_, std::defer_lock };
    if (!concurrent)
        lock.lock();
    else if (!lock.try_lock())
        return true;
    for (const auto* list : { &operations_, &admissions_ })
        if (std::any_of(
                list->begin(), list->end(), [owner](const auto& operation) {
                    return operation->owner == owner;
                }))
            return true;
    return false;
}
} // namespace ilemu
