// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "../support.hpp"
#include "mounted_volume.hpp"
#include "kernel/kernel.hpp"
#include <algorithm>
#include <cerrno>
#include <system_error>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#endif

namespace ilemu {
static bool firmware_mount(const KernelSharedState& state,
    const hfs::VolumeLayout& volumes, const std::filesystem::path& root,
    const std::filesystem::path& path)
{
    if (root.empty() || state.filesystem_renames_pending.load(std::memory_order_acquire))
        return false;
    const auto relative = path.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..")
        return false;
    const auto* mount = kernel_bsd::mounted_entry_for_host_path(root, state.mounts, path);
    return mount && (mount->flags & 1U) && (volumes.volume_for_path(relative.native()).mount_flags & 1U);
}

bool independent_firmware_read(const KernelSharedState& state,
    const hfs::VolumeLayout& volumes, const std::filesystem::path& root,
    const std::filesystem::path& path, int descriptor)
{
    // A hard link could also be reachable through a writable mount.
    struct stat target {};
    if (!firmware_mount(state, volumes, root, path) || ::fstat(descriptor, &target) ||
        !S_ISREG(target.st_mode) || target.st_nlink != 1 ||
        (!state.file_io.empty() && state.file_io.conflicts_with_read(descriptor)))
        return false;

    // FilePageCache keys live descriptor-backed mappings and pending VM
    // snapshots by device/inode. Conservatively exclude even private aliases.
    // An existing writable alias may still generate a writeback.
    const auto vnode = state.shared_mapping_page_cache->retain_file_object(descriptor);
    return vnode && vnode.use_count() == 1;
}

// Probe only already published bytes. Never open a mapping, hash a file,
// or replace RWF_NOWAIT with a blocking host read on a worker.
std::optional<std::uint32_t> CompatibilityKernel::cached_firmware_read(
    int host, const std::filesystem::path& path, std::uint64_t offset, std::span<std::byte> output) const
{
    const auto generation = file_descriptor_generation(host);
    if (!generation)
        return {};
    if (offset >= generation->file_size)
        return 0;
    const auto count = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(output.size(), generation->file_size - offset));
    const auto epoch = shared_state_->guest_file_generation_registry->mutation_generation();
    for (const auto& cached : firmware_reads_) {
        if (cached.bytes.empty() || cached.epoch != epoch || cached.generation != *generation ||
            offset < cached.offset || offset - cached.offset > cached.bytes.size() ||
            count > cached.bytes.size() - (offset - cached.offset))
            continue;
        std::copy_n(cached.bytes.data() + (offset - cached.offset), count, output.data());
        return count;
    }
    const auto identity = cached_file_identity(path, *generation);
    if (!identity)
        return {};
    // Only whole-file loader snapshots are published under the CPU layout tag.
    const auto snapshot = find_immutable_snapshot(*generation, *identity, generation->file_size,
        static_cast<std::uint64_t>(ArmArchitectureVersion::Armv7));
    if (snapshot && snapshot->size() == generation->file_size) {
        std::copy_n(snapshot->data() + offset, count, output.data());
        return count;
    }
    const auto current = shared_state_->guest_file_generation_registry->current(path);
    if (!current || current->generation != generation)
        return {};
    GuestFileBacking key { path, 0, generation->file_size };
    key.cache_path = path.native();
    key.generation = *generation;
    key.generation_revision = current->revision;
    key.content_identity = *identity;
    const auto cache = memory_.file_page_cache();
    for (std::size_t copied = 0; copied < count;) {
        const auto position = offset + copied;
        const auto within = position % guest_memory_page_size;
        const auto start = position - within;
        const auto size = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(guest_memory_page_size, generation->file_size - start));
        const auto page = cache->try_resident_private_page(key, start, size);
        if (!page || page->shared_write_tracking_enabled())
            return {};
        const auto physical = page->try_lock_instruction_read();
        if (!physical)
            return {};
        const auto length = std::min<std::size_t>(size - within, count - copied);
        std::copy_n(page->bytes().data() + within, length, output.data() + copied);
        copied += length;
    }
    // A mapped alias may have completed writeback during a multi-page
    // snapshot. Never return bytes assembled across different revisions.
    if (file_descriptor_generation(host) != generation ||
        shared_state_->guest_file_generation_registry->mutation_generation() != epoch)
        return {};
    return count;
}

