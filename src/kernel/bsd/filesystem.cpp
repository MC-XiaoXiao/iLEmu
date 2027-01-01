// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch guest filesystem access, path and directory operations.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/vfs/vfs_syscalls.c

#include "kernel/kernel.hpp"
#include "posix_shared_memory.hpp"
#include "foundation/open_path_cache.hpp"
#include "filesystem/fsevent_info.hpp"
#include "filesystem/hfs_path_configuration.hpp"
#include "filesystem/mounted_volume.hpp"

#include "kernel/baseband_device.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_file_flags.hpp"
#include "kernel/darwin_bpf_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/darwin_packet_filter_device.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kevent_notifications.hpp"
#include "kernel/null_device.hpp"
#include "kernel/offline_serial_device.hpp"
#include "filesystem/guest_file_security.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <unistd.h>

#include "support.hpp"

namespace ilemu {
namespace {

    bool path_stat_call(std::uint32_t number)
    {
        return number == 188U || number == 190U || number == 338U ||
            number == 340U || number == 341U || number == 342U || number == 470U;
    }

    // Only cache ENOENT for a watched leaf on a read-only firmware volume.
    // Use the resolved host name so a redirected guest link or the preferences
    // fallback still goes through normal resolution on every open. Called with
    // filesystem_mutex held, including the mount-table check.
    std::filesystem::file_status read_only_open_status(const KernelSharedState& state,
        const hfs::VolumeLayout& volumes, const std::filesystem::path& root,
        const std::filesystem::path& host, std::error_code& error)
    {
        struct Missing {
            std::string path;
            std::uint64_t parent {}, mutation {};
        };
        static thread_local std::array<Missing, 256> misses;
        if (host.native().size() > 512)
            return std::filesystem::status(host, error);
        auto& entry = misses[std::hash<std::string> {}(host.native()) % misses.size()];
        const auto& registry = *state.guest_file_generation_registry;
        const auto immutable = [&] {
            const auto* mount = kernel_bsd::mounted_entry_for_host_path(root, state.mounts, host);
            return mount && (mount->flags & 1U) &&
                (volumes.for_host_path(host).mount_flags & 1U);
        };
        if (entry.parent && entry.path == host.native() &&
            entry.mutation == registry.mutation_generation() && immutable() &&
            watched_parent_epoch(root, host) == entry.parent) {
            error = std::make_error_code(std::errc::no_such_file_or_directory);
            return std::filesystem::file_status { std::filesystem::file_type::not_found };
        }
        const auto status = std::filesystem::status(host, error);
        if (status.type() != std::filesystem::file_type::not_found ||
            error != std::errc::no_such_file_or_directory || !immutable())
            return status;
        const auto serial = watched_parent_epoch(root, host);
        const auto mutation = registry.mutation_generation();
        struct stat leaf {};
        // A dangling symlink is not proof of absence in this directory.
        if (serial && ::lstat(host.c_str(), &leaf) < 0 && errno == ENOENT &&
            watched_parent_epoch(root, host) == serial && registry.mutation_generation() == mutation)
            entry = { host.native(), serial, mutation };
        return status;
    }

    // PhotoLibrary publishes a finished data fork, then unlinks the staging
    // name. Android app storage can reject link(2) even within one directory.
    // A snapshot is safe for this handoff only. General links need a shared
    // inode and must still report the host error.
    bool staged_media_link(const std::filesystem::path& source,
        const std::filesystem::path& destination, std::error_code error)
    {
        if (error != std::errc::permission_denied &&
            error != std::errc::operation_not_permitted &&
            error != std::errc::operation_not_supported)
            return false;
        const auto dcim = destination.parent_path().parent_path();
        return dcim.filename() == "DCIM" &&
               source.parent_path() == dcim / ".MISC" / "Incoming";
    }

