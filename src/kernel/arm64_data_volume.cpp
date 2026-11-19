// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/hfs_disk_device.hpp"
#include "bsd/posix_shared_memory.hpp"
#include "bsd/support.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <span>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ilemu {
namespace {

    namespace error = darwin::error;
    namespace flags = darwin::open_flag;
    constexpr std::uint32_t readonly_filesystem = 30;
    constexpr std::uint32_t cross_device_link = 18;
    constexpr std::uint32_t symlink_loop = 62;
    constexpr std::uint32_t open_no_follow = 0x0100;
    constexpr std::uint32_t open_directory = 0x100000;
    constexpr std::uint32_t mount_read_only = 1;
    constexpr std::size_t pathname_size = 1024;
    constexpr std::size_t maximum_io_size = bsd_support::maximum_io;

    std::int32_t signed_word(std::uint64_t value)
    {
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value));
    }

    std::uint32_t file_error(int code = errno)
    {
        switch (code) {
        case EPERM:
            return error::operation_not_permitted;
        case EINTR:
            return error::interrupted;
        case EBADF:
            return error::bad_file_descriptor;
        case EFBIG:
            return 27;
        case EAGAIN:
            return error::would_block;
        case EBUSY:
            return error::device_busy;
        case ELOOP:
            return symlink_loop;
        case EMFILE:
            return error::too_many_open_files;
        case ENAMETOOLONG:
            return error::name_too_long;
        case EOVERFLOW:
            return error::value_too_large;
        case ESPIPE:
            return error::illegal_seek;
        default:
            return bsd_support::darwin_filesystem_error(
                { code, std::generic_category() });
        }
    }

    class Descriptor {
    public:
        explicit Descriptor(int fd = -1)
            : fd_(fd)
        {
        }
        ~Descriptor() { reset(-1); }
        Descriptor(Descriptor&& other) noexcept
            : fd_(other.release())
        {
        }
        Descriptor& operator=(Descriptor&& other) noexcept
        {
            reset(other.release());
            return *this;
        }
        [[nodiscard]] int get() const { return fd_; }
        [[nodiscard]] explicit operator bool() const { return fd_ >= 0; }
        [[nodiscard]] int release() { return std::exchange(fd_, -1); }
        void reset(int fd)
        {
            if (fd_ >= 0) {
                const auto saved_error = errno;
                ::close(fd_);
                errno = saved_error;
            }
            fd_ = fd;
        }

    private:
        int fd_;
    };

    bool valid_hfs_partition(int fd)
    {
        // A raw HFS+/HFSX partition stores its big-endian volume header at
        // byte 1024. Use the actual image length for the BSD media geometry.
        using bsd::hfs_disk::sector_size;
        struct stat status { };
        if (::fstat(fd, &status) < 0 || !S_ISREG(status.st_mode) ||
            status.st_size < 3 * sector_size || status.st_size % sector_size)
            return false;

        std::array<std::uint8_t, sector_size> header { };
        if (::pread(fd, header.data(), header.size(), 2 * sector_size) !=
            static_cast<ssize_t>(header.size()))
            return false;
        const auto big_endian_word = [&](std::size_t offset) {
            return (std::uint32_t { header[offset] } << 24U) |
                   (std::uint32_t { header[offset + 1U] } << 16U) |
                   (std::uint32_t { header[offset + 2U] } << 8U) |
                   header[offset + 3U];
        };
        const auto signature_and_version = big_endian_word(0);
        if (signature_and_version != 0x482b0004U &&
            signature_and_version != 0x48580005U)
            return false;
        const auto block_size = big_endian_word(40);
        const auto blocks = big_endian_word(44);
        return block_size >= sector_size && std::has_single_bit(block_size) &&
               blocks != 0 &&
               std::uint64_t { block_size } * blocks <=
                   static_cast<std::uint64_t>(status.st_size);
    }

    struct AnchoredPath {
        Descriptor parent;
        std::filesystem::path name;
    };

    // All mutating system calls use a directory fd rooted inside the selected
    // firmware. O_NOFOLLOW protects each component after guest symlink
    // resolution.
    std::optional<AnchoredPath> anchor_path(
        const std::filesystem::path& root, const std::filesystem::path& host)
    {
        constexpr auto directory_flags =
            O_PATH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC;
        auto relative = host.lexically_relative(root);
        if (relative.empty() || relative.is_absolute() ||
            relative.filename().empty()) {
            errno = EACCES;
            return std::nullopt;
        }
        Descriptor parent(::open(root.c_str(), directory_flags));
        if (!parent)
            return std::nullopt;
        for (const auto& component : relative.parent_path()) {
            if (component == "..") {
                errno = EACCES;
                return std::nullopt;
            }
            Descriptor next(
                ::openat(parent.get(), component.c_str(), directory_flags));
            if (!next)
                return std::nullopt;
            parent = std::move(next);
        }
        if (relative.filename() == "..") {
            errno = EACCES;
            return std::nullopt;
        }
        return AnchoredPath { std::move(parent), relative.filename() };
    }

    int open_flags(std::uint32_t guest_flags)
    {
        int result = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        const auto access = guest_flags & flags::access_mode;
        result |= access == flags::read_write   ? O_RDWR
                  : access == flags::write_only ? O_WRONLY
                                                : O_RDONLY;
        if ((guest_flags & flags::create) != 0)
            result |= O_CREAT;
        if ((guest_flags & flags::exclusive) != 0)
            result |= O_EXCL;
        if ((guest_flags & flags::truncate) != 0 && access != flags::read_only)
            result |= O_TRUNC;
        if ((guest_flags & flags::append) != 0)
            result |= O_APPEND;
        if ((guest_flags & flags::synchronize) != 0)
            result |= O_SYNC;
        if ((guest_flags & flags::data_synchronize) != 0)
            result |= O_DSYNC;
        if ((guest_flags & open_directory) != 0)
            result |= O_DIRECTORY;
        return result;
    }

} // namespace