bool CompatibilityKernel::try_lane_file_read(Cpu& cpu, std::uint32_t fd, bool positioned)
{
    const auto& r = cpu.registers();
    const auto position = std::uint64_t { r[3] } | (std::uint64_t { r[4] } << 32U);
    if (r[2] > bsd_support::maximum_io || (positioned && position > INT64_MAX)) {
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
    // Keep the common read allocation-free. A larger read uses bounded
    // scratch, never a guest pointer or a prefix of a longer host read.
    static thread_local std::array<std::byte, 64U * 1024U> small;
    std::unique_ptr<std::byte[]> large;
    std::span<std::byte> bytes = small;
    if (r[2] > small.size()) {
        if (r[2] > 1024U * 1024U)
            return false;
        large = std::make_unique_for_overwrite<std::byte[]>(r[2]);
        bytes = { large.get(), r[2] };
    }
    // Task -> shared namespace -> try admission -> cursor. The owner drops
    // admission before guest copyout. Queued reads sharing this cursor must
    // commit first, even when they came through a different fd or process.
    std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
    if (!admission && !admission.try_lock())
        return false;
    const auto& description = regular_file_open_descriptions_.at(fd);
    const auto host = description->host_descriptor();
    const auto& path = file_descriptors_.at(fd);
    const bool busy = !shared_state_->file_io.empty() || shared_state_->shared_file_writer->pending();
    struct stat status {};
    const auto immutable = [&] {
        // Unlike an asynchronous read, this snapshot cannot outlive
        // admission. A private mapping can itself own the resident cache
        // page, so check for actual writeback instead of counting aliases.
        return status.st_nlink == 1 && file_status_flags_.contains(fd) &&
            (file_status_flags_.at(fd) & darwin::open_flag::access_mode) == darwin::open_flag::read_only &&
            firmware_mount(*shared_state_, hfs_volumes_, rootfs_, path) &&
            !shared_state_->shared_mapping_page_cache->pending_writeback(host);
    };
    if (busy && (shared_state_->file_io.conflicts_with_read(host,
            positioned ? std::nullopt : std::optional { description->identifier() }) ||
            (shared_state_->shared_file_writer->pending() &&
                shared_state_->shared_mapping_page_cache->pending_writeback(host))))
        return false;
    auto* cursor = positioned ? nullptr : &file_offsets_.at(fd);
    auto guard = cursor ? cursor->lock() : std::unique_lock<std::mutex> {};
    const std::uint64_t offset = cursor ? static_cast<std::uint64_t>(*cursor) : position;
    if (offset > INT64_MAX)
        return false;
    std::optional<std::uint32_t> result;
#if defined(SYS_preadv2) && defined(RWF_NOWAIT)
    // EOPNOTSUPP is local to a filesystem. Never disable other mounts or
    // the resident cache. A partial NOWAIT prefix is not a regular read.
    iovec buffer { bytes.data(), r[2] };
    const auto count = ::syscall(SYS_preadv2, host, &buffer, 1,
        static_cast<unsigned long>(offset), static_cast<unsigned long>(offset >> 32U), RWF_NOWAIT);
    if (count < 0 && errno != EAGAIN && errno != EOPNOTSUPP && errno != ENOSYS && errno != EINVAL)
        return false; // Never hide an I/O or descriptor error with cached bytes.
    if (count == r[2])
        result = r[2];
    else if (count >= 0) {
        const auto generation = file_descriptor_generation(host);
        if (generation && offset + static_cast<std::uint64_t>(count) >= generation->file_size)
            result = static_cast<std::uint32_t>(count);
    }
#endif
    // Android filesystems can reject RWF_NOWAIT even at EOF. With
    // admission and the cursor pinned, a positional read at or beyond a
    // regular file's end needs no host data read, including on data mounts.
    if (!result) {
        if (::fstat(host, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0)
            return false;
        if (offset >= static_cast<std::uint64_t>(status.st_size))
            result = 0U;
    }
    if (!result && immutable()) {
        result = cached_firmware_read(host, path, offset, bytes.first(r[2]));
        if (result && shared_state_->shared_mapping_page_cache->pending_writeback(host))
            return false;
    }
    if (!result)
        return false;
    const auto transferred = *result;
    if (cursor) {
        // NOWAIT and cache probes are positional. Only the returned prefix
        // must be private, and fallback is still safe before cursor commit.
        if (transferred && !memory_.writable_private_data_range(r[1], transferred))
            return false;
        *cursor = offset + transferred;
        guard.unlock();
    }
    // The bytes and optional fileglob advance are now committed. Guest
    // copyout cannot stall other tasks' file I/O. A short pread only needs
    // its actual destination extent, and EOF touches no guest memory.
    admission.unlock();
    if (positioned && transferred && !memory_.writable_private_data_range(r[1], transferred))
        return false;
    if (transferred && !memory_.copy_to_user(r[1], bytes.first(transferred)))
        bsd_error(cpu, darwin::error::bad_address);
    else
        bsd_success(cpu, transferred);
    return true;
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
    if (kind == FileIoOperation::Kind::Read && access == darwin::open_flag::read_only &&
        description->is_regular_file() && !description->posix_shared_memory &&
        file_rename_effects_.empty() && !shared_state_->filesystem_renames_pending.load(
            std::memory_order_acquire)) {
        const auto host = description->host_descriptor();
        const bool firmware = independent_firmware_read(*shared_state_,
            hfs_volumes_, rootfs_, file->second, host);
        // A pread has no cursor effects. A synchronous read can also pass
        // unrelated operations once all older users of this fileglob retire.
        // Leave mutable AIO and its signal/completion ordering in the FIFO.
        const bool busy = !shared_state_->file_io.empty() || shared_state_->shared_file_writer->pending();
        operation->independent_read = (position && firmware) ||
            (!asynchronous && busy &&
                !shared_state_->file_io.conflicts_with_read(host,
                    position ? std::nullopt : std::optional { description->identifier() }) &&
                (!shared_state_->shared_file_writer->pending() ||
                    !shared_state_->shared_mapping_page_cache->pending_writeback(host)));
        if (firmware && !asynchronous && vectors.empty() && size && size <= 65536U) {
            operation->firmware_epoch = shared_state_->guest_file_generation_registry->mutation_generation();
            operation->firmware_generation = file_descriptor_generation(description->host_descriptor());
        }
    }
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
    const auto mount = kind == FileIoOperation::Kind::Write
        ? hfs_volumes_.for_host_path(file->second).mount_point : std::string {};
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
            // Move the worker's completed buffer only after all guest copies.
            if (operation->firmware_generation && !operation->error && !operation->abandoned && !bytes.empty() &&
                operation->firmware_epoch == shared_state_->guest_file_generation_registry->mutation_generation() &&
                file_descriptor_generation(operation->description->host_descriptor()) == operation->firmware_generation) {
                auto& slot = firmware_reads_[next_firmware_read_++ % firmware_reads_.size()];
                slot = { *operation->firmware_generation, operation->firmware_epoch,
                    request->offset(), request->take_bytes() };
            }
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
        queue.pop(operation);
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
    firmware_reads_ = {};
    pending_aio_suspends_.clear();
    aio_completions_.clear();
}
} // namespace ilemu
