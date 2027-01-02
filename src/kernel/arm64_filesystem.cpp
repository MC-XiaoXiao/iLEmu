// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"
#include "bsd/filesystem/catalog_reader.hpp"
#include "bsd/filesystem/fsevents.hpp"

#include "bsd/hfs_disk_device.hpp"
#include "bsd/security/sandbox.hpp"
#include "bsd/support.hpp"
#include "filesystem/hfs_metadata.hpp"
#include "filesystem/hfs_volume_layout.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/kevent_notifications.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace ilemu {
namespace {

    constexpr std::size_t pathname_size = 1024;
    constexpr std::uint64_t maximum_directory_buffer = 128 * 1024 * 1024;
    constexpr std::uint64_t fsopt_no_follow = 1;
    constexpr std::uint64_t fsopt_report_full_size = 4;
    constexpr std::uint64_t fsopt_pack_invalid = 8;
    constexpr std::size_t statfs64_size = 2168;
    constexpr std::size_t hfs_mount_arguments_size = 48;
    constexpr std::uint32_t mount_read_only = 0x00000001U;
    constexpr std::uint32_t mount_local = 0x00001000U;
    constexpr std::uint32_t mount_quota = 0x00002000U;
    constexpr std::uint32_t mount_root = 0x00004000U;
    constexpr std::uint32_t mount_update = 0x00010000U;
    constexpr std::uint32_t mount_reload = 0x00040000U;
    constexpr std::uint32_t mount_force = 0x00080000U;
    constexpr std::uint32_t mount_union = 0x00000020U;
    constexpr std::uint32_t user_settable_file_flags = 0x0000ffffU;
    constexpr std::uint32_t read_only_filesystem = 30U;
    constexpr std::uint32_t not_block_device = 15U;
    constexpr std::uint32_t no_such_device = 19U;
    // Darwin 13 flags selectable by mount(2), excluding transient commands.
    constexpr std::uint32_t mount_user_flags =
        0x000000dfU | 0x03700400U | 0x10000000U;

    struct AttributeList {
        std::uint16_t bitmap_count;
        std::uint16_t reserved;
        std::uint32_t common, volume, directory, file, fork;
    };
    static_assert(sizeof(AttributeList) == 24 &&
                  std::endian::native == std::endian::little);

    std::uint32_t host_error()
    {
        return bsd_support::darwin_filesystem_error(
            std::error_code { errno, std::generic_category() });
    }

    std::string guest_path_for(
        const std::filesystem::path& root, const std::filesystem::path& host)
    {
        return ("/" / host.lexically_relative(root))
            .lexically_normal()
            .generic_string();
    }

    bool on_mount(std::string_view path, std::string_view mount)
    {
        return mount == "/" || path == mount ||
               (path.starts_with(mount) && path.size() > mount.size() &&
                   path[mount.size()] == '/');
    }

    // fstab describes available volumes. Only mounted entries are visible to
    // statfs and getfsstat64.
    const KernelSharedState::MountEntry* mounted_volume_locked(
        const KernelSharedState& state, std::string_view path)
    {
        const KernelSharedState::MountEntry* selected = nullptr;
        for (const auto& mount : state.mounts) {
            if (on_mount(path, mount.path) &&
                (!selected || selected->path.size() < mount.path.size()))
                selected = &mount;
        }
        return selected;
    }

    std::optional<KernelSharedState::MountEntry> mounted_volume_for_path(
        KernelSharedState& state, std::string_view path)
    {
        const std::shared_lock lock { state.filesystem_mutex };
        const auto* selected = mounted_volume_locked(state, path);
        return selected ? std::optional { *selected } : std::nullopt;
    }

