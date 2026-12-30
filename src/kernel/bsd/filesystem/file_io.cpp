// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "../support.hpp"
#include "kernel/kernel.hpp"
#include <system_error>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#endif

namespace ilemu {
bool CompatibilityKernel::try_lane_file_read(Cpu& cpu, std::uint32_t fd, bool positioned)
{
    const auto& r = cpu.registers();
    const auto position = std::uint64_t { r[3] } | (std::uint64_t { r[4] } << 32U);
    if (positioned && position > INT64_MAX) {
        bsd_error(cpu, darwin::error::invalid_argument);
        return true;
    }
    if (const auto flags = file_status_flags_.find(fd); flags != file_status_flags_.end() &&
        (flags->second & darwin::open_flag::access_mode) == darwin::open_flag::write_only) {
        bsd_error(cpu, darwin::error::bad_file_descriptor);
        return true;
    }
    if (!r[2]) {
        bsd_success(cpu, 0);
        return true;
    }
#if defined(SYS_preadv2) && defined(RWF_NOWAIT)
    // FIFO start samples the cursor under file_io_mutex. Exclude admission
    // until the inline transfer has committed, including across dup/fork.
    const std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
    if (!admission || !shared_state_->file_io.empty())
        return false;
    auto& cursor = file_offsets_.at(fd);
    const auto guard = positioned ? std::unique_lock<std::mutex> {} : cursor.lock();
    const std::uint64_t offset = positioned ? position : static_cast<std::uint64_t>(cursor);
    // preadv2 treats -1 as an instruction to use the host descriptor cursor.
    if (offset > INT64_MAX)
        return false;
    const auto host = regular_file_open_descriptions_.at(fd)->host_descriptor();
    auto bytes = std::make_unique_for_overwrite<std::byte[]>(r[2]);
    iovec buffer { bytes.get(), r[2] };
    // Older Android libc lacks preadv2. A cold page or unsupported host
    // filesystem leaves both guest memory and the shared cursor untouched.
    const auto count = ::syscall(SYS_preadv2, host, &buffer, 1,
        static_cast<unsigned long>(offset), static_cast<unsigned long>(offset >> 32U), RWF_NOWAIT);
    if (count < 0)
        return false;
    const auto transferred = static_cast<std::uint32_t>(count);
    if (!positioned)
        cursor = offset + transferred;
    if (!memory_.copy_to_user(r[1], { bytes.get(), transferred }))
        bsd_error(cpu, darwin::error::bad_address);
    else
        bsd_success(cpu, transferred);
    return true;
#else
    return false;
#endif
}

std::shared_ptr<FileIoOperation> CompatibilityKernel::prepare_file_io(Cpu& cpu,
    std::uint32_t fd, FileIoOperation::Kind kind, std::uint32_t address,
    std::size_t size, std::optional<std::uint64_t> position,
    std::vector<GuestReadVector> vectors, bool asynchronous)
{
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    if (size > bsd_support::maximum_io ||
        (position && *position > static_cast<std::uint64_t>(INT64_MAX))) {
        bsd_error(cpu, darwin::error::invalid_argument);
        return { };
    }
    const auto file = file_descriptors_.find(fd);
    if (file == file_descriptors_.end()) {
        bsd_error(cpu, darwin::error::bad_file_descriptor);
        return { };
    }
    const auto flags =
        file_status_flags_.contains(fd)
            ? static_cast<std::uint32_t>(file_status_flags_.at(fd))
            : darwin::open_flag::read_only;
    const auto access = flags & darwin::open_flag::access_mode;
    if ((kind == FileIoOperation::Kind::Read &&
            access == darwin::open_flag::write_only) ||
        ((kind == FileIoOperation::Kind::Write ||
             (asynchronous && kind == FileIoOperation::Kind::Synchronize)) &&
            access == darwin::open_flag::read_only)) {
        bsd_error(cpu, darwin::error::bad_file_descriptor);
        return { };
    }
    if (virtual_block_descriptors_.contains(fd)) {
        if (kind == FileIoOperation::Kind::Synchronize) {
            bsd_success(cpu, 0);
            return { };
        }
        if (kind != FileIoOperation::Kind::Read || asynchronous) {
            bsd_error(cpu, darwin::error::not_supported);
            return { };
        }
        const auto cursor_lock = file_offsets_[fd].lock();
        const auto offset = position.value_or(file_offsets_[fd]);
        const auto& volume = hfs_volumes_.volume_for_path(
            file->second.lexically_relative(rootfs_).generic_string());
        const auto bytes = hfs::VolumeLayout::read_device(volume, offset, size);
        if (!bytes) {
            bsd_error(cpu, darwin::error::not_supported);
            return { };
        }
        std::size_t copied = 0;
        const auto ok = GuestReadBuffer { address, vectors }.copy(memory_, *bytes, &copied);
        if (!position)
            file_offsets_[fd] = offset + (vectors.empty() ? bytes->size() : copied);
        if (!ok)
            bsd_error(cpu, darwin::error::bad_address);
        else
            bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
        return { };
    }
    if (asynchronous && !shared_state_->file_io.can_submit(size)) {
        bsd_error(cpu, darwin::error::would_block);
        return { };
    }
    const auto description = ensure_regular_file_open_description(fd);
    if (!description) {
        bsd_error(cpu, darwin::error::bad_file_descriptor);
        return { };
    }
    auto operation = std::make_shared<FileIoOperation>();
    operation->kind = kind;
    operation->synchronous = !asynchronous;
    operation->owner = process_.pid;
    operation->descriptor = fd;
    operation->description = description;
    operation->description_identifier = description->identifier();
    operation->path = file->second;
    operation->cursor = file_offsets_[fd];
    if (kind == FileIoOperation::Kind::Write)
        operation->mapping_identity =
            shared_state_->shared_mapping_page_cache->retain_file_object(
                description->host_descriptor());
    operation->position = position;
    operation->append = kind == FileIoOperation::Kind::Write &&
                        (flags & darwin::open_flag::append) != 0 &&
                        (!position || asynchronous);
    // Native pwrite ignores O_APPEND. aio_write preserves append semantics,
    // including advancing the fileglob cursor (kern_aio.c:do_aio_write).
    if (operation->append && asynchronous)
        operation->position.reset();
    operation->address = address;
    operation->vectors = std::move(vectors);
    operation->size = size;
    const auto& mount = hfs_volumes_.for_host_path(file->second).mount_point;
    if (kind == FileIoOperation::Kind::Write && hfs_volumes_.quotas.active(mount)) {
        const auto metadata = query_hfs_metadata(file->second, true, false,
            description->host_descriptor());
        if (!metadata) {
            bsd_error(cpu, darwin::error::io);
            return {};
        }
        struct Charge { std::uint64_t before {}; std::int64_t reserved {}; };
        const auto charge = std::make_shared<Charge>();
        auto quota = hfs_volumes_.quotas;
        const auto descriptor = description->host_descriptor();
        const auto owner = metadata->owner, group = metadata->group;
        const auto state = shared_state_;
        const auto privileged = process_.effective_uid == 0;
        const auto append = operation->append;
        operation->admit_write = [=](std::uint64_t offset, std::size_t count) mutable {
            struct stat status {};
            if (::fstat(descriptor, &status) != 0)
                return darwin::error::io;
            const auto length = static_cast<std::uint64_t>(status.st_size);
            charge->before = (length + 4095U) / 4096U * 4096U;
            if (append) offset = length;
            const auto after = (std::max(length, offset + count) + 4095U) / 4096U * 4096U;
            const auto delta = static_cast<std::int64_t>(after - charge->before);
            const auto error = quota.change(mount, owner, group, delta, 0,
                privileged, static_cast<std::uint32_t>(state->clock.now() / 1'000'000'000U));
            if (!error) charge->reserved = delta;
            return error;
        };
        operation->finish_write = [=]() mutable {
            struct stat status {};
            if (::fstat(descriptor, &status) == 0) {
                const auto after = (std::uint64_t(status.st_size) + 4095U) / 4096U * 4096U;
                const auto actual = static_cast<std::int64_t>(after) - static_cast<std::int64_t>(charge->before);
                static_cast<void>(quota.change(mount, owner, group,
                    actual - charge->reserved, 0, true, static_cast<std::uint32_t>(state->clock.now() / 1'000'000'000U)));
            }
        };
    }
    if (shared_state_->file_io.can_submit(size)) {
        if (!copy_file_io_input(*operation) && !asynchronous) {
            bsd_error(cpu, operation->error);
            return { };
        }
        shared_state_->file_io.push(operation);
        // A failed asynchronous copyin has no worker to publish completion.
        // File interest may already be armed for an unrelated page read.
        if (poll_gate_.attached() && shared_state_->file_io.needs_service(process_.pid))
            invalidate_event_poll();
    } else {
        // Synchronous backpressure retains only the description, cursor and
        // user arguments. Copyin occurs after reserving payload capacity.
        shared_state_->file_io.wait(operation);
    }
    return operation;
}

bool CompatibilityKernel::copy_file_io_input(FileIoOperation& operation)
{
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    if (operation.kind == FileIoOperation::Kind::Write &&
        !operation.vectors.empty()) {
        operation.input.reserve(operation.size);
        for (const auto& vector : operation.vectors) {
            auto bytes = memory_.read_bytes(vector.address, vector.length);
            if (!bytes) {
                if (!operation.input.empty())
                    return true; // Preserve a completed writev prefix.
                operation.error = darwin::error::bad_address;
                return false;
            }
            operation.input.insert(
                operation.input.end(), bytes->begin(), bytes->end());
        }
    } else if (operation.kind == FileIoOperation::Kind::Write) {
        auto bytes = memory_.read_bytes(operation.address, operation.size);
        if (!bytes) {
            operation.error = darwin::error::bad_address;
            return false;
        }
        operation.input = std::move(*bytes);
    } else if (operation.kind == FileIoOperation::Kind::Read) {
        operation.input.resize(operation.size);
    }
    return true;
}

void CompatibilityKernel::wait_for_file_io(
    Cpu& cpu, std::shared_ptr<FileIoOperation> operation)
{
    pending_file_ios_.insert_or_assign(
        cpu.processor_id(), std::move(operation));
    process_.waiting_for_events = true;
    bsd_success(cpu, 0);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::service_file_io()
{
    auto& queue = shared_state_->file_io;
    if (queue.empty())
        return;
    // A shared snapshot can overwrite in-flight descriptor I/O. Keep commit
    // behind persistence, then use the existing revision replay for writes.
    if (shared_state_->shared_file_writer->pending())
        return;
    const bool indexed = poll_gate_.attached();
    const auto release_description = [&](FileIoOperation& operation, bool mutation) {
        // A read or failed admission can still drop the last fileglob after
        // close(2). Publish its final-close effects after releasing the reference.
        const auto& file = operation.description;
        // Regular writes publish their own registry mutation. Final close
        // publishes its own filesystem events. Only lock release and opaque
        // host calls also need to wake unrelated descriptor waiters.
        const bool shared = !indexed ||
            (mutation && operation.kind != FileIoOperation::Kind::Write) ||
            (file && file.use_count() == 1 &&
                shared_state_->advisory_file_locks->has_locks_for_close(*file));
        operation.description.reset();
        return shared;
    };
    const auto publish = [&](bool shared) {
        if (shared)
            shared_state_->note_io_event_transition();
        else
            note_local_io_event_transition_locked();
        // Both FIFO admission and deferred filesystem dispatch in another
        // task may now proceed, even if the next request completes inline.
        if (indexed)
            shared_state_->note_file_event_transition();
    };
    queue.start_ready();
    for (;;) {
        if (const auto waiting = queue.admissible(process_.pid)) {
            queue.retire_admission();
            if (waiting->abandoned || !copy_file_io_input(*waiting)) {
                waiting->committed = true;
                publish(release_description(*waiting, false));
                continue;
            }
            queue.push(waiting);
        }
        const auto operation = queue.completed(process_.pid);
        if (!operation)
            break;
        const auto host_error = operation->cancelled || operation->error ||
                operation->host_work ? 0
                                : operation->sync_request
                                    ? *operation->sync_request->result()
                                    : operation->request->error();
        if (operation->cancelled) {
            operation->error = darwin::error::operation_canceled;
        } else if (operation->error) {
            // AIO copyin faults are completion errors after accepted
            // submission.
        } else if (host_error) {
            operation->error = bsd_support::darwin_filesystem_error(
                std::error_code { host_error, std::generic_category() });
        } else if (operation->kind == FileIoOperation::Kind::HostCall) {
            if (!operation->host_complete(
                    *operation, operation->abandoned ? nullptr : &memory_)) {
                operation->host_work.reset();
                queue.start_ready();
                break;
            }
        } else if (operation->kind == FileIoOperation::Kind::Synchronize) {
            operation->result = 0;
        } else {
            if (operation->kind == FileIoOperation::Kind::Write &&
                operation->mapping_identity &&
                operation->mapping_identity->writeback_revision.load(
                    std::memory_order_acquire) !=
                    operation->writeback_revision) {
                // VM writeback may have overwritten the completed host bytes
                // while the guest kept running. Reapply the same transferred
                // range before publishing mappings/cursor/wakeup. Append keeps
                // its already-selected offset and never appends a second time.
                queue.repeat_write(*operation);
                break;
            }
            const auto& request = operation->request;
            const auto bytes = request->bytes();
            std::size_t transferred = bytes.size();
            if (operation->kind == FileIoOperation::Kind::Write) {
                const auto descriptor =
                    operation->description->host_descriptor();
                static_cast<void>(shared_state_->shared_mapping_page_cache
                        ->reflect_descriptor_write(
                            descriptor, request->offset(), bytes));
                static_cast<void>(shared_state_->guest_file_generation_registry
                        ->publish_descriptor(operation->path, descriptor,
                            GuestFileMutationKind::Write));
                if (!bytes.empty())
                    operation->description->mark_written();
            } else if (!operation->abandoned) {
                const GuestReadBuffer target { operation->address,
                    operation->vectors };
                if (!target.copy(memory_, bytes, &transferred))
                    operation->error = darwin::error::bad_address;
            }
            if (!operation->position) {
                // Scalar read historically advances by the host transfer even
                // on copyout failure; readv advances only the copied prefix.
                const auto advance =
                    operation->vectors.empty() ? bytes.size() : transferred;
                operation->cursor = request->offset() + advance;
            }
            if (!operation->error)
                operation->result = static_cast<std::int32_t>(bytes.size());
        }
        if (operation->finish_write && operation->request)
            operation->finish_write();
        operation->finish_write = {};
        operation->admit_write = {};
        operation->request.reset();
        operation->sync_request.reset();
        operation->host_work.reset();
        operation->host_call = {};
        operation->host_complete = {};
        const bool shared = release_description(*operation,
            operation->kind == FileIoOperation::Kind::Write ||
                (operation->kind == FileIoOperation::Kind::HostCall &&
                    !operation->read_only_host_call));
        operation->mapping_identity.reset();
        operation->committed = true;
        // Commit finishes the ordered file effects. The parked continuation
        // retains its result without holding up the next host transfer.
        queue.pop();
        publish(shared);
        if (!operation->abandoned && operation->notification_signal)
            static_cast<void>(deliver_signal(operation->notification_signal));
        if (operation->synchronous && !operation->abandoned)
            break;
    }
}

bool CompatibilityKernel::deliver_pending_file_io(Cpu& cpu)
{
    service_file_io();
    const auto found = pending_file_ios_.find(cpu.processor_id());
    if (found == pending_file_ios_.end())
        return false;
    if (const auto& sync = found->second->mapping_sync) {
        if (!sync->ready())
            return false;
        found->second->result = 0;
        found->second->error = sync->succeeded() ? 0U : darwin::error::io;
        found->second->committed = true;
    }
    if (!found->second->committed)
        return false;
    const auto operation = found->second;
    pending_file_ios_.erase(found);
    if (operation->error)
        bsd_error(cpu, operation->error);
    else
        bsd_success(cpu, static_cast<std::uint32_t>(operation->result));
    process_.waiting_for_events = false;
    cpu.clear_halt();
    return true;
}

void CompatibilityKernel::abandon_file_io()
{
    // The queue retains host effects and descriptions after exec/exit. A new
    // address space or recycled processor slot must never receive old copyout.
    shared_state_->file_io.abandon(process_.pid);
    pending_file_ios_.clear();
    pending_aio_suspends_.clear();
    aio_completions_.clear();
}
} // namespace ilemu
