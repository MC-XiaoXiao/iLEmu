// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Encode guest HFS attributes, ownership, timestamps and volume
// metadata.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/sys/attr.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/hfs/hfs_attrlist.c

#include "filesystem/hfs_metadata.hpp"

#include "foundation/open_path_cache.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <set>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include <sys/stat.h>
#include <sys/xattr.h>

namespace ilemu::hfs {
namespace {

    // Store only derived fields. Never retain a descriptor, path object,
    // mount override or guest timestamp override in the stat cache.
    struct StatRecord {
        std::uint64_t epoch { };
        std::string root;
        std::string path;
        struct stat host { };
        std::uint32_t mode, owner, group, flags, catalog_id;
        Timestamp creation;

        bool matches(std::uint64_t current, const std::filesystem::path& volume,
            const std::filesystem::path& name, const struct stat& status) const
        {
            return epoch == current && root == volume.native() &&
                path == name.native() && host.st_dev == status.st_dev &&
                host.st_ino == status.st_ino && host.st_size == status.st_size &&
                host.st_nlink == status.st_nlink && host.st_mode == status.st_mode &&
                host.st_ctim.tv_sec == status.st_ctim.tv_sec &&
                host.st_ctim.tv_nsec == status.st_ctim.tv_nsec &&
                host.st_mtim.tv_sec == status.st_mtim.tv_sec &&
                host.st_mtim.tv_nsec == status.st_mtim.tv_nsec;
        }
    };

    std::mutex stat_mutex;
    std::array<StatRecord, 128> stat_records;

    struct InheritedIdentity {
        std::uint64_t epoch { };
        std::string root;
        std::string parent;
        std::optional<std::uint32_t> owner;
        std::optional<std::uint32_t> group;
    };
    InheritedIdentity inherited;

    constexpr std::uint32_t hfs_root_catalog_id = 2;
    constexpr std::uint32_t hfs_root_parent_id = 1;
    constexpr std::uint32_t first_user_catalog_id = 16;
    constexpr std::uint32_t hfs_vnode_tag = 16;
    constexpr std::uint32_t hfs_block_size = allocation_block_size;

    std::optional<std::vector<std::byte>> read_xattr(
        const std::filesystem::path& path, const char* attribute, bool follow,
        int descriptor = -1)
    {
        const std::string_view name { attribute };
        const auto reader = follow ? ::getxattr : ::lgetxattr;
        const auto read = [&](void* buffer, std::size_t size) {
            return descriptor >= 0
                ? ::fgetxattr(descriptor, attribute, buffer, size)
                : reader(path.c_str(), attribute, buffer, size);
        };
        // Dates and FinderInfo fit here. Fetch their value in one syscall,
        // without retaining metadata that a later host/guest write may change.
        // Arbitrary named attributes and resource forks can be large: keep
        // their two-call path instead of adding a likely ERANGE syscall.
        if (name == "user.hfsfuse.record.date_created" ||
            name == "user.hfsfuse.record.date_backedup" ||
            name == "user.com.apple.FinderInfo") {
            std::array<std::byte, 128> inline_value;
            const auto inline_size =
                read(inline_value.data(), inline_value.size());
            if (inline_size >= 0) {
                return std::vector<std::byte> { inline_value.begin(),
                    inline_value.begin() + inline_size };
            }
            if (errno != ERANGE)
                return std::nullopt;
        }

        const auto size = read(nullptr, 0);
        if (size < 0)
            return std::nullopt;
        std::vector<std::byte> result(static_cast<std::size_t>(size));
        if ((size != 0 || descriptor >= 0) &&
            read(result.data(), result.size()) != size) {
            return std::nullopt;
        }
        return result;
    }

    std::optional<std::uint32_t> numeric_xattr(
        const std::filesystem::path& path, const char* name, bool follow,
        int descriptor = -1)
    {
        std::array<char, std::numeric_limits<std::uint32_t>::digits10 + 2>
            inline_value;
        const auto reader = follow ? ::getxattr : ::lgetxattr;
        const auto size = descriptor >= 0
            ? ::fgetxattr(descriptor, name, inline_value.data(),
                  inline_value.size())
            : reader(path.c_str(), name, inline_value.data(),
                  inline_value.size());
        std::optional<std::vector<std::byte>> extended_value;
        std::string_view text;
        if (size < 0) {
            if (errno != ERANGE)
                return std::nullopt;
            extended_value = read_xattr(path, name, follow, descriptor);
            if (!extended_value)
                return std::nullopt;
            text = { reinterpret_cast<const char*>(extended_value->data()),
                extended_value->size() };
        } else {
            text = { inline_value.data(), static_cast<std::size_t>(size) };
        }
        if (text.empty())
            return std::nullopt;
        const auto terminator = text.find('\0');
        const auto length =
            terminator == std::string_view::npos ? text.size() : terminator;
        std::uint32_t result = 0;
        const auto parsed =
            std::from_chars(text.data(), text.data() + length, result, 10);
        return parsed.ec == std::errc { } && parsed.ptr == text.data() + length
                   ? std::optional { result }
                   : std::nullopt;
    }

    std::uint32_t fnv_catalog_id(std::span<const std::byte> bytes)
    {
        std::uint32_t hash = 2'166'136'261U;
        for (const auto byte : bytes) {
            hash ^= std::to_integer<std::uint8_t>(byte);
            hash *= 16'777'619U;
        }
        hash &= 0x7fff'ffffU;
        return hash < first_user_catalog_id ? hash + first_user_catalog_id
                                            : hash;
    }

    std::uint32_t path_catalog_id(
        const std::filesystem::path& root, const std::filesystem::path& path)
    {
        const auto relative = path.lexically_normal().lexically_relative(root);
        const auto text = relative.generic_string();
        return fnv_catalog_id(
            std::as_bytes(std::span { text.data(), text.size() }));
    }

    std::uint32_t inode_catalog_id(const struct stat& status)
    {
        std::array<std::uint64_t, 2> identity { static_cast<std::uint64_t>(
                                                    status.st_dev),
            static_cast<std::uint64_t>(status.st_ino) };
        return fnv_catalog_id(std::as_bytes(std::span { identity }));
    }

