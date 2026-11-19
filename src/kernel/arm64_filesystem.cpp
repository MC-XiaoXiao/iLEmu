// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/support.hpp"
#include "filesystem/hfs_metadata.hpp"
#include "filesystem/hfs_volume_layout.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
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

    struct CloseDirectory {
        void operator()(DIR* directory) const
        {
            static_cast<void>(::closedir(directory));
        }
    };

    std::uint8_t directory_entry_type(
        const dirent& entry, std::filesystem::file_type type)
    {
        if (entry.d_type != DT_UNKNOWN)
            return entry.d_type;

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
    auto metadata = hfs_metadata_.query(host, follow,
        (request.directory & hfs::attribute::directory_entry_count) != 0);
    if (!metadata)
        return ReturnValue::failure(no_entry);

    const auto guest = guest_path_for(rootfs_, host);
    std::vector<std::byte> result;
    {
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        const auto& overrides = shared_state_->hfs_metadata_overrides;
        if (const auto update = overrides.find(metadata->host_identity);
            update != overrides.end()) {
            hfs::MetadataProvider::apply_override(*metadata, update->second);
        }
        if (request.volume != 0) {
            if (!hfs_volumes_.is_mount_root(guest))
                return ReturnValue::failure(invalid_argument);
            result = hfs::MetadataProvider::pack_volume_attributes(
                *metadata, hfs_volumes_.for_guest_path(guest), request);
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
    const auto host_fd = file->second.descriptor;
    struct stat status { };
    if (::fstat(host_fd, &status) < 0)
        return ReturnValue::failure(host_error());
    if (!S_ISDIR(status.st_mode))
        return ReturnValue::failure(invalid_argument);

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
    ::seekdir(directory.get(), static_cast<long>(initial));

    const auto capacity = std::min(args[2], maximum_directory_buffer);
    std::vector<std::byte> result;
    auto position = initial;
    const auto& path = file->second.path;
    while (result.size() < capacity) {
        errno = 0;
        const auto* entry = ::readdir(directory.get());
        if (!entry) {
            if (errno != 0)
                return ReturnValue::failure(host_error());
            break;
        }
        const auto next_position = ::telldir(directory.get());
        if (next_position < 0)
            return ReturnValue::failure(host_error());

        const std::string_view name(entry->d_name);
        auto entry_path = path / name;
        if (name == ".")
            entry_path = path;
        else if (name == "..")
            entry_path = path == rootfs_ ? path : path.parent_path();
        const bool hidden_hfs_record =
            path == rootfs_ && (name == "[HFS+ Private Data]" ||
                                   name == ".HFS+ Private Directory Data\r");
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
    std::string guest;
    if (number == 345) { // statfs64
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
        guest = guest_path_for(rootfs_, host);
    } else { // fstatfs64
        const auto fd = static_cast<int>(args[0]);
        const auto file = files_.find(fd);
        if (file == files_.end()) {
            if (fd < 0 || fd > STDERR_FILENO)
                return ReturnValue::failure(bad_file_descriptor);
            guest = "/";
        } else {
            guest = file->second.guest_path;
        }
    }

    const auto bytes = [&] {
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        return hfs::pack_statfs64(hfs_volumes_.for_guest_path(guest));
    }();
    if (!memory_.copy_to_user(args[1], bytes))
        return ReturnValue::failure(bad_address);
    return { };
}

} // namespace ilemu