    std::optional<std::uint32_t> read_hfs_volume_mtime(
        const std::filesystem::path& rootfs, const bsd::hfs_disk::Partition& disk)
    {
        std::ifstream image { disk.backing(rootfs), std::ios::binary };
        if (image) {
            image.seekg(2 * bsd::hfs_disk::sector_size);
        } else if (disk.minor == 1U) {
            image.open(rootfs.parent_path() / "firmware/system.hfsx.header",
                std::ios::binary);
        }
        std::array<std::uint8_t, 24> header { };
        if (!image.read(reinterpret_cast<char*>(header.data()), header.size()))
            return std::nullopt;
        const auto signature = (std::uint32_t { header[0] } << 24U) |
                               (std::uint32_t { header[1] } << 16U) |
                               (std::uint32_t { header[2] } << 8U) | header[3];
        if (signature != 0x482b0004U && signature != 0x48580005U)
            return std::nullopt;
        const auto hfs_time = (std::uint32_t { header[20] } << 24U) |
                              (std::uint32_t { header[21] } << 16U) |
                              (std::uint32_t { header[22] } << 8U) | header[23];
        constexpr std::uint32_t hfs_unix_epoch_offset = 2'082'844'800U;
        return hfs_time >= hfs_unix_epoch_offset ? hfs_time - hfs_unix_epoch_offset : 0U;
    }

    hfs::VolumeMetadata active_volume(const hfs::VolumeLayout& layout,
        const KernelSharedState::MountEntry& mount)
    {
        auto volume = layout.volume_for_path(mount.path);
        volume.mount_flags = mount.flags | (volume.mount_flags & mount_quota);
        volume.mounted_device = mount.source;
        return volume;
    }

    std::array<std::byte, statfs64_size> mounted_statfs64(
        const hfs::VolumeLayout& layout,
        const KernelSharedState::MountEntry& mount)
    {
        const auto volume = active_volume(layout, mount);
        auto bytes = hfs::pack_statfs64(volume);
        if (const auto partition = bsd::hfs_disk::partition(mount.source)) {
            const auto fsid =
                std::array { partition->device(), volume.filesystem_type };
            std::ranges::copy(
                std::as_bytes(std::span { fsid }), bytes.begin() + 48);
        }
        return bytes;
    }

    struct CloseDirectory {
        void operator()(DIR* directory) const
        {
            static_cast<void>(::closedir(directory));
        }
    };

    std::uint8_t directory_entry_type(
        const bsd::CatalogReader::Entry& entry, std::filesystem::file_type type)
    {
        if (entry.type != DT_UNKNOWN)
            return entry.type;

        using enum std::filesystem::file_type;
        switch (type) {
        case block:
            return DT_BLK;
        case character:
            return DT_CHR;
        case directory:
            return DT_DIR;
        case fifo:
            return DT_FIFO;
        case regular:
            return DT_REG;
        case socket:
            return DT_SOCK;
        case symlink:
            return DT_LNK;
        default:
            return DT_UNKNOWN;
        }
    }

} // namespace

