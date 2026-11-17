// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/file_io.hpp"
#include <algorithm>

namespace ilemu {
bool FileIoQueue::admits(std::size_t size) const
{
    return operations_.size() < maximum_operations &&
           size <= maximum_bytes - bytes_;
}
void FileIoQueue::push(std::shared_ptr<FileIoOperation> operation)
{
    begin_activity();
    bytes_ += operation->size;
    operations_.push_back(std::move(operation));
    if (operations_.size() == 1)
        start();
}
std::shared_ptr<FileIoOperation> FileIoQueue::front() const
{
    return operations_.empty() ? nullptr : operations_.front();
}
std::shared_ptr<FileIoOperation> FileIoQueue::admission() const
{
    return admissions_.empty() ? nullptr : admissions_.front();
}
void FileIoQueue::pop()
{
    bytes_ -= operations_.front()->size;
    operations_.pop_front();
    advance();
    if (!operations_.empty())
        start();
}
void FileIoQueue::start()
{
    if (blocked_by_writeback())
        return;
    advance();
    auto& operation = *operations_.front();
    if (operation.cancelled || operation.error) {
        host_ready_ = true;
        return;
    }
    if (operation.kind == FileIoOperation::Kind::HostCall) {
        if (!metadata_worker_)
            metadata_worker_ = std::make_unique<HostResourceController>();
        operation.host_work = metadata_worker_->submit(
            HostWorkKind::Maintenance, std::nullopt, operation.host_call);
        if (!operation.host_work)
            operation.error = darwin::error::io;
    } else if (operation.kind == FileIoOperation::Kind::Synchronize) {
        if (!synchronizer_)
            synchronizer_ = std::make_unique<HostFileSynchronizer>();
        operation.sync_request = synchronizer_->synchronize(
            operation.description->host_descriptor());
    } else {
        if (operation.mapping_identity)
            operation.writeback_revision =
                operation.mapping_identity->writeback_revision.load(
                    std::memory_order_acquire);
        if (!io_)
            io_ = std::make_unique<HostFileIo>();
        const auto position = operation.position.value_or(operation.cursor);
        if (operation.admit_write) {
            operation.error = operation.admit_write(position, operation.input.size());
            if (operation.error) {
                host_ready_ = true;
                return;
            }
        }
        operation.request = io_->submit(
            operation.description->host_descriptor(), position,
            std::move(operation.input),
            operation.kind == FileIoOperation::Kind::Write, operation.append);
    }
    subscribe_host();
}
void FileIoQueue::start_ready()
{
    if (!operations_.empty() && !host_ready_ && !operations_.front()->committed &&
        !operations_.front()->request && !operations_.front()->sync_request &&
        !operations_.front()->host_work)
        start();
}
void FileIoQueue::continue_host()
{
    host_ready_ = false;
    start();
}
void FileIoQueue::repeat_write(FileIoOperation& operation)
{
    const auto offset = operation.request->offset();
    auto bytes = operation.request->take_bytes();
    operation.writeback_revision =
        operation.mapping_identity->writeback_revision.load(
            std::memory_order_acquire);
    operation.request = io_->submit(operation.description->host_descriptor(),
        offset, std::move(bytes), true, false);
    advance();
    subscribe_host();
}
void FileIoQueue::cancel(const std::shared_ptr<FileIoOperation>& operation)
{
    const auto found =
        std::find(operations_.begin(), operations_.end(), operation);
    const auto first = found == operations_.begin();
    bytes_ -= operation->size;
    operations_.erase(found);
    operation->error = darwin::error::operation_canceled;
    operation->complete();
    operation->description.reset();
    operation->mapping_identity.reset();
    operation->input = std::vector<std::byte> { };
    if (first) {
        advance();
        if (!operations_.empty())
            start();
    }
    finish_service();
}
void FileIoQueue::abandon(std::uint32_t owner)
{
    for (const auto* list : { &operations_, &admissions_ })
        for (const auto& operation : *list)
            if (operation->owner == owner) {
                operation->abandoned = true;
                if (!operation->request && !operation->sync_request &&
                    !operation->host_work)
                    operation->cancelled = true;
            }
}
void FileIoQueue::advance()
{
    ++generation_;
    host_ready_ = false;
    writer_waiting_ = false;
}
void FileIoQueue::subscribe_host()
{
    auto& operation = *operations_.front();
    const HostCompletionToken token { 0, generation_ };
    if (operation.error)
        host_ready_ = true;
    else if (operation.host_work)
        operation.host_work->subscribe(completions_, token);
    else if (operation.sync_request)
        operation.sync_request->subscribe(completions_, token);
    else
        operation.request->subscribe(completions_, token);
}
void FileIoQueue::service_completions()
{
    if (!completions_->pending())
        return;
    for (const auto token : completions_->take()) {
        if (token.generation != generation_)
            continue;
        if (token.processor == 0)
            host_ready_ = true;
        else {
            assert(token.processor == 1);
            writer_waiting_ = false;
        }
    }
}
bool FileIoQueue::blocked_by_writeback()
{
    if (writer_waiting_)
        return true;
    writer_waiting_ = shared_file_writer_ && shared_file_writer_->subscribe_pending(
        completions_, { 1, generation_ });
    return writer_waiting_;
}
bool FileIoQueue::needs_service(std::uint32_t owner) const
{
    if (completions_->pending())
        return true;
    if (writer_waiting_)
        return false;
    if (!admissions_.empty()) {
        const auto& operation = *admissions_.front();
        if (operation.abandoned || (operation.owner == owner && admits(operation.size)))
            return true;
    }
    if (operations_.empty())
        return false;
    const auto& operation = *operations_.front();
    return (operation.owner == owner || operation.abandoned) &&
        (host_ready_ || operation.cancelled);
}
void FileIoQueue::begin_activity()
{
    if (idle_published_) {
        idle_event_.reset();
        idle_published_ = false;
    }
}
bool FileIoQueue::subscribe_pending(const std::shared_ptr<HostCompletionQueue>& queue,
    HostCompletionToken token)
{
    if (empty())
        return false;
    if (!idle_event_)
        idle_event_ = std::make_unique<HostCompletionSource>();
    idle_event_->subscribe(queue, token);
    return true;
}
void FileIoQueue::finish_service()
{
    if (empty() && idle_event_ && !idle_published_) {
        idle_published_ = true;
        idle_event_->complete();
    }
}
} // namespace ilemu