    std::uint32_t catalog_id(const std::filesystem::path& root,
        const std::filesystem::path& path, const struct stat& status,
        bool follow_symlink, bool is_root, int descriptor = -1,
        bool check_record = true)
    {
        if (is_root)
            return hfs_root_catalog_id;
        if (check_record) {
            if (const auto original = numeric_xattr(path,
                    "user.hfsfuse.record.cnid", follow_symlink, descriptor))
                return *original;
        }
        if (!S_ISDIR(status.st_mode) && status.st_nlink > 1)
            return path_catalog_id(root, path);
        return inode_catalog_id(status);
    }

    // Resolved absolute paths normally need neither a normalized copy nor
    // a component-by-component relative path. Preserve lexical semantics
    // for relative roots, parent references and unusual separators.
    struct QueryPath {
        std::filesystem::path normalized;
        std::filesystem::path relative;
        std::string_view name;
        bool is_root;
        bool descendant;

        QueryPath(const std::filesystem::path& root, const std::filesystem::path& path)
        {
            const std::string_view text = path.native();
            const std::string_view prefix = root.native();
            if (root.is_absolute() && !prefix.ends_with('/') &&
                text.starts_with(prefix) && text.size() > prefix.size() &&
                text[prefix.size()] == '/' && !text.ends_with('/') &&
                text.find("/.", prefix.size()) == text.npos &&
                text.find("//", prefix.size()) == text.npos) {
                name = text.substr(prefix.size() + 1U);
                is_root = false;
                descendant = true;
                return;
            }
            normalized = path.lexically_normal();
            is_root = normalized == root;
            relative = normalized.lexically_relative(root);
            name = relative.native();
            descendant = !relative.empty() && relative != "." && *relative.begin() != "..";
        }
    };

    // Host-created files and their parents often have no HFS attributes.
    // Only a complete list can rule them out for this query. A large list
    // (ERANGE) or any other error falls back to individual lookups.
    bool lacks_record_attributes(const std::filesystem::path& path,
        bool follow = true, int descriptor = -1)
    {
        std::array<char, 128> names;
        const auto reader = follow ? ::listxattr : ::llistxattr;
        const auto size = descriptor >= 0
            ? ::flistxattr(descriptor, names.data(), names.size())
            : reader(path.c_str(), names.data(), names.size());
        if (size < 0 || static_cast<std::size_t>(size) > names.size())
            return false;
        // listxattr returns a sequence of NUL-terminated names, not one
        // string. An empty list is conclusive, a malformed entry is not.
        std::string_view remaining { names.data(), static_cast<std::size_t>(size) };
        while (!remaining.empty()) {
            const auto end = remaining.find('\0');
            if (end == 0 || end == std::string_view::npos ||
                remaining.substr(0, end).starts_with("user.hfsfuse.record."))
                return false;
            remaining.remove_prefix(end + 1);
        }
        return true;
    }

    void inherit_identity(const std::filesystem::path& root,
        const std::filesystem::path& path, std::size_t parent_count,
        std::optional<std::uint32_t>& owner,
        std::optional<std::uint32_t>& group)
    {
        auto current = path;
        // The query established containment once. Walk both attributes along
        // that same parent chain, stopping each independently when found and
        // never reading the root's parent. Use root itself on the final hop
        // so relative roots (including ".") retain their correct spelling.
        while ((!owner || !group) && parent_count != 0U) {
            current = --parent_count == 0U ? root : current.parent_path();
            if (!owner && !group && lacks_record_attributes(current))
                continue;
            if (!owner)
                owner = numeric_xattr(
                    current, "user.hfsfuse.record.owner_id", true);
            if (!group)
                group = numeric_xattr(
                    current, "user.hfsfuse.record.group_id", true);
        }
    }

    constexpr std::int64_t days_from_civil(
        int year, unsigned month, unsigned day)
    {
        year -= month <= 2U;
        const auto era = (year >= 0 ? year : year - 399) / 400;
        const auto year_of_era = static_cast<unsigned>(year - era * 400);
        const auto shifted_month = month > 2U ? month - 3U : month + 9U;
        const auto day_of_year = (153U * shifted_month + 2U) / 5U + day - 1U;
        const auto day_of_era = year_of_era * 365U + year_of_era / 4U -
                                year_of_era / 100U + day_of_year;
        return era * 146097 + static_cast<int>(day_of_era) - 719468;
    }

    std::optional<Timestamp> parse_hfs_time(std::span<const std::byte> bytes)
    {
        if (bytes.size() < 19)
            return std::nullopt;
        const std::string_view value {
            reinterpret_cast<const char*>(bytes.data()), bytes.size()
        };
        const auto number = [&](std::size_t offset,
                                std::size_t count) -> std::optional<int> {
            int result = 0;
            const auto parsed = std::from_chars(
                value.data() + offset, value.data() + offset + count, result);
            return parsed.ec == std::errc { } ? std::optional { result }
                                              : std::nullopt;
        };
        const auto year = number(0, 4);
        const auto month = number(5, 2);
        const auto day = number(8, 2);
        const auto hour = number(11, 2);
        const auto minute = number(14, 2);
        const auto second = number(17, 2);
        if (!year || !month || !day || !hour || !minute || !second) {
            return std::nullopt;
        }
        std::int64_t epoch =
            days_from_civil(*year, static_cast<unsigned>(*month),
                static_cast<unsigned>(*day)) *
                86'400 +
            *hour * 3'600 + *minute * 60 + *second;
        if (value.size() >= 24 && (value[19] == '+' || value[19] == '-')) {
            const auto zone_hour = number(20, 2).value_or(0);
            const auto zone_minute = number(22, 2).value_or(0);
            const auto offset = zone_hour * 3'600 + zone_minute * 60;
            epoch += value[19] == '+' ? -offset : offset;
        }
        return Timestamp { static_cast<std::int32_t>(std::clamp<std::int64_t>(
                               epoch, std::numeric_limits<std::int32_t>::min(),
                               std::numeric_limits<std::int32_t>::max())),
            0 };
    }