bool Arm64DarwinKernel::writable_guest_path(
    const std::filesystem::path& host) const
{
    if (host.empty())
        return false;
    const auto relative = host.lexically_relative(rootfs_ / "private/var");
    if (relative.empty() || *relative.begin() == "..")
        return false;
    const auto& volume = hfs_volumes_.for_host_path(host);
    return volume.mount_point == "/private/var" &&
           (volume.mount_flags & mount_read_only) == 0;
}

// The data tree uses the same storage convention as FirmwareStorage: host
// owner access keeps it usable, and HFS metadata carries guest mode and owner.
void Arm64DarwinKernel::create_file_metadata(const std::filesystem::path& host,
    int descriptor, std::uint32_t type, std::uint32_t mode)
{
    const auto metadata = hfs_metadata_.query(host, true, false, descriptor);
    if (!metadata)
        return;
    const auto timestamp =
        bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    auto& update =
        shared_state_->hfs_metadata_overrides[metadata->host_identity];
    update.observe(*metadata);
    update.mode = type | (mode & ~process_->file_creation_mask & 07777U);
    update.owner = process_->effective_uid;
    update.group = process_->effective_gid;
    update.creation_time = timestamp;
    update.modification_time = timestamp;
    update.change_time = timestamp;
    static_cast<void>(
        hfs::MetadataProvider::persist_override(*metadata, update));
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::open(const Arguments& args)
{
    const auto path = memory_.read_c_string(args[0], pathname_size);
    if (!path)
        return ReturnValue::failure(error::bad_address);
    return open_path(*path, static_cast<std::uint32_t>(args[1]),
        static_cast<std::uint32_t>(args[2]));
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::open_path(
    std::string_view path, std::uint32_t guest_flags, std::uint32_t mode,
    int target_fd)
{
    if (path.empty())
        return ReturnValue::failure(error::no_entry);
    const auto access = guest_flags & flags::access_mode;
    if (access == flags::access_mode)
        return ReturnValue::failure(error::invalid_argument);
    const auto fd = target_fd < 0 ? available_descriptor() : target_fd;
    if (fd < 0 ||
        static_cast<std::uint64_t>(fd) >=
            process_->resource_limits[darwin::resource::open_files].current)
        return ReturnValue::failure(error::too_many_open_files);

    const std::scoped_lock filesystem_lock { shared_state_->filesystem_mutex };
    const bool exclusive = (guest_flags & (flags::create | flags::exclusive)) ==
                           (flags::create | flags::exclusive);
    const auto host = resolve_guest_path(
        path, (guest_flags & open_no_follow) == 0 && !exclusive);
    if (host.empty())
        return ReturnValue::failure(error::permission_denied);
    {
        const std::scoped_lock socket_lock { shared_state_->socket_mutex };
        if (shared_state_->unix_socket_nodes.contains(host.generic_string())) {
            if (exclusive)
                return ReturnValue::failure(error::file_exists);
            return ReturnValue::failure((guest_flags & open_directory) != 0
                                            ? error::not_directory
                                            : error::operation_not_supported);
        }
    }
    const auto guest =
        ("/" / host.lexically_relative(rootfs_)).lexically_normal();
    const auto lock_kind = (guest_flags & flags::exclusive_lock) != 0
                               ? std::optional { bsd::AdvisoryLockKind::Exclusive }
                           : (guest_flags & flags::shared_lock) != 0
                               ? std::optional { bsd::AdvisoryLockKind::Shared }
                               : std::nullopt;
    const bool truncate_after_lock =
        lock_kind && (guest_flags & flags::truncate) != 0;
    const auto host_flags =
        open_flags(guest_flags) & ~(truncate_after_lock ? O_TRUNC : 0);
    const bool writes =
        access != flags::read_only || (guest_flags & flags::truncate) != 0;
    const bool creates = (guest_flags & flags::create) != 0;
    const bool virtual_null = guest == "/dev/null" || guest == "/dev/console";
    const bool virtual_random =
        guest == "/dev/random" || guest == "/dev/urandom";
    auto where = host;
    Descriptor descriptor;
    bool filesystem_vnode = false;
    if (const auto disk = bsd::hfs_disk::partition(guest.generic_string());
        disk && hfs_volumes_.for_mounted_device(disk->block_name())
                        .mounted_device == disk->block_name()) {
        if (exclusive)
            return ReturnValue::failure(error::file_exists);
        if ((guest_flags & open_directory) != 0)
            return ReturnValue::failure(error::not_directory);
        if (writes)
            return ReturnValue::failure(readonly_filesystem);
        bool wheel = process_->effective_uid == 0;
        for (std::uint32_t index = 0; !wheel && index < process_->groups.count();
             ++index) {
            wheel = process_->groups.at(index, process_->effective_gid) == 0;
        }
        if (!wheel)
            return ReturnValue::failure(error::permission_denied);

        where = disk->backing(rootfs_);
        descriptor.reset(::open(
            where.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (!descriptor)
            return ReturnValue::failure(
                errno == ENOENT ? error::no_such_device_or_address : file_error());
        if (!valid_hfs_partition(descriptor.get()))
            return ReturnValue::failure(error::io);
    } else if (virtual_null || virtual_random) {
        if (exclusive)
            return ReturnValue::failure(error::file_exists);
        if (virtual_random && writes)
            return ReturnValue::failure(error::permission_denied);
        where = virtual_null ? "/dev/null" : "/dev/urandom";
        descriptor.reset(
            ::open(where.c_str(), host_flags & ~(O_CREAT | O_EXCL | O_TRUNC)));
    } else {
        filesystem_vnode = true;
        const bool writable = writable_guest_path(host);
        if (writes && !writable)
            return ReturnValue::failure(readonly_filesystem);
        const auto anchor = anchor_path(rootfs_, host);
        if (!anchor)
            return ReturnValue::failure(file_error());
        const auto parent = anchor->parent.get();
        const auto* name = anchor->name.c_str();
        bool created = false;
        if (creates && writable) {
            descriptor.reset(::openat(parent, name, host_flags | O_EXCL, 0600));
            created = static_cast<bool>(descriptor);
            if (!created && (errno != EEXIST || exclusive))
                return ReturnValue::failure(file_error());
        }
        if (!descriptor) {
            if (creates && !writable) {
                struct stat status { };
                if (::fstatat(parent, name, &status, AT_SYMLINK_NOFOLLOW) != 0)
                    return ReturnValue::failure(
                        errno == ENOENT ? readonly_filesystem : file_error());
                if (exclusive)
                    return ReturnValue::failure(error::file_exists);
            }
            descriptor.reset(
                ::openat(parent, name, host_flags & ~(O_CREAT | O_EXCL)));
        }
        if (descriptor && (created || (host_flags & O_TRUNC) != 0)) {
            if (created)
                create_file_metadata(host, descriptor.get(), S_IFREG, mode);
            static_cast<void>(shared_state_->guest_file_generation_registry
                    ->publish_descriptor(host, descriptor.get(),
                        created ? GuestFileMutationKind::InstallReplace
                                : GuestFileMutationKind::Truncate));
        }
    }
    if (!descriptor)
        return ReturnValue::failure(file_error());

    // Resolve the vnode identity once while the descriptor and pathname agree.
    // Renames, unlinks, and descriptor transfers retain this open description.
    std::uint32_t vnode = 0;
    if (filesystem_vnode) {
        if (const auto metadata =
                hfs_metadata_.query(where, true, false, descriptor.get()))
            vnode = metadata->permanent_id;
    }
    auto description =
        shared_state_->advisory_file_locks->open(vnode, descriptor.get());
    static_cast<void>(descriptor.release());
    OpenFile opened { description, std::move(where),
        guest.generic_string(), OpenFileStatusFlags { guest_flags },
        (guest_flags & flags::close_on_exec) != 0 };
    if (lock_kind) {
        if (vnode == 0)
            return ReturnValue::failure(error::not_supported);
        if (!shared_state_->advisory_file_locks->try_acquire(
                *description, *lock_kind)) {
            if ((guest_flags & flags::non_block) != 0 || target_fd >= 0)
                return ReturnValue::failure(error::would_block);
            file_lock_waits_.emplace(current_thread_slot_,
                FileLockWait { std::move(description), *lock_kind,
                    std::move(opened), truncate_after_lock });
            thread_blocked_ = true;
            return { };
        }
    }
    return install_open_file(fd, std::move(opened), truncate_after_lock);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::install_open_file(
    int fd, OpenFile opened, bool truncate)
{
    if (truncate) {
        if (::ftruncate(opened.descriptor(), 0) < 0)
            return ReturnValue::failure(file_error());
        static_cast<void>(shared_state_->guest_file_generation_registry
                ->publish_descriptor(opened.path, opened.descriptor(),
                    GuestFileMutationKind::Truncate));
    }
    files_.insert_or_assign(fd, std::move(opened));
    forget_kevent_descriptor(fd);
    console_fds_.erase(fd);
    sockets_.erase(fd);
    kqueues_.erase(fd);
    descriptor_guards_.erase(fd);
    extra_descriptor_flags_.erase(fd);
    return { .first = static_cast<std::uint64_t>(fd) };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::flock(
    int fd, std::uint32_t operation)
{
    const auto file = files_.find(fd);
    if (file == files_.end())
        return ReturnValue::failure(valid_descriptor(fd)
                                        ? error::not_supported
                                        : error::bad_file_descriptor);
    const auto& description = file->second.description;
    if (description->permanent_file_id() == 0)
        return ReturnValue::failure(error::not_supported);
    const auto& locks = shared_state_->advisory_file_locks;
    using namespace darwin::flock_operation;
    if ((operation & unlock) != 0) {
        locks->release(*description);
        shared_state_->note_io_event_transition();
        return { };
    }
    const auto kind = (operation & exclusive) != 0
                          ? std::optional { bsd::AdvisoryLockKind::Exclusive }
                      : (operation & shared) != 0
                          ? std::optional { bsd::AdvisoryLockKind::Shared }
                          : std::nullopt;
    if (!kind)
        return ReturnValue::failure(error::bad_file_descriptor);
    if (locks->try_acquire(*description, *kind)) {
        shared_state_->note_io_event_transition();
        return { };
    }
    if ((operation & non_blocking) != 0)
        return ReturnValue::failure(error::would_block);

    // XNU drops a shared lock when a blocking upgrade has to wait.
    if (*kind == bsd::AdvisoryLockKind::Exclusive) {
        locks->release(*description);
        shared_state_->note_io_event_transition();
    }
    file_lock_waits_.emplace(current_thread_slot_,
        FileLockWait { description, *kind, std::nullopt });
    thread_blocked_ = true;
    return { };
}

void Arm64DarwinKernel::collect_ready_file_locks(
    std::vector<Arm64ThreadWake>& ready)
{
    for (auto entry = file_lock_waits_.begin(); entry != file_lock_waits_.end();) {
        auto& [slot, wait] = *entry;
        if (!shared_state_->advisory_file_locks->try_acquire(
                *wait.description, wait.kind)) {
            ++entry;
            continue;
        }
        ReturnValue result;
        if (wait.opening) {
            const auto fd = available_descriptor();
            result = fd >= 0
                         ? install_open_file(fd, std::move(*wait.opening), wait.truncate)
                         : ReturnValue::failure(error::too_many_open_files);
        }
        ready.push_back({ slot, result.error ? result.error : result.first,
            result.error != 0 });
        entry = file_lock_waits_.erase(entry);
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::fchdir(int fd)
{
    const auto file = files_.find(fd);
    if (file == files_.end()) {
        if (sockets_.contains(fd) || kqueues_.contains(fd))
            return ReturnValue::failure(error::invalid_argument);
        return ReturnValue::failure(console_fds_.contains(fd)
                                        ? error::not_directory
                                        : error::bad_file_descriptor);
    }

    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    const auto descriptor = file->second.descriptor();
    struct stat opened { };
    if (::fstat(descriptor, &opened) < 0)
        return ReturnValue::failure(file_error());
    if (!S_ISDIR(opened.st_mode))
        return ReturnValue::failure(error::not_directory);

    // Resolve the open vnode if a rename changed the name saved at open().
    std::error_code ec;
    const auto target = std::filesystem::read_symlink(
        std::filesystem::path { "/proc/self/fd" } / std::to_string(descriptor), ec);
    if (ec)
        return ReturnValue::failure(bsd_support::darwin_filesystem_error(ec));
    const auto relative = target.lexically_relative(rootfs_);
    if (relative.empty() || *relative.begin() == "..")
        return ReturnValue::failure(error::permission_denied);
    struct stat linked { };
    if (::lstat(target.c_str(), &linked) < 0)
        return ReturnValue::failure(file_error());
    if (opened.st_dev != linked.st_dev || opened.st_ino != linked.st_ino)
        return ReturnValue::failure(error::no_entry);

    if (process_->effective_uid != 0) {
        const auto metadata = hfs_metadata_.query(target, true, false, descriptor);
        const auto mode = metadata ? metadata->mode : opened.st_mode;
        const auto owner = metadata ? metadata->owner : opened.st_uid;
        const auto group = metadata ? metadata->group : opened.st_gid;
        auto search = S_IXOTH;
        if (process_->effective_uid == owner) {
            search = S_IXUSR;
        } else {
            for (std::uint32_t index = 0; index < process_->groups.count();
                 ++index) {
                if (process_->groups.at(index, process_->effective_gid) == group) {
                    search = S_IXGRP;
                    break;
                }
            }
        }
        if ((mode & static_cast<std::uint32_t>(search)) == 0)
            return ReturnValue::failure(error::permission_denied);
    }

    working_directory_ = ("/" / relative).lexically_normal();
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::disk_ioctl(
    const Arguments& args)
{
    using bsd::hfs_disk::sector_size;
    const auto file = files_.find(signed_word(args[0]));
    if (file == files_.end())
        return ReturnValue::failure(error::inappropriate_ioctl);
    const auto disk = bsd::hfs_disk::partition(file->second.guest_path);
    if (!disk || file->second.path != disk->backing(rootfs_))
        return ReturnValue::failure(error::inappropriate_ioctl);

    // XNU 2422 bsd/sys/disk.h. Image-backed media use fixed 512-byte sectors.
    bool copied;
    switch (static_cast<std::uint32_t>(args[1])) {
    case 0x20006416U: // DKIOCSYNCHRONIZECACHE
        return { }; // This descriptor cannot dirty the backing media.
    case 0x40046417U: // DKIOCISFORMATTED
        copied = memory_.write32(args[2], 1U);
        break;
    case 0x40046418U: // DKIOCGETBLOCKSIZE
    case 0x4004644dU: // DKIOCGETPHYSICALBLOCKSIZE
        copied = memory_.write32(args[2], sector_size);
        break;
    case 0x40086419U: { // DKIOCGETBLOCKCOUNT
        struct stat status { };
        if (::fstat(file->second.descriptor(), &status) < 0)
            return ReturnValue::failure(file_error());
        copied = memory_.write64(args[2], status.st_size / sector_size);
        break;
    }
    case 0x4004641dU: // DKIOCISWRITABLE
    case 0x4004644cU: // DKIOCGETFEATURES
        copied = memory_.write32(args[2], 0U);
        break;
    case 0x40086440U: // DKIOCGETMAXBLOCKCOUNTREAD
        copied = memory_.write64(args[2], maximum_io_size / sector_size);
        break;
    case 0x40086446U: // DKIOCGETMAXBYTECOUNTREAD
        copied = memory_.write64(args[2], maximum_io_size);
        break;
    default:
        return ReturnValue::failure(error::inappropriate_ioctl);
    }
    return copied ? ReturnValue { } : ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::write(int fd,
    std::uint64_t address, std::uint64_t length,
    std::optional<std::uint64_t> offset)
{
    const WriteVector vector { address, length };
    return write(fd, std::span { &vector, 1 }, length, offset);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::write_vectors(
    const Arguments& args)
{
    const auto count = static_cast<std::uint32_t>(args[2]);
    if (count == 0 || count > darwin::io::maximum_vector_count)
        return ReturnValue::failure(error::invalid_argument);
    // Darwin's user64_iovec is two 64-bit words.
    constexpr std::uint64_t length_offset = sizeof(std::uint64_t);
    constexpr std::uint64_t vector_size = 2 * length_offset;
    if (!memory_.accessible(args[1], count * vector_size, MemoryPermission::Read))
        return ReturnValue::failure(error::bad_address);

    std::vector<WriteVector> vectors;
    vectors.reserve(count);
    std::uint64_t residual = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto at = args[1] + index * vector_size;
        const auto base = memory_.read64(at);
        const auto length = memory_.read64(at + length_offset);
        if (!base || !length)
            return ReturnValue::failure(error::bad_address);
        vectors.push_back({ *base, *length });
        // XNU's uio_calculateresid excludes null bases. A null vector still
        // faults if the transfer runs into it before the residual is drained.
        if (*base == 0)
            continue;
        if (*length > maximum_io_size - residual)
            return ReturnValue::failure(error::invalid_argument);
        residual += *length;
    }
    return write(signed_word(args[0]), vectors, residual);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::write(int fd,
    std::span<const WriteVector> vectors, std::uint64_t length,
    std::optional<std::uint64_t> offset)
{
    const auto socket = sockets_.contains(fd);
    const auto file = files_.find(fd);
    const auto console = console_fds_.find(fd);
    if (!socket) {
        if (file == files_.end()) {
            if (console == console_fds_.end() || console->second == 0)
                return ReturnValue::failure(error::bad_file_descriptor);
        } else if (file->second.description->posix_shared_memory) {
            return ReturnValue::failure(error::not_supported);
        } else if ((file->second.status_flags & flags::access_mode) ==
                   flags::read_only) {
            return ReturnValue::failure(error::bad_file_descriptor);
        }
    }
    const auto guest_console = !socket &&
        (file == files_.end() || file->second.guest_path == "/dev/console");
    if (offset && (socket || guest_console))
        return ReturnValue::failure(error::illegal_seek);
    if (length > maximum_io_size ||
        (offset && *offset > static_cast<std::uint64_t>(
                                 std::numeric_limits<off_t>::max()))) {
        return ReturnValue::failure(error::invalid_argument);
    }

    // Copy the guest payload before submitting one backend write. This keeps
    // append and shared descriptor position updates atomic across vectors.
    std::vector<std::byte> bytes(static_cast<std::size_t>(length));
    std::size_t copied = 0;
    for (const auto& vector : vectors) {
        if (copied == bytes.size())
            break;
        const auto amount = static_cast<std::size_t>(
            std::min<std::uint64_t>(vector.length, bytes.size() - copied));
        const auto destination = std::span(bytes).subspan(copied, amount);
        if (!memory_.copy_out(vector.address, destination))
            return ReturnValue::failure(error::bad_address);
        copied += amount;
    }
    if (socket)
        return write_socket(fd, std::move(bytes));
    if (guest_console) {
        if (!bytes.empty()) {
            output_.write(std::string_view(
                reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        }
        return { .first = length };
    }

    const auto& opened = file->second;
    const auto host_fd = opened.descriptor();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    const bool virtual_null = opened.guest_path == "/dev/null";
    if (!virtual_null && !writable_guest_path(opened.path))
        return ReturnValue::failure(readonly_filesystem);
    ssize_t count;
    if (offset) {
        const auto status = ::fcntl(host_fd, F_GETFL);
        if (status < 0)
            return ReturnValue::failure(file_error());
        // Darwin pwrite ignores O_APPEND. Linux pwrite otherwise appends.
        if ((status & O_APPEND) != 0 &&
            ::fcntl(host_fd, F_SETFL, status & ~O_APPEND) != 0)
            return ReturnValue::failure(file_error());
        count = ::pwrite(
            host_fd, bytes.data(), bytes.size(), static_cast<off_t>(*offset));
        const auto saved_error = errno;
        if ((status & O_APPEND) != 0)
            static_cast<void>(::fcntl(host_fd, F_SETFL, status));
        errno = saved_error;
    } else {
        count = ::write(host_fd, bytes.data(), bytes.size());
    }
    if (count < 0)
        return ReturnValue::failure(file_error());
    if (count != 0 && !virtual_null) {
        static_cast<void>(
            shared_state_->guest_file_generation_registry->publish_descriptor(
                opened.path, host_fd, GuestFileMutationKind::Write));
    }
    return { .first = static_cast<std::uint64_t>(count) };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::mutate_file(
    std::uint32_t number, const Arguments& args)
{
    const bool descriptor_form =
        number == 95 || number == 123 || number == 124 || number == 201;
    const bool change_mode = number == 15 || number == 124;
    const bool change_owner = number == 16 || number == 123;
    const bool truncate = number == 200 || number == 201;
    const auto fd = signed_word(args[0]);
    const auto file = files_.find(fd);
    if (descriptor_form && file == files_.end())
        return ReturnValue::failure(error::bad_file_descriptor);
    if (descriptor_form && file->second.description->posix_shared_memory) {
        if (number != 201)
            return ReturnValue::failure(error::invalid_argument);
        return ReturnValue::failure(bsd::posix_shm::truncate(*shared_state_,
            *file->second.description->posix_shared_memory,
            file->second.status_flags, args[1], AddressSpace64::user_page_size));
    }
    if (number == 95) // fsync does not require write access to the descriptor.
        return ::fsync(file->second.descriptor()) == 0
                   ? ReturnValue { }
                   : ReturnValue::failure(file_error());

    const auto path_address = number == 57 ? args[1] : args[0];
    const auto path = descriptor_form
                          ? std::optional<std::string> { }
                          : memory_.read_c_string(path_address, pathname_size);
    if (!descriptor_form && !path)
        return ReturnValue::failure(error::bad_address);
    if (path && path->empty())
        return ReturnValue::failure(error::no_entry);

    const auto registry = shared_state_->guest_file_generation_registry;
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    const bool follows = change_mode || change_owner || truncate;
    const auto host = descriptor_form ? file->second.path
                                      : resolve_guest_path(*path, follows);
    if (host.empty())
        return ReturnValue::failure(error::permission_denied);
    const bool writable = writable_guest_path(host);

    if (number == 9 || number == 128) { // link or rename
        const auto new_guest_path =
            memory_.read_c_string(args[1], pathname_size);
        if (!new_guest_path)
            return ReturnValue::failure(error::bad_address);
        if (new_guest_path->empty())
            return ReturnValue::failure(error::no_entry);
        const auto destination = resolve_guest_path(*new_guest_path, false);
        if (destination.empty())
            return ReturnValue::failure(error::permission_denied);
        if (writable_guest_path(destination) != writable)
            return ReturnValue::failure(cross_device_link);
        if (!writable)
            return ReturnValue::failure(readonly_filesystem);
        if (host == rootfs_ / "private/var" ||
            destination == rootfs_ / "private/var")
            return ReturnValue::failure(error::device_busy);

        const auto source = anchor_path(rootfs_, host);
        if (!source)
            return ReturnValue::failure(file_error());
        const auto target = anchor_path(rootfs_, destination);
        if (!target)
            return ReturnValue::failure(file_error());
        const auto source_fd = source->parent.get();
        const auto target_fd = target->parent.get();
        const auto* source_name = source->name.c_str();
        const auto* target_name = target->name.c_str();
        if (number == 9) {
            if (::linkat(source_fd, source_name, target_fd, target_name, 0) !=
                0)
                return ReturnValue::failure(file_error());
            static_cast<void>(registry->publish(
                destination, GuestFileMutationKind::InstallReplace));
            return { };
        }

        struct stat before { };
        if (::fstatat(source_fd, source_name, &before, AT_SYMLINK_NOFOLLOW) !=
                0 ||
            ::renameat(source_fd, source_name, target_fd, target_name) != 0) {
            return ReturnValue::failure(file_error());
        }
        if (S_ISDIR(before.st_mode)) {
            registry->publish_subtree_rename(host, destination);
        } else {
            registry->publish_rename(host, destination);
        }
        return { };
    }

    if (!writable)
        return ReturnValue::failure(readonly_filesystem);
    if (number == 10 || number == 15 || number == 16) {
        const std::scoped_lock socket_lock { shared_state_->socket_mutex };
        const auto key = host.generic_string();
        auto& nodes = shared_state_->unix_socket_nodes;
        const auto socket = nodes.find(key);
        if (socket != nodes.end()) {
            const auto uid = process_->effective_uid;
            const auto gid = process_->effective_gid;
            if (number == 15)
                return ReturnValue::failure(socket->second.change_mode(
                    uid, static_cast<std::uint32_t>(args[1])));
            if (number == 16)
                return ReturnValue::failure(socket->second.change_owner(uid,
                    gid, static_cast<std::uint32_t>(args[1]),
                    static_cast<std::uint32_t>(args[2])));
            const auto parent =
                hfs_metadata_.query(host.parent_path(), true, false);
            if (!parent)
                return ReturnValue::failure(error::no_entry);
            if (uid != 0) {
                auto permissions = parent->mode;
                if (uid == parent->owner)
                    permissions >>= 6U;
                else {
                    for (std::uint32_t index = 0;
                         index < process_->groups.count(); ++index) {
                        if (process_->groups.at(index, gid) == parent->group) {
                            permissions >>= 3U;
                            break;
                        }
                    }
                }
                if ((permissions & (W_OK | X_OK)) != (W_OK | X_OK))
                    return ReturnValue::failure(error::permission_denied);
                if ((parent->mode & S_ISVTX) != 0 && uid != parent->owner &&
                    uid != socket->second.owner())
                    return ReturnValue::failure(error::operation_not_permitted);
            }
            nodes.erase(socket);
            // Open references and already queued connections remain valid.
            shared_state_->unix_listeners.erase(key);
            shared_state_->note_io_event_transition();
            return { };
        }
    }
    if (number == 201 &&
        (file->second.status_flags & flags::access_mode) == flags::read_only)
        return ReturnValue::failure(error::invalid_argument);
    if (truncate &&
        args[1] > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
        return ReturnValue::failure(error::invalid_argument);

    // Descriptor calls bind to the originally opened inode across renames.
    // Path calls anchor the final component before reading or changing it.
    Descriptor opened;
    int host_fd;
    if (descriptor_form) {
        host_fd = file->second.descriptor();
    } else {
        const auto anchor = anchor_path(rootfs_, host);
        if (!anchor)
            return ReturnValue::failure(file_error());
        const auto parent = anchor->parent.get();
        const auto* name = anchor->name.c_str();
        switch (number) {
        case 10: // unlink
        case 137: // rmdir
            if (host == rootfs_ / "private/var")
                return ReturnValue::failure(error::device_busy);
            if (::unlinkat(parent, name, number == 137 ? AT_REMOVEDIR : 0) != 0)
                return ReturnValue::failure(file_error());
            if (number == 137)
                registry->publish_subtree_remove(host);
            else
                static_cast<void>(
                    registry->publish(host, GuestFileMutationKind::Unlink));
            return { };
        case 57: { // symlink
            const auto target = memory_.read_c_string(args[0], pathname_size);
            if (!target)
                return ReturnValue::failure(error::bad_address);
            if (::symlinkat(target->c_str(), parent, name) != 0)
                return ReturnValue::failure(file_error());
            // A symlink target is resolved inside the guest namespace when
            // used.
            static_cast<void>(
                registry->publish(host, GuestFileMutationKind::InstallReplace));
            return { };
        }
        case 136: // mkdir
            if (::mkdirat(parent, name, 0700) != 0)
                return ReturnValue::failure(file_error());
            opened.reset(::openat(
                parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (opened)
                create_file_metadata(host, opened.get(), S_IFDIR,
                    static_cast<std::uint32_t>(args[1]));
            registry->publish_subtree_create(host);
            return { };
        default:
            opened.reset(::openat(parent, name,
                O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                    (truncate ? O_WRONLY : O_RDONLY)));
            if (!opened)
                return ReturnValue::failure(file_error());
            host_fd = opened.get();
        }
    }

    if (truncate) {
        if (::ftruncate(host_fd, static_cast<off_t>(args[1])) != 0)
            return ReturnValue::failure(file_error());
        static_cast<void>(registry->publish_descriptor(
            host, host_fd, GuestFileMutationKind::Truncate));
        return { };
    }

    auto metadata = hfs_metadata_.query(host, true, false, host_fd);
    if (!metadata)
        return ReturnValue::failure(error::io);
    auto& update =
        shared_state_->hfs_metadata_overrides[metadata->host_identity];
    hfs::MetadataProvider::apply_override(*metadata, update);
    const auto uid = process_->effective_uid;
    if (uid != 0 && uid != metadata->owner)
        return ReturnValue::failure(error::operation_not_permitted);
    update.observe(*metadata);
    if (change_mode) {
        update.mode = (metadata->mode & ~07777U) |
                      (static_cast<std::uint32_t>(args[1]) & 07777U);
    } else if (change_owner) {
        const auto owner = static_cast<std::uint32_t>(args[1]);
        const auto group = static_cast<std::uint32_t>(args[2]);
        if (uid != 0 && ((owner != UINT32_MAX && owner != uid) ||
                            (group != UINT32_MAX && group != metadata->group &&
                                group != process_->effective_gid))) {
            return ReturnValue::failure(error::operation_not_permitted);
        }
        if (owner != UINT32_MAX)
            update.owner = owner;
        if (group != UINT32_MAX)
            update.group = group;
        if (uid != 0)
            update.mode = metadata->mode & ~06000U;
    }
    update.change_time =
        bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    static_cast<void>(
        hfs::MetadataProvider::persist_override(*metadata, update));
    return { };
}

} // namespace ilemu