    std::error_code publish_data_fork(const hfs::Metadata& source,
        const std::filesystem::path& destination)
    {
        const auto input = ::open(source.host_path.c_str(),
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (input < 0)
            return { errno, std::generic_category() };
        const auto output = ::open(destination.c_str(),
            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (output < 0) {
            const auto error = errno;
            ::close(input);
            return { error, std::generic_category() };
        }
        int error = 0;
        auto remaining = source.data_length;
        while (remaining) {
            const auto written = ::sendfile(output, input, nullptr,
                std::min<std::uint64_t>(remaining, 16U * 1024U * 1024U));
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0) {
                error = written ? errno : EIO;
                break;
            }
            remaining -= static_cast<std::uint64_t>(written);
        }
        ::close(input);
        if (::close(output) != 0 && !error)
            error = errno;
        if (error)
            ::unlink(destination.c_str());
        return { error, std::generic_category() };
    }

    constexpr std::uint32_t random_device_minor = 0;
    constexpr std::uint32_t console_device_minor = 1;
    constexpr std::uint32_t wifi_event_device_minor = 2;
    constexpr std::uint32_t fsevents_device_minor = 48;

    std::optional<std::string_view> simple_device_kind(std::string_view path)
    {
        if (bsd::null_device::is_path(path))
            return bsd::null_device::descriptor_kind;
        if (path == "/dev/console")
            return "console";
        if (path == "/dev/random" || path == "/dev/urandom" || path == "/dev/srandom")
            return "random";
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::uint32_t> virtual_character_device_minor(
        std::string_view descriptor_kind)
    {
        if (descriptor_kind == "random") {
            return random_device_minor;
        }
        if (descriptor_kind == "fsevents-device")
            return fsevents_device_minor;
        if (descriptor_kind == CompassDevice::descriptor_kind)
            return CompassDevice::device_minor;
        if (descriptor_kind == "console") {
            return console_device_minor;
        }
        if (descriptor_kind == bsd::null_device::descriptor_kind) {
            return bsd::null_device::device_minor;
        }
        if (descriptor_kind ==
            darwin::network::apple80211_driver::event_descriptor_kind) {
            return wifi_event_device_minor;
        }
        if (descriptor_kind == bsd::baseband_device::descriptor_kind) {
            return bsd::baseband_device::device_minor;
        }
        if (descriptor_kind == bsd::offline_serial_device::descriptor_kind) {
            return bsd::offline_serial_device::device_minor;
        }
        if (descriptor_kind == bsd::offline_serial_device::reset_descriptor_kind)
            return bsd::offline_serial_device::reset_device_minor;
        if (const auto minor =
                darwin::packet_filter::minor_for_descriptor(descriptor_kind)) {
            return *minor;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::uint32_t> virtual_character_path_minor(
        std::string_view path, bool compass_available = false)
    {
        if (path == "/dev/fsevents")
            return fsevents_device_minor;
        if (path == "/dev/random" || path == "/dev/urandom" ||
            path == "/dev/srandom") {
            return random_device_minor;
        }
        if (path == "/dev/console") {
            return console_device_minor;
        }
        if (compass_available && path == CompassDevice::path)
            return CompassDevice::device_minor;
        if (bsd::null_device::is_path(path)) {
            return bsd::null_device::device_minor;
        }
        if (path == darwin::network::apple80211_driver::event_device_path) {
            return wifi_event_device_minor;
        }
        if (bsd::baseband_device::is_path(path)) {
            return bsd::baseband_device::device_minor;
        }
        if (bsd::offline_serial_device::is_path(path)) {
            return bsd::offline_serial_device::device_minor;
        }
        if (path == bsd::offline_serial_device::reset_path)
            return bsd::offline_serial_device::reset_device_minor;
        if (const auto minor = darwin::packet_filter::minor_for_path(path)) {
            return *minor;
        }
        return std::nullopt;
    }

} // namespace

bool bsd_support::is_virtual_character_device(std::string_view descriptor_kind)
{
    return virtual_character_device_minor(descriptor_kind).has_value();
}

void CompatibilityKernel::dispatch_bsd_fstat(
    Cpu& cpu, std::uint32_t number, bool filesystem_locked)
{
    auto& registers = cpu.registers();
    const bool wide = number != 189U;
    const auto write_device = [&](std::uint32_t minor, bool character, std::uint16_t mode = 0640) {
        return wide ? write_guest_device_stat64(registers[1], minor, character, mode)
                    : write_guest_device_stat(registers[1], minor, character, mode);
    };
    auto descriptor = registers[0];
    if (fsevent_descriptors_.contains(descriptor)) {
        bsd_error(cpu, darwin::error::bad_file_descriptor);
        return;
    }
    if (const auto duplicate = duplicated_descriptors_.find(descriptor);
        duplicate != duplicated_descriptors_.end()) {
        descriptor = duplicate->second;
    }
    const auto finish_extended_security = [&]() -> bool {
        if (number == 343 && registers[3] != 0 &&
            !memory_.write32(registers[3], 0)) {
            bsd_error(cpu, bsd_support::bad_address);
            return false;
        }
        return true;
    };
    if (const auto queue = kqueues_.find(descriptor);
        queue != kqueues_.end()) {
        if (!write_guest_kqueue_stat(registers[1], 0, wide)) {
            bsd_error(cpu, bsd_support::bad_address);
        } else if (finish_extended_security()) {
            bsd_success(cpu, 0);
        }
        return;
    }
    if (const auto block = virtual_block_descriptors_.find(descriptor);
        block != virtual_block_descriptors_.end()) {
        if (!write_device(block->second.first, block->second.second)) {
            bsd_error(cpu, bsd_support::bad_address);
        } else if (finish_extended_security()) {
            bsd_success(cpu, 0);
        }
        return;
    }
    if (const auto bpf = bpf_descriptors_.find(descriptor);
        bpf != bpf_descriptors_.end()) {
        if (!write_device(32U + bpf->second->minor, true)) {
            bsd_error(cpu, bsd_support::bad_address);
        } else if (finish_extended_security()) {
            bsd_success(cpu, 0);
        }
        return;
    }
    if (const auto device = virtual_descriptors_.find(descriptor);
        device != virtual_descriptors_.end()) {
        const auto minor = virtual_character_device_minor(device->second);
        if (!minor) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (!write_device(*minor, true,
                device->second == "fsevents-device" ? 0644 : 0640)) {
            bsd_error(cpu, bsd_support::bad_address);
        } else if (finish_extended_security()) {
            bsd_success(cpu, 0);
        }
        return;
    }
    const auto found = file_descriptors_.find(descriptor);
    if (found == file_descriptors_.end()) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return;
    }
    const auto description =
        ensure_regular_file_open_description(descriptor);
    if (description && description->posix_shared_memory) {
        if (!bsd::posix_shm::stat32(memory_, registers[1], wide,
                *shared_state_, *description->posix_shared_memory))
            bsd_error(cpu, bsd_support::bad_address);
        else if (finish_extended_security())
            bsd_success(cpu, 0);
        return;
    }
    auto metadata = filesystem_locked
        ? hfs_metadata_.query(found->second, true, false,
            description ? description->host_descriptor() : -1,
            hfs::MetadataQueryFields::Stat)
        : query_hfs_metadata(found->second, true, false,
            description ? description->host_descriptor() : -1,
            hfs::MetadataQueryFields::Stat);
    if (metadata && filesystem_locked)
        apply_volume_metadata_locked(*metadata);
    if (metadata && description && description->device_number() != 0U) {
        metadata->device_number = description->device_number();
        metadata->filesystem_type = description->filesystem_type();
    }
    if (!metadata || !(wide ? write_guest_stat64(registers[1], *metadata)
                            : write_guest_stat(registers[1], *metadata))) {
        bsd_error(cpu, bsd_support::bad_address);
        return;
    }
    if (number == 343 && registers[2] != 0U) {
        const auto stored = query_hfs_named_attribute(*metadata, true,
            bsd::file_security::attribute_name);
        const auto error = bsd::file_security::GuestFileSecurity::copy_out(
            memory_, registers[2], registers[3], stored);
        if (error != 0U) {
            bsd_error(cpu, error);
            return;
        }
    } else if (!finish_extended_security()) {
        return;
    }
    bsd_success(cpu, 0);
    return;
}

// App containers inherit mobile's global preferences until they create their own plist.
std::filesystem::path CompatibilityKernel::resolve_read_path(const Cpu& cpu,
    const std::string& path, bool follow, bool ordinary) const
{
    auto host = ordinary ? resolve_read_only_open(rootfs_, path)
                         : resolve_guest_path(cpu, path, follow);
    if (!host.native().ends_with("/Library/Preferences/.GlobalPreferences.plist"))
        return host;
    const auto container = host.parent_path().parent_path().parent_path();
    const auto applications = container.parent_path().lexically_relative(rootfs_);
    if (applications != "var/mobile/Applications" &&
        applications != "private/var/mobile/Applications")
        return host;
    std::error_code error;
    if (std::filesystem::symlink_status(host, error).type() !=
        std::filesystem::file_type::not_found)
        return host;
    return resolve_guest_path(cpu,
        "/var/mobile/Library/Preferences/.GlobalPreferences.plist", follow);
}

void CompatibilityKernel::dispatch_bsd_lseek(Cpu& cpu)
{
    const auto& registers = cpu.registers();
    auto fd = registers[0];
    if (const auto duplicate = duplicated_descriptors_.find(fd);
        duplicate != duplicated_descriptors_.end()) {
        fd = duplicate->second;
    }
    const auto file = file_descriptors_.find(fd);
    if (file == file_descriptors_.end()) {
        bsd_error(cpu, virtual_descriptors_.contains(fd)
                           ? 29
                           : bsd_support::bad_file_descriptor); // ESPIPE
        return;
    }
    // Resolve a lazy host description before locking the cursor: opening
    // may take filesystem_mutex, while writes acquire that mutex first.
    static_cast<void>(ensure_regular_file_open_description(fd));
    const auto offset_lock = file_offsets_[fd].lock();
    const auto raw_offset =
        static_cast<std::uint64_t>(registers[1]) |
        (static_cast<std::uint64_t>(registers[2]) << 32U);
    const auto offset = static_cast<std::int64_t>(raw_offset);
    std::int64_t base = 0;
    switch (registers[3]) {
    case 0:
        break; // SEEK_SET
    case 1:
        base = static_cast<std::int64_t>(file_offsets_[fd]);
        break; // SEEK_CUR
    case 2: { // SEEK_END
        if (virtual_block_descriptors_.contains(fd)) {
            base = static_cast<std::int64_t>(hfs::VolumeLayout::device_size(
                hfs_volumes_.volume_for_path(
                    file->second.lexically_relative(rootfs_).generic_string())));
            break;
        }
        const auto description = ensure_regular_file_open_description(fd);
        struct stat status { };
        if (!description ||
            ::fstat(description->host_descriptor(), &status) != 0) {
            bsd_error(cpu,
                description
                    ? bsd_support::darwin_filesystem_error(std::error_code {
                          errno, std::generic_category() })
                    : bsd_support::bad_file_descriptor);
            return;
        }
        base = static_cast<std::int64_t>(status.st_size);
        break;
    }
    default:
        bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    if (offset == std::numeric_limits<std::int64_t>::min() ||
        (offset < 0 && base < -offset) ||
        (offset > 0 &&
            base > std::numeric_limits<std::int64_t>::max() - offset)) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    const auto position = base + offset;
    if (position < 0) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    file_offsets_[fd] = static_cast<std::uint64_t>(position);
    const auto result = static_cast<std::uint64_t>(position);
    bsd_success(cpu, static_cast<std::uint32_t>(result),
        static_cast<std::uint32_t>(result >> 32U));
}

void CompatibilityKernel::dispatch_bsd_readlink(Cpu& cpu, const std::string& path)
{
    const auto& registers = cpu.registers();
    if (registers[2] > bsd_support::maximum_io) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    const auto host = resolve_guest_path(cpu, path, false);
    // readlink already rejects non-links. Avoid a separate lstat and
    // parsing the returned bytes as a filesystem::path.
    std::array<char, 4096> local;
    std::vector<char> large;
    std::span<char> buffer = local;
    if (registers[2] > local.size()) {
        large.resize(registers[2]);
        buffer = large;
    }
    const auto length = ::readlink(host.c_str(), buffer.data(), buffer.size());
    if (length < 0) {
        bsd_error(cpu, bsd_support::darwin_filesystem_error({ errno, std::generic_category() }));
        return;
    }
    const auto count = std::min(static_cast<std::uint32_t>(length), registers[2]);
    const auto bytes = std::as_bytes(buffer.first(count));
    if (!memory_.copy_to_user(registers[1], bytes)) {
        bsd_error(cpu, bsd_support::bad_address);
        return;
    }
    bsd_success(cpu, static_cast<std::uint32_t>(count));
}

void CompatibilityKernel::open_simple_device(Cpu& cpu, std::string_view kind, std::uint32_t flags)
{
    const auto fd = allocate_file_descriptor();
    if (!fd) {
        bsd_error(cpu, darwin::error::too_many_open_files);
        return;
    }
    const DarwinFileFlags file_flags { shared_state_->darwin_version };
    virtual_descriptors_.emplace(*fd, kind);
    file_status_flags_[*fd] = file_flags.status(flags, true);
    descriptor_flags_[*fd] = file_flags.descriptor(flags);
    bsd_success(cpu, *fd);
}

bool CompatibilityKernel::open_vnode_locked(
    Cpu& cpu, std::filesystem::path host, std::uint32_t flags, bool lane)
{
    const auto fd = allocate_file_descriptor();
    if (!fd) {
        bsd_error(cpu, darwin::error::too_many_open_files);
        return true;
    }
    // Pin the vnode before publishing the slot. Only the owner can leave a
    // lazy description behind. The catalog, path cache and advisory registry
    // synchronize their own bookkeeping, and mutex_ owns the descriptor maps.
    auto description = open_file_description_locked(host, flags & darwin::open_flag::access_mode);
    if (lane) {
        if (!description)
            return false;
        ++host_poll_descriptor_generation_;
    }
    const DarwinFileFlags file_flags { shared_state_->darwin_version };
    file_descriptors_.emplace(*fd, std::move(host));
    file_offsets_.emplace(*fd, 0);
    file_status_flags_[*fd] = file_flags.status(flags, true);
    descriptor_flags_[*fd] = file_flags.descriptor(flags);
    if (description)
        regular_file_open_descriptions_.emplace(*fd, std::move(description));
    bsd_success(cpu, *fd);
    return true;
}

void CompatibilityKernel::dispatch_bsd_statfs_locked(
    Cpu& cpu, std::uint32_t number, const std::string& path, bool virtual_path)
{
    const auto host = resolve_guest_path(cpu, path);
    std::error_code error;
    if (!virtual_path && !std::filesystem::exists(host, error)) {
        bsd_error(cpu, darwin::error::no_entry);
        return;
    }
    const auto mount = kernel_bsd::mounted_volume_for_host_path(
        hfs_volumes_, rootfs_, shared_state_->mounts, host);
    const auto volume = hfs_volumes_.volume_for_path(mount.mount_point);
    if (number == 345U && output_.enabled("[vfs]"))
        output_.write("[vfs] statfs64 " + path + " volume=" + volume.mount_point +
            " free-blocks=" + std::to_string(volume.free_blocks) + "\n");
    const auto output = cpu.registers()[1];
    if (number == 157U ? write_guest_statfs(output, volume) : write_guest_statfs64(output, volume))
        bsd_success(cpu, 0);
    else
        bsd_error(cpu, bsd_support::bad_address);
}

void CompatibilityKernel::dispatch_bsd_getdirentries(Cpu& cpu, bool extended_entries)
{
    const auto& registers = cpu.registers();
    auto fd = registers[0];
    if (const auto duplicate = duplicated_descriptors_.find(fd);
        duplicate != duplicated_descriptors_.end()) {
        fd = duplicate->second;
    }
    const auto descriptor = file_descriptors_.find(fd);
    if (descriptor == file_descriptors_.end()) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return;
    }
    std::error_code directory_error;
    if (!std::filesystem::is_directory(
            descriptor->second, directory_error)) {
        bsd_error(cpu, 20); // ENOTDIR
        return;
    }
    std::uint32_t enumeration_error = 0;
    const auto* cached = cached_directory_entries(descriptor->second, enumeration_error);
    if (!cached) {
        bsd_error(cpu, enumeration_error);
        return;
    }
    const auto& entries = *cached;
    auto& cursor = file_offsets_[fd];
    const auto cursor_lock = cursor.lock();
    auto entry_index = static_cast<std::size_t>(cursor);
    if (entry_index > entries.size())
        entry_index = entries.size();
    const auto initial_index = entry_index;
    std::vector<std::byte> bytes;
    bytes.reserve(registers[2]);
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffU);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t byte = 0; byte < 4; ++byte) {
            bytes[offset + byte] =
                static_cast<std::byte>(value >> (byte * 8U));
        }
    };
    while (entry_index < entries.size()) {
        const auto& entry = entries[entry_index];
        if (extended_entries) {
            if (!hfs::append_directory_entry64(bytes, registers[2],
                    entry.name, entry.catalog_id, entry_index + 1U, entry.type))
                break;
            ++entry_index;
            continue;
        }
        const auto record_size = static_cast<std::uint16_t>(
            (8U + entry.name.size() + 1U + 3U) & ~3U);
        if (record_size > registers[2] - bytes.size())
            break;
        const auto start = bytes.size();
        bytes.resize(start + record_size);
        put32(start, entry.catalog_id);
        put16(start + 4, record_size);
        bytes[start + 6] = static_cast<std::byte>(entry.type);
        bytes[start + 7] = static_cast<std::byte>(entry.name.size());
        for (std::size_t byte = 0; byte < entry.name.size(); ++byte) {
            bytes[start + 8 + byte] =
                static_cast<std::byte>(entry.name[byte]);
        }
        ++entry_index;
    }
    const auto position_written =
        registers[3] == 0 ||
        (extended_entries ? memory_.write64(registers[3],
                                static_cast<std::uint64_t>(entry_index))
                          : memory_.write32(registers[3],
                                static_cast<std::uint32_t>(initial_index)));
    if (!memory_.copy_to_user(registers[1], bytes) || !position_written) {
        bsd_error(cpu, bsd_support::bad_address);
        return;
    }
    cursor = entry_index;
    bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
}

bool CompatibilityKernel::try_lane_filesystem(Cpu& cpu, std::uint32_t number)
{
    // Shared publication can finish before this task updates its descriptor paths.
    if (!file_rename_effects_.empty())
        return false;
    const auto& r = cpu.registers();
    const auto renaming = [&] {
        return shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) != 0;
    };
    const auto busy = [&] {
        return shared_state_->shared_file_writer->pending() || !shared_state_->file_io.empty();
    };
    // Check the resolved host vnode, never a guest path prefix. While only
    // reads are outstanding the shared namespace lock already suffices.
    const auto lookup_allowed = [&](const std::filesystem::path& host) {
        if (!busy())
            return true;
        const std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
        if (!admission)
            return false;
        if (!shared_state_->shared_file_writer->pending() && shared_state_->file_io.only_reads())
            return true;
        // Only compare identities. O_PATH cannot activate a device or
        // block opening a FIFO. Namespace mutations remain global barriers.
#ifdef O_PATH
        constexpr int mode = O_PATH;
#else
        constexpr int mode = O_RDONLY | O_NONBLOCK;
#endif
        const int fd = ::open(host.c_str(), mode | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            return false;
        const bool allowed = !shared_state_->file_io.conflicts_with_read(fd) &&
            (!shared_state_->shared_file_writer->pending() ||
                !shared_state_->shared_mapping_page_cache->pending_writeback(fd));
        ::close(fd);
        return allowed;
    };
    if (number == darwin::syscall::open) {
        namespace flags = darwin::open_flag;
        if (rootfs_.empty() || (r[1] & flags::access_mode) == flags::access_mode)
            return false;
        const auto path = memory_.read_resident_c_string(r[0]);
        if (!path || path->empty())
            return false;
        const auto device = simple_device_kind(*path);
        if (!device && ((r[1] & (flags::access_mode | flags::create | flags::truncate |
                flags::exclusive | flags::shared_lock | flags::exclusive_lock)) ||
                path->starts_with("/dev/") || *path == CompassDevice::path ||
                path->ends_with("/..namedfork/rsrc") ||
                (host_network_policy_ == HostNetworkPolicy::Host &&
                    (*path == "/etc/resolv.conf" || *path == "/var/run/resolv.conf"))))
            return false;
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (renaming() || (device && busy()))
            return false;
        if (output_.enabled("[vfs]"))
            output_.write("[vfs] open " + *path + "\n");
        if (device) {
            ++host_poll_descriptor_generation_;
            open_simple_device(cpu, *device, r[1]);
            return true;
        }
        const bool ordinary = !r[1] && path->front() == '/';
        auto host = resolve_read_path(cpu, *path, true, ordinary);
        if (!lookup_allowed(host))
            return false;
        std::error_code error;
        const auto status = ordinary
            ? read_only_open_status(*shared_state_, hfs_volumes_, rootfs_, host, error)
            : std::filesystem::status(host, error);
        if (status.type() == std::filesystem::file_type::not_found) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }
        if (!std::filesystem::is_regular_file(status) && !std::filesystem::is_directory(status))
            return false;
        return open_vnode_locked(cpu, std::move(host), r[1], true);
    }
    const std::shared_lock lock { shared_state_->filesystem_mutex, std::try_to_lock };
    if (!lock || renaming())
        return false;
    if (busy() && number != 153U && number != darwin::syscall::read && number != 6U &&
        number != 33U && number != darwin::syscall::fcntl && !path_stat_call(number) &&
        !((number == 220U || number == 349U) && !shared_state_->shared_file_writer->pending() &&
            shared_state_->file_io.only_reads()))
        return false;
    if (number == 10U) {
        // Match unlink's socket lookup before the vnode lookup. Never
        // remove a vnode on a lane: quota, watch and sidecar publication
        // belong to the serial namespace transaction.
        const auto path = memory_.read_resident_c_string(r[0]);
        if (!path)
            return false;
        const auto host = resolve_guest_path(cpu, *path, false);
        {
            const std::unique_lock sockets { shared_state_->socket_mutex, std::try_to_lock };
            if (!sockets || shared_state_->unix_socket_nodes.contains(host.generic_string()))
                return false;
        }
        std::error_code error;
        const auto status = std::filesystem::symlink_status(host, error);
        if (error || status.type() == std::filesystem::file_type::not_found)
            bsd_error(cpu, darwin::error::no_entry);
        else if (std::filesystem::is_directory(status))
            bsd_error(cpu, 21U);
        else
            return false;
        return true;
    }
    if (number == 349U)
        return dispatch_bsd_directory(cpu, number);
    if (number == 6U) {
        const auto fd = r[0];
        if (descriptor_guards_.contains(fd) || duplicated_descriptors_.contains(fd) ||
            virtual_block_descriptors_.contains(fd) || fsevent_descriptors_.contains(fd) ||
            socket_options_.contains(fd) || host_sockets_.contains(fd))
            return false;
        if (const auto device = virtual_descriptors_.find(fd); device != virtual_descriptors_.end()) {
            const auto& kind = device->second;
            if (busy() || (kind != bsd::null_device::descriptor_kind && kind != "console" &&
                kind != "random" && kind != "resolver-config" && kind != "kqueue"))
                return false;
        } else {
            const auto file = regular_file_open_descriptions_.find(fd);
            if (file == regular_file_open_descriptions_.end() || !file_descriptors_.contains(fd) ||
                file->second->posix_shared_memory || file->second->posix_semaphore)
                return false;
            if (busy()) {
                const std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
                const auto host = file->second->host_descriptor();
                if (!admission || (shared_state_->shared_file_writer->pending() &&
                        shared_state_->shared_mapping_page_cache->pending_writeback(host)) ||
                    shared_state_->file_io.conflicts_with_read(host, file->second->identifier()))
                    return false;
            }
            // Only task-local owners can update close_owner without racing
            // a close in another process. A local dup pins the fileglob.
            const auto owners = file->second.use_count();
            if (owners != 1 && owners != std::ranges::count_if(regular_file_open_descriptions_,
                    [&](const auto& slot) { return slot.second == file->second; }))
                return false;
            if ((owners == 1 && file->second->written()) ||
                shared_state_->advisory_file_locks->has_locks_for_close(*file->second, process_.pid))
                return false;
            if (!file->second->is_regular_file()) {
                std::error_code error;
                if (!std::filesystem::is_directory(file_descriptors_.at(fd), error))
                    return false;
            }
        }
        // The ordinary release detaches fd knotes and publishes poll generations.
        if (release_file_descriptor(fd))
            bsd_success(cpu, 0);
        else
            bsd_error(cpu, bsd_support::bad_file_descriptor);
        return true;
    }
    if (number == darwin::syscall::read || number == 153U || number == 344U) {
        const auto duplicate = duplicated_descriptors_.find(r[0]);
        const auto fd = duplicate == duplicated_descriptors_.end() ? r[0] : duplicate->second;
        const auto file = regular_file_open_descriptions_.find(fd);
        if (file == regular_file_open_descriptions_.end() || !file_descriptors_.contains(fd) ||
            file->second->posix_shared_memory || virtual_block_descriptors_.contains(fd) ||
            virtual_descriptors_.contains(fd) || fsevent_descriptors_.contains(fd) ||
            socket_options_.contains(fd) || (number != 153U && !file_offsets_.contains(fd)))
            return false;
        if (number != 344U)
            return file->second->is_regular_file() && try_lane_file_read(cpu, fd, number == 153U);
        // /dev enumeration consults device providers.
        if (descriptor_guards_.contains(r[0]) || descriptor_guards_.contains(fd) ||
            r[2] > 65536U || (r[2] && !memory_.writable_private_data_range(r[1], r[2])) ||
            (r[3] && !memory_.writable_private_data_range(r[3], 8U)) ||
            file_descriptors_.at(fd) == rootfs_ / "dev")
            return false;
        dispatch_bsd_getdirentries(cpu, true);
        return true;
    }
    if (number == 220U)
        return try_lane_getattrlist(cpu);
    if (number == 157U || number == 345U) { // statfs / statfs64
        if (!memory_.writable_private_data_range(r[1], number == 157U ? 272U : 2168U))
            return false;
        const auto path = memory_.read_resident_c_string(r[0]);
        if (!path || path->starts_with("/dev/") || *path == CompassDevice::path)
            return false;
        dispatch_bsd_statfs_locked(cpu, number, *path, false);
        return true;
    }
    if (number == 158U || number == 346U) { // fstatfs / fstatfs64
        // mutex_ pins this open description. Only use an already resolved
        // filesystem under filesystem_mutex. Quota flags are synchronized internally.
        const auto fd = r[0];
        const auto file = regular_file_open_descriptions_.find(fd);
        if (file == regular_file_open_descriptions_.end() || !file_descriptors_.contains(fd) ||
            duplicated_descriptors_.contains(fd) || file->second->posix_shared_memory)
            return false;
        const auto* volume = hfs_volumes_.find_filesystem(
            file->second->device_number(), file->second->filesystem_type());
        const auto size = number == 158U ? 272U : 2168U;
        if (!volume || !memory_.writable_private_data_range(r[1], size))
            return false;
        const auto snapshot = hfs_volumes_.volume_for_path(volume->mount_point);
        const bool copied = number == 158U ? write_guest_statfs(r[1], snapshot)
                                           : write_guest_statfs64(r[1], snapshot);
        if (copied)
            bsd_success(cpu, 0);
        else
            bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    if (number == 199 || number == darwin::syscall::fcntl) {
        const auto duplicate = duplicated_descriptors_.find(r[0]);
        const auto fd = duplicate == duplicated_descriptors_.end() ? r[0] : duplicate->second;
        const auto path = file_descriptors_.find(fd);
        if (path == file_descriptors_.end())
            return false;
        if (number == 199) {
            if (descriptor_guards_.contains(r[0]) || descriptor_guards_.contains(fd))
                return false;
            const auto file = regular_file_open_descriptions_.find(fd);
            if (file == regular_file_open_descriptions_.end() || !file->second->is_regular_file() ||
                file->second->posix_shared_memory || virtual_block_descriptors_.contains(fd) ||
                virtual_descriptors_.contains(fd) || !file_offsets_.contains(fd))
                return false;
            // The existing description avoids lazy open under filesystem_mutex.
            // dup/fork share the cursor lock across SEEK_CUR and the update.
            dispatch_bsd_lseek(cpu);
            return true;
        }
        if (r[1] != darwin::fcntl_command::get_path) {
            // The record-lock handler must not lazily open a vnode under
            // filesystem_mutex. A contended blocking request retries serially.
            const auto file = regular_file_open_descriptions_.find(fd);
            const bool query = r[1] == darwin::fcntl_command::get_record_lock ||
                r[1] == darwin::fcntl_command::get_ofd_lock;
            const bool timed = r[1] == darwin::fcntl_command::set_ofd_lock_timeout || r[1] == 10U;
            const auto size = darwin::record_lock::size + (timed ? 8U : 0U);
            if (file == regular_file_open_descriptions_.end() || !file->second->is_regular_file() ||
                file->second->posix_shared_memory || !memory_.private_anonymous_range(r[2], size) ||
                !memory_.accessible(r[2], size, MemoryPermission::Read) ||
                (query && !memory_.writable_private_data_range(r[2], size)))
                return false;
            // Only SEEK_END depends on file size. The lock adapter reads
            // whence from guest memory again, so rule out conflicting
            // writers for the entire vnode regardless of the input value.
            if (busy()) {
                const std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
                const auto host = file->second->host_descriptor();
                if (!admission || shared_state_->file_io.conflicts_with_read(host, file->second->identifier()) ||
                    (shared_state_->shared_file_writer->pending() &&
                        shared_state_->shared_mapping_page_cache->pending_writeback(host)))
                    return false;
            }
            return dispatch_bsd_record_locking(cpu, r[1], true);
        }
        // F_GETPATH needs only the pinned lexical path, including directories.
        const auto length = path->second.native().size();
        if (length > 4094U)
            return false;
        const auto capacity = static_cast<std::uint32_t>(length + 2U);
        if (!memory_.writable_private_data_range(r[2], capacity))
            return false;
        dispatch_bsd_descriptor_memory(cpu, number, true);
        return true;
    }
    if (number == 58U) {
        if (r[2] > 4096U || (r[2] && !memory_.writable_private_data_range(r[1], r[2])))
            return false;
        const auto path = memory_.read_resident_c_string(r[0]);
        if (!path)
            return false;
        dispatch_bsd_readlink(cpu, *path);
        return true;
    }
    if (number == 33) {
        // A single non-faulting input snapshot also admits path literals
        // stored in resident images. The lane never writes through this pointer.
        const auto path = memory_.read_resident_c_string(r[0]);
        if (!path)
            return false;
        const auto device = simple_device_kind(*path);
        if (!device && (path->starts_with("/dev/") || *path == CompassDevice::path ||
                bsd::baseband_device::is_path(*path) || bsd::baseband_device::is_mux_channel_path(*path)))
            return false;
        if (output_.enabled("[vfs]"))
            output_.write("[vfs] access " + *path + "\n");
        if (device) {
            bsd_success(cpu, 0);
            return true;
        }
        // W_OK selects the ordinary path, without the preferences fallback.
        const auto host = (r[1] & 2U) ? resolve_guest_path(cpu, *path) : resolve_read_path(cpu, *path, true);
        if (!lookup_allowed(host))
            return false;
        std::error_code error;
        if (std::filesystem::exists(host, error))
            bsd_success(cpu, 0);
        else
            bsd_error(cpu, darwin::error::no_entry);
        return true;
    }

    // Both stat layouts use a resident path snapshot and metadata under
    // filesystem_mutex. Variable-size security copyout stays serial.
    if ((number == 341U || number == 342U) && (r[2] || r[3]))
        return false;
    const bool wide = number != 188U && number != 190U;
    const auto size = wide ? 108U : 96U;
    const bool at = number == 470U;
    const auto output = r[at ? 2 : 1];
    constexpr auto nofollow = 0x20U;
    if ((at && (r[3] & ~nofollow)) || !memory_.writable_private_data_range(output, size))
        return false;
    auto path = memory_.read_resident_c_string(r[at ? 1 : 0]);
    if (!path)
        return false;
    if (at) {
        path = guest_path_at(cpu, r[0], std::move(*path));
        if (!path)
            return true; // The descriptor or pathname error is final.
    }
    if (*path == CompassDevice::path || bsd::baseband_device::is_path(*path) ||
        bsd::baseband_device::is_mux_channel_path(*path))
        return false;
    const auto write_device = [&](std::uint32_t minor, bool character, std::uint16_t mode = 0640) {
        return wide ? write_guest_device_stat64(output, minor, character, mode)
                    : write_guest_device_stat(output, minor, character, mode);
    };
    bool copied;
    if (const auto minor = virtual_character_path_minor(*path)) {
        copied = write_device(*minor, true, *path == "/dev/fsevents" ? 0644 : 0640);
    } else if (const auto bpf_minor = darwin::bpf::device_minor(*path)) {
        copied = write_device(32U + *bpf_minor, true);
    } else if (const auto* device = hfs_volumes_.find_device(*path)) {
        copied = write_device(device->device_number & 0x00ff'ffffU,
            path->starts_with("/dev/rdisk"));
    } else {
        const bool follow = at ? !(r[3] & nofollow) :
            number == 188U || number == 338U || number == 341U;
        const auto host = resolve_read_path(cpu, *path, follow);
        if (!lookup_allowed(host))
            return false;
        auto metadata = hfs_metadata_.query(host, follow, false, -1, hfs::MetadataQueryFields::Stat);
        if (!metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }
        apply_volume_metadata_locked(*metadata);
        copied = wide ? write_guest_stat64(output, *metadata) : write_guest_stat(output, *metadata);
    }
    if (copied)
        bsd_success(cpu, 0);
    else
        bsd_error(cpu, bsd_support::bad_address);
    return true;
}

void CompatibilityKernel::dispatch_bsd_filesystem(
    Cpu& cpu, std::uint32_t number)
{
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    service_completed_file_renames();
    const auto virtual_stream_io = (number == 3U || number == 4U) &&
        !file_descriptors_.contains(cpu.registers()[0]);
    const bool writing = shared_state_->shared_file_writer->pending();
    const bool queued = !shared_state_->file_io.empty();
    const bool lookup = number == darwin::syscall::open || number == 33U || path_stat_call(number);
    if ((writing || queued) && lookup && try_lane_filesystem(cpu, number))
        return;
    // A pinned pread can enter the queue during unrelated VM writeback.
    // The queue checks eligibility before either issuing or committing it.
    const bool pinned_read = number == 153U &&
        regular_file_open_descriptions_.contains(cpu.registers()[0]);
    if (!virtual_stream_io && writing && !pinned_read && defer_filesystem_dispatch(cpu, number))
        return;
    if (queued && number != 6 && number != 153 && number != 154 &&
        number != darwin::syscall::synchronize_file &&
        !(number == 220U && shared_state_->file_io.only_reads()) &&
        defer_filesystem_dispatch(cpu, number))
        return;
    if (shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) != 0 &&
        filesystem_dispatch_conflicts_with_rename(cpu, number) &&
        defer_filesystem_dispatch(cpu, number))
        return;
    if (number == 136U || number == 475U || number == 220U) {
        dispatch_bsd_filesystem_metadata(cpu, number);
        return;
    }
    if (dispatch_bsd_directory(cpu, number))
        return;
    if (dispatch_bsd_filesystem_control(cpu, number)) {
        return;
    }
    if (dispatch_bsd_filesystem_persistence(cpu, number)) {
        return;
    }
    if (dispatch_bsd_filesystem_timestamps(cpu, number)) {
        return;
    }
    if (dispatch_bsd_filesystem_locking(cpu, number)) {
        return;
    }
    if (dispatch_bsd_filesystem_ownership(cpu, number)) {
        return;
    }
    auto& registers = cpu.registers();
    const auto charge_quota = [&](const std::filesystem::path& host,
                                  std::uint32_t owner, std::uint32_t group,
                                  std::int64_t bytes, std::int64_t inodes,
                                  bool release = false) {
        return hfs_volumes_.quotas.change(hfs_volumes_.for_host_path(host).mount_point,
            owner, group, bytes, inodes, release || process_.effective_uid == 0,
            static_cast<std::uint32_t>(shared_state_->clock.now() / 1'000'000'000U));
    };
    const auto volume_for_descriptor_path =
        [&](const auto& host_path) -> hfs::VolumeMetadata {
        const auto relative = host_path.lexically_normal().lexically_relative(
            rootfs_.lexically_normal());
        if (relative.empty() &&
            host_path.lexically_normal() != rootfs_.lexically_normal()) {
            return hfs_volumes_.volume_for_path("/");
        }
        const auto& volume = kernel_bsd::mounted_volume_for_host_path(
            hfs_volumes_, rootfs_, shared_state_->mount_snapshot(), host_path);
        return hfs_volumes_.volume_for_path(volume.mount_point);
    };
    const auto volume_for_open_descriptor = [&](std::uint32_t descriptor)
        -> hfs::VolumeMetadata {
        const auto opened = regular_file_open_descriptions_.find(descriptor);
        if (opened != regular_file_open_descriptions_.end()) {
            if (const auto* volume = hfs_volumes_.find_filesystem(
                    opened->second->device_number(),
                    opened->second->filesystem_type()))
                return hfs_volumes_.volume_for_path(volume->mount_point);
        }
        const auto file = file_descriptors_.find(descriptor);
        return file == file_descriptors_.end() ? hfs_volumes_.volume_for_path("/")
            : volume_for_descriptor_path(file->second);
    };
    const auto reject_unavailable_baseband = [&](std::string_view path) {
        if (!bsd::baseband_device::is_path(path) ||
            shared_state_->baseband_device_state.available()) {
            return false;
        }
        bsd_error(cpu, darwin::error::no_such_device_or_address);
        return true;
    };
    switch (number) {
    case darwin::syscall::path_configuration: {
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto host = resolve_guest_path(cpu, *path, true);
        if (!hfs_metadata_.query_directory_entry(host, true)) {
            bsd_error(cpu, bsd_support::darwin_filesystem_error(
                std::error_code { errno, std::generic_category() }, 2U));
            return;
        }
        if (const auto value = hfs::PathConfiguration::value(registers[1]))
            bsd_success(cpu, *value);
        else
            bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    case darwin::syscall::filesystem_path_from_id: {
        // XNU fsgetpath: fsid_t followed by an unaligned syscall uint64_t
        // object ID; the return count includes the terminating NUL.
        const auto fsid = memory_.read32(registers[2]);
        const auto fsid_type = memory_.read32(registers[2] + 4U);
        if (!fsid || !fsid_type) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (registers[1] > 4096U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        if (!kernel_bsd::mounted_volume_for_filesystem_id(
                hfs_volumes_, shared_state_->mount_snapshot(), *fsid, *fsid_type)) {
            bsd_error(cpu, 45U); // ENOTSUP: no matching mounted filesystem
            return;
        }
        const auto object_id = static_cast<std::uint64_t>(registers[3]) |
            (static_cast<std::uint64_t>(registers[4]) << 32U);
        const auto host = hfs_metadata_.path_for_catalog_id(object_id);
        if (!host || !kernel_bsd::matches_filesystem_id(
                volume_for_descriptor_path(*host), *fsid, *fsid_type)) {
            bsd_error(cpu, 2U);
            return;
        }
        const auto relative = host->lexically_relative(rootfs_);
        const auto path = (*host == rootfs_ ? std::filesystem::path { "/" }
                          : std::filesystem::path { "/" } / relative).generic_string();
        if (path.size() + 1U > registers[1]) {
            bsd_error(cpu, 28U); // ENOSPC, as build_path reports
            return;
        }
        if (!memory_.copy_to_user(registers[0], std::as_bytes(
                std::span { path.c_str(), path.size() + 1U }))) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, static_cast<std::uint32_t>(path.size() + 1U));
        return;
    }
    case 9: { // link
        const auto source_path = memory_.read_c_string(registers[0]);
        const auto destination_path = memory_.read_c_string(registers[1]);
        if (!source_path || !destination_path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto source = resolve_guest_path(cpu, *source_path, true);
        const auto destination = resolve_guest_path(cpu, *destination_path, false);
        std::error_code error;
        const auto status = std::filesystem::status(source, error);
        if (error || status.type() == std::filesystem::file_type::not_found) {
            bsd_error(cpu, bsd_support::darwin_filesystem_error(error, 2U));
            return;
        }
        if (std::filesystem::is_directory(status)) {
            bsd_error(cpu, 1U); // EPERM
            return;
        }
        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            std::filesystem::create_hard_link(source, destination, error);
            if (!error) {
                const auto source_resource =
                    hfs::MetadataProvider::resource_sidecar(source);
                const auto destination_resource =
                    hfs::MetadataProvider::resource_sidecar(destination);
                std::error_code resource_error;
                if (std::filesystem::is_regular_file(
                        source_resource, resource_error)) {
                    std::filesystem::create_hard_link(
                        source_resource, destination_resource, resource_error);
                    if (resource_error) {
                        std::filesystem::remove(destination, error);
                        error = resource_error;
                    }
                }
            }
        }
        if (staged_media_link(source, destination, error) &&
            std::filesystem::is_regular_file(status)) {
            const auto original = query_hfs_metadata(source, true, false);
            if (original && !original->resource_length) {
                const auto bytes = static_cast<std::int64_t>(
                    hfs::quota_allocation(original->data_length));
                if (const auto quota_error = charge_quota(destination,
                        original->owner, original->group, bytes, 1)) {
                    bsd_error(cpu, quota_error);
                    return;
                }
                const std::lock_guard lock { shared_state_->filesystem_mutex };
                error = publish_data_fork(*original, destination);
                if (!error) {
                    const auto copy = hfs_metadata_.query(destination, false,
                        false, -1, hfs::MetadataQueryFields::Identity);
                    if (copy) {
                        auto& update = shared_state_->hfs_metadata_overrides[
                            copy->host_identity];
                        update.observe(*copy);
                        update.mode = original->mode;
                        update.owner = original->owner;
                        update.group = original->group;
                        update.data_protection_class =
                            original->data_protection_class;
                        update.creation_time = original->creation_time;
                        update.modification_time = original->modification_time;
                        persist_hfs_metadata(*copy, update);
                    } else {
                        ::unlink(destination.c_str());
                        error = std::make_error_code(std::errc::io_error);
                    }
                }
                if (error)
                    static_cast<void>(charge_quota(destination, original->owner,
                        original->group, -bytes, -1, true));
            }
        }
        if (error) {
            bsd_error(cpu, bsd_support::darwin_filesystem_error(error));
            return;
        }
        output_.write(
            "[vfs] link " + *source_path + " -> " + *destination_path + "\n");
        directory_entries_cache_.clear();
        publish_fsevent(FseventType::CreateFile, destination);
        publish_fsevent(FseventType::StatChanged, destination.parent_path());
        bsd_success(cpu, 0);
        return;
    }
    case 10: { // unlink
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        {
            const auto node_path = resolve_guest_path(cpu, *path, false).generic_string();
            std::lock_guard socket_lock { shared_state_->socket_mutex };
            if (const auto node = shared_state_->unix_socket_nodes.find(node_path);
                node != shared_state_->unix_socket_nodes.end()) {
                const auto object = node->second.io_object_id;
                shared_state_->unix_socket_nodes.erase(node);
                if (object)
                    shared_state_->note_io_object_transition(object);
                // Existing connections and the listening open description
                // remain alive, but new pathname lookups must stop now.
                shared_state_->unix_listeners.erase(node_path);
                output_.write("[network] unlink " + *path + "\n");
                bsd_success(cpu, 0);
                return;
            }
        }
        std::error_code error;
        const auto host = resolve_guest_path(cpu, *path, false);
        const auto status = std::filesystem::symlink_status(host, error);
        if (error || status.type() == std::filesystem::file_type::not_found) {
            bsd_error(cpu, 2);
            return;
        }
        if (std::filesystem::is_directory(status)) {
            bsd_error(cpu, 21); // EISDIR
            return;
        }
        const auto metadata = query_hfs_metadata(host, false);
        const auto event_info = metadata
            ? std::optional { make_fsevent_file_info(*metadata) } : std::nullopt;
        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            if (!std::filesystem::remove(host, error)) {
                bsd_error(cpu, bsd_support::darwin_filesystem_error(error, 2U));
                return;
            }
            std::error_code resource_error;
            static_cast<void>(std::filesystem::remove(
                hfs::MetadataProvider::resource_sidecar(host), resource_error));
            // HFS vnode metadata belongs to the inode, not to one catalog
            // name.  Keep it while another hard link still names the inode.
            if (metadata && metadata->link_count <= 1U) {
                shared_state_->hfs_metadata_overrides.erase(
                    metadata->host_identity);
                shared_state_->hfs_named_attribute_overrides.erase(
                    metadata->host_identity);
            }
        }
        if (metadata && metadata->link_count <= 1U)
            static_cast<void>(charge_quota(host, metadata->owner, metadata->group,
                -static_cast<std::int64_t>(hfs::quota_allocation(metadata->data_length) +
                    metadata->resource_allocation_size), -1, true));
        static_cast<void>(
            shared_state_->guest_file_generation_registry->publish(
                host, GuestFileMutationKind::Unlink));
        directory_entries_cache_.clear();
        output_.write("[vfs] unlink " + *path + "\n");
        publish_fsevent(FseventType::Delete, host, {}, event_info);
        bsd_success(cpu, 0);
        return;
    }
    case 5: // open
    case 216: // open_dprotected_np
    case 463: // openat
    case 464: // openat_nocancel
    case 479: { // openbyid_np
        const bool relative_to_descriptor = number == 463U || number == 464U;
        const bool by_identifier = number == 479U;
        const auto flags = registers[relative_to_descriptor || by_identifier ? 2 : 1];
        const auto mode = number == 216U ? registers[4]
                          : by_identifier ? 0U
                          : relative_to_descriptor ? registers[3]
                                                   : registers[2];
        constexpr std::uint32_t raw_encrypted = 1U; // O_DP_GETRAWENCRYPTED
        if (number == 216U && (registers[3] & raw_encrypted) != 0U &&
            (flags & darwin::open_flag::access_mode) !=
                darwin::open_flag::read_only) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        if ((flags & darwin::open_flag::access_mode) ==
            darwin::open_flag::access_mode) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        const DarwinFileFlags file_flags { shared_state_->darwin_version };
        // The VFS exposes an unencrypted volume (F_GETPROTECTIONCLASS=0).
        // Raw reads therefore use the same bytes and descriptor lifecycle as
        // open; a requested creation class adds no encryption metadata.
        std::optional<std::string> path;
        if (by_identifier) {
            // XNU openbyid_np resolves the catalog object and enters the same
            // open path as a pathname call; it does not create another vnode.
            if (process_.effective_uid != 0U) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return;
            }
            const auto fsid = memory_.read32(registers[0]);
            const auto fsid_type = memory_.read32(registers[0] + 4U);
            const auto object = memory_.read64(registers[1]);
            if (!fsid || !fsid_type || !object) {
                bsd_error(cpu, darwin::error::bad_address);
                return;
            }
            const auto host = kernel_bsd::mounted_volume_for_filesystem_id(
                hfs_volumes_, shared_state_->mount_snapshot(), *fsid, *fsid_type)
                ? hfs_metadata_.path_for_catalog_id(*object) : std::nullopt;
            if (!host || !kernel_bsd::matches_filesystem_id(
                    volume_for_descriptor_path(*host), *fsid, *fsid_type)) {
                bsd_error(cpu, darwin::error::no_entry);
                return;
            }
            path = (*host == rootfs_ ? std::filesystem::path { "/" }
                : std::filesystem::path { "/" } / host->lexically_relative(rootfs_))
                .generic_string();
        } else {
            path = relative_to_descriptor
                ? read_guest_path_at(cpu, registers[0], registers[1])
                : memory_.read_c_string(registers[0]);
        }
        if (!path) {
            if (!relative_to_descriptor)
                bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (path->empty()) {
            bsd_error(cpu, darwin::error::no_entry);
            return;
        }
        if (rootfs_.empty()) {
            bsd_error(cpu, 2); // ENOENT
            return;
        }
        const auto ordinary = number == 5U && flags == 0U &&
            path->front() == '/' && !path->starts_with("/dev/") &&
            !path->ends_with("/..namedfork/rsrc");
        const auto read_only = (flags & (darwin::open_flag::access_mode |
            darwin::open_flag::create | darwin::open_flag::truncate)) ==
            darwin::open_flag::read_only;
        auto host = read_only ? resolve_read_path(cpu, *path, true, ordinary)
                              : resolve_guest_path(cpu, *path);
        std::shared_ptr<bsd::baseband_device::OpenDescription>
            baseband_description;
        if (*path == "/dev/fsevents") {
            // XNU fseventsopen checks the caller's superuser credential.
            if (process_.effective_uid != 0U) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return;
            }
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, darwin::error::too_many_open_files);
                return;
            }
            virtual_descriptors_[*fd] = "fsevents-device";
            file_status_flags_[*fd] = file_flags.status(flags, true);
            descriptor_flags_[*fd] = file_flags.descriptor(flags);
            bsd_success(cpu, *fd);
            return;
        }
        output_.write("[vfs] open " + *path + "\n");
        if (reject_unavailable_baseband(*path)) {
            return;
        }
        if (bsd::baseband_device::is_mux_channel_path(*path) &&
            !shared_state_->baseband_device_state.mux_channel_path_available(
                *path)) {
            // This profile has no guest-visible DLCI setup capability. Do not
            // allocate a descriptor that could be mistaken for a modem
            // endpoint.
            constexpr auto error = darwin::error::no_such_device_or_address;
            bsd_error(cpu, error);
            return;
        }
        if (host_network_policy_ == HostNetworkPolicy::Host &&
            (*path == "/etc/resolv.conf" || *path == "/var/run/resolv.conf")) {
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            virtual_descriptors_.emplace(*fd, "resolver-config");
            file_offsets_.emplace(*fd, 0);
            file_status_flags_[*fd] = file_flags.status(flags, true);
            descriptor_flags_[*fd] = file_flags.descriptor(flags);
            bsd_success(cpu, *fd);
            return;
        }
        if (bsd::baseband_device::is_path(*path)) {
            if (!shared_state_->baseband_device_state.available()) {
                // There is no modem attached to the simulator. Report the same
                // device-level failure a real kernel returns before a client
                // can send an AT command; do not turn a silent successful write
                // into a fake radio state.
                bsd_error(cpu, darwin::error::no_such_device_or_address);
                return;
            }
            baseband_description =
                shared_state_->baseband_device_state.open_description(
                    *path, process_.pid);
            if (!baseband_description) {
                bsd_error(cpu, darwin::error::device_busy);
                return;
            }
        }
        if (const auto minor = darwin::bpf::device_minor(*path)) {
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            virtual_descriptors_.emplace(*fd, darwin::bpf::descriptor_kind);
            auto state = std::make_shared<darwin::bpf::DescriptorState>();
            state->minor = *minor;
            bpf_descriptors_.emplace(*fd, std::move(state));
            file_status_flags_[*fd] = file_flags.status(flags, true);
            descriptor_flags_[*fd] = file_flags.descriptor(flags);
            bsd_success(cpu, *fd);
            return;
        }
        if (const auto minor = darwin::packet_filter::minor_for_path(*path)) {
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            virtual_descriptors_.emplace(
                *fd, *minor == darwin::packet_filter::manager_minor
                         ? darwin::packet_filter::manager_descriptor_kind
                         : darwin::packet_filter::control_descriptor_kind);
            file_status_flags_[*fd] = file_flags.status(flags, true);
            descriptor_flags_[*fd] = file_flags.descriptor(flags);
            bsd_success(cpu, *fd);
            return;
        }
        if (*path == darwin::network::apple80211_driver::event_device_path) {
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            virtual_descriptors_.emplace(
                *fd, darwin::network::apple80211_driver::event_descriptor_kind);
            namespace driver = darwin::network::apple80211_driver;
            auto stream = std::make_shared<driver::EventStream>();
            {
                std::lock_guard socket_lock { shared_state_->socket_mutex };
                auto& listeners = shared_state_->wifi_event_listeners;
                std::erase_if(listeners,
                    [](const auto& entry) { return entry.expired(); });
                listeners.emplace_back(stream);
                stream->enqueue(driver::link_event(wifi_state_->snapshot()));
            }
            wifi_driver_event_streams_.emplace(*fd, std::move(stream));
            file_status_flags_[*fd] = file_flags.status(flags, true);
            descriptor_flags_[*fd] = file_flags.descriptor(flags);
            bsd_success(cpu, *fd);
            return;
        }
        if (const auto kind = simple_device_kind(*path)) {
            open_simple_device(cpu, *kind, flags);
            return;
        }
        if ((bsd::baseband_device::is_path(*path) &&
                shared_state_->baseband_device_state.available()) ||
            bsd::offline_serial_device::is_path(*path) ||
            *path == bsd::offline_serial_device::reset_path ||
            (*path == CompassDevice::path && shared_state_->sensors &&
                shared_state_->sensors->available(MotionSensor::MagneticField))) {
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            const auto kind = *path == CompassDevice::path
                                  ? CompassDevice::descriptor_kind
                              : bsd::baseband_device::is_path(*path)
                                  ? bsd::baseband_device::descriptor_kind
                              : bsd::offline_serial_device::is_path(*path)
                                  ? bsd::offline_serial_device::descriptor_kind
                                  : bsd::offline_serial_device::reset_descriptor_kind;
            virtual_descriptors_.emplace(*fd, kind);
            if (kind == bsd::offline_serial_device::reset_descriptor_kind)
                bluetooth_reset_open_descriptions_[*fd] =
                    std::make_shared<bsd::offline_serial_device::ResetOpenDescription>(
                        shared_state_->offline_serial);
            if (baseband_description)
                baseband_open_descriptions_[*fd] =
                    std::move(baseband_description);
            file_status_flags_[*fd] = file_flags.status(flags, true);
            descriptor_flags_[*fd] = file_flags.descriptor(flags);
            bsd_success(cpu, *fd);
            return;
        }
        if (const auto* device = hfs_volumes_.find_device(*path)) {
            const auto& volume = *device;
            const auto backing = rootfs_ /
                std::filesystem::path { volume.mount_point }.relative_path();
            std::error_code backing_error;
            if (!std::filesystem::is_directory(backing, backing_error)) {
                bsd_error(cpu, 2);
                return;
            }
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            file_descriptors_.emplace(*fd, backing);
            file_offsets_.emplace(*fd, 0);
            file_status_flags_[*fd] = file_flags.status(flags, true);
            descriptor_flags_[*fd] = file_flags.descriptor(flags);
            const auto minor = volume.device_number & 0x00ff'ffffU;
            virtual_block_descriptors_.emplace(
                *fd, std::pair { minor, path->starts_with("/dev/rdisk") });
            bsd_success(cpu, *fd);
            return;
        }
        std::error_code error;
        bool created = false;
        bool truncated = false;
        const auto previous_metadata = hfs_volumes_.quotas.active(
            hfs_volumes_.for_host_path(host).mount_point)
            ? query_hfs_metadata(host, true, false) : std::nullopt;
        {
            std::lock_guard filesystem_lock { shared_state_->filesystem_mutex };
            auto status = ordinary
                ? read_only_open_status(*shared_state_, hfs_volumes_, rootfs_, host, error)
                : std::filesystem::status(host, error);
            const auto exists = std::filesystem::exists(status);
            // Match exists(path, error) for a known not_found status.
            if (std::filesystem::status_known(status))
                error.clear();
            if (error && error != std::errc::no_such_file_or_directory) {
                bsd_error(cpu, error == std::errc::permission_denied
                                   ? darwin::error::permission_denied
                                   : darwin::error::io);
                return;
            }
            error.clear();
            if (exists && (flags & (darwin::open_flag::create |
                                       darwin::open_flag::exclusive)) ==
                              (darwin::open_flag::create |
                                  darwin::open_flag::exclusive)) {
                bsd_error(cpu, darwin::error::file_exists);
                return;
            }
            if (!exists) {
                if ((flags & darwin::open_flag::create) == 0) {
                    bsd_error(cpu, darwin::error::no_entry);
                    return;
                }
                if (!std::filesystem::is_directory(host.parent_path(), error)) {
                    bsd_error(cpu, darwin::error::no_entry);
                    return;
                }
                if (const auto quota_error = charge_quota(host,
                        process_.effective_uid, process_.effective_gid, 0, 1)) {
                    bsd_error(cpu, quota_error);
                    return;
                }
                std::ofstream create { host,
                    std::ios::binary | std::ios::trunc };
                if (!create) {
                    static_cast<void>(charge_quota(host, process_.effective_uid,
                        process_.effective_gid, 0, -1, true));
                    bsd_error(cpu, darwin::error::io);
                    return;
                }
                created = true;
                static_cast<void>(
                    shared_state_->guest_file_generation_registry->publish(
                        host, GuestFileMutationKind::InstallReplace));
                output_.write("[vfs] create " + *path + " mode=" +
                              std::to_string(mode & 07777U) + "\n");
            }
            if (created)
                status = std::filesystem::status(host, error);
            if (error || (!std::filesystem::is_regular_file(status) &&
                             !std::filesystem::is_directory(status))) {
                bsd_error(cpu, error == std::errc::permission_denied
                                   ? darwin::error::permission_denied
                                   : darwin::error::no_entry);
                return;
            }
            const auto access = flags & darwin::open_flag::access_mode;
            if (std::filesystem::is_directory(status) &&
                access != darwin::open_flag::read_only) {
                bsd_error(cpu, darwin::error::is_directory);
                return;
            }
            if (std::filesystem::is_regular_file(status) &&
                (flags & darwin::open_flag::truncate) != 0 &&
                access != darwin::open_flag::read_only) {
                std::filesystem::resize_file(host, 0, error);
                if (error) {
                    bsd_error(cpu, darwin::error::io);
                    return;
                }
                if (previous_metadata)
                    static_cast<void>(charge_quota(host, previous_metadata->owner, previous_metadata->group,
                        -static_cast<std::int64_t>(hfs::quota_allocation(previous_metadata->data_length)), 0, true));
                const auto truncated_file =
                    shared_state_->guest_file_generation_registry->publish(
                        host, GuestFileMutationKind::Truncate);
                if (truncated_file.generation)
                    shared_state_->shared_mapping_page_cache->reflect_truncate(
                        *truncated_file.generation);
                truncated = true;
            }
        }
        if (created) {
            const auto timestamp =
                bsd_support::guest_filesystem_timestamp(shared_state_->clock);
            const auto metadata = hfs_metadata_.query(host, true, false, -1,
                hfs::MetadataQueryFields::Identity);
            if (!metadata) {
                bsd_error(cpu, darwin::error::io);
                return;
            }
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            auto& metadata_override =
                shared_state_->hfs_metadata_overrides[metadata->host_identity];
            metadata_override.observe(*metadata);
            metadata_override.mode =
                0100000U | (mode & ~process_.file_creation_mask & 07777U);
            metadata_override.owner = process_.effective_uid;
            metadata_override.group = process_.effective_gid;
            metadata_override.creation_time = timestamp;
            metadata_override.modification_time = timestamp;
            metadata_override.change_time = timestamp;
            persist_hfs_metadata(*metadata, metadata_override);
        }
        if (created)
            directory_entries_cache_.clear();
        if (created)
            publish_fsevent(FseventType::CreateFile, host);
        else if (truncated)
            publish_fsevent(FseventType::StatChanged, host);
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        open_vnode_locked(cpu, std::move(host), flags, false);
        return;
    }
    case 6: { // close
        const auto fd = registers[0];
        if (reject_guarded_descriptor(cpu, fd, DarwinFileGuard::close))
            return;
        if (!release_file_descriptor(fd)) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
        } else {
            bsd_success(cpu, 0);
        }
        return;
    }
    case 18: { // getfsstat / legacy ogetfsstat
        const auto mounts = shared_state_->mount_snapshot();
        const auto mount_count =
            static_cast<std::uint32_t>(mounts.size());
        if (registers[0] == 0) {
            bsd_success(cpu, mount_count);
            return;
        }
        constexpr std::uint32_t guest_statfs_size = 272;
        const auto capacity = registers[1] / guest_statfs_size;
        const auto count = std::min(capacity, mount_count);
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto& mount = mounts[index];
            const auto* source = hfs_volumes_.find_device(mount.source);
            auto volume = hfs_volumes_.volume_for_path(
                source ? source->mount_point : mount.path);
            volume.mount_point = mount.path;
            if (!mount.source.empty())
                volume.mounted_device = mount.source;
            if (!write_guest_statfs(
                    registers[0] + index * guest_statfs_size, volume)) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
        }
        bsd_success(cpu, count);
        return;
    }
    case 33: { // access
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        output_.write("[vfs] access " + *path + "\n");
        if (reject_unavailable_baseband(*path)) {
            return;
        }
        if (bsd::baseband_device::is_mux_channel_path(*path) &&
            !shared_state_->baseband_device_state.mux_channel_path_available(
                *path)) {
            bsd_error(cpu, darwin::error::no_such_device_or_address);
            return;
        }
        if (*path == "/dev/fsevents") {
            // devfs publishes mode 0644; open additionally checks superuser.
            if ((registers[1] & 1U) != 0U ||
                ((registers[1] & 2U) != 0U && process_.effective_uid != 0U))
                bsd_error(cpu, darwin::error::permission_denied);
            else
                bsd_success(cpu, 0);
            return;
        }
        if (simple_device_kind(*path) || hfs_volumes_.find_device(*path) ||
            *path == darwin::network::apple80211_driver::event_device_path ||
            darwin::packet_filter::minor_for_path(*path) ||
            (bsd::baseband_device::is_path(*path) &&
                shared_state_->baseband_device_state.available()) ||
            bsd::offline_serial_device::is_path(*path) ||
            *path == bsd::offline_serial_device::reset_path ||
            (*path == CompassDevice::path && shared_state_->sensors &&
                shared_state_->sensors->available(MotionSensor::MagneticField))) {
            bsd_success(cpu, 0);
            return;
        }
        if (darwin::bpf::device_minor(*path)) {
            bsd_success(cpu, 0);
            return;
        }
        std::error_code error;
        const auto host = (registers[1] & 2U) != 0U // W_OK
            ? resolve_guest_path(cpu, *path) : resolve_read_path(cpu, *path, true);
        if (!std::filesystem::exists(host, error)) {
            bsd_error(cpu, 2); // ENOENT
        } else {
            // Firmware files are exposed read/execute; write checks will move
            // to the per-process overlay rather than mutating the extracted
            // image.
            bsd_success(cpu, 0);
        }
        return;
    }
    case 36: // sync
        // Guest filesystem state is applied synchronously to the extracted
        // backing tree and virtual mount table, so there is nothing deferred.
        bsd_success(cpu, 0);
        return;
    case darwin::syscall::revoke: {
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto host = resolve_guest_path(cpu, *path);
        std::error_code error;
        const auto status = std::filesystem::status(host, error);
        const auto virtual_console = *path == "/dev/console";
        if (error && !virtual_console) {
            bsd_error(cpu, bsd_support::darwin_filesystem_error(error));
            return;
        }
        if (!virtual_console && !std::filesystem::is_character_file(status) &&
            !std::filesystem::is_block_file(status)) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        if (process_.effective_uid != 0) {
            const auto metadata = query_hfs_metadata(host, true);
            if (!metadata || metadata->owner != process_.effective_uid) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return;
            }
        }
        // Device endpoints are guest-owned objects rather than host
        // descriptors. A subsequent open therefore receives fresh endpoint
        // state without asking the host kernel to revoke an unrelated device
        // node.
        output_.write("[vfs] revoke " + *path + "\n");
        bsd_success(cpu, 0);
        return;
    }
    case 57: { // symlink
        const auto target = memory_.read_c_string(registers[0]);
        const auto link_path = memory_.read_c_string(registers[1]);
        if (!target || !link_path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (target->size() >= 4096U) {
            bsd_error(cpu, 63U); // ENAMETOOLONG
            return;
        }
        const auto host = resolve_guest_path(cpu, *link_path, false);
        std::error_code error;
        if (const auto quota_error = charge_quota(host, process_.effective_uid,
                process_.effective_gid, 0, 1)) {
            bsd_error(cpu, quota_error);
            return;
        }
        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            std::filesystem::create_symlink(*target, host, error);
        }
        if (error) {
            static_cast<void>(charge_quota(host, process_.effective_uid,
                process_.effective_gid, 0, -1, true));
            bsd_error(cpu, bsd_support::darwin_filesystem_error(error));
            return;
        }
        const auto metadata = hfs_metadata_.query(host, false);
        if (!metadata) {
            bsd_error(cpu, 5U);
            return;
        }
        const auto timestamp =
            bsd_support::guest_filesystem_timestamp(shared_state_->clock);
        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            auto& metadata_override =
                shared_state_->hfs_metadata_overrides[metadata->host_identity];
            metadata_override.observe(*metadata);
            metadata_override.mode =
                0120000U | (0777U & ~process_.file_creation_mask);
            metadata_override.owner = process_.effective_uid;
            metadata_override.group = process_.effective_gid;
            metadata_override.creation_time = timestamp;
            metadata_override.modification_time = timestamp;
            metadata_override.change_time = timestamp;
            persist_hfs_metadata(*metadata, metadata_override);
        }
        output_.write("[vfs] symlink " + *link_path + " -> " + *target + "\n");
        publish_fsevent(FseventType::CreateFile, host);
        bsd_success(cpu, 0);
        return;
    }
    case 58: { // readlink
        const auto path = memory_.read_c_string(registers[0]);
        if (!path)
            bsd_error(cpu, bsd_support::bad_address);
        else
            dispatch_bsd_readlink(cpu, *path);
        return;
    }
    case 128: // rename
        dispatch_bsd_filesystem_rename(cpu);
        return;
    case 137: { // rmdir
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        std::error_code error;
        const auto host = resolve_guest_path(cpu, *path, false);
        const auto status = std::filesystem::symlink_status(host, error);
        if (error || status.type() == std::filesystem::file_type::not_found) {
            bsd_error(cpu, 2);
        } else if (!std::filesystem::is_directory(status)) {
            bsd_error(cpu, 20); // ENOTDIR
        } else if (host.lexically_normal() == rootfs_.lexically_normal()) {
            bsd_error(cpu, 16U); // EBUSY
        } else {
            const auto metadata = query_hfs_metadata(host, false);
            const auto event_info = metadata
                ? std::optional { make_fsevent_file_info(*metadata) } : std::nullopt;
            {
                const std::lock_guard filesystem_lock {
                    shared_state_->filesystem_mutex
                };
                if (!std::filesystem::remove(host, error)) {
                    bsd_error(
                        cpu, bsd_support::darwin_filesystem_error(error, 66U));
                    return;
                }
                if (metadata) {
                    shared_state_->hfs_metadata_overrides.erase(
                        metadata->host_identity);
                    shared_state_->hfs_named_attribute_overrides.erase(
                        metadata->host_identity);
                }
            }
            if (metadata)
                static_cast<void>(charge_quota(host, metadata->owner, metadata->group,
                    0, -1, true));
            shared_state_->guest_file_generation_registry
                ->publish_subtree_remove(host);
            directory_entries_cache_.clear();
            output_.write("[vfs] rmdir " + *path + "\n");
            publish_fsevent(FseventType::Delete, host, {}, event_info);
            bsd_success(cpu, 0);
        }
        return;
    }
    case 153: { // pread
        if (const auto device = virtual_descriptors_.find(registers[0]);
            device != virtual_descriptors_.end() &&
            device->second == "random") {
            const auto size = static_cast<std::size_t>(registers[2]);
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            std::vector<std::byte> bytes(size);
            for (auto& byte : bytes) {
                random_state_ ^= random_state_ << 13U;
                random_state_ ^= random_state_ >> 7U;
                random_state_ ^= random_state_ << 17U;
                byte = static_cast<std::byte>(random_state_ & 0xffU);
            }
            if (!memory_.copy_to_user(registers[1], bytes)) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
            return;
        }
        const auto offset = static_cast<std::uint64_t>(registers[3]) |
                            (static_cast<std::uint64_t>(registers[4]) << 32U);
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end())
            fd = duplicate->second;
        if (auto operation = prepare_file_io(cpu, fd, FileIoOperation::Kind::Read,
                registers[1], registers[2], offset))
            wait_for_file_io(cpu, std::move(operation));
        return;
    }
    case 154: { // pwrite
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end())
            fd = duplicate->second;
        const auto offset = static_cast<std::uint64_t>(registers[3]) |
                            (static_cast<std::uint64_t>(registers[4]) << 32U);
        if (auto operation = prepare_file_io(cpu, fd, FileIoOperation::Kind::Write,
                registers[1], registers[2], offset))
            wait_for_file_io(cpu, std::move(operation));
        return;
    }
    case 157: // statfs
    case 345: { // statfs64
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const bool virtual_path = number == 345U &&
            (virtual_character_path_minor(*path, *path == CompassDevice::path &&
                shared_state_->sensors && shared_state_->sensors->available(MotionSensor::MagneticField)) ||
                darwin::bpf::device_minor(*path) || hfs_volumes_.find_device(*path));
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        dispatch_bsd_statfs_locked(cpu, number, *path, virtual_path);
        return;
    }
    case 165: { // quotactl
        // XNU vfs_syscalls.c and hfs_vfsops.c: QCMD packs the command
        // above the low-byte user/group selector. Quota records and limits
        // belong to the guest mount, independently of host quota policy.
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto metadata = query_hfs_metadata(
            resolve_guest_path(cpu, *path), true, false);
        if (!metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return;
        }
        const auto command = registers[1] >> 8U;
        const auto type = registers[1] & 0xffU;
        const auto uid = registers[2] == 0xffffffffU
                             ? process_.effective_uid : registers[2];
        if (command != 0x600U && command != 0x700U &&
            !(command == 0x300U && uid == process_.effective_uid) &&
            process_.effective_uid != 0U) {
            bsd_error(cpu, darwin::error::operation_not_permitted);
            return;
        }
        if (type >= 2U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        hfs::QuotaRecord record {};
        std::filesystem::path quota_file;
        if (command == 0x100U) {
            const auto filename = memory_.read_c_string(registers[3]);
            if (!filename) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            quota_file = resolve_guest_path(cpu, *filename);
        } else if (command == 0x400U || command == 0x500U) {
            const auto input = memory_.read_bytes(registers[3], record.size());
            if (!input) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            std::copy(input->begin(), input->end(), record.begin());
        }
        const auto& volume = hfs_volumes_.volume_for_path(
            metadata->host_path.lexically_relative(rootfs_).generic_string());
        const auto error = hfs_volumes_.quotas.control(volume.mount_point,
            command, type, uid, record, quota_file,
            static_cast<std::uint32_t>(shared_state_->clock.now() / 1'000'000'000U));
        if (error) {
            bsd_error(cpu, error);
            return;
        }
        if ((command == 0x300U || command == 0x700U) &&
            !memory_.copy_to_user(registers[3], std::span {record}.first(
                command == 0x700U ? 4U : record.size()))) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, 0U);
        return;
    }

    case 159: { // unmount
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto resolved_path = (std::filesystem::path { "/" } /
            resolve_guest_path(cpu, *path).lexically_relative(rootfs_))
            .lexically_normal().generic_string();
        std::unique_lock mount_lock { shared_state_->filesystem_mutex };
        const auto found = std::find_if(shared_state_->mounts.begin(),
            shared_state_->mounts.end(),
            [&](const KernelSharedState::MountEntry& mount) {
                return mount.path == resolved_path;
            });
        if (found == shared_state_->mounts.end() || found->path == "/") {
            bsd_error(cpu, found == shared_state_->mounts.end() ? 22U : 16U);
            return;
        }
        shared_state_->mounts.erase(found);
        mount_lock.unlock();
        {
            const std::lock_guard mach_lock { shared_state_->mach_mutex };
            if (const auto& notes = shared_state_->kevent_notifications) {
                notes->post_filesystem(darwin::kqueue::filesystem_note_unmount);
                shared_state_->note_io_event_transition();
            }
        }
        invalidate_open_paths();
        bsd_success(cpu, 0);
        return;
    }
    case 167: { // mount
        const auto type = memory_.read_c_string(registers[0], 32);
        const auto path = memory_.read_c_string(registers[1]);
        if (!type || !path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto host = resolve_guest_path(cpu, *path);
        std::error_code path_error;
        if (!std::filesystem::is_directory(host, path_error)) {
            bsd_error(cpu, path_error ? 2U : 20U);
            return;
        }
        std::string source;
        if (registers[3] != 0) {
            if (const auto source_pointer = memory_.read32(registers[3]);
                source_pointer) {
                source = memory_.read_c_string(*source_pointer).value_or("");
            }
        }
        const auto resolved_path = (std::filesystem::path { "/" } /
            host.lexically_relative(rootfs_)).lexically_normal().generic_string();
        const KernelSharedState::MountEntry entry { *type, resolved_path, source,
            registers[2] };
        {
            std::unique_lock mount_lock { shared_state_->filesystem_mutex };
            auto& mounts = shared_state_->mounts;
            const auto existing = std::find_if(mounts.begin(), mounts.end(),
                [&](const auto& mount) { return mount.path == resolved_path; });
            std::uint32_t event = 0;
            if (existing == mounts.end()) {
                mounts.push_back(entry);
                event = darwin::kqueue::filesystem_note_mount;
            } else if (existing->type != entry.type ||
                       existing->source != entry.source ||
                       existing->flags != entry.flags) {
                *existing = entry;
                event = darwin::kqueue::filesystem_note_update;
            }
            mount_lock.unlock();
            const std::lock_guard mach_lock { shared_state_->mach_mutex };
            if (const auto& notes = shared_state_->kevent_notifications;
                notes && event != 0) {
                notes->post_filesystem(event);
                shared_state_->note_io_event_transition();
            }
        }
        invalidate_open_paths();
        output_.write(
            "[vfs] mount " + *type + " " + source + " on " + *path + "\n");
        bsd_success(cpu, 0);
        return;
    }
    case 158: // fstatfs
        if (!file_descriptors_.contains(registers[0]) &&
            !virtual_descriptors_.contains(registers[0]) && registers[0] > 2) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
        } else if (!write_guest_statfs(registers[1],
                volume_for_open_descriptor(registers[0]))) {
            bsd_error(cpu, bsd_support::bad_address);
        } else {
            bsd_success(cpu, 0);
        }
        return;
    case 346: { // fstatfs64
        auto descriptor = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(descriptor);
            duplicate != duplicated_descriptors_.end()) {
            descriptor = duplicate->second;
        }
        if (!file_descriptors_.contains(descriptor) &&
            !virtual_descriptors_.contains(descriptor) &&
            !virtual_block_descriptors_.contains(descriptor) &&
            !bpf_descriptors_.contains(descriptor) && descriptor > 2) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        const auto& volume = volume_for_open_descriptor(descriptor);
        if (!write_guest_statfs64(registers[1], volume)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    case 347: { // getfsstat64
        const auto mounts = shared_state_->mount_snapshot();
        const auto mount_count =
            static_cast<std::uint32_t>(mounts.size());
        if (registers[0] == 0) {
            bsd_success(cpu, mount_count);
            return;
        }
        constexpr std::uint32_t guest_statfs64_size = 2168;
        const auto capacity = registers[1] / guest_statfs64_size;
        const auto count = std::min(capacity, mount_count);
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto& mount = mounts[index];
            const auto* source = hfs_volumes_.find_device(mount.source);
            auto volume = hfs_volumes_.volume_for_path(
                source ? source->mount_point : mount.path);
            volume.mount_point = mount.path;
            if (!mount.source.empty())
                volume.mounted_device = mount.source;
            if (!write_guest_statfs64(
                    registers[0] + index * guest_statfs64_size, volume)) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
        }
        bsd_success(cpu, count);
        return;
    }
    case 200: { // truncate
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto length = static_cast<std::uint64_t>(registers[1]) |
                            (static_cast<std::uint64_t>(registers[2]) << 32U);
        if (length > 128ULL * 1024ULL * 1024ULL) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto host = resolve_guest_path(cpu, *path);
        const auto metadata = hfs_volumes_.quotas.active(
            hfs_volumes_.for_host_path(host).mount_point)
            ? query_hfs_metadata(host, true, false) : std::nullopt;
        const auto delta = metadata
            ? static_cast<std::int64_t>(hfs::quota_allocation(length)) -
              static_cast<std::int64_t>(hfs::quota_allocation(metadata->data_length)) : 0;
        if (metadata) {
            if (const auto e = charge_quota(host, metadata->owner, metadata->group, delta, 0)) {
                bsd_error(cpu, e);
                return;
            }
        }
        std::error_code error;
        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            std::filesystem::resize_file(
                host, static_cast<std::uintmax_t>(length), error);
        }
        if (error) {
            if (metadata)
                static_cast<void>(charge_quota(host, metadata->owner, metadata->group, -delta, 0, true));
            bsd_error(cpu, bsd_support::darwin_filesystem_error(error));
            return;
        }
        const auto truncated_file =
            shared_state_->guest_file_generation_registry->publish(
                host, GuestFileMutationKind::Truncate);
        if (truncated_file.generation)
            shared_state_->shared_mapping_page_cache->reflect_truncate(
                *truncated_file.generation);
        publish_fsevent(FseventType::StatChanged, host);
        bsd_success(cpu, 0);
        return;
    }
    case 201: { // ftruncate
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        const auto file = file_descriptors_.find(fd);
        if (file == file_descriptors_.end()) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        const auto length = static_cast<std::uint64_t>(registers[1]) |
                            (static_cast<std::uint64_t>(registers[2]) << 32U);
        if (length > 128ULL * 1024ULL * 1024ULL) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto description = ensure_regular_file_open_description(fd);
        if (!description) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (const auto& object = description->posix_shared_memory) {
            const auto options = file_status_flags_.contains(fd)
                ? static_cast<std::uint32_t>(file_status_flags_.at(fd))
                : darwin::open_flag::read_only;
            if (const auto error = bsd::posix_shm::truncate(
                    *shared_state_, *object, options, length, AddressSpace::page_size))
                bsd_error(cpu, error);
            else
                bsd_success(cpu, 0);
            return;
        }
        const auto metadata = hfs_volumes_.quotas.active(
            hfs_volumes_.for_host_path(file->second).mount_point)
            ? query_hfs_metadata(file->second, true, false, description->host_descriptor())
            : std::nullopt;
        const auto delta = metadata
            ? static_cast<std::int64_t>(hfs::quota_allocation(length)) -
              static_cast<std::int64_t>(hfs::quota_allocation(metadata->data_length)) : 0;
        if (metadata) {
            if (const auto e = charge_quota(file->second, metadata->owner, metadata->group, delta, 0)) {
                bsd_error(cpu, e);
                return;
            }
        }
        if (::ftruncate(description->host_descriptor(),
                static_cast<off_t>(length)) != 0) {
            if (metadata)
                static_cast<void>(charge_quota(file->second, metadata->owner, metadata->group, -delta, 0, true));
            bsd_error(
                cpu, bsd_support::darwin_filesystem_error(
                         std::error_code { errno, std::generic_category() }));
            return;
        }
        static_cast<void>(
            shared_state_->guest_file_generation_registry->publish_descriptor(
                file->second, description->host_descriptor(),
                GuestFileMutationKind::Truncate));
        // The descriptor can still name a detached vnode after a rename.
        if (const auto generation = file_descriptor_generation(description->host_descriptor()))
            shared_state_->shared_mapping_page_cache->reflect_truncate(
                *generation);
        const auto changed = query_hfs_metadata(file->second, true, false,
            description->host_descriptor());
        if (changed)
            publish_fsevent(FseventType::StatChanged, file->second, {},
                make_fsevent_file_info(*changed));
        bsd_success(cpu, 0);
        return;
    }
    case 196: // getdirentries
    case 344: // getdirentries64
        dispatch_bsd_getdirentries(cpu, number == 344);
        return;
    case 199:
        dispatch_bsd_lseek(cpu);
        return;
    case 221: { // setattrlist
        const auto path = memory_.read_c_string(registers[0]);
        const auto bitmap_count = memory_.read16(registers[1]);
        if (!path || !bitmap_count || *bitmap_count != 5) {
            bsd_error(cpu, path && bitmap_count ? bsd_support::invalid_argument
                                                : bsd_support::bad_address);
            return;
        }
        std::array<std::uint32_t, 5> masks { };
        for (std::uint32_t index = 0; index < masks.size(); ++index) {
            const auto mask = memory_.read32(registers[1] + 4U + index * 4U);
            if (!mask) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            masks[index] = *mask;
        }
        using namespace hfs::attribute;
        constexpr std::uint32_t supported_common_set_attributes =
            common_script | common_creation_time | common_modification_time |
            common_change_time | common_access_time | common_backup_time |
            common_finder_info | common_owner_id | common_group_id |
            common_access_mask | common_flags;
        if ((masks[0] & ~supported_common_set_attributes) != 0 ||
            masks[1] != 0 || masks[2] != 0 || masks[3] != 0 || masks[4] != 0 ||
            registers[3] > 8192U) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto attributes = memory_.read_bytes(registers[2], registers[3]);
        if (!attributes) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        std::size_t cursor = 0;
        const auto take32 = [&]() -> std::optional<std::uint32_t> {
            if (cursor + sizeof(std::uint32_t) > attributes->size()) {
                return std::nullopt;
            }
            std::uint32_t value = 0;
            for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
                value |=
                    std::to_integer<std::uint32_t>((*attributes)[cursor + byte])
                    << (byte * 8U);
            }
            cursor += sizeof(value);
            return value;
        };
        const auto take_time = [&]() -> std::optional<hfs::Timestamp> {
            const auto seconds = take32();
            const auto nanoseconds = take32();
            if (!seconds || !nanoseconds || *nanoseconds >= 1'000'000'000U) {
                return std::nullopt;
            }
            return hfs::Timestamp { std::bit_cast<std::int32_t>(*seconds),
                static_cast<std::int32_t>(*nanoseconds) };
        };
        hfs::MetadataOverride update;
        if ((masks[0] & common_script) != 0 && !take32()) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto read_timestamp = [&](std::uint32_t bit,
                                        std::optional<hfs::Timestamp>& target) {
            if ((masks[0] & bit) == 0)
                return true;
            target = take_time();
            return target.has_value();
        };
        if (!read_timestamp(common_creation_time, update.creation_time) ||
            !read_timestamp(
                common_modification_time, update.modification_time) ||
            !read_timestamp(common_change_time, update.change_time) ||
            !read_timestamp(common_access_time, update.access_time) ||
            !read_timestamp(common_backup_time, update.backup_time)) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        if ((masks[0] & common_finder_info) != 0) {
            if (cursor + 32U > attributes->size()) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            std::array<std::byte, 32> finder_info { };
            std::copy_n(
                attributes->begin() + static_cast<std::ptrdiff_t>(cursor),
                finder_info.size(), finder_info.begin());
            update.finder_info = finder_info;
            cursor += finder_info.size();
        }
        const auto read_word = [&](std::uint32_t bit,
                                   std::optional<std::uint32_t>& target) {
            if ((masks[0] & bit) == 0)
                return true;
            target = take32();
            return target.has_value();
        };
        if (!read_word(common_owner_id, update.owner) ||
            !read_word(common_group_id, update.group) ||
            !read_word(common_access_mask, update.mode) ||
            !read_word(common_flags, update.flags) ||
            cursor != attributes->size()) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        constexpr std::uint32_t fsopt_nofollow = 0x00000001U;
        const auto follow_symlink = (registers[4] & fsopt_nofollow) == 0;
        const auto host = resolve_guest_path(cpu, *path, follow_symlink);
        const auto existing = query_hfs_metadata(host, follow_symlink);
        if (!existing) {
            bsd_error(cpu, 2);
            return;
        }
        if (update.mode) {
            update.mode = (existing->mode & ~07777U) | (*update.mode & 07777U);
        }
        if (!update.change_time) {
            update.change_time =
                bsd_support::guest_filesystem_timestamp(shared_state_->clock);
        }
        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            auto& destination =
                shared_state_->hfs_metadata_overrides[existing->host_identity];
            destination.observe(*existing);
            if (update.mode)
                destination.mode = update.mode;
            if (update.owner)
                destination.owner = update.owner;
            if (update.group)
                destination.group = update.group;
            if (update.flags)
                destination.flags = update.flags;
            if (update.creation_time) {
                destination.creation_time = update.creation_time;
            }
            if (update.modification_time) {
                destination.modification_time = update.modification_time;
            }
            if (update.change_time) {
                destination.change_time = update.change_time;
            }
            if (update.access_time) {
                destination.access_time = update.access_time;
            }
            if (update.backup_time) {
                destination.backup_time = update.backup_time;
            }
            if (update.finder_info) {
                destination.finder_info = update.finder_info;
                const auto empty = std::all_of(update.finder_info->begin(),
                    update.finder_info->end(),
                    [](std::byte value) { return value == std::byte { }; });
                auto& finder_attribute =
                    shared_state_->hfs_named_attribute_overrides[existing
                            ->host_identity]["com.apple.FinderInfo"];
                finder_attribute =
                    empty ? std::nullopt
                          : std::optional { std::vector<std::byte> {
                                update.finder_info->begin(),
                                update.finder_info->end() } };
            }
            persist_hfs_metadata(*existing, destination);
        }
        const auto event_info = make_fsevent_file_info(*existing, &update);
        if (masks[0] != common_access_time && masks[0] != common_backup_time)
            publish_fsevent(update.owner || update.group || update.mode
                    ? FseventType::Chown : FseventType::StatChanged,
                host, {}, event_info);
        if (update.finder_info)
            publish_fsevent(FseventType::FinderInfoChanged, host, {}, event_info);
        bsd_success(cpu, 0);
        return;
    }
    case darwin::syscall::get_extended_attribute:
    case darwin::syscall::get_extended_attribute_fd:
    case darwin::syscall::set_extended_attribute:
    case darwin::syscall::set_extended_attribute_fd:
    case darwin::syscall::remove_extended_attribute:
    case darwin::syscall::remove_extended_attribute_fd:
    case darwin::syscall::list_extended_attributes:
    case darwin::syscall::list_extended_attributes_fd: {
        using namespace darwin::extended_attribute;
        const auto descriptor_form = (number & 1U) != 0;
        const auto operation =
            (number - darwin::syscall::get_extended_attribute) / 2U;
        const auto options_register = operation <= 1U   ? 5U
                                      : operation == 2U ? 2U
                                                        : 3U;
        const auto options = registers[options_register];
        const auto allowed_options =
            operation == 1U ? no_follow | create | replace : no_follow;
        if ((options & ~allowed_options) != 0 ||
            (descriptor_form && (options & no_follow) != 0) ||
            ((options & (create | replace)) == (create | replace))) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto follow_symlink = (options & no_follow) == 0;
        std::filesystem::path host;
        int host_descriptor = -1;
        if (descriptor_form) {
            auto descriptor = registers[0];
            if (const auto duplicate = duplicated_descriptors_.find(descriptor);
                duplicate != duplicated_descriptors_.end()) {
                descriptor = duplicate->second;
            }
            const auto found = file_descriptors_.find(descriptor);
            if (found == file_descriptors_.end()) {
                bsd_error(cpu, bsd_support::bad_file_descriptor);
                return;
            }
            host = found->second;
            if (const auto description =
                    ensure_regular_file_open_description(descriptor))
                host_descriptor = description->host_descriptor();
        } else {
            const auto path = memory_.read_c_string(registers[0]);
            if (!path) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            host = resolve_guest_path(cpu, *path, follow_symlink);
        }
        // Reads need the vnode identity for guest overrides. Mutation also needs
        // ownership, fork allocation and timestamps for quota and persistence.
        const auto metadata = operation == 0U || operation == 3U
            ? hfs_metadata_.query(host, follow_symlink, false, host_descriptor,
                  hfs::MetadataQueryFields::Identity)
            : query_hfs_metadata(host, follow_symlink, false, host_descriptor);
        if (!metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return;
        }

        if (operation == 3U) { // listxattr/flistxattr
            const auto names = query_hfs_named_attributes(*metadata, follow_symlink);
            std::vector<std::byte> packed;
            for (const auto& name : names) {
                std::transform(name.begin(), name.end(),
                    std::back_inserter(packed),
                    [](char value) { return static_cast<std::byte>(value); });
                packed.push_back(std::byte { });
            }
            const auto buffer = registers[1];
            const auto size = registers[2];
            if (buffer == 0 || size == 0) {
                bsd_success(cpu, static_cast<std::uint32_t>(packed.size()));
                return;
            }
            if (size < packed.size()) {
                bsd_error(cpu, darwin::error::result_too_large);
                return;
            }
            if (!memory_.copy_to_user(buffer, packed)) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            bsd_success(cpu, static_cast<std::uint32_t>(packed.size()));
            return;
        }

        const auto name =
            memory_.read_c_string(registers[1], maximum_name_length + 1U);
        if (!name) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (name->empty() || name->size() > maximum_name_length) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto existing = query_hfs_named_attribute(*metadata, follow_symlink, *name);

        if (operation == 0U) { // getxattr/fgetxattr
            if (!existing) {
                bsd_error(cpu, darwin::error::no_attribute);
                return;
            }
            const auto value = registers[2];
            const auto size = registers[3];
            const auto position = registers[4];
            if (*name != resource_fork_name && position != 0) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            if (value == 0 || size == 0) {
                bsd_success(cpu, static_cast<std::uint32_t>(existing->size()));
                return;
            }
            if (position >= existing->size()) {
                bsd_success(cpu, 0);
                return;
            }
            const auto remaining = existing->size() - position;
            const auto count = *name == resource_fork_name
                                   ? std::min<std::size_t>(size, remaining)
                                   : remaining;
            if (*name != resource_fork_name && size < remaining) {
                bsd_error(cpu, darwin::error::result_too_large);
                return;
            }
            if (!memory_.copy_to_user(
                    value, std::span { *existing }.subspan(position, count))) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            bsd_success(cpu, static_cast<std::uint32_t>(count));
            return;
        }

        if (operation == 1U) { // setxattr/fsetxattr
            const auto value = registers[2];
            const auto size = registers[3];
            const auto position = registers[4];
            if (value == 0 || size == 0 || size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            if ((options & create) != 0 && existing) {
                bsd_error(cpu, darwin::error::file_exists);
                return;
            }
            if ((options & replace) != 0 && !existing) {
                bsd_error(cpu, darwin::error::no_attribute);
                return;
            }
            if (*name == finder_info_name && (position != 0 || size != 32U)) {
                bsd_error(cpu, darwin::error::result_too_large);
                return;
            }
            if (*name != resource_fork_name && position != 0) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            if (*name == resource_fork_name && metadata->object_type != 1U) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return;
            }
            const auto incoming = memory_.read_bytes(value, size);
            if (!incoming) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            auto replacement = *incoming;
            if (*name == resource_fork_name) {
                replacement = existing.value_or(std::vector<std::byte> { });
                if (position > bsd_support::maximum_io ||
                    size > bsd_support::maximum_io - position) {
                    bsd_error(cpu, darwin::error::argument_list_too_long);
                    return;
                }
                replacement.resize(
                    std::max<std::size_t>(replacement.size(), position + size));
                std::copy(incoming->begin(), incoming->end(),
                    replacement.begin() + position);
            }
            const auto quota_delta = *name == resource_fork_name
                ? static_cast<std::int64_t>(hfs::quota_allocation(replacement.size())) -
                    static_cast<std::int64_t>(metadata->resource_allocation_size) : 0;
            if (quota_delta != 0) {
                if (const auto error = charge_quota(host, metadata->owner,
                        metadata->group, quota_delta, 0)) {
                    bsd_error(cpu, error);
                    return;
                }
            }
            {
                const std::lock_guard filesystem_lock {
                    shared_state_->filesystem_mutex
                };
                if (*name == resource_fork_name) {
                    std::ofstream stream {
                        hfs::MetadataProvider::resource_sidecar(host),
                        std::ios::binary | std::ios::trunc
                    };
                    stream.write(
                        reinterpret_cast<const char*>(replacement.data()),
                        static_cast<std::streamsize>(replacement.size()));
                    if (!stream) {
                        static_cast<void>(charge_quota(host, metadata->owner,
                            metadata->group, -quota_delta, 0, true));
                        bsd_error(cpu, darwin::error::io);
                        return;
                    }
                }
                auto& named_override =
                    shared_state_->hfs_named_attribute_overrides[metadata
                            ->host_identity][*name];
                const auto empty_finder =
                    *name == finder_info_name &&
                    std::all_of(replacement.begin(), replacement.end(),
                        [](std::byte byte) { return byte == std::byte { }; });
                named_override =
                    empty_finder ? std::nullopt : std::optional { replacement };
                auto& metadata_override =
                    shared_state_
                        ->hfs_metadata_overrides[metadata->host_identity];
                metadata_override.observe(*metadata);
                if (*name == finder_info_name) {
                    std::array<std::byte, 32> finder_info { };
                    std::copy(replacement.begin(), replacement.end(),
                        finder_info.begin());
                    metadata_override.finder_info = finder_info;
                } else if (*name == resource_fork_name) {
                    metadata_override.resource_length = replacement.size();
                    metadata_override.resource_allocation_size =
                        (replacement.size() + hfs::allocation_block_size - 1U) &
                        ~(static_cast<std::uint64_t>(
                              hfs::allocation_block_size) -
                            1U);
                }
                metadata_override.change_time =
                    bsd_support::guest_filesystem_timestamp(
                        shared_state_->clock);
                persist_hfs_metadata(*metadata, metadata_override);
            }
            publish_fsevent(FseventType::XattrModified, host, {},
                make_fsevent_file_info(*metadata));
            bsd_success(cpu, 0);
            return;
        }

        // removexattr/fremovexattr
        if (!existing) {
            bsd_error(cpu, darwin::error::no_attribute);
            return;
        }
        if (*name == resource_fork_name) {
            std::error_code error;
            static_cast<void>(std::filesystem::remove(
                hfs::MetadataProvider::resource_sidecar(host), error));
            if (error) {
                bsd_error(cpu, bsd_support::darwin_filesystem_error(error));
                return;
            }
        }
        if (*name == resource_fork_name)
            static_cast<void>(charge_quota(host, metadata->owner, metadata->group,
                -static_cast<std::int64_t>(metadata->resource_allocation_size), 0, true));
        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            shared_state_->hfs_named_attribute_overrides[metadata
                    ->host_identity][*name] = std::nullopt;
            auto& metadata_override =
                shared_state_->hfs_metadata_overrides[metadata->host_identity];
            metadata_override.observe(*metadata);
            if (*name == finder_info_name) {
                metadata_override.finder_info = std::array<std::byte, 32> { };
            } else if (*name == resource_fork_name) {
                metadata_override.resource_length = 0;
                metadata_override.resource_allocation_size = 0;
            }
            metadata_override.change_time =
                bsd_support::guest_filesystem_timestamp(shared_state_->clock);
            persist_hfs_metadata(*metadata, metadata_override);
        }
        publish_fsevent(FseventType::XattrRemoved, host, {},
            make_fsevent_file_info(*metadata));
        bsd_success(cpu, 0);
        return;
    }
    case 338: // stat64
    case 340: // lstat64
    case 341: // stat64_extended
    case 342: // lstat64_extended
    case 470: { // fstatat64
        constexpr std::uint32_t at_symlink_nofollow = 0x20U;
        if (number == 470 && (registers[3] & ~at_symlink_nofollow) != 0U) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto path = number == 470
            ? read_guest_path_at(cpu, registers[0], registers[1])
            : memory_.read_c_string(registers[0]);
        if (!path) {
            if (number != 470)
                bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto stat_address = registers[number == 470 ? 2 : 1];
        output_.write("[vfs] stat64 " + *path + "\n");
        const auto finish_extended_security = [&, this](
            const hfs::Metadata* metadata = nullptr,
            bool follow_symlink = true) -> bool {
            if (number == 341 || number == 342) {
                if (metadata != nullptr && registers[2] != 0U) {
                    const auto stored = query_hfs_named_attribute(*metadata,
                        follow_symlink, bsd::file_security::attribute_name);
                    const auto error = bsd::file_security::GuestFileSecurity::
                        copy_out(memory_, registers[2], registers[3], stored);
                    if (error != 0U) {
                        bsd_error(cpu, error);
                        return false;
                    }
                } else if (registers[3] != 0U &&
                    !memory_.write32(registers[3], 0U)) {
                    bsd_error(cpu, bsd_support::bad_address);
                    return false;
                }
            }
            return true;
        };
        if (reject_unavailable_baseband(*path)) {
            return;
        }
        if (bsd::baseband_device::is_mux_channel_path(*path) &&
            !shared_state_->baseband_device_state.mux_channel_path_available(
                *path)) {
            bsd_error(cpu, darwin::error::no_such_device_or_address);
            return;
        }
        if (const auto minor = virtual_character_path_minor(*path, shared_state_->sensors &&
                shared_state_->sensors->available(MotionSensor::MagneticField))) {
            if (!write_guest_device_stat64(stat_address, *minor, true,
                    *path == "/dev/fsevents" ? 0644 : 0640)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else if (finish_extended_security()) {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto minor = darwin::bpf::device_minor(*path)) {
            if (!write_guest_device_stat64(stat_address, 32U + *minor, true)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else if (finish_extended_security()) {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto* device = hfs_volumes_.find_device(*path)) {
            const auto minor = device->device_number & 0x00ff'ffffU;
            if (!write_guest_device_stat64(
                stat_address, minor, path->starts_with("/dev/rdisk"))) {
                bsd_error(cpu, bsd_support::bad_address);
            } else if (finish_extended_security()) {
                bsd_success(cpu, 0);
            }
            return;
        }
        const auto follow_symlink = number == 470
            ? (registers[3] & at_symlink_nofollow) == 0U
            : number == 338 || number == 341;
        const auto host = resolve_read_path(cpu, *path, follow_symlink);
        const auto metadata = query_hfs_metadata(host, follow_symlink, false, -1,
            hfs::MetadataQueryFields::Stat);
        if (!metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return;
        }
        if (!write_guest_stat64(stat_address, *metadata)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (!finish_extended_security(&*metadata, follow_symlink)) {
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    case 189: // fstat
    case 339: // fstat64
    case 343: // fstat64_extended
        dispatch_bsd_fstat(cpu, number);
        return;
    case 188: // stat
    case 190: { // lstat
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        output_.write("[vfs] stat " + *path + "\n");
        if (reject_unavailable_baseband(*path)) {
            return;
        }
        if (bsd::baseband_device::is_mux_channel_path(*path) &&
            !shared_state_->baseband_device_state.mux_channel_path_available(
                *path)) {
            bsd_error(cpu, darwin::error::no_such_device_or_address);
            return;
        }
        if (const auto minor = virtual_character_path_minor(*path, shared_state_->sensors &&
                shared_state_->sensors->available(MotionSensor::MagneticField))) {
            if (!write_guest_device_stat(registers[1], *minor, true,
                    *path == "/dev/fsevents" ? 0644 : 0640)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto minor = darwin::bpf::device_minor(*path)) {
            if (!write_guest_device_stat(registers[1], 32U + *minor, true)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto* device = hfs_volumes_.find_device(*path)) {
            const auto minor = device->device_number & 0x00ff'ffffU;
            if (!write_guest_device_stat(
                    registers[1], minor, path->starts_with("/dev/rdisk"))) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        const auto follow_symlink = number == 188;
        const auto host = resolve_read_path(cpu, *path, follow_symlink);
        const auto metadata = query_hfs_metadata(host, follow_symlink, false, -1,
            hfs::MetadataQueryFields::Stat);
        if (!metadata) {
            bsd_error(cpu, 2);
            return;
        }
        if (!write_guest_stat(registers[1], *metadata)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    default:
        trace_unknown(cpu, "BSD syscall", number);
        bsd_error(cpu, bsd_support::not_implemented);
        return;
    }
}

} // namespace ilemu
