// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"
#include "bsd/filesystem/fsevents.hpp"

#include "bsd/hfs_disk_device.hpp"
#include "bsd/filesystem/vnode_acl.hpp"
#include "bsd/posix_shared_memory.hpp"
#include "bsd/security/sandbox.hpp"
#include "bsd/support.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_file_sync.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_packet_filter_device.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#if defined(__linux__)
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif
#include <set>
#include <span>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ilemu {
namespace {

    using bsd::file_security::VnodeAcl;
    namespace error = darwin::error;
    namespace flags = darwin::open_flag;
    namespace pf = darwin::packet_filter;
    constexpr std::uint32_t packet_filter_mode = S_IFCHR | 0600U;

    // The control and manager nodes share one guest PF instance. Never
    // forward these ioctls to a host device.
    std::uint32_t packet_filter_ioctl(AddressSpace64& memory, pf::State& state,
        std::uint32_t command, std::uint64_t address)
    {
        switch (command) {
        case pf::ioctl_set_debug: {
            const auto level = memory.read32(address);
            if (!level)
                return error::bad_address;
            state.set_debug(*level);
            return 0;
        }
        case pf::ioctl_get_limit:
        case pf::ioctl_set_limit:
        case pf::ioctl_get_timeout:
        case pf::ioctl_set_timeout: {
            std::array<std::uint32_t, 2> request;
            if (!memory.copy_out(address, std::as_writable_bytes(std::span { request })))
                return error::bad_address;
            const auto [index, value] = request;
            const auto previous = command == pf::ioctl_get_limit ? state.get_limit(index)
                : command == pf::ioctl_set_limit ? state.set_limit(index, value)
                : command == pf::ioctl_get_timeout ? state.get_timeout(index)
                                                   : state.set_timeout(index, value);
            if (!previous)
                return error::invalid_argument;
            return memory.write32(address + 4, *previous) ? 0U : error::bad_address;
        }
        case pf::ioctl_set_interface_flag:
        case pf::ioctl_clear_interface_flag: {
            std::array<char, 40> request;
            if (!memory.copy_out(address, std::as_writable_bytes(std::span { request })))
                return error::bad_address;
            std::uint32_t value;
            std::memcpy(&value, request.data() + 36, sizeof(value));
            state.update_interface_flags({ request.data(), strnlen(request.data(), 16) },
                value, command == pf::ioctl_clear_interface_flag);
            return 0;
        }
        case 0xcc20441cU: // DIOCDELETERULE, no installed rules
        case 0xc0104405U: // DIOCGETSTARTERS, no active starter tokens
            return error::no_entry;
        default:
            return error::inappropriate_ioctl;
        }
    }

    constexpr std::uint32_t readonly_filesystem = 30;
    constexpr std::uint32_t cross_device_link = 18;
    constexpr std::uint32_t symlink_loop = 62;
    constexpr std::uint32_t open_no_follow = 0x0100;
    constexpr std::uint32_t open_directory = 0x100000;
    constexpr std::uint32_t mount_read_only = 1;
    constexpr std::size_t pathname_size = 1024;
    constexpr std::size_t maximum_io_size = bsd_support::maximum_io;
    constexpr std::uint32_t immutable_or_append = 0x0006'0006U;

    std::uint32_t read_vnode_times(const AddressSpace64& memory,
        std::uint64_t address, std::array<timespec, 2>& times)
    {
        if (address == 0)
            return 0;
        // Darwin user64_timeval has a 16-byte stride with 32-bit microseconds.
        struct UserTimeval {
            std::int64_t seconds;
            std::int32_t microseconds;
            std::uint32_t padding;
        };
        static_assert(sizeof(UserTimeval) == 16 &&
                      std::endian::native == std::endian::little);
        std::array<UserTimeval, 2> input;
        if (!memory.copy_out(address, std::as_writable_bytes(std::span { input })))
            return error::bad_address;
        for (std::size_t index = 0; index < input.size(); ++index) {
            const auto& time = input[index];
            if (time.microseconds < 0 || time.microseconds >= 1'000'000)
                return error::invalid_argument;
            if (!std::in_range<time_t>(time.seconds))
                return error::value_too_large;
            times[index] = { static_cast<time_t>(time.seconds), time.microseconds * 1000 };
        }
        return 0;
    }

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
        [[nodiscard]] std::shared_ptr<const int> share() &&
        {
            auto owner = std::make_shared<Descriptor>(std::move(*this));
            return { owner, &owner->fd_ };
        }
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

#if defined(__linux__)
    // KEEP_SIZE reservations may allocate extents past the logical EOF.
    std::optional<std::uint64_t> end_of_allocated_extents(
        int fd, std::uint64_t starting_offset)
    {
        constexpr std::uint32_t capacity = 8;
        alignas(fiemap) std::array<std::byte,
            sizeof(fiemap) + capacity * sizeof(fiemap_extent)> storage { };
        auto* request = reinterpret_cast<fiemap*>(storage.data());
        auto end = starting_offset;
        for (;;) {
            request->fm_start = end;
            request->fm_length = std::numeric_limits<std::uint64_t>::max() - end;
            request->fm_flags = FIEMAP_FLAG_SYNC;
            request->fm_extent_count = capacity;
            if (::ioctl(fd, FS_IOC_FIEMAP, request) < 0)
                return std::nullopt;
            if (request->fm_mapped_extents == 0)
                return end;
            const auto& last = request->fm_extents[request->fm_mapped_extents - 1U];
            if (last.fe_length >= std::numeric_limits<std::uint64_t>::max() - last.fe_logical ||
                last.fe_logical + last.fe_length <= end) {
                errno = EIO;
                return std::nullopt;
            }
            end = last.fe_logical + last.fe_length;
            if ((last.fe_flags & FIEMAP_EXTENT_LAST) != 0)
                return end;
        }
    }
#endif

} // namespace

std::filesystem::path Arm64DarwinKernel::linked_descriptor_path(int descriptor)
{
    std::error_code ec;
    const auto target = std::filesystem::read_symlink(
        std::filesystem::path { "/proc/self/fd" } / std::to_string(descriptor), ec);
    struct stat opened { }, linked { };
    if (ec || ::fstat(descriptor, &opened) != 0 ||
        ::lstat(target.c_str(), &linked) != 0 ||
        opened.st_dev != linked.st_dev || opened.st_ino != linked.st_ino)
        return { };
    return target;
}


bool Arm64DarwinKernel::writable_guest_path(
    const std::filesystem::path& host) const
{
    // The base is canonical. Compare whole components without allocating
    // a relative path on every read of a system-volume file.
    const auto [base, suffix] = std::mismatch(
        data_root_.begin(), data_root_.end(), host.begin(), host.end());
    if (base != data_root_.end() || (suffix != host.end() && suffix->native() == ".."))
        return false;
    const auto& volume = hfs_volumes_.for_host_path(host);
    return volume.mount_point == "/private/var" &&
           (volume.mount_flags & mount_read_only) == 0;
}

bool Arm64DarwinKernel::guest_vnode_allows(
    const hfs::Metadata& metadata, std::uint32_t mode, std::uint32_t acl_right) const
{
    const auto credentials = current_posix_identity();
    if (credentials.effective_uid == 0)
        return (mode & X_OK) == 0 || (metadata.mode & 0111U) != 0;
    const auto in_group = [&](std::uint32_t group) {
        if (credentials.effective_gid == group)
            return true;
        for (std::uint32_t index = 0; index < credentials.groups.count();
            ++index)
            if (credentials.groups.at(index, credentials.effective_gid) ==
                group)
                return true;
        return false;
    };
    const auto shift = credentials.effective_uid == metadata.owner ? 6U
                       : in_group(metadata.group)                  ? 3U
                                                                   : 0U;
    const auto missing = mode & ~(metadata.mode >> shift);
    if (!missing)
        return true;
    const auto security = named_attribute_locked(
        metadata, bsd::file_security::attribute_name, true);
    if (!security)
        return false;
    std::uint32_t requested = 0;
    if (missing & R_OK)
        requested |= acl_right ? acl_right : VnodeAcl::read_data;
    if (missing & W_OK)
        requested |= acl_right ? acl_right : VnodeAcl::write_data;
    if (missing & X_OK)
        requested |= VnodeAcl::execute;
    return requested && VnodeAcl::grants(*security, credentials.effective_uid,
                            in_group, requested);
}

std::optional<hfs::Metadata> Arm64DarwinKernel::guest_vnode_metadata_locked(
    const std::filesystem::path& host, bool follow, int descriptor,
    hfs::MetadataQueryFields fields) const
{
    auto metadata = hfs_metadata_.query(host, follow, false, descriptor, fields);
    if (metadata) {
        const auto& overrides = shared_state_->hfs_metadata_overrides;
        const auto update = overrides.find(metadata->host_identity);
        if (update != overrides.end())
            hfs::MetadataProvider::apply_override(*metadata, update->second);
    }
    return metadata;
}

Arm64DarwinKernel::SeatbeltLabel Arm64DarwinKernel::seatbelt_label() const
{
    return bsd::sandbox::active_profile(*shared_state_, pid());
}

std::uint32_t Arm64DarwinKernel::check_seatbelt_vnode(const SeatbeltLabel& label,
    std::string_view operation, const std::filesystem::path& host,
    std::optional<std::uint32_t> mode, bool known_missing) const
{
    if (!label)
        return 0;
    const auto relative = host.lexically_relative(rootfs_);
    if (!host.is_absolute() || relative.empty() || *relative.begin() == "..")
        return error::operation_not_permitted;
    const auto guest = ("/" / relative).lexically_normal().generic_string();
    return bsd::sandbox::evaluate(label, {
        .operation = operation,
        .guest_path = guest,
        .file_mode = mode ? std::optional { static_cast<std::uint16_t>(*mode) }
                          : std::nullopt,
        .known_missing_vnode = known_missing,
    });
}

std::uint32_t Arm64DarwinKernel::check_seatbelt_fd_locked(const SeatbeltLabel& label,
    std::string_view operation, const OpenFile& file) const
{
    if (!label)
        return 0;
    const auto descriptor = file.descriptor();
    if (const auto disk = bsd::hfs_disk::partition(file.guest_path);
        disk && file.path == disk->backing(rootfs_)) {
        return check_seatbelt_vnode(label, operation,
            rootfs_ / std::filesystem::path(file.guest_path).relative_path(),
            bsd::hfs_disk::node_mode);
    }
    if ((file.path == "/dev/null" &&
            (file.guest_path == "/dev/null" || file.guest_path == "/dev/console")) ||
        (file.path == "/dev/urandom" &&
            (file.guest_path == "/dev/random" || file.guest_path == "/dev/urandom"))) {
        return check_seatbelt_vnode(label, operation,
            rootfs_ / std::filesystem::path(file.guest_path).relative_path(), S_IFCHR | 0666U);
    }

    // The saved pathname may name a different vnode after rename or unlink.
    // Derive the current path from the open description and verify identity.
    const auto target = linked_descriptor_path(descriptor);
    if (target.empty())
        return error::operation_not_permitted;
    const auto metadata = guest_vnode_metadata_locked(
        target, true, descriptor, hfs::MetadataQueryFields::Stat);
    if (!metadata)
        return error::operation_not_permitted;
    return check_seatbelt_vnode(label, operation, target, metadata->mode);
}