    void write32(
        std::span<std::byte> bytes, std::size_t offset, std::uint32_t value)
    {
        for (std::size_t index = 0; index < 4; ++index) {
            bytes[offset + index] =
                static_cast<std::byte>(value >> (index * 8U));
        }
    }

    void write64(
        std::span<std::byte> bytes, std::size_t offset, std::uint64_t value)
    {
        for (std::size_t index = 0; index < 8; ++index) {
            bytes[offset + index] =
                static_cast<std::byte>(value >> (index * 8U));
        }
    }

    std::size_t common_fixed_size(std::uint32_t mask, AttributeTimeLayout layout)
    {
        using namespace attribute;
        const auto timespec_size = layout == AttributeTimeLayout::Time64 ? 16U : 8U;
        std::size_t size = 0;
        if (mask & common_name)
            size += 8;
        if (mask & common_device)
            size += 4;
        if (mask & common_fsid)
            size += 8;
        if (mask & common_object_type)
            size += 4;
        if (mask & common_object_tag)
            size += 4;
        if (mask & common_object_id)
            size += 8;
        if (mask & common_permanent_id)
            size += 8;
        if (mask & common_parent_id)
            size += 8;
        if (mask & common_script)
            size += 4;
        if (mask & common_creation_time)
            size += timespec_size;
        if (mask & common_modification_time)
            size += timespec_size;
        if (mask & common_change_time)
            size += timespec_size;
        if (mask & common_access_time)
            size += timespec_size;
        if (mask & common_backup_time)
            size += timespec_size;
        if (mask & common_finder_info)
            size += 32;
        if (mask & common_owner_id)
            size += 4;
        if (mask & common_group_id)
            size += 4;
        if (mask & common_access_mask)
            size += 4;
        if (mask & common_flags)
            size += 4;
        if (mask & common_user_access)
            size += 4;
        if (mask & common_file_id)
            size += 8;
        if (mask & common_parent_file_id)
            size += 8;
        if (mask & common_full_path)
            size += 8;
        if (mask & common_returned_attributes)
            size += 20;
        return size;
    }

    std::size_t directory_fixed_size(std::uint32_t mask)
    {
        return static_cast<std::size_t>(
                   std::popcount(mask & attribute::directory_supported_mask)) *
               4U;
    }

    std::size_t file_fixed_size(std::uint32_t mask)
    {
        using namespace attribute;
        std::size_t size = 0;
        for (const auto bit :
            { file_link_count, file_io_block_size, file_clump_size, file_device_type }) {
            if (mask & bit)
                size += 4;
        }
        for (const auto bit : { file_total_size, file_allocation_size,
                 file_data_length, file_data_allocation_size,
                 file_resource_length, file_resource_allocation_size }) {
            if (mask & bit)
                size += 8;
        }
        return size;
    }

    std::size_t volume_fixed_size(std::uint32_t mask)
    {
        using namespace attribute;
        std::size_t size = 0;
        for (const auto bit :
            { volume_filesystem_type, volume_signature, volume_io_block_size,
                volume_object_count, volume_file_count, volume_directory_count,
                volume_max_object_count, volume_mount_flags }) {
            if (mask & bit)
                size += 4;
        }
        for (const auto bit : { volume_size, volume_space_free,
                 volume_space_available, volume_minimum_allocation,
                 volume_allocation_clump, volume_encodings_used }) {
            if (mask & bit)
                size += 8;
        }
        for (const auto bit :
            { volume_mount_point, volume_name, volume_mounted_device }) {
            if (mask & bit)
                size += 8;
        }
        if (mask & volume_capabilities)
            size += 32;
        if (mask & volume_uuid)
            size += 16;
        if (mask & volume_attributes)
            size += 40;
        return size;
    }