std::uint32_t Arm64DarwinKernel::mounted_device_for_path(
    const std::filesystem::path& host) const
{
    // stat/fstat already resolved the vnode. Borrow its ordinary absolute
    // suffix only for mount selection, never for resolution or access checks.
    const std::string_view root = rootfs_.native();
    const std::string_view text = host.native();
    std::string normalized;
    std::string_view guest;
    if (rootfs_.is_absolute() && !root.ends_with('/') && text.starts_with(root) &&
        text.size() > root.size() && text[root.size()] == '/' &&
        text.find("/.", root.size()) == text.npos && text.find("//", root.size()) == text.npos) {
        guest = text.substr(root.size());
    } else {
        normalized = guest_path_for(rootfs_, host);
        guest = normalized;
    }
    const std::shared_lock lock { shared_state_->filesystem_mutex };
    const auto* mount = mounted_volume_locked(*shared_state_, guest);
    const auto partition =
        mount ? bsd::hfs_disk::partition(mount->source) : std::nullopt;
    return partition ? partition->device() : hfs::filesystem_identifier;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::filesystem_control(
    const Arguments& args)
{
    using namespace darwin::error;
    if (const auto denied = bsd::sandbox::enforce(
            *shared_state_, pid(), { .operation = "system-fsctl" }))
        return ReturnValue::failure(denied);
    constexpr std::uint32_t get_mount_time = 0x4004'6812; // SPOTLIGHT_IOC_GET_MOUNT_TIME
    constexpr std::uint32_t get_last_mtime = 0x4004'6813; // SPOTLIGHT_IOC_GET_LAST_MTIME
    const auto options = static_cast<std::uint32_t>(args[3]);
    if ((options & ~fsopt_no_follow) != 0)
        return ReturnValue::failure(invalid_argument);
    const auto path = memory_.read_c_string(args[0], pathname_size);
    if (!path)
        return ReturnValue::failure(bad_address);
    if (path->empty())
        return ReturnValue::failure(no_entry);
    const auto follow = (options & fsopt_no_follow) == 0;
    const auto host = resolve_guest_path(*path, follow);
    if (host.empty())
        return ReturnValue::failure(permission_denied);
    {
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (const auto status = check_assumed_guest_search_locked(*path, follow))
            return ReturnValue::failure(status);
        if (const auto status = check_guest_search_locked(host))
            return ReturnValue::failure(status);
        if (!guest_vnode_metadata_locked(host, follow))
            return ReturnValue::failure(no_entry);
    }
    const auto command = args[1];
    if (command != get_mount_time && command != get_last_mtime)
        return ReturnValue::failure(not_supported);
    const auto mount =
        mounted_volume_for_path(*shared_state_, guest_path_for(rootfs_, host));
    if (!mount || mount->type != "hfs")
        return ReturnValue::failure(not_supported);

    std::uint32_t time = 0;
    if (command == get_mount_time) {
        const std::scoped_lock lock { shared_state_->mach_mutex };
        const auto init = shared_state_->processes.find(1U);
        const auto boot = init == shared_state_->processes.end()
                              ? 0U : init->second.start_wall_nanoseconds;
        time = static_cast<std::uint32_t>(
            mount->mounted_wall_nanoseconds.value_or(boot) / 1'000'000'000U);
    } else {
        const auto disk = bsd::hfs_disk::partition(mount->source);
        const auto mtime = disk ? read_hfs_volume_mtime(rootfs_, *disk)
                                : std::nullopt;
        if (mtime) {
            time = *mtime;
        } else {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            const auto directory = rootfs_ / std::filesystem::path(mount->path).relative_path();
            const auto metadata = guest_vnode_metadata_locked(directory, true);
            if (!metadata)
                return ReturnValue::failure(io);
            time = static_cast<std::uint32_t>(
                std::max<std::int64_t>(0, metadata->modification_time.seconds));
        }
    }
    return memory_.write32(args[2], time) ? ReturnValue { }
                                          : ReturnValue::failure(bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::getattrlist(
    const Arguments& args)
{
    using namespace darwin::error;
    const auto path = memory_.read_c_string(args[0], pathname_size);
    AttributeList list;
    if (!path ||
        !memory_.copy_out(args[1], std::as_writable_bytes(std::span(&list, 1))))
        return ReturnValue::failure(bad_address);
    if (path->empty())
        return ReturnValue::failure(no_entry);

    const hfs::AttributeRequest request { list.common, list.volume,
        list.directory, list.file, list.fork,
        hfs::AttributeTimeLayout::Time64 };
    const auto options = args[4];
    const bool pack_invalid = (options & fsopt_pack_invalid) != 0;
    const bool returned_attributes =
        (request.common & hfs::attribute::common_returned_attributes) != 0;
    if (list.bitmap_count != 5 ||
        !hfs::MetadataProvider::valid_request(request) ||
        (pack_invalid && !returned_attributes)) {
        return ReturnValue::failure(invalid_argument);
    }

    const bool follow = (options & fsopt_no_follow) == 0;
    const auto host = resolve_guest_path(*path, follow);
    if (host.empty())
        return ReturnValue::failure(permission_denied);
    // Seatbelt also consumes the guest mode, even for a name-only query.
    // Keep the packing bitmap unchanged while omitting unrelated xattrs,
    // parent lookups and resource fork probes.
    auto fields = request;
    fields.common |= hfs::attribute::common_access_mask;
    auto metadata = hfs_metadata_.query(host, follow,
        (request.directory & hfs::attribute::directory_entry_count) != 0,
        -1, hfs::MetadataQueryFields::All, &fields);
    if (!metadata)
        return ReturnValue::failure(no_entry);

    const auto guest = request.volume || (request.common & hfs::attribute::common_full_path)
        ? guest_path_for(rootfs_, host) : std::string {};
    const auto label = seatbelt_label();
    const auto mount = request.volume != 0
                           ? mounted_volume_for_path(*shared_state_, guest)
                           : std::nullopt;
    if (request.volume != 0 && (!mount || mount->path != guest))
        return ReturnValue::failure(invalid_argument);
    std::vector<std::byte> result;
    {
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (const auto status = check_assumed_guest_search_locked(*path, follow))
            return ReturnValue::failure(status);
        const auto& overrides = shared_state_->hfs_metadata_overrides;
        if (const auto update = overrides.find(metadata->host_identity);
            update != overrides.end()) {
            hfs::MetadataProvider::apply_override(*metadata, update->second);
        }
        if (const auto denied = check_seatbelt_vnode(
                label, "file-read-metadata", host, metadata->mode))
            return ReturnValue::failure(denied);
        if (mount) {
            result = hfs::MetadataProvider::pack_volume_attributes(
                *metadata, active_volume(hfs_volumes_, *mount), request);
        }
    }
    if (request.volume == 0) {
        result = returned_attributes
                     ? hfs::MetadataProvider::pack_returned_attributes(
                           *metadata, request, guest, pack_invalid)
                     : hfs::MetadataProvider::pack_attributes(
                           *metadata, request, guest);
    }

    const auto size_to_copy = std::min<std::uint64_t>(args[3], result.size());
    const auto reported_size = static_cast<std::uint32_t>(
        (options & fsopt_report_full_size) != 0 ? result.size() : size_to_copy);
    std::memcpy(result.data(), &reported_size, sizeof(reported_size));
    if (!memory_.copy_to_user(args[2], std::span(result).first(size_to_copy)))
        return ReturnValue::failure(bad_address);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::setattrlist(const Arguments& args)
{
    using namespace darwin::error;
    const auto path = memory_.read_c_string(args[0], pathname_size);
    AttributeList list;
    if (!path || !memory_.copy_out(args[1], std::as_writable_bytes(std::span(&list, 1))))
        return ReturnValue::failure(bad_address);
    if (path->empty())
        return ReturnValue::failure(no_entry);
    if (list.bitmap_count != 5 || list.volume || list.directory || list.file || list.fork ||
        (args[4] & ~fsopt_no_follow) != 0)
        return ReturnValue::failure(invalid_argument);
    if ((list.common & ~hfs::attribute::common_creation_time) != 0)
        return ReturnValue::failure(not_supported);

    const bool follow = (args[4] & fsopt_no_follow) == 0;
    const auto host = resolve_guest_path(*path, follow);
    if (host.empty())
        return ReturnValue::failure(permission_denied);
    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    if (const auto status = check_assumed_guest_search_locked(*path, follow))
        return ReturnValue::failure(status);
    if (const auto status = check_guest_search_locked(host))
        return ReturnValue::failure(status);
    const auto metadata = guest_vnode_metadata_locked(host, follow);
    if (!metadata)
        return ReturnValue::failure(no_entry);
    if (list.common == 0)
        return { };

    // The 11A470a carrier overlay copies a user64_timespec, without the
    // length prefix used by getattrlist's output buffer.
    std::array<std::int64_t, 2> creation;
    if (args[3] < sizeof(creation))
        return ReturnValue::failure(invalid_argument);
    if (args[3] > 8192U)
        return ReturnValue::failure(no_memory);
    if (!memory_.accessible(args[2], args[3], MemoryPermission::Read) ||
        !memory_.copy_out(args[2], std::as_writable_bytes(std::span(creation))))
        return ReturnValue::failure(bad_address);
    if (creation[1] < 0 || creation[1] >= 1'000'000'000)
        return ReturnValue::failure(invalid_argument);
    if (creation[0] < std::numeric_limits<std::int32_t>::min() ||
        creation[0] > std::numeric_limits<std::int32_t>::max())
        return ReturnValue::failure(value_too_large);
    if (!writable_guest_path(host))
        return ReturnValue::failure(read_only_filesystem);
    if (const auto denied = check_seatbelt_vnode(label, "file-write-times", host, metadata->mode))
        return ReturnValue::failure(denied);
    const auto uid = current_posix_identity().effective_uid;
    if ((uid != 0 && uid != metadata->owner) ||
        (metadata->flags & 0x0006'0006U) != 0)
        return ReturnValue::failure(operation_not_permitted);

    hfs::MetadataOverride update;
    // The extracted HFS catalog carries creation dates at second precision.
    update.creation_time = hfs::Timestamp { static_cast<std::int32_t>(creation[0]), 0 };
    if (metadata->object_type != 5U && !hfs::MetadataProvider::persist_override(*metadata, update))
        return ReturnValue::failure(io);
    auto& current = shared_state_->hfs_metadata_overrides[metadata->host_identity];
    current.creation_time = update.creation_time;
    // Linux cannot store user xattrs on a link. Its guest date stays on the
    // link's vnode, separately from the target's persisted HFS date.
    const auto after = hfs_metadata_.query(host, follow, false);
    current.observe(after ? *after : *metadata);
    current.change_time = bsd_support::guest_filesystem_timestamp(shared_state_->clock);
    static_cast<void>(shared_state_->guest_file_generation_registry->publish(
        host, GuestFileMutationKind::Metadata));
    publish_fsevent_locked(bsd::FseventType::StatChanged, *metadata);
    shared_state_->note_io_event_transition();
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::getdirentries64(
    const Arguments& args)
{
    using namespace darwin::error;
    const auto file = files_.find(static_cast<int>(args[0]));
    if (file == files_.end() ||
        (file->second.status_flags & darwin::open_flag::access_mode) ==
            darwin::open_flag::write_only) {
        return ReturnValue::failure(bad_file_descriptor);
    }
    const auto host_fd = file->second.descriptor();
    struct stat status { };
    if (::fstat(host_fd, &status) < 0)
        return ReturnValue::failure(host_error());
    if (!S_ISDIR(status.st_mode))
        return ReturnValue::failure(invalid_argument);
    if (const auto label = seatbelt_label()) {
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (const auto denied = check_seatbelt_fd_locked(
                label, "file-read-data", file->second))
            return ReturnValue::failure(denied);
    }

    const auto initial = ::lseek(host_fd, 0, SEEK_CUR);
    if (initial < 0)
        return ReturnValue::failure(host_error());
    if (static_cast<std::uint64_t>(initial) > std::numeric_limits<long>::max())
        return ReturnValue::failure(value_too_large);

    // Enumerate through a separate open description so host readdir buffering
    // does not advance the guest fd past the last entry copied out.
    const auto enumeration_fd =
        ::openat(host_fd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (enumeration_fd < 0)
        return ReturnValue::failure(host_error());
    std::unique_ptr<DIR, CloseDirectory> directory(::fdopendir(enumeration_fd));
    if (!directory) {
        const auto error = host_error();
        ::close(enumeration_fd);
        return ReturnValue::failure(error);
    }
    bsd::CatalogReader catalog(directory.get(), static_cast<long>(initial),
        !writable_guest_path(file->second.path));

    const auto capacity = std::min(args[2], maximum_directory_buffer);
    // Reuse storage for ordinary reads, without retaining a guest-sized
    // allocation after a large directory request.
    thread_local std::vector<std::byte> scratch;
    std::vector<std::byte> large;
    auto& result = capacity <= 64U * 1024U ? scratch : large;
    result.clear();
    auto position = initial;
    const auto& path = file->second.path;
    const bool at_root = path == rootfs_;
    // Reuse the parsed directory prefix for siblings. Dot entries refer to
    // the directory itself or its guest parent, including at the root.
    std::filesystem::path child, parent;
    while (result.size() < capacity) {
        errno = 0;
        const auto* entry = catalog.next();
        if (!entry) {
            if (errno != 0)
                return ReturnValue::failure(host_error());
            break;
        }
        const auto next_position = catalog.position();
        if (next_position < 0)
            return ReturnValue::failure(host_error());

        const std::string_view name(entry->name);
        const auto& entry_path = [&]() -> const std::filesystem::path& {
            if (name == "." || (name == ".." && at_root))
                return path;
            if (name == "..") {
                parent = path.parent_path();
                return parent;
            }
            if (child.empty())
                child = path / name;
            else
                child.replace_filename(name);
            return child;
        }();
        const bool hidden_hfs_record = at_root &&
            (name == "[HFS+ Private Data]" || name == ".HFS+ Private Directory Data\r");
        if (hidden_hfs_record ||
            hfs::MetadataProvider::is_resource_sidecar(entry_path)) {
            position = next_position;
            continue;
        }
        const auto metadata =
            hfs_metadata_.query_directory_entry(entry_path, false);
        if (!metadata) {
            position = next_position;
            continue;
        }
        if (result.capacity() == 0)
            result.reserve(std::min<std::uint64_t>(capacity, 8192));
        if (!hfs::append_directory_entry64(result, capacity, name,
                metadata->catalog_id, static_cast<std::uint64_t>(next_position),
                directory_entry_type(*entry, metadata->type))) {
            break;
        }
        position = next_position;
    }

    if (!memory_.copy_to_user(args[1], result))
        return ReturnValue::failure(bad_address);
    if (::lseek(host_fd, position, SEEK_SET) < 0)
        return ReturnValue::failure(host_error());
    // XNU reports the starting cookie after the read advances the fd.
    if (!memory_.write64(args[3], static_cast<std::uint64_t>(initial)))
        return ReturnValue::failure(bad_address);
    return { .first = result.size() };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::statfs(
    std::uint32_t number, const Arguments& args)
{
    using namespace darwin::error;
    const auto label = seatbelt_label();
    if (number == 347) { // getfsstat64
        std::vector<KernelSharedState::MountEntry> mounts;
        {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            if (args[0] == 0)
                return { .first = shared_state_->mounts.size() };
            mounts = shared_state_->mounts;
        }
        const auto size =
            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[1]));
        if (size < 0)
            return ReturnValue::failure(invalid_argument);
        const auto count = std::min(
            mounts.size(), static_cast<std::size_t>(size) / statfs64_size);
        if (count * statfs64_size >
            std::numeric_limits<std::uint64_t>::max() - args[0])
            return ReturnValue::failure(bad_address);
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        for (std::size_t index = 0; index < count; ++index) {
            if (label) {
                const auto host = rootfs_ / std::filesystem::path(mounts[index].path).relative_path();
                const auto metadata = guest_vnode_metadata_locked(
                    host, true, -1, hfs::MetadataQueryFields::Stat);
                if (const auto denied = check_seatbelt_vnode(label, "file-read-metadata", host,
                        metadata ? std::optional { metadata->mode } : std::nullopt))
                    return ReturnValue::failure(denied);
            }
            const auto bytes = mounted_statfs64(hfs_volumes_, mounts[index]);
            if (!memory_.copy_to_user(args[0] + index * statfs64_size, bytes))
                return ReturnValue::failure(bad_address);
        }
        return { .first = count };
    }

    std::string resolved;
    std::string_view guest;
    if (number == 345) { // statfs64
        const auto path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(bad_address);
        if (path->empty())
            return ReturnValue::failure(no_entry);
        const auto host = resolve_guest_path(*path);
        if (host.empty())
            return ReturnValue::failure(permission_denied);
        resolved = guest_path_for(rootfs_, host);
        guest = resolved;
        struct stat status { };
        const auto disk = bsd::hfs_disk::partition(guest);
        if (!disk &&
            ::stat(host.c_str(), &status) < 0)
            return ReturnValue::failure(host_error());
        if (label) {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            const auto metadata = disk ? std::nullopt : guest_vnode_metadata_locked(
                host, true, -1, hfs::MetadataQueryFields::Stat);
            const auto mode = disk ? bsd::hfs_disk::node_mode
                : metadata ? metadata->mode : status.st_mode;
            if (const auto denied = check_seatbelt_vnode(label, "file-read-metadata", host, mode))
                return ReturnValue::failure(denied);
        }
    } else { // fstatfs64
        const auto fd = static_cast<int>(args[0]);
        const auto file = files_.find(fd);
        if (file == files_.end()) {
            if (!console_fds_.contains(fd))
                return ReturnValue::failure(bad_file_descriptor);
            guest = "/";
        } else {
            if (label) {
                const std::shared_lock lock { shared_state_->filesystem_mutex };
                if (const auto denied = check_seatbelt_fd_locked(
                        label, "file-read-metadata", file->second))
                    return ReturnValue::failure(denied);
            }
            guest = file->second.guest_path;
        }
    }

    std::array<std::byte, statfs64_size> bytes;
    {
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        const auto* mount = mounted_volume_locked(*shared_state_, guest);
        if (!mount)
            return ReturnValue::failure(no_entry);
        bytes = mounted_statfs64(hfs_volumes_, *mount);
    }
    if (!memory_.copy_to_user(args[1], bytes))
        return ReturnValue::failure(bad_address);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::mount_filesystem(
    const Arguments& args)
{
    using namespace darwin::error;
    if (const auto denied = bsd::sandbox::enforce(
            *shared_state_, pid(), { .operation = "file-mount" }))
        return ReturnValue::failure(denied);
    const auto type = memory_.read_c_string(args[0], 16);
    const auto path = memory_.read_c_string(args[1], pathname_size);
    if (!type || !path)
        return ReturnValue::failure(bad_address);
    if (*type != "hfs")
        return ReturnValue::failure(no_such_device);
    if (path->empty())
        return ReturnValue::failure(no_entry);
    if (current_posix_identity().effective_uid != 0)
        return ReturnValue::failure(operation_not_permitted);

    const auto host = resolve_guest_path(*path);
    if (host.empty())
        return ReturnValue::failure(permission_denied);
    struct stat status { };
    if (::stat(host.c_str(), &status) < 0)
        return ReturnValue::failure(host_error());
    if (!S_ISDIR(status.st_mode))
        return ReturnValue::failure(not_directory);
    const auto target = guest_path_for(rootfs_, host);
    const auto flags = static_cast<std::uint32_t>(args[2]);
    if ((flags & (mount_reload | mount_union)) != 0)
        return ReturnValue::failure(operation_not_supported);
    if (!memory_.accessible(
            args[3], hfs_mount_arguments_size, MemoryPermission::Read))
        return ReturnValue::failure(bad_address);
    const auto device_pointer = memory_.read64(args[3]);
    if (!device_pointer)
        return ReturnValue::failure(bad_address);
    const auto source = memory_.read_c_string(*device_pointer, pathname_size);
    if (!source)
        return ReturnValue::failure(bad_address);
    const auto partition = bsd::hfs_disk::partition(*source);
    if (!partition)
        return ReturnValue::failure(no_entry);
    if (partition->character)
        return ReturnValue::failure(not_block_device);
    {
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        const auto& volume =
            hfs_volumes_.for_mounted_device(partition->block_name());
        if (volume.mounted_device != partition->block_name() ||
            volume.mount_point != target)
            return ReturnValue::failure(invalid_argument);
    }

    using namespace darwin::kqueue;
    const auto new_flags = (flags & mount_user_flags) | mount_local |
                           (target == "/" ? mount_root : 0U);
    const auto update = (flags & mount_update) != 0 || target == "/";
    {
        std::unique_lock mount_lock { shared_state_->filesystem_mutex };
        auto& mounts = shared_state_->mounts;
        const auto current = std::ranges::find(
            mounts, target, &KernelSharedState::MountEntry::path);
        std::uint32_t event;
        if (current == mounts.end()) {
            if (update)
                return ReturnValue::failure(invalid_argument);
            mounts.push_back({ *type, target, *source, new_flags,
                shared_state_->clock.wall_time() });
            event = filesystem_note_mount;
        } else {
            if (!update)
                return ReturnValue::failure(device_busy);
            if (current->type != *type || current->source != *source)
                return ReturnValue::failure(invalid_argument);
            if (current->flags == new_flags)
                return { };
            current->flags = new_flags;
            event = filesystem_note_update;
        }
        mount_lock.unlock();
        const std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (const auto& notes = shared_state_->kevent_notifications)
            notes->post_filesystem(event);
        shared_state_->note_io_event_transition();
    }
    output_.line("[vfs] arm64 " + std::string(update ? "remount " : "mount ") +
                 *source + " on " + target);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::unmount_filesystem(
    const Arguments& args)
{
    using namespace darwin::error;
    if (const auto denied = bsd::sandbox::enforce(
            *shared_state_, pid(), { .operation = "file-unmount" }))
        return ReturnValue::failure(denied);
    const auto path = memory_.read_c_string(args[0], pathname_size);
    if (!path)
        return ReturnValue::failure(bad_address);
    if (path->empty())
        return ReturnValue::failure(no_entry);
    const auto host = resolve_guest_path(*path);
    if (host.empty())
        return ReturnValue::failure(permission_denied);
    struct stat status { };
    if (::stat(host.c_str(), &status) < 0)
        return ReturnValue::failure(host_error());

    const auto target = guest_path_for(rootfs_, host);
    const auto flags = static_cast<std::uint32_t>(args[1]);
    std::string source;
    {
        std::unique_lock mount_lock { shared_state_->filesystem_mutex };
        auto& mounts = shared_state_->mounts;
        const auto current = std::ranges::find(
            mounts, target, &KernelSharedState::MountEntry::path);
        if (current == mounts.end())
            return ReturnValue::failure(invalid_argument);
        // ARM64 HFS mounts are owned by root.
        if (current_posix_identity().effective_uid != 0)
            return ReturnValue::failure(operation_not_permitted);
        if ((current->flags & mount_root) != 0 || current->path == "/")
            return ReturnValue::failure(device_busy);
        if ((flags & mount_force) == 0 &&
            (on_mount(working_directory_.generic_string(), target) ||
                std::ranges::any_of(thread_working_directories_,
                    [&](const auto& entry) {
                        return on_mount(entry.second.generic_string(), target);
                    }) ||
                std::ranges::any_of(files_, [&](const auto& file) {
                    return on_mount(file.second.guest_path, target);
                }))) {
            return ReturnValue::failure(device_busy);
        }
        source = std::move(current->source);
        mounts.erase(current);
        mount_lock.unlock();
        const std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (const auto& notes = shared_state_->kevent_notifications)
            notes->post_filesystem(darwin::kqueue::filesystem_note_unmount);
        shared_state_->note_io_event_transition();
    }
    output_.line("[vfs] arm64 unmount " + source + " from " + target);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::change_file_flags(
    std::uint32_t number, const Arguments& args)
{
    using namespace darwin::error;
    const OpenFile* opened = nullptr;
    std::filesystem::path host;
    if (number == darwin::syscall::change_flags_fd) {
        const auto fd = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[0]));
        const auto file = files_.find(fd);
        if (file == files_.end() || file->second.descriptor() < 0)
            return ReturnValue::failure(valid_descriptor(fd)
                    ? invalid_argument : bad_file_descriptor);
        opened = &file->second;
        host = opened->path;
    } else {
        const auto path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(bad_address);
        if (path->empty())
            return ReturnValue::failure(no_entry);
        host = resolve_guest_path(*path);
        if (host.empty())
            return ReturnValue::failure(permission_denied);
    }
    const auto mount =
        mounted_volume_for_path(*shared_state_, guest_path_for(rootfs_, host));
    const auto label = seatbelt_label();
    {
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        const auto descriptor = opened ? opened->descriptor() : -1;
        const auto linked = opened ? linked_descriptor_path(descriptor) : host;
        const auto metadata = guest_vnode_metadata_locked(host, true, descriptor);
        if (!metadata)
            return ReturnValue::failure(host_error());
        if (!mount || (mount->flags & mount_read_only) != 0 ||
            !writable_guest_path(host) || (!linked.empty() && !writable_guest_path(linked)))
            return ReturnValue::failure(read_only_filesystem);
        const auto denied = opened
            ? check_seatbelt_fd_locked(label, "file-write-flags", *opened)
            : check_seatbelt_vnode(label, "file-write-flags", host, metadata->mode);
        if (denied)
            return ReturnValue::failure(denied);

        const auto requested = static_cast<std::uint32_t>(args[1]);
        const auto changed = requested ^ metadata->flags;
        if (changed == 0)
            return { };
        const auto uid = current_posix_identity().effective_uid;
        if (uid != 0 &&
            (uid != metadata->owner || (changed & ~user_settable_file_flags) != 0))
            return ReturnValue::failure(operation_not_permitted);

        auto& update = shared_state_->hfs_metadata_overrides[metadata->host_identity];
        update.observe(*metadata);
        update.flags = requested;
        if (hfs::MetadataProvider::persist_override(*metadata, update)) {
            if (const auto after = hfs_metadata_.query(host, true, false, descriptor))
                update.observe(*after);
        }
        update.change_time =
            bsd_support::guest_filesystem_timestamp(shared_state_->clock);
        if (!linked.empty()) {
            static_cast<void>(shared_state_->guest_file_generation_registry->publish_descriptor(
                linked, descriptor, GuestFileMutationKind::Metadata));
            publish_fsevent_locked(bsd::FseventType::StatChanged, *metadata);
        }
    }
    {
        const std::scoped_lock lock { shared_state_->mach_mutex };
        shared_state_->note_io_event_transition();
    }
    return { };
}

} // namespace ilemu