std::uint32_t Arm64DarwinKernel::check_seatbelt_file_path_query(
    const SeatbeltLabel& label, std::string_view operation, std::string_view path) const
{
    if (path.empty())
        return error::no_entry;
    const bool reads = operation == "file-read-data";
    if (reads && path.front() != '/')
        return error::operation_not_permitted;
    const std::shared_lock lock { shared_state_->filesystem_mutex };
    const auto search = reads ? check_assumed_guest_search_locked(path)
                              : check_guest_path_search_locked(path, true);
    if (search)
        return search;
    const auto host = resolve_guest_path(path);
    if (host.empty())
        return error::permission_denied;
    if (const auto status = check_guest_search_locked(host))
        return status;
    const auto anchor = anchor_path(rootfs_, host);
    if (!anchor)
        return file_error();

    // Pin the vnode without reading its contents. The path lookup supplies
    // the HFS metadata because Linux does not support fgetxattr on O_PATH.
    const Descriptor descriptor(::openat(anchor->parent.get(),
        anchor->name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (!descriptor)
        return file_error();
    struct stat pinned { };
    if (::fstat(descriptor.get(), &pinned) != 0)
        return file_error();
    if (!S_ISREG(pinned.st_mode) && !S_ISDIR(pinned.st_mode))
        return error::operation_not_permitted;
    const auto metadata = guest_vnode_metadata_locked(host, true);
    if (!metadata || metadata->host_identity != hfs::HostIdentity {
            static_cast<std::uint64_t>(pinned.st_dev),
            static_cast<std::uint64_t>(pinned.st_ino) } ||
        linked_descriptor_path(descriptor.get()) != host)
        return error::operation_not_permitted;
    return check_seatbelt_vnode(label, operation, host, metadata->mode);
}

std::uint32_t Arm64DarwinKernel::check_guest_search_locked(
    const std::filesystem::path& host) const
{
    if (current_posix_identity().effective_uid == 0 || host == rootfs_)
        return 0;
    const auto relative = host.lexically_relative(rootfs_);
    if (relative.empty() || *relative.begin() == "..")
        return error::permission_denied;
    auto parent = rootfs_;
    for (const auto& component : relative) {
        const auto metadata = guest_vnode_metadata_locked(parent, true);
        if (!metadata)
            return error::no_entry;
        if (!S_ISDIR(metadata->mode))
            return error::not_directory;
        if (!guest_vnode_allows(*metadata, X_OK))
            return error::permission_denied;
        parent /= component;
    }
    return 0;
}

std::optional<std::vector<std::byte>> Arm64DarwinKernel::named_attribute_locked(
    const hfs::Metadata& metadata, std::string_view name, bool follow) const
{
    const auto& overrides = shared_state_->hfs_named_attribute_overrides;
    if (const auto inode = overrides.find(metadata.host_identity);
        inode != overrides.end()) {
        if (const auto found = inode->second.find(std::string { name });
            found != inode->second.end())
            return found->second;
    }
    return hfs_metadata_.named_attribute(
        metadata.host_path, name, follow, metadata.host_descriptor);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::extended_attribute(
    std::uint32_t number, const Arguments& args)
{
    using namespace darwin::extended_attribute;
    const bool setting = number == darwin::syscall::set_extended_attribute ||
                         number == darwin::syscall::set_extended_attribute_fd;
    const bool removing =
        number == darwin::syscall::remove_extended_attribute ||
        number == darwin::syscall::remove_extended_attribute_fd;
    const bool writing = setting || removing;
    // Each path-based xattr operation is followed by its fd variant.
    const bool descriptor_form = (number & 1U) != 0;
    const bool listing = number == darwin::syscall::list_extended_attributes ||
                         number == darwin::syscall::list_extended_attributes_fd;
    const auto options = static_cast<std::uint32_t>(args[listing ? 3U : removing ? 2U : 5U]);
    const auto forbidden = descriptor_form ? no_follow | no_security | no_default
                         : setting         ? ~(no_follow | create | replace)
                                           : ~no_follow;
    if ((options & forbidden) != 0 ||
        (setting && (options & (create | replace)) == (create | replace)))
        return ReturnValue::failure(error::invalid_argument);
    const bool follow = (options & no_follow) == 0;
    std::optional<std::string> path;
    if (!descriptor_form) {
        path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(error::bad_address);
        if (path->empty())
            return ReturnValue::failure(error::no_entry);
    }
    const auto hidden = [](std::string_view attribute) {
        return attribute.starts_with("hfsfuse.") ||
               attribute.starts_with("com.apple.system.");
    };
    std::optional<std::string> name;
    if (!listing) {
        name = memory_.read_c_string(args[1], maximum_name_length + 1U);
        if (!name)
            return ReturnValue::failure(memory_.accessible(
                       args[1], maximum_name_length + 1U, MemoryPermission::Read)
                    ? error::name_too_long : error::bad_address);
        if (name->empty())
            return ReturnValue::failure(error::invalid_argument);
        if (hidden(*name) && (writing || current_posix_identity().effective_uid != 0 ||
                                 *name != bsd::file_security::attribute_name))
            return ReturnValue::failure(error::operation_not_permitted);
    }
    if (setting && descriptor_form && args[3] != 0 && args[2] == 0)
        return ReturnValue::failure(error::invalid_argument);
    const OpenFile* opened = nullptr;
    if (descriptor_form) {
        const auto fd = signed_word(args[0]);
        const auto file = files_.find(fd);
        if (console_fds_.contains(fd))
            return ReturnValue::failure(error::operation_not_permitted);
        if (file == files_.end() || file->second.descriptor() < 0)
            return ReturnValue::failure(valid_descriptor(fd)
                    ? error::invalid_argument : error::bad_file_descriptor);
        opened = &file->second;
        const auto relative = opened->path.lexically_relative(rootfs_);
        // Device vnodes have no HFS extended attributes. In particular, the
        // raw partition descriptor points to a host backing image.
        if (relative.empty() || *relative.begin() == "..")
            return ReturnValue::failure(error::operation_not_permitted);
    }
    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    const auto host = opened ? opened->path : resolve_guest_path(*path, follow);
    if (host.empty())
        return ReturnValue::failure(error::permission_denied);
    if (!opened) {
        if (const auto status = check_assumed_guest_search_locked(*path, follow))
            return ReturnValue::failure(status);
        if (const auto status = check_guest_search_locked(host))
            return ReturnValue::failure(status);
    }
    const auto descriptor = opened ? opened->descriptor() : -1;
    auto linked = opened ? linked_descriptor_path(descriptor) : host;
    const auto relative = linked.lexically_relative(rootfs_);
    if (relative.empty() || *relative.begin() == "..") {
        if (opened && writing && !linked.empty())
            return ReturnValue::failure(readonly_filesystem);
        linked.clear();
    }
    const auto& live = linked.empty() ? host : linked;
    const auto metadata = guest_vnode_metadata_locked(live, follow, descriptor);
    if (!metadata)
        return ReturnValue::failure(opened ? file_error() : error::no_entry);
    const auto operation = writing ? "file-write-xattr" : "file-read-xattr";
    const auto denied = opened ? check_seatbelt_fd_locked(label, operation, *opened)
                               : check_seatbelt_vnode(label, operation, host, metadata->mode);
    if (denied)
        return ReturnValue::failure(denied);
    if (writing && (!writable_guest_path(host) || !writable_guest_path(live)))
        return ReturnValue::failure(readonly_filesystem);
    if (!guest_vnode_allows(*metadata, writing ? W_OK : R_OK,
            writing ? VnodeAcl::write_xattr : VnodeAcl::read_xattr))
        return ReturnValue::failure(error::permission_denied);

    if (listing) {
        // Read attributes from the pinned vnode even when its original path
        // has been replaced. A resource sidecar is usable only at a live link.
        const auto stored = hfs_metadata_.named_attributes(linked, follow, descriptor);
        std::set<std::string> names(stored.begin(), stored.end());
        const auto& overrides = shared_state_->hfs_named_attribute_overrides;
        if (const auto inode = overrides.find(metadata->host_identity);
            inode != overrides.end()) {
            for (const auto& [attribute, contents] : inode->second) {
                if (contents)
                    names.insert(attribute);
                else
                    names.erase(attribute);
            }
        }
        std::vector<std::byte> packed;
        for (const auto& attribute : names) {
            if (hidden(attribute))
                continue;
            const auto bytes = std::as_bytes(
                std::span { attribute.c_str(), attribute.size() + 1U });
            packed.insert(packed.end(), bytes.begin(), bytes.end());
        }
        if (args[1] == 0 || args[2] == 0)
            return { packed.size() };
        if (args[2] < packed.size())
            return ReturnValue::failure(error::result_too_large);
        return memory_.copy_to_user(args[1], packed)
                   ? ReturnValue { packed.size() }
                   : ReturnValue::failure(error::bad_address);
    }

    const bool resource = *name == resource_fork_name;
    // The sidecar representation needs a live, unique directory entry.
    // Named attributes backed by host xattrs use the inode directly.
    if (resource && opened && (linked.empty() || metadata->link_count != 1U))
        return ReturnValue::failure(error::not_supported);
    const auto existing = named_attribute_locked(*metadata, *name, follow);
    const auto position = removing ? 0U : static_cast<std::uint32_t>(args[4]);
    const auto value = removing ? 0U : args[2];
    const auto size = removing ? 0U : args[3];
    const bool size_query =
        value == 0 || size == 0 || size == UINT64_MAX || size == UINT32_MAX;
    if (position != 0 && !resource && (writing || !size_query))
        return ReturnValue::failure(error::invalid_argument);
    if (!writing) {
        if (!existing)
            return ReturnValue::failure(error::no_attribute);
        if (size_query)
            return { existing->size() };
        if (position >= existing->size())
            return { };
        const auto remaining = existing->size() - position;
        if (!resource && size < remaining)
            return ReturnValue::failure(error::result_too_large);
        const auto count = std::min<std::uint64_t>(size, remaining);
        return memory_.copy_to_user(value, std::span { *existing }.subspan(position, count))
                   ? ReturnValue { count }
                   : ReturnValue::failure(error::bad_address);
    }

    if ((metadata->flags & 0x0006'0006U) != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    if (metadata->object_type == 5U)
        return ReturnValue::failure(error::not_supported);
    if (setting && (options & create) != 0 && existing)
        return ReturnValue::failure(error::file_exists);
    if ((removing || (options & replace) != 0) && !existing)
        return ReturnValue::failure(error::no_attribute);
    if ((size != 0 && value == 0) || size > maximum_io_size)
        return ReturnValue::failure(error::invalid_argument);
    if (setting && *name == finder_info_name && size != 32U)
        return ReturnValue::failure(error::result_too_large);
    if (resource && metadata->object_type != 1U)
        return ReturnValue::failure(error::operation_not_permitted);

    std::vector<std::byte> incoming(static_cast<std::size_t>(size));
    if (!incoming.empty() && !memory_.copy_out(value, incoming))
        return ReturnValue::failure(error::bad_address);
    if (removing) {
        // Remove any legacy inline resource fork before unlinking the
        // sidecar, so it cannot reappear when the file is reopened.
        if (!hfs::MetadataProvider::persist_named_attribute(
                *metadata, *name, std::nullopt))
            return ReturnValue::failure(file_error());
        if (resource &&
            ::unlink(hfs::MetadataProvider::resource_sidecar(live).c_str()) !=
                0 &&
            errno != ENOENT)
            return ReturnValue::failure(file_error());
    } else if (resource) {
        if (position > maximum_io_size || size > maximum_io_size - position)
            return ReturnValue::failure(error::argument_list_too_long);
        auto bytes = existing.value_or(std::vector<std::byte> { });
        bytes.resize(std::max<std::size_t>(bytes.size(), position + size));
        std::copy(incoming.begin(), incoming.end(), bytes.begin() + position);
        const auto sidecar = hfs::MetadataProvider::resource_sidecar(live);
        auto temporary = sidecar.string() + ".tmp-XXXXXX";
        const auto fd = ::mkstemp(temporary.data());
        if (fd < 0)
            return ReturnValue::failure(file_error());
        std::size_t written = 0;
        while (written < bytes.size()) {
            const auto count = ::write(fd, bytes.data() + written, bytes.size() - written);
            if (count <= 0)
                break;
            written += static_cast<std::size_t>(count);
        }
        const auto closed = ::close(fd);
        if (written != bytes.size() || closed != 0 ||
            ::rename(temporary.c_str(), sidecar.c_str()) != 0) {
            static_cast<void>(::unlink(temporary.c_str()));
            return ReturnValue::failure(error::io);
        }
    } else if (!hfs::MetadataProvider::persist_named_attribute(*metadata, *name, incoming)) {
        return ReturnValue::failure(file_error());
    }

    auto& named_overrides = shared_state_->hfs_named_attribute_overrides;
    if (const auto overrides = named_overrides.find(metadata->host_identity);
        overrides != named_overrides.end()) {
        overrides->second.erase(*name);
        if (overrides->second.empty())
            named_overrides.erase(overrides);
    }
    auto& update = shared_state_->hfs_metadata_overrides[metadata->host_identity];
    update.observe(hfs_metadata_.query(live, follow, false, descriptor).value_or(*metadata));
    update.change_time = bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    if (!linked.empty()) {
        static_cast<void>(shared_state_->guest_file_generation_registry->publish_descriptor(
            linked, descriptor, GuestFileMutationKind::Metadata));
        publish_fsevent_locked(removing ? bsd::FseventType::RemoveAttribute
                                        : bsd::FseventType::SetAttribute,
            *metadata);
    }
    shared_state_->note_io_event_transition();
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::static_content_hint(int fd)
{
    const auto file = files_.find(fd);
    if (file == files_.end() || file->second.descriptor() < 0)
        return ReturnValue::failure(error::bad_file_descriptor);
    const auto& opened = file->second;
    const auto label = seatbelt_label();
    const std::shared_lock lock { shared_state_->filesystem_mutex };
    const auto relative = opened.path.lexically_relative(rootfs_);
    if (relative.empty() || *relative.begin() == "..")
        return ReturnValue::failure(error::inappropriate_ioctl);
    const auto descriptor = opened.descriptor();
    const auto linked = linked_descriptor_path(descriptor);
    const auto& host = linked.empty() ? opened.path : linked;
    const auto metadata = guest_vnode_metadata_locked(host, true, descriptor);
    if (!metadata)
        return ReturnValue::failure(error::no_entry);
    if (!S_ISREG(metadata->mode) && !S_ISDIR(metadata->mode))
        return ReturnValue::failure(error::inappropriate_ioctl);
    // Darwin's fcntl turns a failed vnode WRITE_DATA check into EBADF.
    if (!writable_guest_path(opened.path) || !writable_guest_path(host) ||
        !guest_vnode_allows(*metadata, W_OK) || (metadata->flags & 0x0006'0006U) != 0 ||
        check_seatbelt_fd_locked(label, "file-write-data", opened) != 0)
        return ReturnValue::failure(error::bad_file_descriptor);

    // Enabling or disabling the HFS SSD placement hint leaves the backing
    // filesystem's ordinary allocation policy in effect.
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::file_protection(
    std::uint32_t operation, const Arguments& args)
{
    const auto file = files_.find(signed_word(args[0]));
    if (file == files_.end() || file->second.description->posix_shared_memory ||
        file->second.description->posix_semaphore)
        return ReturnValue::failure(error::bad_file_descriptor);
    const auto& opened = file->second;
    if (opened.description->hfs_device_offset)
        return ReturnValue::failure(error::invalid_argument);
    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    const auto metadata = guest_vnode_metadata_locked(
        opened.path, true, opened.descriptor());
    if (!metadata)
        return ReturnValue::failure(error::no_entry);
    if (metadata->object_type != 1U && !S_ISDIR(metadata->mode))
        return ReturnValue::failure(error::invalid_argument);
    if (const auto status = check_seatbelt_fd_locked(label,
            operation == darwin::fcntl_command::get_protection_class
                ? "file-read-xattr" : "file-write-xattr", opened))
        return ReturnValue::failure(status);
    auto& overrides = shared_state_->hfs_metadata_overrides;
    if (operation == darwin::fcntl_command::get_protection_class)
        return { metadata->data_protection_class };

    const auto protection = static_cast<std::uint32_t>(args[2]);
    if (!writable_guest_path(opened.path) ||
        !guest_vnode_allows(*metadata, W_OK) || (metadata->flags & 0x0006'0006U) != 0)
        return ReturnValue::failure(error::bad_file_descriptor);
    const bool directory = S_ISDIR(metadata->mode);
    if ((directory && protection > 4U) ||
        (!directory && (protection == 0 || protection > 6U ||
                        (protection == 6U && metadata->data_length != 0))))
        return ReturnValue::failure(error::invalid_argument);
    hfs::MetadataOverride update;
    update.data_protection_class = protection;
    if (!hfs::MetadataProvider::persist_override(*metadata, update))
        return ReturnValue::failure(file_error());
    auto& cached = overrides[metadata->host_identity];
    cached.data_protection_class.reset();
    cached.observe(*metadata);
    cached.change_time = bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::preallocate_file(const Arguments& args)
{
    constexpr std::uint32_t allocate_contiguous = 0x02U;
    constexpr std::uint32_t allocate_all = 0x04U;
    constexpr std::uint32_t physical_eof_mode = 3U;
    constexpr std::uint32_t volume_position_mode = 4U;
    const auto found = files_.find(signed_word(args[0]));
    if (found == files_.end() || found->second.descriptor() < 0 ||
        (found->second.status_flags & flags::access_mode) == flags::read_only)
        return ReturnValue::failure(error::bad_file_descriptor);

    // Darwin fstore_t has two 32-bit fields followed by three signed off_t
    // fields. XNU copies the entire record back after VNOP_ALLOCATE.
    std::array<std::byte, 32> record { };
    if (!memory_.copy_out(args[2], record))
        return ReturnValue::failure(error::bad_address);
    std::uint32_t options, mode;
    std::int64_t offset, requested;
    std::memcpy(&options, record.data(), sizeof(options));
    std::memcpy(&mode, record.data() + 4, sizeof(mode));
    std::memcpy(&offset, record.data() + 8, sizeof(offset));
    std::memcpy(&requested, record.data() + 16, sizeof(requested));
    if ((mode == physical_eof_mode && offset != 0) ||
        (mode == volume_position_mode && offset <= 0) ||
        (mode != physical_eof_mode && mode != volume_position_mode))
        return ReturnValue::failure(error::invalid_argument);

    const auto finish = [&](std::uint32_t status, std::uint64_t bytes = 0) {
        std::memcpy(record.data() + 24, &bytes, sizeof(bytes));
        const auto copied = memory_.copy_to_user(args[2], record);
        return ReturnValue::failure(status != 0 ? status : copied ? 0U : error::bad_address);
    };
    const auto& file = found->second;
    const auto fd = file.descriptor();
    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    if (const auto status = check_seatbelt_fd_locked(label, "file-write-data", file))
        return finish(status);

    struct stat before { };
    if (::fstat(fd, &before) != 0)
        return finish(file_error());
    if (!S_ISREG(before.st_mode))
        return finish(error::is_directory);
    if (requested < 0)
        return finish(error::invalid_argument);
    if (!writable_guest_path(file.path))
        return finish(readonly_filesystem);
    if (const auto metadata = guest_vnode_metadata_locked(file.path, true, fd);
        metadata && (metadata->flags & 0x0006'0006U) != 0)
        return finish(error::operation_not_permitted);

#if defined(__linux__)
    const auto& volume = hfs_volumes_.for_host_path(file.path);
    const auto block_size = static_cast<std::uint64_t>(volume.block_size);
    const auto round_up = [block_size](std::uint64_t bytes) {
        return ((bytes + block_size - 1U) / block_size) * block_size;
    };
    const auto volume_size = block_size * volume.total_blocks;
    if (static_cast<std::uint64_t>(before.st_size) > volume_size)
        return finish(error::no_space_on_device);
    const auto physical_end = end_of_allocated_extents(
        fd, round_up(static_cast<std::uint64_t>(before.st_size)));
    if (!physical_end)
        return finish(errno == EOPNOTSUPP || errno == ENOTTY ? error::not_supported : file_error());
    if (*physical_end > volume_size)
        return finish(error::no_space_on_device);
    const auto start = round_up(*physical_end);
    const auto goal = static_cast<std::uint64_t>(requested);
    if (mode == volume_position_mode && goal < start)
        return finish(error::invalid_argument);
    const auto additional = mode == physical_eof_mode ? goal : goal - start;
    if (additional == 0)
        return finish(0);
    // The host cannot guarantee one contiguous physical extent. ENOSPC
    // permits the same unqualified retry callers use on fragmented HFS.
    if ((options & allocate_contiguous) != 0)
        return finish(error::no_space_on_device);
    const auto length = round_up(additional);
    if (start > volume_size || length > volume_size - start)
        return finish(error::no_space_on_device);
    const auto start_offset = static_cast<off_t>(start);
    const auto allocation_length = static_cast<off_t>(length);
    // F_VOLPOSMODE supplies a placement hint. The host chooses extents while
    // the guest EOF is unchanged.
    if (::fallocate(fd, FALLOC_FL_KEEP_SIZE, start_offset, allocation_length) == 0)
        return finish(0, length);
    const auto host_error = errno;
    if ((options & allocate_all) != 0 && host_error == ENOSPC)
        static_cast<void>(::fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
            start_offset, allocation_length));
    struct stat after { };
    const auto actual = ::fstat(fd, &after) == 0 && after.st_blocks > before.st_blocks
        ? std::min<std::uint64_t>(length,
              static_cast<std::uint64_t>(after.st_blocks - before.st_blocks) * 512U)
        : 0U;
    return finish(host_error == EOPNOTSUPP ? error::not_supported : file_error(host_error), actual);
#else
    return finish(error::not_supported);
#endif
}

// The data tree uses the same storage convention as FirmwareStorage: host
// owner access keeps it usable, and HFS metadata carries guest mode and owner.
bool Arm64DarwinKernel::create_file_metadata(const std::filesystem::path& host,
    int descriptor, std::uint32_t type, std::uint32_t mode,
    std::optional<std::uint32_t> protection)
{
    const auto credentials = current_posix_identity();
    const auto metadata = hfs_metadata_.query(host, true, false, descriptor);
    if (!metadata)
        return false;
    const auto timestamp =
        bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    auto& update =
        shared_state_->hfs_metadata_overrides[metadata->host_identity];
    update.observe(*metadata);
    update.mode = type | (mode & ~process_->file_creation_mask & 07777U);
    update.owner = credentials.effective_uid;
    update.group = credentials.effective_gid;
    update.creation_time = timestamp;
    update.modification_time = timestamp;
    update.change_time = timestamp;
    update.data_protection_class = protection;
    const auto persisted = hfs::MetadataProvider::persist_override(*metadata, update);
    if (!persisted && protection) {
        shared_state_->hfs_metadata_overrides.erase(metadata->host_identity);
        return false;
    }
    constexpr auto name = bsd::file_security::attribute_name;
    if (const auto parent =
            guest_vnode_metadata_locked(host.parent_path(), true)) {
        if (const auto security = named_attribute_locked(*parent, name, true)) {
            auto acl = VnodeAcl::inherit(*security, type == S_IFDIR);
            if (acl && !hfs::MetadataProvider::persist_named_attribute(
                           *metadata, name, acl))
                shared_state_->hfs_named_attribute_overrides[metadata
                        ->host_identity][name] = std::move(acl);
        }
    }
    return persisted;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::open(const Arguments& args)
{
    const auto path = memory_.read_c_string(args[0], pathname_size);
    if (!path)
        return ReturnValue::failure(error::bad_address);
    return open_path(*path, static_cast<std::uint32_t>(args[1]),
        static_cast<std::uint32_t>(args[2]));
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::open_data_protected(
    const Arguments& args)
{
    const auto flags = static_cast<std::uint32_t>(args[1]);
    constexpr std::uint32_t raw_encrypted = 1U;
    const auto protection_flags = static_cast<std::uint32_t>(args[3]);
    if ((protection_flags & ~raw_encrypted) != 0)
        return ReturnValue::failure(error::invalid_argument);
    const bool raw = (protection_flags & raw_encrypted) != 0;
    if (raw && (flags & (darwin::open_flag::access_mode |
                           darwin::open_flag::create |
                           darwin::open_flag::truncate)) != 0)
        return ReturnValue::failure(error::invalid_argument);
    const auto path = memory_.read_c_string(args[0], pathname_size);
    if (!path)
        return ReturnValue::failure(error::bad_address);
    return open_path(*path, flags, static_cast<std::uint32_t>(args[4]), -1,
        static_cast<std::uint32_t>(args[2]), raw);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::open_path(
    std::string_view path, std::uint32_t guest_flags, std::uint32_t mode,
    int target_fd, std::optional<std::uint32_t> protection, bool raw_encrypted)
{
    const auto credentials = current_posix_identity();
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

    const auto label = seatbelt_label();
    const std::scoped_lock filesystem_lock { shared_state_->filesystem_mutex };
    const bool exclusive = (guest_flags & (flags::create | flags::exclusive)) ==
                           (flags::create | flags::exclusive);
    const bool follow = (guest_flags & open_no_follow) == 0 && !exclusive;
    if (const auto status = check_assumed_guest_search_locked(path, follow))
        return ReturnValue::failure(status);
    const auto host = resolve_guest_path(
        path, follow);
    if (host.empty())
        return ReturnValue::failure(error::permission_denied);
    {
        const std::scoped_lock socket_lock { shared_state_->socket_mutex };
        if (!shared_state_->unix_socket_nodes.empty() &&
            shared_state_->unix_socket_nodes.contains(host.generic_string())) {
            if (exclusive)
                return ReturnValue::failure(error::file_exists);
            return ReturnValue::failure((guest_flags & open_directory) != 0
                                            ? error::not_directory
                                            : error::operation_not_supported);
        }
    }
    const auto guest =
        ("/" / host.lexically_relative(rootfs_)).lexically_normal();
    if (raw_encrypted) {
        if (const auto status = check_guest_search_locked(host))
            return ReturnValue::failure(status);
        const auto existing = guest_vnode_metadata_locked(host, follow);
        if (!existing)
            return ReturnValue::failure(error::no_entry);
        // Directories have no encrypted file payload. Keep their native
        // enumeration fd usable without substituting plaintext for ciphertext.
        if (!S_ISDIR(existing->mode))
            return ReturnValue::failure(error::not_supported);
        if (!guest_vnode_allows(*existing, R_OK))
            return ReturnValue::failure(error::permission_denied);
        guest_flags |= open_directory;
    }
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
    const auto check_open = [&](std::uint32_t vnode_mode) {
        if (access != flags::write_only) {
            if (const auto status = check_seatbelt_vnode(label, "file-read-data", host, vnode_mode))
                return status;
        }
        return writes ? check_seatbelt_vnode(label, "file-write-data", host, vnode_mode) : 0U;
    };
    auto where = host;
    Descriptor descriptor;
    std::shared_ptr<const int> device_descriptor;
    bool filesystem_vnode = false;
    const bool packet_filter = pf::minor_for_path(guest.native()).has_value();
    if (guest == bsd::fsevents_device_path || packet_filter) {
        if (credentials.effective_uid != 0)
            return ReturnValue::failure(error::operation_not_permitted);
        if (exclusive)
            return ReturnValue::failure(error::file_exists);
        if ((guest_flags & open_directory) != 0)
            return ReturnValue::failure(error::not_directory);
        if (const auto status = check_open(packet_filter ? packet_filter_mode : bsd::fsevents_node_mode))
            return ReturnValue::failure(status);
        OpenFile opened { shared_state_->advisory_file_locks->open(0, -1), host,
            guest.native(), OpenFileStatusFlags { guest_flags },
            (guest_flags & flags::close_on_exec) != 0 };
        return install_open_file(fd, std::move(opened), false, target_fd < 0);
    } else if (const auto disk = bsd::hfs_disk::partition(guest.native());
        disk && hfs_volumes_.for_mounted_device(disk->block_name())
                        .mounted_device == disk->block_name()) {
        if (exclusive)
            return ReturnValue::failure(error::file_exists);
        if ((guest_flags & open_directory) != 0)
            return ReturnValue::failure(error::not_directory);
        if (writes)
            return ReturnValue::failure(readonly_filesystem);
        bool wheel = credentials.effective_uid == 0;
        for (std::uint32_t index = 0; !wheel && index < credentials.groups.count();
             ++index) {
            wheel = credentials.groups.at(index, credentials.effective_gid) == 0;
        }
        if (!wheel)
            return ReturnValue::failure(error::permission_denied);
        if (const auto status = check_open(bsd::hfs_disk::node_mode))
            return ReturnValue::failure(status);

        where = disk->backing(rootfs_);
        descriptor.reset(::open(
            where.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (!descriptor && errno == ENOENT) {
            if (lock_kind)
                return ReturnValue::failure(error::not_supported);
            auto description = shared_state_->advisory_file_locks->open(0, -1);
            description->hfs_device_offset = 0;
            OpenFile opened { std::move(description), where, guest.generic_string(),
                OpenFileStatusFlags { guest_flags }, (guest_flags & flags::close_on_exec) != 0 };
            return install_open_file(fd, std::move(opened), false, target_fd < 0);
        }
        if (!descriptor)
            return ReturnValue::failure(file_error());
        if (!valid_hfs_partition(descriptor.get()))
            return ReturnValue::failure(error::io);
    } else if (virtual_null || virtual_random) {
        if (exclusive)
            return ReturnValue::failure(error::file_exists);
        if (virtual_random && writes)
            return ReturnValue::failure(error::permission_denied);
        if (const auto status = check_open(S_IFCHR | 0666U))
            return ReturnValue::failure(status);
        where = virtual_null ? "/dev/null" : "/dev/urandom";
        const auto device_flags = host_flags & ~(O_CREAT | O_EXCL | O_TRUNC);
        // launchd typically redirects three streams per job to /dev/null.
        // Share only the stateless host handle, never the guest fileglob.
        if (virtual_null && !(device_flags & (O_DIRECTORY | O_APPEND | O_SYNC | O_DSYNC))) {
            auto& cached = shared_state_->null_device_descriptors.at(access);
            device_descriptor = cached.lock();
            if (!device_descriptor) {
                descriptor.reset(::open(where.c_str(), device_flags));
                if (!descriptor)
                    return ReturnValue::failure(file_error());
                device_descriptor = std::move(descriptor).share();
                cached = device_descriptor;
            }
        } else {
            descriptor.reset(::open(where.c_str(), device_flags));
        }
    } else {
        filesystem_vnode = true;
        const bool writable = writable_guest_path(host);
        if (writes && !writable) {
            // A non-creating open must first find the vnode. In particular,
            // absent device nodes report ENOENT even on a read-only root.
            if (!creates) {
                const auto anchor = anchor_path(rootfs_, host);
                if (!anchor)
                    return ReturnValue::failure(file_error());
                struct stat status { };
                if (::fstatat(anchor->parent.get(), anchor->name.c_str(),
                        &status, AT_SYMLINK_NOFOLLOW) != 0)
                    return ReturnValue::failure(file_error());
            }
            return ReturnValue::failure(readonly_filesystem);
        }
        std::optional<std::uint32_t> creation_class;
        const bool determine_protection = protection && !raw_encrypted;
        if (determine_protection || assumed_thread_ids_.contains(current_thread_slot_)) {
            if (const auto status = check_guest_search_locked(host))
                return ReturnValue::failure(status);
            if (const auto existing = guest_vnode_metadata_locked(host, follow)) {
                if (exclusive)
                    return ReturnValue::failure(error::file_exists);
                const auto permissions = (access != flags::write_only ? R_OK : 0U) |
                                         (writes ? W_OK : 0U);
                if (!guest_vnode_allows(*existing, permissions))
                    return ReturnValue::failure(error::permission_denied);
            } else if (creates && writable) {
                const auto directory = guest_vnode_metadata_locked(host.parent_path(), true);
                if (!directory)
                    return ReturnValue::failure(error::no_entry);
                if (!guest_vnode_allows(*directory, W_OK | X_OK))
                    return ReturnValue::failure(error::permission_denied);
                if (determine_protection) {
                    const auto inherited = directory->data_protection_class;
                    // Darwin 13 HFS inherits the directory class, then the
                    // volume default (class D) when the caller supplied none.
                    creation_class = *protection >= 1U && *protection <= 6U
                                         ? *protection
                                     : inherited >= 1U && inherited <= 4U
                                         ? inherited
                                         : 4U;
                }
            }
        }
        const auto anchor = anchor_path(rootfs_, host);
        if (!anchor)
            return ReturnValue::failure(file_error());
        const auto parent = anchor->parent.get();
        const auto* name = anchor->name.c_str();
        bool existing_vnode = false;
        if (label) {
            struct stat status { };
            existing_vnode = ::fstatat(parent, name, &status, AT_SYMLINK_NOFOLLOW) == 0;
            if (existing_vnode) {
                if (exclusive)
                    return ReturnValue::failure(error::file_exists);
                const auto metadata = guest_vnode_metadata_locked(
                    host, follow, -1, hfs::MetadataQueryFields::Stat);
                if (const auto denied = check_open(metadata ? metadata->mode : status.st_mode))
                    return ReturnValue::failure(denied);
            } else if (errno != ENOENT || !creates || !writable) {
                return ReturnValue::failure(creates && !writable && errno == ENOENT
                        ? readonly_filesystem : file_error());
            } else if (const auto denied = check_seatbelt_vnode(
                           label, "file-write-create", host, std::nullopt, true)) {
                return ReturnValue::failure(denied);
            }
        }
        bool created = false;
        if (creates && writable && !existing_vnode) {
            descriptor.reset(::openat(parent, name, host_flags | O_EXCL, 0600));
            created = static_cast<bool>(descriptor);
            if (!created && (errno != EEXIST || exclusive || label))
                return ReturnValue::failure(file_error());
        }
        if (!descriptor) {
            if (creates && !writable && !existing_vnode) {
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
            if (created &&
                !create_file_metadata(host, descriptor.get(), S_IFREG, mode,
                    creation_class) && creation_class) {
                static_cast<void>(::unlinkat(parent, name, 0));
                return ReturnValue::failure(error::io);
            }
            static_cast<void>(shared_state_->guest_file_generation_registry
                    ->publish_descriptor(host, descriptor.get(),
                        created ? GuestFileMutationKind::InstallReplace
                                : GuestFileMutationKind::Truncate));
            if (!created)
                memory_.reflect_file_descriptor_truncate(descriptor.get(), 0);
            publish_file_fsevent_locked(created ? bsd::FseventType::CreateFile
                                                : bsd::FseventType::ContentModified,
                host, true, descriptor.get());
        }
    }
    if (!descriptor && !device_descriptor)
        return ReturnValue::failure(file_error());

    // Resolve the vnode identity once while the descriptor and pathname agree.
    // Renames, unlinks, and descriptor transfers retain this open description.
    std::uint32_t vnode = 0;
    if (filesystem_vnode) {
        if (const auto metadata =
                hfs_metadata_.query(where, true, false, descriptor.get(),
                    hfs::MetadataQueryFields::Identity))
            vnode = metadata->permanent_id;
    }
    auto description =
        shared_state_->advisory_file_locks->open(vnode, descriptor.get());
    static_cast<void>(descriptor.release());
    description->device_descriptor = std::move(device_descriptor);
    OpenFile opened { description, std::move(where),
        guest.generic_string(),
        OpenFileStatusFlags { guest_flags & ~darwin::fcntl_command::single_writer_status },
        (guest_flags & flags::close_on_exec) != 0 };
    if (lock_kind) {
        if (vnode == 0)
            return ReturnValue::failure(error::not_supported);
        if (!shared_state_->advisory_file_locks->try_acquire(
                *description, *lock_kind)) {
            if ((guest_flags & flags::non_block) != 0 || target_fd >= 0)
                return ReturnValue::failure(error::would_block);
            invalidate_wait_sources();
            file_lock_waits_.emplace(current_thread_slot_,
                FileLockWait { std::move(description), *lock_kind,
                    std::move(opened), truncate_after_lock });
            thread_blocked_ = true;
            return { };
        }
    }
    // A fixed descriptor is installed in the staged exec table. Its live
    // knotes are retired only when that table commits.
    return install_open_file(fd, std::move(opened), truncate_after_lock, target_fd < 0);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::install_open_file(
    int fd, OpenFile opened, bool truncate, bool retire_kevents)
{
    if (truncate) {
        if (::ftruncate(opened.descriptor(), 0) < 0)
            return ReturnValue::failure(file_error());
        memory_.reflect_file_descriptor_truncate(opened.descriptor(), 0);
        static_cast<void>(shared_state_->guest_file_generation_registry
                ->publish_descriptor(opened.path, opened.descriptor(),
                    GuestFileMutationKind::Truncate));
        publish_file_fsevent_locked(bsd::FseventType::ContentModified,
            opened.path, true, opened.descriptor());
    }
    constexpr std::uint32_t close_on_fork = 0x0800'0000U;
    const bool fork_close = shared_state_->darwin_version >= DarwinGeneration::Ios9 &&
        (opened.status_flags & close_on_fork) != 0;
    if (fork_close)
        opened.status_flags.replace(close_on_fork, 0);
    files_.insert_or_assign(fd, std::move(opened));
    if (retire_kevents)
        forget_kevent_descriptor(fd);
    console_fds_.erase(fd);
    sockets_.erase(fd);
    kqueues_.erase(fd);
    descriptor_guards_.erase(fd);
    if (fork_close)
        extra_descriptor_flags_.insert_or_assign(fd, DarwinFileGuard::descriptor_close_on_fork);
    else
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
    invalidate_wait_sources();
    file_lock_waits_.emplace(current_thread_slot_,
        FileLockWait { description, *kind, std::nullopt });
    thread_blocked_ = true;
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::record_lock(
    const Cpu64& cpu, int fd, std::uint32_t operation, std::uint64_t address)
{
    const auto file = files_.find(fd);
    if (file == files_.end() || file->second.description->posix_shared_memory)
        return ReturnValue::failure(error::bad_file_descriptor);
    const auto& opened = file->second;
    const auto& description = opened.description;
    const auto vnode = description->permanent_file_id();
    if (vnode == 0)
        return ReturnValue::failure(error::not_supported);
    namespace wire = darwin::record_lock;
    struct UserFlock {
        std::int64_t start;
        std::int64_t length;
        std::uint32_t pid;
        std::uint16_t type;
        std::uint16_t whence;
    };
    static_assert(sizeof(UserFlock) == wire::size &&
                  std::endian::native == std::endian::little);
    // Darwin LP64 flocktimeout appends a 64-bit timespec to the flock.
    struct UserFlockTimeout {
        UserFlock lock;
        std::int64_t seconds;
        std::int64_t nanoseconds;
    };
    static_assert(sizeof(UserFlockTimeout) == wire::size + 16);
    namespace command = darwin::fcntl_command;
    const bool ofd = operation >= command::set_ofd_lock && operation <= command::set_ofd_lock_timeout;
    const bool timed = operation == command::set_record_lock_timeout ||
        operation == command::set_ofd_lock_timeout;
    UserFlockTimeout argument { };
    const auto bytes = std::as_writable_bytes(std::span { &argument, 1 });
    if (!memory_.copy_out(address, bytes.first(timed ? sizeof(argument) : wire::size)))
        return ReturnValue::failure(error::bad_address);
    auto& request = argument.lock;
    if (argument.seconds < 0 || argument.nanoseconds < 0 ||
        argument.nanoseconds >= 1'000'000'000)
        return ReturnValue::failure(error::invalid_argument);
    const bool query = operation == command::get_record_lock || operation == command::get_ofd_lock;
    if (request.type != wire::read && request.type != wire::write &&
        (query || request.type != wire::unlock))
        return ReturnValue::failure(error::invalid_argument);

    std::int64_t base = 0;
    switch (request.whence) {
    case SEEK_SET:
        break;
    case SEEK_CUR:
        base = ::lseek(opened.descriptor(), 0, SEEK_CUR);
        if (base < 0)
            return ReturnValue::failure(file_error());
        break;
    case SEEK_END: {
        struct stat status { };
        if (::fstat(opened.descriptor(), &status) < 0)
            return ReturnValue::failure(file_error());
        base = status.st_size;
        break;
    }
    default:
        return ReturnValue::failure(error::invalid_argument);
    }
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    const auto relative = request.start;
    const auto span = request.length;
    if (base < 0 || relative < -base)
        return ReturnValue::failure(error::invalid_argument);
    if (relative > maximum - base)
        return ReturnValue::failure(error::value_too_large);
    const auto beginning = base + relative;
    if (span < -beginning)
        return ReturnValue::failure(error::invalid_argument);
    if (span > 0 && span - 1 > maximum - beginning)
        return ReturnValue::failure(error::value_too_large);

    const auto mode = request.type == wire::write ? bsd::AdvisoryLockKind::Exclusive
                                           : bsd::AdvisoryLockKind::Shared;
    const auto low = static_cast<std::uint64_t>(beginning + std::min<std::int64_t>(span, 0));
    const auto high = static_cast<std::uint64_t>(beginning) +
                      static_cast<std::uint64_t>(std::max<std::int64_t>(span, 0));
    const bsd::RecordLockRange range { mode, low,
        span == 0 ? std::nullopt : std::optional { high } };
    const auto owner = ofd ? bsd::RecordLockOwner::open_description(description->identifier())
                           : bsd::RecordLockOwner::process(pid());
    const auto& registry = shared_state_->advisory_file_locks;
    if (query) {
        const auto conflict = registry->record_conflict(vnode, owner, range);
        if (conflict) {
            request.start = static_cast<std::int64_t>(conflict->start);
            request.length = conflict->end
                ? static_cast<std::int64_t>(*conflict->end - conflict->start) : 0;
            request.pid = conflict->owner_pid;
            request.type = conflict->kind == bsd::AdvisoryLockKind::Exclusive
                ? wire::write : wire::read;
            request.whence = SEEK_SET;
        } else {
            request.type = wire::unlock;
        }
        return memory_.copy_to_user(address, std::as_bytes(std::span { &request, 1 }))
            ? ReturnValue { } : ReturnValue::failure(error::bad_address);
    }
    if (request.type == wire::unlock) {
        registry->unlock_record_lock(vnode, owner, range);
        shared_state_->note_io_event_transition();
        return { };
    }
    const auto access = opened.status_flags & flags::access_mode;
    if ((request.type == wire::read && access == flags::write_only) ||
        (request.type == wire::write && access == flags::read_only))
        return ReturnValue::failure(error::bad_file_descriptor);
    if (registry->try_set_record_lock(vnode, owner, range)) {
        shared_state_->note_io_event_transition();
        return { };
    }
    if (operation == command::set_record_lock || operation == command::set_ofd_lock)
        return ReturnValue::failure(error::would_block);
    // A zero timespec, like F_SETLKW, waits indefinitely in XNU msleep.
    std::optional<std::uint64_t> deadline;
    if (argument.seconds || argument.nanoseconds)
        deadline = relative_deadline(cpu, static_cast<std::uint64_t>(argument.seconds),
            static_cast<std::uint32_t>(argument.nanoseconds));
    invalidate_wait_summary();
    record_lock_waits_.emplace(current_thread_slot_,
        RecordLockWait { description, range, owner, deadline });
    thread_blocked_ = true;
    return { };
}

void Arm64DarwinKernel::release_record_locks(std::uint32_t file)
{
    if (file == 0)
        return;
    shared_state_->advisory_file_locks->unlock_record_lock(file,
        bsd::RecordLockOwner::process(pid()),
        bsd::RecordLockRange { bsd::AdvisoryLockKind::Shared, 0, std::nullopt });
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
            const std::scoped_lock lock { shared_state_->filesystem_mutex };
            const auto fd = available_descriptor();
            result = fd >= 0
                         ? install_open_file(fd, std::move(*wait.opening), wait.truncate)
                         : ReturnValue::failure(error::too_many_open_files);
        }
        ready.push_back({ slot, result.error ? result.error : result.first,
            result.error != 0 });
        invalidate_wait_sources();
        entry = file_lock_waits_.erase(entry);
    }
    for (auto entry = record_lock_waits_.begin(); entry != record_lock_waits_.end();) {
        const auto& [slot, wait] = *entry;
        if (!shared_state_->advisory_file_locks->try_set_record_lock(
                wait.description->permanent_file_id(), wait.owner, wait.range)) {
            ++entry;
            continue;
        }
        shared_state_->note_io_event_transition();
        ready.push_back({ slot, 0, false });
        invalidate_wait_summary();
        entry = record_lock_waits_.erase(entry);
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::fchdir(
    int fd, bool per_thread)
{
    // __pthread_fchdir(-1) restores the process directory for this thread.
    if (per_thread && fd == -1)
        return thread_working_directories_.erase(current_thread_slot_)
                   ? ReturnValue { }
                   : ReturnValue::failure(error::bad_file_descriptor);
    const auto credentials = current_posix_identity();
    const auto file = files_.find(fd);
    if (file == files_.end()) {
        if (sockets_.contains(fd) || kqueues_.contains(fd))
            return ReturnValue::failure(error::invalid_argument);
        return ReturnValue::failure(console_fds_.contains(fd)
                                        ? error::not_directory
                                        : error::bad_file_descriptor);
    }

    const auto label = seatbelt_label();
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
    if (label) {
        const auto metadata = guest_vnode_metadata_locked(target, true, descriptor);
        if (const auto status = check_seatbelt_vnode(label, "file-read-metadata",
                target, metadata ? metadata->mode : opened.st_mode))
            return ReturnValue::failure(status);
    }

    if (credentials.effective_uid != 0) {
        const auto metadata = hfs_metadata_.query(target, true, false, descriptor);
        const auto mode = metadata ? metadata->mode : opened.st_mode;
        const auto owner = metadata ? metadata->owner : opened.st_uid;
        const auto group = metadata ? metadata->group : opened.st_gid;
        auto search = S_IXOTH;
        if (credentials.effective_uid == owner) {
            search = S_IXUSR;
        } else {
            for (std::uint32_t index = 0; index < credentials.groups.count();
                 ++index) {
                if (credentials.groups.at(index, credentials.effective_gid) == group) {
                    search = S_IXGRP;
                    break;
                }
            }
        }
        if ((mode & static_cast<std::uint32_t>(search)) == 0)
            return ReturnValue::failure(error::permission_denied);
    }

    set_working_directory(("/" / relative).lexically_normal(), per_thread);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::disk_ioctl(
    const Arguments& args)
{
    using bsd::hfs_disk::sector_size;
    const auto file = files_.find(signed_word(args[0]));
    if (file == files_.end())
        return ReturnValue::failure(error::inappropriate_ioctl);
    if (file->second.guest_path == bsd::fsevents_device_path)
        return fsevents_ioctl(file->second, args);
    if (pf::minor_for_path(file->second.guest_path)) {
        if (const auto status = check_seatbelt_vnode(seatbelt_label(), "file-ioctl",
                file->second.path, packet_filter_mode))
            return ReturnValue::failure(status);
        return ReturnValue::failure(packet_filter_ioctl(memory_,
            shared_state_->packet_filter_device_state, static_cast<std::uint32_t>(args[1]), args[2]));
    }
    const auto disk = bsd::hfs_disk::partition(file->second.guest_path);
    if (!disk || file->second.path != disk->backing(rootfs_))
        return ReturnValue::failure(error::inappropriate_ioctl);
    if (const auto status = check_seatbelt_fd_locked(seatbelt_label(), "file-ioctl", file->second))
        return ReturnValue::failure(status);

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
        std::uint64_t size;
        if (file->second.description->hfs_device_offset.has_value()) {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            const auto& volume = hfs_volumes_.for_mounted_device(disk->block_name());
            size = hfs::VolumeLayout::device_size(volume);
        } else {
            struct stat status { };
            if (::fstat(file->second.descriptor(), &status) < 0)
                return ReturnValue::failure(file_error());
            size = static_cast<std::uint64_t>(status.st_size);
        }
        copied = memory_.write64(args[2], size / sector_size);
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
        } else if (file->second.guest_path == bsd::fsevents_device_path) {
            return ReturnValue::failure((file->second.status_flags & flags::access_mode) ==
                    flags::read_only ? error::bad_file_descriptor : error::io);
        } else if (file->second.description->posix_shared_memory ||
                   file->second.description->posix_semaphore) {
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
    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    const auto result = file != files_.end()
        ? check_seatbelt_fd_locked(label, "file-write-data", file->second)
        : check_seatbelt_vnode(label, "file-write-data", rootfs_ / "dev/console", S_IFCHR | 0666U);
    if (result != 0)
        return ReturnValue::failure(result);
    if (guest_console) {
        if (!bytes.empty()) {
            output_.write(std::string_view(
                reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        }
        return { .first = length };
    }

    const auto& opened = file->second;
    const auto host_fd = opened.descriptor();
    const bool virtual_null = opened.guest_path == "/dev/null";
    if (!virtual_null && !writable_guest_path(opened.path))
        return ReturnValue::failure(readonly_filesystem);
    if (!virtual_null && !memory_.flush_shared_file_descriptor(host_fd))
        return ReturnValue::failure(error::io);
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
        const auto end = offset ? 0 : ::lseek(host_fd, 0, SEEK_CUR);
        if (offset || end >= count)
            memory_.reflect_file_descriptor_write(host_fd,
                offset.value_or(static_cast<std::uint64_t>(end - count)),
                std::span { bytes }.first(static_cast<std::size_t>(count)));
        static_cast<void>(
            shared_state_->guest_file_generation_registry->publish_descriptor(
                opened.path, host_fd, GuestFileMutationKind::Write));
        if (!shared_state_->fsevent_watchers.empty()) {
            const auto path = linked_descriptor_path(host_fd);
            if (writable_guest_path(path))
                publish_file_fsevent_locked(bsd::FseventType::ContentModified,
                    path, true, host_fd);
        }
    }
    return { .first = static_cast<std::uint64_t>(count) };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::set_vnode_times_locked(
    const hfs::Metadata& metadata, std::array<timespec, 2> times,
    bool use_current_time, const std::filesystem::path& linked_path)
{
    if ((metadata.flags & immutable_or_append) != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    const auto uid = current_posix_identity().effective_uid;
    const bool owner = uid == 0 || uid == metadata.owner;
    const auto now = bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    if (use_current_time) {
        if (!owner && !guest_vnode_allows(metadata, W_OK))
            return ReturnValue::failure(error::permission_denied);
        times.fill({ now.seconds, now.nanoseconds / 1000 * 1000 });
    } else if (!owner) {
        return ReturnValue::failure(error::operation_not_permitted);
    }
    const auto fd = metadata.host_descriptor;
    if (::futimens(fd, times.data()) != 0)
        return ReturnValue::failure(file_error());

    auto& update = shared_state_->hfs_metadata_overrides[metadata.host_identity];
    const auto after = hfs_metadata_.query(metadata.host_path, true, false, fd);
    update.observe(after ? *after : metadata);
    update.change_time = now;
    if (!linked_path.empty()) {
        static_cast<void>(shared_state_->guest_file_generation_registry->publish_descriptor(
            linked_path, fd, GuestFileMutationKind::Metadata));
        publish_file_fsevent_locked(bsd::FseventType::StatChanged, linked_path, true, fd);
    }
    shared_state_->note_io_event_transition();
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::change_extended_file_attributes(
    std::uint32_t number, const Arguments& args)
{
    const auto credentials = current_posix_identity();
    const bool timestamps = number == darwin::syscall::update_file_times_fd;
    const bool path_form = number == darwin::syscall::change_mode_extended;
    std::array<timespec, 2> times { };
    std::optional<std::vector<std::byte>> acl;
    // chmod_extended uses NULL to preserve the ACL and 1 to remove it.
    const bool change_acl = !timestamps && args[4] != (path_form ? 0U : UINT64_MAX);
    if (timestamps) {
        if (const auto status = read_vnode_times(memory_, args[1], times))
            return ReturnValue::failure(status);
    } else if (change_acl && args[4] > 1) {
        auto supplied = bsd::file_security::GuestFileSecurity::read(memory_, args[4]);
        if (supplied.error)
            return ReturnValue::failure(supplied.error);
        acl = std::move(supplied.bytes);
    }

    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    Descriptor pinned;
    const OpenFile* opened = nullptr;
    int descriptor;
    std::filesystem::path host;
    std::filesystem::path linked;
    if (path_form) {
        const auto path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(memory_.accessible(
                    args[0], pathname_size, MemoryPermission::Read)
                    ? error::name_too_long : error::bad_address);
        if (path->empty())
            return ReturnValue::failure(error::no_entry);
        if (const auto status = check_guest_path_search_locked(*path, true))
            return ReturnValue::failure(status);
        host = resolve_guest_path(*path);
        if (host.empty())
            return ReturnValue::failure(error::permission_denied);
        {
            const std::scoped_lock socket_lock { shared_state_->socket_mutex };
            if (shared_state_->unix_socket_nodes.contains(host.generic_string()))
                return ReturnValue::failure(error::not_supported);
        }
        const auto anchor = anchor_path(rootfs_, host);
        if (!anchor)
            return ReturnValue::failure(file_error());
        const Descriptor identity(::openat(anchor->parent.get(), anchor->name.c_str(),
            O_PATH | O_NOFOLLOW | O_CLOEXEC));
        if (!identity)
            return ReturnValue::failure(file_error());
        struct stat status { };
        if (::fstat(identity.get(), &status) != 0)
            return ReturnValue::failure(file_error());
        if (!writable_guest_path(host))
            return ReturnValue::failure(readonly_filesystem);
        if (!S_ISREG(status.st_mode) && !S_ISDIR(status.st_mode))
            return ReturnValue::failure(error::not_supported);
        // Open the pinned inode for the HFS xattr backend. The path lookup
        // above does not open guest device nodes or follow host symlinks.
        const auto pinned_path = std::filesystem::path { "/proc/self/fd" } /
            std::to_string(identity.get());
        pinned.reset(::open(pinned_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        if (!pinned)
            return ReturnValue::failure(file_error());
        descriptor = pinned.get();
        linked = linked_descriptor_path(descriptor);
        if (linked != host)
            return ReturnValue::failure(error::no_entry);
    } else {
        const auto fd = signed_word(args[0]);
        const auto file = files_.find(fd);
        if (file == files_.end() || file->second.descriptor() < 0)
            return ReturnValue::failure(valid_descriptor(fd)
                    ? error::invalid_argument : error::bad_file_descriptor);
        opened = &file->second;
        descriptor = opened->descriptor();
        linked = linked_descriptor_path(descriptor);
        host = linked.empty() ? opened->path : linked;
    }
    if (opened && (!writable_guest_path(opened->path) || !writable_guest_path(host)))
        return ReturnValue::failure(readonly_filesystem);
    const auto metadata = guest_vnode_metadata_locked(host, true, descriptor);
    if (!metadata)
        return ReturnValue::failure(file_error());

    const auto uid = credentials.effective_uid;
    const bool owner = uid == 0 || uid == metadata->owner;
    const auto check = [&](std::string_view operation) {
        return opened ? check_seatbelt_fd_locked(label, operation, *opened)
                      : check_seatbelt_vnode(label, operation, host, metadata->mode);
    };
    auto& overrides = shared_state_->hfs_metadata_overrides;
    const auto now = bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    if (timestamps) {
        if (const auto denied = check("file-write-times"))
            return ReturnValue::failure(denied);
        return set_vnode_times_locked(*metadata, times, args[1] == 0, linked);
    } else {
        const auto requested_uid = static_cast<std::uint32_t>(args[1]);
        const auto requested_gid = static_cast<std::uint32_t>(args[2]);
        const auto requested_mode = static_cast<std::uint32_t>(args[3]);
        constexpr auto kauth_id_none =
            0xffff'ff9bU; // KAUTH_UID_NONE / KAUTH_GID_NONE
        const bool has_uid =
            requested_uid != UINT32_MAX && requested_uid != kauth_id_none;
        const bool has_gid =
            requested_gid != UINT32_MAX && requested_gid != kauth_id_none;
        const bool set_uid = has_uid && requested_uid != metadata->owner;
        const bool set_gid = has_gid && requested_gid != metadata->group;
        const bool set_mode = requested_mode != UINT32_MAX;
        auto mode = set_mode ? (metadata->mode & ~07777U) | (requested_mode & 07777U)
                             : metadata->mode;
        if (set_mode) {
            if (const auto denied = check("file-write-mode"))
                return ReturnValue::failure(denied);
        }
        if (set_uid || set_gid || (path_form && (has_uid || has_gid))) {
            if (const auto denied = check("file-write-owner"))
                return ReturnValue::failure(denied);
        }
        if ((mode & ~metadata->mode & 06000U) != 0) {
            if (const auto denied = check("file-write-setugid"))
                return ReturnValue::failure(denied);
        }
        constexpr auto security_name = bsd::file_security::attribute_name;
        bool set_acl = false;
        std::optional<std::vector<std::byte>> current;
        if (change_acl || (path_form && uid != 0 && (set_mode || has_uid || has_gid)))
            current = named_attribute_locked(*metadata, security_name, true);
        if (change_acl) {
            if (const auto denied = check("file-write-xattr"))
                return ReturnValue::failure(denied);
            acl = bsd::file_security::GuestFileSecurity::replace_acl(current, std::move(acl));
            set_acl = acl != current;
        }
        const bool clears_set_id = path_form && uid != 0 && (has_uid || has_gid);
        if (!set_uid && !set_gid && !set_acl && mode == metadata->mode &&
            !(clears_set_id && (mode & 06000U) != 0))
            return { };
        if (!owner || (uid != 0 && set_uid) ||
            (metadata->flags & immutable_or_append) != 0)
            return ReturnValue::failure(error::operation_not_permitted);
        if (uid != 0) {
            if (set_gid || (set_mode && (mode & S_ISGID) != 0)) {
                const auto group = set_gid ? requested_gid : metadata->group;
                bool member = false;
                for (std::uint32_t index = 0; index < credentials.groups.count(); ++index)
                    member |= credentials.groups.at(index, credentials.effective_gid) == group;
                if (!member)
                    return ReturnValue::failure(error::operation_not_permitted);
            }
            if (set_gid || clears_set_id)
                mode &= ~06000U;
        }
        const auto supported = [](const auto& security) {
            return !security ||
                   VnodeAcl::visit_grants(*security, [](const auto&) { });
        };
        if (path_form &&
            ((set_acl && !supported(acl)) || (uid != 0 && !supported(current))))
            return ReturnValue::failure(error::not_supported);

        // Publish mode/owner/group and the ACL as one VFS operation.
        auto& update = overrides[metadata->host_identity];
        update.observe(*metadata);
        if (mode != metadata->mode)
            update.mode = mode;
        if (set_uid)
            update.owner = requested_uid;
        if (set_gid)
            update.group = requested_gid;
        // The inode-keyed overlays retain valid guest metadata on backing
        // filesystems that cannot persist an individual HFS attribute.
        static_cast<void>(hfs::MetadataProvider::persist_override(*metadata, update));
        if (set_acl) {
            auto& names = shared_state_->hfs_named_attribute_overrides;
            if (!hfs::MetadataProvider::persist_named_attribute(*metadata, security_name, acl)) {
                names[metadata->host_identity][security_name] = std::move(acl);
            } else if (const auto inode = names.find(metadata->host_identity); inode != names.end()) {
                inode->second.erase(security_name);
                if (inode->second.empty())
                    names.erase(inode);
            }
        }
    }

    auto& update = overrides[metadata->host_identity];
    const auto after = hfs_metadata_.query(host, true, false, descriptor);
    update.observe(after ? *after : *metadata);
    update.change_time = now;
    if (!linked.empty()) {
        static_cast<void>(shared_state_->guest_file_generation_registry->publish_descriptor(
            linked, descriptor, GuestFileMutationKind::Metadata));
        if (path_form)
            publish_file_fsevent_locked(bsd::FseventType::ChangeOwner, linked, true, descriptor);
    }
    shared_state_->note_io_event_transition();
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sync_file(
    int fd, Arm64FileSync* file_sync, bool data_only)
{
    const auto file = files_.find(fd);
    if (file == files_.end())
        return ReturnValue::failure(error::bad_file_descriptor);
    const auto& description = file->second.description;
    if (description->posix_shared_memory)
        return ReturnValue::failure(error::invalid_argument);
    if (description->hfs_device_offset)
        return { };
    const auto host_fd = description->host_descriptor();
    if (host_fd < 0)
        return ReturnValue::failure(error::bad_file_descriptor);
    const Arm64FileSync::Synchronize synchronize = data_only
        ? +[](int descriptor) {
              return ::fdatasync(descriptor) == 0 ? 0U : file_error();
          }
        : +[](int descriptor) {
              return ::fsync(descriptor) == 0 ? 0U : file_error();
          };
    if (file_sync) {
        if (!file_sync->submit(pid(), current_thread_slot_, description, synchronize))
            return ReturnValue::failure(error::no_memory);
        thread_blocked_ = true;
        return { };
    }
    if (!memory_.flush_shared_file_descriptor(host_fd))
        return ReturnValue::failure(error::io);
    const auto result = synchronize(host_fd);
    return result ? ReturnValue::failure(result) : ReturnValue { };
}

std::uint32_t Arm64DarwinKernel::resolve_at_path(
    int directory, std::string& path) const
{
    constexpr int at_fdcwd = -2;
    if (path.empty())
        return error::no_entry;
    if (path.front() == '/' || directory == at_fdcwd)
        return 0;
    const auto entry = files_.find(directory);
    if (entry == files_.end())
        return error::bad_file_descriptor;
    const auto fd = entry->second.descriptor();
    struct stat status { };
    if (::fstat(fd, &status) < 0)
        return file_error();
    if (!S_ISDIR(status.st_mode))
        return error::not_directory;
    const auto base = linked_descriptor_path(fd).lexically_relative(rootfs_);
    if (base.empty() || *base.begin() == "..")
        return error::no_entry;
    path = ("/" / base / path).generic_string();
    return path.size() >= pathname_size ? error::name_too_long : 0;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::mutate_file(
    std::uint32_t number, const Arguments& original)
{
    auto args = original;
    std::optional<std::string> relative;
    bool no_follow = false;
    if (number == 463 || number == 464 || number == 467 || number == 468 ||
        number == 475) {
        relative = memory_.read_c_string(args[1], pathname_size);
        if (!relative)
            return ReturnValue::failure(error::bad_address);
        if (const auto status =
                resolve_at_path(signed_word(args[0]), *relative))
            return ReturnValue::failure(status);
        if (number == 463 || number == 464)
            return open_path(*relative, static_cast<std::uint32_t>(args[2]),
                static_cast<std::uint32_t>(args[3]));
        if (number == 475) {
            number = 136; // mkdir
        } else {
            constexpr std::uint32_t at_symlink_nofollow = 0x20;
            const auto options =
                static_cast<std::uint32_t>(args[number == 467 ? 3 : 4]);
            if (options & ~at_symlink_nofollow)
                return ReturnValue::failure(error::invalid_argument);
            no_follow = (options & at_symlink_nofollow) != 0;
            number = number == 467 ? 15 : 16;
        }
        args[1] = original[2];
        args[2] = original[3];
    }
    const auto credentials = current_posix_identity();
    const bool descriptor_form = number == 123 || number == 124 || number == 201;
    const bool change_mode = number == 15 || number == 124;
    const bool owner_no_follow = number == darwin::syscall::change_owner_no_follow;
    const bool change_owner = number == 16 || number == 123 || owner_no_follow;
    const bool change_times = number == darwin::syscall::update_file_times;
    const bool truncate = number == 200 || number == 201;
    const auto fd = signed_word(args[0]);
    const auto file = files_.find(fd);
    if (descriptor_form && file == files_.end())
        return ReturnValue::failure(error::bad_file_descriptor);
    if (descriptor_form && file->second.description->posix_shared_memory) {
        if (number != 201)
            return ReturnValue::failure(error::invalid_argument);
        auto& object = *file->second.description->posix_shared_memory;
        if (const auto denied = bsd::sandbox::evaluate(seatbelt_label(),
                { .operation = "ipc-posix-shm-write-data",
                    .posix_ipc_name = object.name }))
            return ReturnValue::failure(denied);
        return ReturnValue::failure(bsd::posix_shm::truncate(*shared_state_,
            object, file->second.status_flags, args[1], AddressSpace64::user_page_size));
    }
    const auto path_address = number == 57 ? args[1] : args[0];
    const auto path = descriptor_form ? std::optional<std::string> {}
        : relative ? std::move(relative) : memory_.read_c_string(path_address, pathname_size);
    if (!descriptor_form && !path)
        return ReturnValue::failure(error::bad_address);
    if (path && path->empty())
        return ReturnValue::failure(error::no_entry);

    const auto registry = shared_state_->guest_file_generation_registry;
    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    no_follow |= owner_no_follow;
    const bool follows = ((change_mode || change_owner) && !no_follow) ||
                         change_times || truncate;
    const auto host = descriptor_form ? file->second.path
                                      : resolve_guest_path(*path, follows);
    if (host.empty())
        return ReturnValue::failure(error::permission_denied);
    const bool assumed = assumed_thread_ids_.contains(current_thread_slot_);
    if (!descriptor_form && assumed) {
        if (const auto status = check_assumed_guest_search_locked(*path, follows))
            return ReturnValue::failure(status);
    }
    if (no_follow || change_times) {
        if (const auto status = check_guest_search_locked(host))
            return ReturnValue::failure(status);
    }
    const bool writable = writable_guest_path(host);
    const auto check_parent = [&](const std::filesystem::path& object, bool removing) {
        const auto parent = guest_vnode_metadata_locked(object.parent_path(), true);
        const auto right = removing        ? VnodeAcl::delete_child
                           : number == 136 ? VnodeAcl::add_subdirectory
                                           : VnodeAcl::write_data;
        if (!parent || !guest_vnode_allows(*parent, W_OK | X_OK, right))
            return error::permission_denied;
        if (credentials.effective_uid != 0 && (parent->mode & S_ISVTX) != 0 &&
            credentials.effective_uid != parent->owner && removing) {
            if (const auto target = guest_vnode_metadata_locked(object, false);
                target && credentials.effective_uid != target->owner)
                return error::operation_not_permitted;
        }
        return 0U;
    };
    if (assumed && (number == 10 || number == 57 || number == 136 || number == 137 || number == 128)) {
        if (const auto status = check_parent(host, number == 10 || number == 137 || number == 128))
            return ReturnValue::failure(status);
    }
    const auto check_path = [&](std::string_view operation, const std::filesystem::path& object) {
        if (!label)
            return 0U;
        const auto metadata = guest_vnode_metadata_locked(object, follows);
        if (metadata)
            return check_seatbelt_vnode(label, operation, object, metadata->mode);
        struct stat status { };
        if (::lstat(object.c_str(), &status) == 0)
            return check_seatbelt_vnode(label, operation, object, status.st_mode);
        return errno == ENOENT
            ? check_seatbelt_vnode(label, operation, object, std::nullopt, true)
            : error::operation_not_permitted;
    };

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
        if (assumed) {
            if (const auto status = check_assumed_guest_search_locked(*new_guest_path, false))
                return ReturnValue::failure(status);
            if (const auto status = check_parent(destination, number == 128))
                return ReturnValue::failure(status);
        }
        if (!writable)
            return ReturnValue::failure(readonly_filesystem);
        if (host == rootfs_ / "private/var" ||
            destination == rootfs_ / "private/var")
            return ReturnValue::failure(error::device_busy);
        if (const auto status = check_path(number == 9 ? "file-write-data" :
                "file-write-unlink", host))
            return ReturnValue::failure(status);
        if (const auto status = check_path("file-write-create", destination))
            return ReturnValue::failure(status);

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
            publish_file_fsevent_locked(bsd::FseventType::CreateFile, destination, false);
            return { };
        }

        if (label) {
            struct stat replaced { };
            if (::fstatat(target_fd, target_name, &replaced, AT_SYMLINK_NOFOLLOW) == 0) {
                if (const auto status = check_path("file-write-unlink", destination))
                    return ReturnValue::failure(status);
            } else if (errno != ENOENT) {
                return ReturnValue::failure(file_error());
            }
        }
        struct stat before { };
        const auto event_source = shared_state_->fsevent_watchers.empty() ? std::nullopt
            : guest_vnode_metadata_locked(host, false);
        auto event_target = event_source ? guest_vnode_metadata_locked(destination, false)
                                         : std::nullopt;
        if (event_source && !event_target) {
            event_target.emplace();
            event_target->host_path = destination;
        }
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
        if (event_source)
            publish_fsevent_locked(bsd::FseventType::Rename, *event_source, &*event_target);
        return { };
    }

    if (!writable) {
        if (number == 136) { // mkdir
            // Darwin resolves the existing leaf before authorizing creation.
            // A symlink on the system volume can already name a data directory.
            if (const auto status = check_guest_search_locked(host))
                return ReturnValue::failure(status);
            const auto anchor = anchor_path(rootfs_, host);
            if (!anchor)
                return ReturnValue::failure(file_error());
            struct stat existing { };
            if (::fstatat(anchor->parent.get(), anchor->name.c_str(), &existing,
                    AT_SYMLINK_NOFOLLOW) == 0) {
                if (const auto status = check_path("file-read-metadata", host))
                    return ReturnValue::failure(status);
                return ReturnValue::failure(error::file_exists);
            }
            if (errno != ENOENT)
                return ReturnValue::failure(file_error());
        }
        return ReturnValue::failure(readonly_filesystem);
    }
    if (number == 10 || number == 15 || number == 16 || owner_no_follow) {
        const std::scoped_lock socket_lock { shared_state_->socket_mutex };
        const auto key = host.generic_string();
        auto& nodes = shared_state_->unix_socket_nodes;
        const auto socket = nodes.find(key);
        if (socket != nodes.end()) {
            if (const auto status = check_seatbelt_vnode(label,
                    change_mode ? "file-write-mode" : change_owner ? "file-write-owner"
                                                                   : "file-write-unlink",
                    host, socket->second.mode()))
                return ReturnValue::failure(status);
            const auto uid = credentials.effective_uid;
            const auto gid = credentials.effective_gid;
            if (number == 15)
                return ReturnValue::failure(socket->second.change_mode(
                    uid, static_cast<std::uint32_t>(args[1])));
            if (change_owner)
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
                         index < credentials.groups.count(); ++index) {
                        if (credentials.groups.at(index, gid) == parent->group) {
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
    if (truncate && !descriptor_form && assumed) {
        const auto metadata = guest_vnode_metadata_locked(host, true);
        if (metadata && !guest_vnode_allows(*metadata, W_OK))
            return ReturnValue::failure(error::permission_denied);
    }
    const std::string_view operation = change_mode ? "file-write-mode"
        : change_owner ? "file-write-owner" : change_times ? "file-write-times"
        : truncate ? "file-write-data"
        : (number == 10 || number == 137) ? "file-write-unlink" : "file-write-create";
    const auto denied = descriptor_form
        ? check_seatbelt_fd_locked(label, operation, file->second)
        : check_path(operation, host);
    if (denied != 0)
        return ReturnValue::failure(denied);

    // Descriptor calls bind to the originally opened inode across renames.
    // Path calls anchor the final component before reading or changing it.
    Descriptor opened;
    int host_fd;
    struct stat path_status { };
    bool link_vnode = false;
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
        case 137: { // rmdir
            if (host == rootfs_ / "private/var")
                return ReturnValue::failure(error::device_busy);
            const auto removed = shared_state_->fsevent_watchers.empty() ? std::nullopt
                : guest_vnode_metadata_locked(host, false);
            if (::unlinkat(parent, name, number == 137 ? AT_REMOVEDIR : 0) != 0)
                return ReturnValue::failure(file_error());
            if (number == 137)
                registry->publish_subtree_remove(host);
            else
                static_cast<void>(
                    registry->publish(host, GuestFileMutationKind::Unlink));
            if (removed)
                publish_fsevent_locked(bsd::FseventType::Delete, *removed);
            return { };
        }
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
            publish_file_fsevent_locked(bsd::FseventType::CreateFile, host, false);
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
            publish_file_fsevent_locked(bsd::FseventType::CreateDirectory,
                host, false, opened.get());
            return { };
        default:
            if (no_follow) {
                if (::fstatat(parent, name, &path_status, AT_SYMLINK_NOFOLLOW) != 0)
                    return ReturnValue::failure(file_error());
                if (S_ISLNK(path_status.st_mode)) {
                    link_vnode = true;
                    host_fd = -1;
                    break;
                }
            }
            opened.reset(::openat(parent, name,
                O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                    (truncate ? O_WRONLY : O_RDONLY)));
            if (!opened)
                return ReturnValue::failure(file_error());
            host_fd = opened.get();
        }
    }

    if (truncate) {
        if (!memory_.flush_shared_file_descriptor(host_fd))
            return ReturnValue::failure(error::io);
        if (::ftruncate(host_fd, static_cast<off_t>(args[1])) != 0)
            return ReturnValue::failure(file_error());
        memory_.reflect_file_descriptor_truncate(host_fd, args[1]);
        static_cast<void>(registry->publish_descriptor(
            host, host_fd, GuestFileMutationKind::Truncate));
        if (!shared_state_->fsevent_watchers.empty()) {
            const auto event_path = descriptor_form ? linked_descriptor_path(host_fd) : host;
            if (writable_guest_path(event_path))
                publish_file_fsevent_locked(bsd::FseventType::ContentModified,
                    event_path, true, host_fd);
        }
        return { };
    }

    const auto metadata = guest_vnode_metadata_locked(host, !link_vnode, host_fd);
    if (!metadata)
        return ReturnValue::failure(link_vnode ? file_error() : error::io);
    const hfs::HostIdentity anchored_identity {
        static_cast<std::uint64_t>(path_status.st_dev),
        static_cast<std::uint64_t>(path_status.st_ino),
    };
    if (link_vnode && (metadata->object_type != 5U || metadata->host_identity != anchored_identity))
        return ReturnValue::failure(error::no_entry);
    if (change_times) {
        std::array<timespec, 2> times { };
        if (const auto status = read_vnode_times(memory_, args[1], times))
            return ReturnValue::failure(status);
        return set_vnode_times_locked(*metadata, times, args[1] == 0, host);
    }
    const auto uid = credentials.effective_uid;
    const auto owner = static_cast<std::uint32_t>(args[1]);
    const auto group = static_cast<std::uint32_t>(args[2]);
    if (change_owner && owner == UINT32_MAX && group == UINT32_MAX)
        return { };
    if ((uid != 0 && uid != metadata->owner) ||
        (change_owner && (metadata->flags & immutable_or_append) != 0))
        return ReturnValue::failure(error::operation_not_permitted);
    if (change_mode && (static_cast<std::uint32_t>(args[1]) & ~metadata->mode & 06000U) != 0) {
        const auto status = descriptor_form
            ? check_seatbelt_fd_locked(label, "file-write-setugid", file->second)
            : check_seatbelt_vnode(label, "file-write-setugid", host, metadata->mode);
        if (status != 0)
            return ReturnValue::failure(status);
    }
    if (change_owner && uid != 0) {
        if (owner != UINT32_MAX && owner != uid)
            return ReturnValue::failure(error::operation_not_permitted);
        if (group != UINT32_MAX && group != metadata->group && group != credentials.effective_gid) {
            bool member = false;
            for (std::uint32_t index = 0; index < credentials.groups.count(); ++index)
                member |= credentials.groups.at(index, credentials.effective_gid) == group;
            if (!member)
                return ReturnValue::failure(error::operation_not_permitted);
        }
    }
    auto& update = shared_state_->hfs_metadata_overrides[metadata->host_identity];
    update.observe(*metadata);
    if (change_mode) {
        update.mode = (metadata->mode & ~07777U) |
                      (static_cast<std::uint32_t>(args[1]) & 07777U);
    } else if (change_owner) {
        if (owner != UINT32_MAX)
            update.owner = owner;
        if (group != UINT32_MAX)
            update.group = group;
        if (uid != 0)
            update.mode = metadata->mode & ~06000U;
    }
    if (hfs::MetadataProvider::persist_override(*metadata, update)) {
        const auto after = hfs_metadata_.query(host, true, false, host_fd);
        if (after)
            update.observe(*after);
    }
    update.change_time = bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    if (!shared_state_->fsevent_watchers.empty()) {
        const auto event_path = descriptor_form ? linked_descriptor_path(host_fd) : host;
        if (writable_guest_path(event_path))
            publish_file_fsevent_locked(change_owner ? bsd::FseventType::ChangeOwner
                                                     : bsd::FseventType::StatChanged,
                event_path, !link_vnode, host_fd);
    }
    shared_state_->note_io_event_transition();
    return { };
}

} // namespace ilemu