    std::size_t padded_string_size(std::string_view value)
    {
        return (value.size() + 1U + 3U) & ~3U;
    }

} // namespace

std::optional<DirectoryEntryMetadata> MetadataProvider::query_directory_entry(
    const std::filesystem::path& path, bool follow_symlink) const
{
    struct stat status { };
    if ((follow_symlink ? ::stat(path.c_str(), &status)
                        : ::lstat(path.c_str(), &status)) != 0) {
        return std::nullopt;
    }
    using Type = std::filesystem::file_type;
    const auto type = S_ISDIR(status.st_mode)    ? Type::directory
                      : S_ISREG(status.st_mode)  ? Type::regular
                      : S_ISLNK(status.st_mode)  ? Type::symlink
                      : S_ISBLK(status.st_mode)  ? Type::block
                      : S_ISCHR(status.st_mode)  ? Type::character
                      : S_ISFIFO(status.st_mode) ? Type::fifo
                      : S_ISSOCK(status.st_mode) ? Type::socket
                                                 : Type::unknown;
    // Enumeration only needs identity and type. Full attribute queries may
    // walk ancestors and read resource forks; none of that changes these
    // fields.
    const QueryPath query_path { normalized_root_, path };
    const auto id = catalog_id(root_, path, status, follow_symlink, query_path.is_root);
    const auto permanent = !S_ISDIR(status.st_mode) && status.st_nlink > 1
        ? inode_catalog_id(status) : id;
    if (query_path.is_root || query_path.descendant)
        remember_catalog_path(id, permanent, path);
    return DirectoryEntryMetadata { id, type, permanent };
}

std::optional<Metadata> MetadataProvider::query(
    const std::filesystem::path& path, bool follow_symlink,
    bool include_directory_entry_count, int host_descriptor,
    MetadataQueryFields fields, const AttributeRequest* attributes) const
{
    const auto needs_common = [attributes, fields](std::uint32_t mask) {
        return fields != MetadataQueryFields::Identity &&
               (!attributes || (attributes->common & mask) != 0U);
    };
    struct stat status { };
    if ((host_descriptor >= 0 ? ::fstat(host_descriptor, &status)
            : follow_symlink  ? ::stat(path.c_str(), &status)
                              : ::lstat(path.c_str(), &status)) != 0) {
        return std::nullopt;
    }
    const QueryPath query_path { normalized_root_, path };
    const auto is_root = query_path.is_root;
    const auto is_descendant = query_path.descendant;
    Metadata result;
    result.host_path = path;
    result.host_descriptor = host_descriptor;
    result.host_identity = { static_cast<std::uint64_t>(status.st_dev),
        static_cast<std::uint64_t>(status.st_ino) };
    if (is_root) {
        result.name = "/";
    } else {
        const auto& text = path.native();
        result.name.assign(text, text.rfind('/') + 1U);
    }
    result.directory = S_ISDIR(status.st_mode);
    result.object_type = result.directory          ? 2U
                         : S_ISLNK(status.st_mode) ? 5U
                                                   : 1U;
    result.mode = static_cast<std::uint32_t>(status.st_mode);
    const auto epoch = host_descriptor >= 0 && S_ISREG(status.st_mode) &&
            follow_symlink && !attributes && is_descendant &&
            (fields == MetadataQueryFields::Stat ||
                fields == MetadataQueryFields::Identity) &&
            path.native().size() <= 512
        ? watched_parent_epoch(root_, path, host_descriptor,
              result.host_identity[0], result.host_identity[1])
        : 0;
    auto& record = stat_records[status.st_ino % stat_records.size()];
    bool cached = false;
    if (epoch) {
        const std::lock_guard lock { stat_mutex };
        if (record.matches(epoch, root_, path, status)) {
            cached = true;
            result.catalog_id = record.catalog_id;
            if (fields == MetadataQueryFields::Stat) {
                result.mode = record.mode;
                result.owner = record.owner;
                result.group = record.group;
                result.flags = record.flags;
                result.creation_time = record.creation;
            }
        }
    }
    bool check_record = !cached;
    if (!cached) {
        if (needs_common(attribute::common_access_mask)) {
            if (const auto mode = numeric_xattr(path, "user.hfsfuse.record.file_mode",
                    follow_symlink, host_descriptor)) {
                result.mode = *mode;
            } else if (!attributes) {
                check_record = !lacks_record_attributes(
                    path, follow_symlink, host_descriptor);
            }
        }
        // An unrequested identity is already resolved for this partial query, so
        // the shared parent walk visits only missing, requested owner/group data.
        const auto identity = [&](std::uint32_t mask, const char* name)
            -> std::optional<std::uint32_t> {
            if (!needs_common(mask))
                return 0U;
            if (!check_record)
                return std::nullopt;
            return numeric_xattr(path, name, follow_symlink, host_descriptor);
        };
        auto owner = identity(attribute::common_owner_id, "user.hfsfuse.record.owner_id");
        auto group = identity(attribute::common_group_id, "user.hfsfuse.record.group_id");
        if ((!owner || !group) && is_descendant) {
            // A batch often visits each vnode only once. Share the ancestor
            // walk across siblings, including an absent inherited attribute.
            const bool both = epoch && !owner && !group;
            const auto parent = both ? path.parent_path().string() : std::string { };
            bool hit = false;
            if (both) {
                const std::lock_guard lock { stat_mutex };
                if (inherited.epoch == epoch && inherited.root == root_.native() &&
                    inherited.parent == parent) {
                    owner = inherited.owner;
                    group = inherited.group;
                    hit = true;
                }
            }
            if (!hit) {
                const auto& relative = query_path.relative;
                const auto depth = relative.empty()
                    ? 1 + std::ranges::count(query_path.name, '/')
                    : std::distance(relative.begin(), relative.end());
                inherit_identity(normalized_root_, relative.empty() ? path : query_path.normalized,
                    static_cast<std::size_t>(depth), owner, group);
                if (both) {
                    const std::lock_guard lock { stat_mutex };
                    inherited = { epoch, root_.native(), parent, owner, group };
                }
            }
        }
        // Older data-volume imports retained modes but lost the ownership
        // records, including the one on the mobile home itself. Use the
        // same guest identity as factory data volumes, after explicit and
        // inherited HFS attributes. Keep this out of the sibling cache:
        // /var/mobile and /var/root share a parent.
        std::uint32_t fallback = 0;
        if ((!owner || !group) && is_descendant) {
            auto name = query_path.name;
            if (name.starts_with("private/"))
                name.remove_prefix(sizeof("private/") - 1);
            if (name == "var/mobile" || name.starts_with("var/mobile/"))
                fallback = 501;
        }
        result.owner = owner.value_or(fallback);
        result.group = group.value_or(fallback);
        if (check_record && needs_common(attribute::common_flags))
            result.flags = numeric_xattr(path, "user.hfsfuse.record.bsd_flags",
                follow_symlink, host_descriptor).value_or(0);
        result.catalog_id = catalog_id(root_, path, status, follow_symlink,
            is_root, host_descriptor, check_record);
    }
    result.link_count = static_cast<std::uint32_t>(status.st_nlink);
    // Extracted HFS volumes preserve the guest catalog ID as an xattr. Use
    // that identity for ordinary vnodes; only true hard links need the host
    // inode to share one identity across multiple catalog names.
    const auto hardlinked_file = !result.directory && status.st_nlink > 1;
    result.permanent_id = hardlinked_file
        ? inode_catalog_id(status) : result.catalog_id;
    if (is_root || is_descendant)
        remember_catalog_path(result.catalog_id, result.permanent_id, path);
    result.data_length = S_ISREG(status.st_mode)
                             ? static_cast<std::uint64_t>(status.st_size)
                             : 0;
    result.data_allocation_size =
        static_cast<std::uint64_t>(status.st_blocks) * 512U;
    result.modification_time =
        Timestamp { static_cast<std::int32_t>(status.st_mtim.tv_sec),
            static_cast<std::int32_t>(status.st_mtim.tv_nsec) };
    result.change_time =
        Timestamp { static_cast<std::int32_t>(status.st_ctim.tv_sec),
            static_cast<std::int32_t>(status.st_ctim.tv_nsec) };
    result.access_time =
        Timestamp { static_cast<std::int32_t>(status.st_atim.tv_sec),
            static_cast<std::int32_t>(status.st_atim.tv_nsec) };
    result.host_modification_time = result.modification_time;
    result.host_change_time = result.change_time;
    if (!cached || fields == MetadataQueryFields::Identity)
        result.creation_time = result.change_time;
    if (check_record && needs_common(attribute::common_creation_time))
        result.creation_time =
            parse_hfs_time(read_xattr(path, "user.hfsfuse.record.date_created",
                               follow_symlink, host_descriptor)
                               .value_or(std::vector<std::byte> { }))
                .value_or(result.change_time);
    if (epoch && !cached && fields == MetadataQueryFields::Stat) {
        const std::lock_guard lock { stat_mutex };
        record = { epoch, root_.native(), path.native(), status, result.mode,
            result.owner, result.group, result.flags, result.catalog_id,
            result.creation_time };
    }
    // stat/stat64 consume only the fields above. Keep vnode index publication,
    // descriptor identity and host timestamps before skipping extended HFS data.
    if (fields == MetadataQueryFields::Stat ||
        fields == MetadataQueryFields::Identity)
        return result;
    if (!attributes && check_record)
        result.data_protection_class = numeric_xattr(path,
            "user.hfsfuse.record.protection_class", follow_symlink, host_descriptor)
                                           .value_or(0);
    if (is_root) {
        result.parent_catalog_id = hfs_root_parent_id;
    } else if (!attributes || (attributes->volume == 0U &&
                   needs_common(attribute::common_parent_id |
                       attribute::common_parent_file_id))) {
        struct stat parent_status { };
        const auto parent = path.parent_path();
        result.parent_catalog_id =
            ::stat(parent.c_str(), &parent_status) == 0
                ? numeric_xattr(parent, "user.hfsfuse.record.cnid", true)
                      .value_or(parent == root_
                                    ? hfs_root_catalog_id
                                    : inode_catalog_id(parent_status))
                : hfs_root_catalog_id;
    }
    constexpr auto resource_fields = attribute::file_total_size |
        attribute::file_allocation_size | attribute::file_resource_length |
        attribute::file_resource_allocation_size;
    if (!attributes || (!result.directory && attributes->volume == 0U &&
            (attributes->file & resource_fields) != 0U)) {
        const auto sidecar = resource_sidecar(path);
        std::error_code resource_error;
        const auto sidecar_size = std::filesystem::file_size(sidecar, resource_error);
        if (!resource_error) {
            result.resource_length = sidecar_size;
        } else {
            // Attribute encoders consume only the fork length, not its bytes.
            const auto reader = follow_symlink ? ::getxattr : ::lgetxattr;
            const auto size = host_descriptor >= 0
                ? ::fgetxattr(host_descriptor, "user.com.apple.ResourceFork", nullptr, 0)
                : reader(path.c_str(), "user.com.apple.ResourceFork", nullptr, 0);
            if (size >= 0)
                result.resource_length = static_cast<std::uint64_t>(size);
        }
        result.resource_allocation_size =
            (result.resource_length + hfs_block_size - 1U) &
            ~(static_cast<std::uint64_t>(hfs_block_size) - 1U);
    }
    if (check_record && needs_common(attribute::common_backup_time))
        result.backup_time =
            parse_hfs_time(read_xattr(path, "user.hfsfuse.record.date_backedup",
                               follow_symlink, host_descriptor)
                               .value_or(std::vector<std::byte> { }))
                .value_or(Timestamp { });
    if (needs_common(attribute::common_finder_info)) {
        if (const auto finder = read_xattr(path, "user.com.apple.FinderInfo",
                follow_symlink, host_descriptor)) {
            std::copy_n(finder->begin(),
                std::min(finder->size(), result.finder_info.size()),
                result.finder_info.begin());
        }
    }
    if (result.directory && include_directory_entry_count &&
        (!attributes || (attributes->volume == 0U &&
            (attributes->directory & attribute::directory_entry_count) != 0U))) {
        std::error_code error;
        for (std::filesystem::directory_iterator iterator { path, error }, end;
            !error && iterator != end; iterator.increment(error)) {
            if (!is_resource_sidecar(iterator->path())) {
                ++result.directory_entry_count;
            }
        }
    }
    return result;
}

bool MetadataProvider::valid_request(const AttributeRequest& request)
{
    using namespace attribute;
    // RETURNED_ATTRS permits recognized attributes without backend data.
    // The shared optional-attribute encoder omits them, or reserves zeroed
    // slots under FSOPT_PACK_INVAL_ATTRS, and clears their returned bits.
    if (((request.common & common_returned_attributes) == 0 &&
            (request.common & ~common_supported_mask) != 0) ||
        request.fork != 0) {
        return false;
    }
    if (request.volume != 0) {
        return (request.common & ~volume_common_supported_mask) == 0 &&
               (request.volume & ~volume_valid_mask) == 0 &&
               (request.volume & volume_info) != 0 && request.directory == 0 &&
               request.file == 0;
    }
    return (request.directory & ~directory_supported_mask) == 0 &&
           (request.file & ~file_supported_mask) == 0;
}

bool MetadataProvider::valid_directory_request(const AttributeRequest& request)
{
    using namespace attribute;
    constexpr auto common = common_supported_mask &
                            ~(common_returned_attributes | common_full_path);
    return request.volume == 0 && request.fork == 0 &&
           !(request.common & ~common) &&
           !(request.directory & ~directory_supported_mask) &&
           !(request.file & ~(file_supported_mask | file_clump_size));
}

static std::vector<std::byte> pack_object_attributes(const Metadata& metadata,
    const AttributeRequest& request, std::string_view guest_path,
    std::size_t type_size)
{
    using namespace attribute;
    const auto fixed_size = 4U + common_fixed_size(request.common, request.time_layout) + type_size;
    const auto name_size = (request.common & common_name) != 0
                               ? (metadata.name.size() + 1U + 3U) & ~3U
                               : 0U;
    const auto path_size = (request.common & common_full_path) != 0
                               ? padded_string_size(guest_path)
                               : 0U;
    std::vector<std::byte> result(fixed_size + name_size + path_size);
    write32(result, 0, static_cast<std::uint32_t>(result.size()));
    std::size_t cursor = 4;
    auto word = [&](std::uint32_t value) {
        write32(result, cursor, value);
        cursor += 4;
    };
    auto wide = [&](std::uint64_t value) {
        write64(result, cursor, value);
        cursor += 8;
    };
    auto object_id = [&](std::uint32_t value) {
        word(value);
        word(0);
    };
    auto timestamp = [&](Timestamp value) {
        if (request.time_layout == AttributeTimeLayout::Time64) {
            wide(static_cast<std::uint64_t>(value.seconds));
            wide(static_cast<std::uint64_t>(value.nanoseconds));
        } else {
            word(static_cast<std::uint32_t>(value.seconds));
            word(static_cast<std::uint32_t>(value.nanoseconds));
        }
    };
    // ATTR_CMN_RETURNED_ATTRS precedes all ordinary common attributes.
    if (request.common & common_returned_attributes) {
        word(request.common);
        word(0);
        word(metadata.directory ? request.directory : 0);
        word(metadata.directory ? 0 : request.file);
        word(0);
    }
    if (request.common & common_name) {
        word(static_cast<std::uint32_t>(fixed_size - cursor));
        word(static_cast<std::uint32_t>(metadata.name.size() + 1U));
    }
    if (request.common & common_device)
        word(metadata.device_number);
    if (request.common & common_fsid) {
        word(metadata.device_number);
        word(metadata.filesystem_type);
    }
    if (request.common & common_object_type)
        word(metadata.object_type);
    if (request.common & common_object_tag)
        word(hfs_vnode_tag);
    if (request.common & common_object_id)
        object_id(metadata.catalog_id);
    if (request.common & common_permanent_id)
        object_id(metadata.permanent_id);
    if (request.common & common_parent_id)
        object_id(metadata.parent_catalog_id);
    if (request.common & common_script)
        word(0);
    if (request.common & common_creation_time)
        timestamp(metadata.creation_time);
    if (request.common & common_modification_time)
        timestamp(metadata.modification_time);
    if (request.common & common_change_time)
        timestamp(metadata.change_time);
    if (request.common & common_access_time)
        timestamp(metadata.access_time);
    if (request.common & common_backup_time)
        timestamp(metadata.backup_time);
    if (request.common & common_finder_info) {
        std::copy(metadata.finder_info.begin(), metadata.finder_info.end(),
            result.begin() + static_cast<std::ptrdiff_t>(cursor));
        cursor += metadata.finder_info.size();
    }
    if (request.common & common_owner_id)
        word(metadata.owner);
    if (request.common & common_group_id)
        word(metadata.group);
    if (request.common & common_access_mask)
        word(metadata.mode);
    if (request.common & common_flags)
        word(metadata.flags);
    if (request.common & common_user_access)
        word(7); // emulated root credential
    if (request.common & common_file_id)
        wide(metadata.permanent_id);
    if (request.common & common_parent_file_id)
        wide(metadata.parent_catalog_id);
    if (request.common & common_full_path) {
        word(static_cast<std::uint32_t>(fixed_size + name_size - cursor));
        word(static_cast<std::uint32_t>(guest_path.size() + 1U));
    }

    if (metadata.directory) {
        const auto directory_value = [&](std::uint32_t bit,
                                         std::uint32_t value) {
            if (request.directory & bit)
                word(value);
        };
        directory_value(directory_link_count, metadata.link_count);
        directory_value(directory_entry_count, metadata.directory_entry_count);
        directory_value(directory_mount_status, 0);
    }

    if (!metadata.directory) {
        const auto file_word = [&](std::uint32_t bit, std::uint32_t value) {
            if (request.file & bit)
                word(value);
        };
        const auto file_wide = [&](std::uint32_t bit, std::uint64_t value) {
            if (request.file & bit)
                wide(value);
        };
        file_word(file_link_count, metadata.link_count);
        file_wide(
            file_total_size, metadata.data_length + metadata.resource_length);
        file_wide(file_allocation_size,
            metadata.data_allocation_size + metadata.resource_allocation_size);
        file_word(file_io_block_size, hfs_block_size);
        file_word(file_clump_size, allocation_block_size);
        file_word(file_device_type, 0);
        file_wide(file_data_length, metadata.data_length);
        file_wide(file_data_allocation_size, metadata.data_allocation_size);
        file_wide(file_resource_length, metadata.resource_length);
        file_wide(
            file_resource_allocation_size, metadata.resource_allocation_size);
    }

    if (name_size != 0) {
        std::memcpy(result.data() + fixed_size, metadata.name.c_str(),
            metadata.name.size() + 1U);
    }
    if (path_size != 0)
        std::memcpy(result.data() + fixed_size + name_size, guest_path.data(),
            guest_path.size());
    return result;
}

bool append_directory_entry64(std::vector<std::byte>& buffer,
    std::size_t capacity, std::string_view name, std::uint64_t catalog_id,
    std::uint64_t seek_offset, std::uint8_t type)
{
    constexpr std::size_t maximum_name_length = 1023;
    if (name.size() > maximum_name_length || buffer.size() > capacity)
        return false;
    // HFS EXT_DIRENT_LEN adds the terminating NUL and struct tail padding.
    const auto record_size = (25U + name.size() + 7U) & ~std::size_t { 7 };
    if (record_size > capacity - buffer.size())
        return false;
    const auto start = buffer.size();
    buffer.resize(start + record_size);
    const auto record = std::span(buffer).subspan(start, record_size);
    write64(record, 0, catalog_id);
    write64(record, 8, seek_offset);
    record[16] = static_cast<std::byte>(record_size);
    record[17] = static_cast<std::byte>(record_size >> 8U);
    record[18] = static_cast<std::byte>(name.size());
    record[19] = static_cast<std::byte>(name.size() >> 8U);
    record[20] = static_cast<std::byte>(type);
    std::memcpy(record.data() + 21, name.data(), name.size());
    return true;
}

std::vector<std::byte> MetadataProvider::pack_attributes(
    const Metadata& metadata, const AttributeRequest& request,
    std::string_view guest_path)
{
    return pack_object_attributes(metadata, request, guest_path,
        metadata.directory ? directory_fixed_size(request.directory)
                           : file_fixed_size(request.file));
}

std::size_t MetadataProvider::directory_entry_budget(const AttributeRequest& request)
{
    // HFS sizes its catalog batch using the fixed fields and an estimated
    // 22-byte name, even when ATTR_CMN_NAME was not requested.
    constexpr std::size_t average_name_size = 22;
    return 4U + common_fixed_size(request.common, request.time_layout) +
           directory_fixed_size(request.directory) + file_fixed_size(request.file) +
           average_name_size;
}

std::vector<std::byte> MetadataProvider::pack_directory_entry(
    const Metadata& metadata, const AttributeRequest& request)
{
    // HFS readdirattr reserves a common variable-data offset for every entry.
    // Only the applicable type's fields are written after the common fields.
    return pack_object_attributes(metadata, request, {},
        directory_fixed_size(request.directory) + file_fixed_size(request.file));
}

std::vector<std::byte> MetadataProvider::pack_volume_attributes(
    const Metadata& root, const VolumeMetadata& volume,
    const AttributeRequest& request)
{
    using namespace attribute;
    const auto fixed_size = 4U + common_fixed_size(request.common, request.time_layout) +
                            volume_fixed_size(request.volume);
    std::size_t variable_size = 0;
    if (request.common & common_name) {
        variable_size += padded_string_size(volume.name);
    }
    if (request.volume & volume_mount_point) {
        variable_size += padded_string_size(volume.mount_point);
    }
    if (request.volume & volume_name) {
        variable_size += padded_string_size(volume.name);
    }
    if (request.volume & volume_mounted_device) {
        variable_size += padded_string_size(volume.mounted_device);
    }
    std::vector<std::byte> result(fixed_size + variable_size);
    write32(result, 0, static_cast<std::uint32_t>(result.size()));
    std::size_t cursor = 4;
    std::size_t variable_cursor = fixed_size;
    auto word = [&](std::uint32_t value) {
        write32(result, cursor, value);
        cursor += 4;
    };
    auto wide = [&](std::uint64_t value) {
        write64(result, cursor, value);
        cursor += 8;
    };
    auto object_id = [&](std::uint32_t value) {
        word(value);
        word(0);
    };
    auto timestamp = [&](Timestamp value) {
        if (request.time_layout == AttributeTimeLayout::Time64) {
            wide(static_cast<std::uint64_t>(value.seconds));
            wide(static_cast<std::uint64_t>(value.nanoseconds));
        } else {
            word(static_cast<std::uint32_t>(value.seconds));
            word(static_cast<std::uint32_t>(value.nanoseconds));
        }
    };
    auto string = [&](std::string_view value) {
        word(static_cast<std::uint32_t>(variable_cursor - cursor));
        word(static_cast<std::uint32_t>(value.size() + 1U));
        std::memcpy(
            result.data() + variable_cursor, value.data(), value.size());
        variable_cursor += padded_string_size(value);
    };

    if (request.common & common_returned_attributes) {
        word(request.common);
        word(request.volume);
        word(0);
        word(0);
        word(0);
    }

    // Darwin 8's volume-common view represents the mounted filesystem, not
    // the root catalog record.  Consequently object IDs/type are zero while
    // ownership and times are sourced from the HFS root vnode/volume.
    if (request.common & common_name)
        string(volume.name);
    if (request.common & common_device)
        word(volume.device_number);
    if (request.common & common_fsid) {
        word(volume.device_number);
        word(volume.filesystem_type);
    }
    if (request.common & common_object_type)
        word(0);
    if (request.common & common_object_tag)
        word(hfs_vnode_tag);
    if (request.common & common_object_id)
        object_id(0);
    if (request.common & common_permanent_id)
        object_id(0);
    if (request.common & common_parent_id)
        object_id(0);
    if (request.common & common_script)
        word(0);
    if (request.common & common_creation_time)
        timestamp(root.creation_time);
    if (request.common & common_modification_time)
        timestamp(root.modification_time);
    if (request.common & common_change_time)
        timestamp(root.modification_time);
    if (request.common & common_access_time)
        timestamp(root.access_time);
    if (request.common & common_backup_time)
        timestamp(root.backup_time);
    if (request.common & common_finder_info) {
        std::copy(root.finder_info.begin(), root.finder_info.end(),
            result.begin() + static_cast<std::ptrdiff_t>(cursor));
        cursor += root.finder_info.size();
    }
    if (request.common & common_owner_id)
        word(root.owner);
    if (request.common & common_group_id)
        word(root.group);
    if (request.common & common_access_mask)
        word(root.mode);
    if (request.common & common_flags)
        word(root.flags);
    if (request.common & common_user_access)
        word(7);

    const auto mask = request.volume;
    if (mask & volume_filesystem_type)
        word(volume.filesystem_type);
    if (mask & volume_signature)
        word(volume.signature);
    if (mask & volume_size) {
        wide(static_cast<std::uint64_t>(volume.block_size) *
             volume.total_blocks);
    }
    if (mask & volume_space_free) {
        wide(
            static_cast<std::uint64_t>(volume.block_size) * volume.free_blocks);
    }
    if (mask & volume_space_available) {
        wide(
            static_cast<std::uint64_t>(volume.block_size) * volume.free_blocks);
    }
    if (mask & volume_minimum_allocation)
        wide(volume.block_size);
    if (mask & volume_allocation_clump)
        wide(volume.allocation_clump);
    if (mask & volume_io_block_size)
        word(volume.io_block_size);
    if (mask & volume_object_count) {
        word(volume.file_count + volume.directory_count);
    }
    if (mask & volume_file_count)
        word(volume.file_count);
    if (mask & volume_directory_count)
        word(volume.directory_count);
    if (mask & volume_max_object_count)
        word(0xffff'ffffU);
    if (mask & volume_mount_point)
        string(volume.mount_point);
    if (mask & volume_name)
        string(volume.name);
    if (mask & volume_mount_flags)
        word(volume.mount_flags);
    if (mask & volume_mounted_device)
        string(volume.mounted_device);
    if (mask & volume_encodings_used)
        wide(volume.encodings_used);
    if (mask & volume_capabilities) {
        // Mirrors xnu hfs_attrlist.c for an HFSX, non-journal-active
        // volume.  HFS+ advertises journal capability even when inactive.
        constexpr std::uint32_t path_from_id = 0x00004000U;
        constexpr std::array<std::uint32_t, 8> capabilities { 0x00000f0fU |
                                                                  path_from_id,
            0x000003dfU, 0, 0, 0x00000fffU | path_from_id, 0x000003ffU, 0, 0 };
        for (const auto value : capabilities)
            word(value);
    }
    if (mask & volume_uuid) {
        std::copy(volume.uuid.begin(), volume.uuid.end(),
            result.begin() + static_cast<std::ptrdiff_t>(cursor));
        cursor += volume.uuid.size();
    }
    if (mask & volume_attributes) {
        constexpr std::array<std::uint32_t, 5> attributes { 0x003f'ffffU,
            volume_valid_mask, directory_supported_mask, 0x0000'7fffU,
            0x0000'0003U };
        for (const auto value : attributes)
            word(value); // validattr
        for (const auto value : attributes)
            word(value); // nativeattr
    }
    return result;
}

void MetadataProvider::apply_override(
    Metadata& metadata, const MetadataOverride& override)
{
    if (override.mode)
        metadata.mode = *override.mode;
    if (override.owner)
        metadata.owner = *override.owner;
    if (override.group)
        metadata.group = *override.group;
    if (override.flags)
        metadata.flags = *override.flags;
    if (override.creation_time)
        metadata.creation_time = *override.creation_time;
    if (override.modification_time &&
        (!override.observed_modification_time ||
            *override.observed_modification_time ==
                metadata.host_modification_time)) {
        metadata.modification_time = *override.modification_time;
    }
    if (override.change_time &&
        (!override.observed_change_time ||
            *override.observed_change_time == metadata.host_change_time))
        metadata.change_time = *override.change_time;
    if (override.access_time && (!override.observed_modification_time ||
                                    *override.observed_modification_time ==
                                        metadata.host_modification_time))
        metadata.access_time = *override.access_time;
    if (override.backup_time)
        metadata.backup_time = *override.backup_time;
    if (override.finder_info)
        metadata.finder_info = *override.finder_info;
    if (override.resource_length) {
        metadata.resource_length = *override.resource_length;
    }
    if (override.resource_allocation_size) {
        metadata.resource_allocation_size = *override.resource_allocation_size;
    }
}

std::optional<std::vector<std::byte>> MetadataProvider::named_attribute(
    const std::filesystem::path& path, std::string_view name,
    bool follow_symlink, int host_descriptor) const
{
    if (name.empty() || name.size() > 127U)
        return std::nullopt;
    if (name == "com.apple.ResourceFork" && !path.empty()) {
        const auto sidecar = resource_sidecar(path);
        struct stat status {};
        if (::lstat(sidecar.c_str(), &status) == 0 && S_ISREG(status.st_mode)) {
            const auto size = static_cast<std::uint64_t>(status.st_size);
            if (!size || size > std::numeric_limits<std::size_t>::max()) {
                return std::nullopt;
            }
            std::vector<std::byte> result(static_cast<std::size_t>(size));
            std::ifstream stream { sidecar, std::ios::binary };
            if (!stream.read(reinterpret_cast<char*>(result.data()),
                    static_cast<std::streamsize>(result.size()))) {
                return std::nullopt;
            }
            return result;
        }
    }
    std::string host_name { "user." };
    host_name.append(name);
    auto result = read_xattr(path, host_name.c_str(), follow_symlink, host_descriptor);
    if (result && name == "com.apple.FinderInfo" &&
        std::all_of(result->begin(), result->end(),
            [](std::byte value) { return value == std::byte { }; })) {
        return std::nullopt;
    }
    return result;
}

std::vector<std::string> MetadataProvider::named_attributes(
    const std::filesystem::path& path, bool follow_symlink,
    int host_descriptor) const
{
    std::set<std::string> names;
    const auto reader = follow_symlink ? ::listxattr : ::llistxattr;
    const auto size =
        (host_descriptor >= 0 ? ::flistxattr(host_descriptor, nullptr, 0)
                              : reader(path.c_str(), nullptr, 0));
    if (size > 0) {
        std::vector<char> buffer(static_cast<std::size_t>(size));
        const auto received =
            (host_descriptor >= 0
                    ? ::flistxattr(
                          host_descriptor, buffer.data(), buffer.size())
                    : reader(path.c_str(), buffer.data(), buffer.size()));
        std::size_t cursor = 0;
        while (received > 0 && cursor < static_cast<std::size_t>(received)) {
            const std::string_view host_name { buffer.data() + cursor };
            cursor += host_name.size() + 1U;
            constexpr std::string_view prefix { "user." };
            if (!host_name.starts_with(prefix))
                continue;
            const auto guest_name = host_name.substr(prefix.size());
            if (guest_name.starts_with("hfsfuse.record."))
                continue;
            if (named_attribute(
                    path, guest_name, follow_symlink, host_descriptor)) {
                names.emplace(guest_name);
            }
        }
    }
    if (named_attribute(
            path, "com.apple.ResourceFork", follow_symlink, host_descriptor)) {
        names.emplace("com.apple.ResourceFork");
    }
    return { names.begin(), names.end() };
}

bool MetadataProvider::is_resource_sidecar(const std::filesystem::path& path)
{
    return path.native().ends_with(resource_sidecar_suffix);
}

std::filesystem::path MetadataProvider::resource_sidecar(
    const std::filesystem::path& path)
{
    auto result = path;
    result += resource_sidecar_suffix;
    return result;
}

} // namespace ilemu::hfs
