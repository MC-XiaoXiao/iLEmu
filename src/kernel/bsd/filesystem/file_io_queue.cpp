// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/file_io.hpp"
#include <algorithm>

namespace ilemu {
bool FileIoOperation::ready() const
{
    return cancelled || error ||
           (host_work ? host_work->finished()
            : sync_request ? sync_request->result().has_value()
                         : request && request->ready());
}
bool FileIoQueue::admits(std::size_t size) const
{
    const std::lock_guard lock { mutex_ };
    return operations_.size() < maximum_operations &&
           size <= maximum_bytes - bytes_;
}
void FileIoQueue::push(std::shared_ptr<FileIoOperation> operation)
{
    const std::lock_guard lock { mutex_ };
    stage(std::move(operation));
    if (operations_.size() == 1)
        start();
}
void FileIoQueue::stage(std::shared_ptr<FileIoOperation> operation)
{
    const std::lock_guard lock { mutex_ };
    const auto size = operation->size;
    {
        const std::lock_guard owners { owners_mutex_ };
        operations_.push_back(std::move(operation));
        publish_size_locked();
    }
    bytes_ += size;
}
std::shared_ptr<FileIoOperation> FileIoQueue::front() const
{
    const std::lock_guard lock { mutex_ };
    return operations_.empty() ? nullptr : operations_.front();
}
std::shared_ptr<FileIoOperation> FileIoQueue::completed(
    std::uint32_t owner) const
{
    const std::lock_guard lock { mutex_ };
    if (operations_.empty())
        return nullptr;
    const auto& operation = operations_.front();
    if ((!operation->abandoned && operation->owner != owner) ||
        !operation->ready()) {
        return nullptr;
    }
    return operation;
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
        (waiting->owner != owner || !admits(waiting->size))) {
        return nullptr;
    }
    return waiting;
}
void FileIoQueue::pop()
{
    const std::lock_guard lock { mutex_ };
    retire_front();
    if (!operations_.empty())
        start();
}
void FileIoQueue::retire_front()
{
    const std::lock_guard lock { mutex_ };
    bytes_ -= operations_.front()->size;
    {
        const std::lock_guard owners { owners_mutex_ };
        operations_.pop_front();
        publish_size_locked();
    }
}
void FileIoQueue::start()
{
    if (shared_file_writer_ && shared_file_writer_->pending())
        return;
    auto& operation = *operations_.front();
    if (operation.cancelled || operation.error)
        return;
    if (operation.kind == FileIoOperation::Kind::HostCall) {
        if (!metadata_worker_)
            metadata_worker_ = std::make_unique<HostResourceController>();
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
        if (!io_)
            io_ = std::make_unique<HostFileIo>(completion_wake_);
        const auto position = operation.position.value_or(operation.cursor);
        if (operation.admit_write) {
            operation.error = operation.admit_write(position, operation.input.size());
            if (operation.error)
                return;
        }
        operation.request = io_->submit(
            operation.description->host_descriptor(), position,
            std::move(operation.input),
            operation.kind == FileIoOperation::Kind::Write, operation.append);
    }
}
void FileIoQueue::start_ready()
{
    const std::lock_guard lock { mutex_ };
    if (!operations_.empty() && !operations_.front()->committed &&
        !operations_.front()->request && !operations_.front()->sync_request &&
        !operations_.front()->host_work)
        start();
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
    const auto found =
        std::find(operations_.begin(), operations_.end(), operation);
    const auto first = found == operations_.begin();
    bytes_ -= operation->size;
    {
        const std::lock_guard owners { owners_mutex_ };
        operations_.erase(found);
        publish_size_locked();
    }
    operation->error = darwin::error::operation_canceled;
    operation->committed = true;
    operation->description.reset();
    operation->mapping_identity.reset();
    operation->input = std::vector<std::byte> { };
    if (first && !operations_.empty())
        start();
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
bool FileIoQueue::owns(std::uint32_t owner) const
{
    if (empty())
        return false;
    const std::lock_guard lock { owners_mutex_ };
    return owns_locked(owner);
}
bool FileIoQueue::owns_concurrent(std::uint32_t owner) const
{
    if (empty())
        return false;
    const std::unique_lock lock { owners_mutex_, std::try_to_lock };
    return !lock.owns_lock() || owns_locked(owner);
}
bool FileIoQueue::owns_locked(std::uint32_t owner) const
{
    for (const auto* list : { &operations_, &admissions_ })
        if (std::any_of(
                list->begin(), list->end(), [owner](const auto& operation) {
                    return operation->owner == owner;
                }))
            return true;
    return false;
}
} // namespace ilemu
