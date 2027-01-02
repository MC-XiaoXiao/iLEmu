/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "device_state/application_installation.hpp"

#if defined(ILEMU_HAS_LIBPLIST)
#include "application_storage.hpp"
#include "crypto/host_uuid.hpp"
#include "foundation/macho.hpp"

#include <array>
#include <charconv>
#include <optional>
#endif

namespace ilemu {
#if defined(ILEMU_HAS_LIBPLIST)
namespace {
    using namespace application_storage;
    using Status = ApplicationInstallStatus;
    constexpr int file_flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;

    Plist manifest(int directory, const char* name = "Info.plist")
    {
        const Descriptor file { ::openat(directory, name, file_flags) };
        struct stat info { };
        if (file.value < 0 || ::fstat(file.value, &info) != 0 ||
            info.st_size > 4 * 1024 * 1024)
            return { nullptr, plist_free };
        plist_format_t format { };
        return read_dictionary(file.value, info, format);
    }

    std::string_view field(plist_t dictionary, const char* key)
    {
        return plist_string(plist_dict_get_item(dictionary, key));
    }

    bool component(std::string_view name)
    {
        return !name.empty() && name != "." && name != ".." &&
               name.find_first_of("/\\") == std::string_view::npos &&
               name.find('\0') == std::string_view::npos;
    }

    using Version = std::array<unsigned, 3>;
    std::optional<Version> product_version(std::string_view text)
    {
        if (text.empty())
            return std::nullopt;
        Version version { };
        for (auto& part : version) {
            const auto* end = text.data() + text.size();
            const auto [next, error] = std::from_chars(text.data(), end, part);
            if (error != std::errc { })
                return std::nullopt;
            if (next == end)
                return version;
            if (*next != '.')
                return std::nullopt;
            text.remove_prefix(
                static_cast<std::size_t>(next - text.data()) + 1);
        }
        return std::nullopt;
    }

    Status validate(const std::filesystem::path& rootfs,
        const std::filesystem::path& bundle, int directory, plist_t info,
        ArmArchitectureVersion architecture)
    {
        const auto id = field(info, "CFBundleIdentifier");
        const auto name = field(info, "CFBundleExecutable");
        const auto type = field(info, "CFBundlePackageType");
        if (id.empty() || id.size() > 255 || id.starts_with("com.apple.") ||
            id.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                 "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") !=
                std::string_view::npos ||
            !component(id) || !component(name) ||
            (!type.empty() && type != "APPL"))
            return Status::InvalidPackage;
        const auto path = bundle / name;
        const Descriptor executable { ::openat(
            directory, path.filename().c_str(), file_flags) };
        struct stat stat { };
        if (executable.value < 0 || ::fstat(executable.value, &stat) != 0 ||
            !S_ISREG(stat.st_mode))
            return Status::InvalidPackage;
        // The loader snapshots the entire executable (all slices in a FAT
        // binary). Bound that allocation independently of the archive size.
        if (stat.st_size > 256 * 1024 * 1024)
            return Status::TooLarge;
        try {
            if (!MachOImage::supports_arm32(path, architecture))
                return Status::Incompatible;
            const auto image = MachOImage::parse(path, architecture);
            if (image.file_type() != 2U) // MH_EXECUTE
                return Status::InvalidPackage;
            if (image.encrypted_range())
                return Status::Encrypted;
            if (architecture == ArmArchitectureVersion::Armv6K &&
                (image.cpu_subtype() & 0xffU) >= 9U)
                return Status::Incompatible;
        } catch (const std::exception&) {
            return Status::InvalidPackage;
        }
        const auto minimum = field(info, "MinimumOSVersion");
        if (plist_dict_get_item(info, "MinimumOSVersion")) {
            const auto required = product_version(minimum);
            if (!required)
                return Status::InvalidPackage;
            const Descriptor system { ::open(
                (rootfs / "System/Library/CoreServices").c_str(),
                directory_flags) };
            const auto firmware = manifest(system.value, "SystemVersion.plist");
            if (firmware) {
                const auto actual =
                    product_version(field(firmware.get(), "ProductVersion"));
                if (actual && *required > *actual)
                    return Status::Incompatible;
            }
        }
        if (::fchmod(executable.value, 0755) != 0)
            fail("set application executable mode");
        return Status::Installed;
    }

    // A staged bundle and the data volume are on the same app-private
    // filesystem. Reversing moves in stack order restores the old bundle on
    // publication failure.
    struct Move {
        int from;
        std::string source;
        int to;
        std::string destination;
        bool committed { };

        Move(int from, std::string source, int to, std::string destination)
            : from(from)
            , source(std::move(source))
            , to(to)
            , destination(std::move(destination))
        {
            if (::renameat(from, this->source.c_str(), to,
                    this->destination.c_str()) != 0)
                fail("move application bundle");
        }

        Move(const Move&) = delete;
        ~Move()
        {
            if (!committed)
                ::renameat(to, destination.c_str(), from, source.c_str());
        }
    };

    Plist user_record(plist_t info, plist_t cache, const std::string& path)
    {
        // Installation-only fields (including entitlements, paths and home)
        // never come from the untrusted Info.plist.
        Plist record { plist_new_dict(), plist_free };
        for (const char* key : { "CFBundleIdentifier", "CFBundleExecutable",
                 "CFBundleVersion", "CFBundleShortVersionString",
                 "CFBundleName", "CFBundlePackageType", "CFBundleDisplayName",
                 "CFBundleIcons", "CFBundleIconFile", "CFBundleIconFiles",
                 "CFBundleURLTypes", "LSRequiresIPhoneOS", "UIPrerenderedIcon",
                 "UIDeviceFamily", "UIFileSharingEnabled",
                 "UIRequiredDeviceCapabilities", "MinimumOSVersion" }) {
            if (auto value = plist_dict_get_item(info, key))
                plist_dict_set_item(record.get(), key, plist_copy(value));
        }
        if (field(record.get(), "CFBundleIconFile").empty()) {
            const auto icons = plist_dict_get_item(info, "CFBundleIconFiles");
            if (auto icon = plist_array_get_item(icons, 0);
                !plist_string(icon).empty())
                plist_dict_set_item(
                    record.get(), "CFBundleIconFile", plist_copy(icon));
        }
        plist_dict_set_item(
            record.get(), "ApplicationType", plist_new_string("User"));
        plist_dict_set_item(
            record.get(), "Path", plist_new_string(path.c_str()));
        plist_dict_set_item(record.get(), "CodeInfoIdentifier",
            plist_copy(plist_dict_get_item(info, "CFBundleIdentifier")));
        if (auto sequence = plist_dict_get_item(cache, "SequenceNumber")) {
            std::uint64_t counter { };
            plist_get_uint_val(sequence, &counter);
            plist_dict_set_item(
                cache, "SequenceNumber", plist_new_uint(++counter));
            plist_dict_set_item(
                record.get(), "SequenceNumber", plist_new_uint(counter));
        }
        return record;
    }

    InstalledApplication install_legacy(int mobile, int stage,
        const std::string& name, plist_t info,
        const std::function<bool(std::string_view)>& running)
    {
        const Descriptor library { ::openat(
            mobile, "Library", directory_flags) };
        const Descriptor caches { ::openat(
            library.value, "Caches", directory_flags) };
        const Descriptor file { ::openat(
            caches.value, installation_cache, file_flags) };
        struct stat original { };
        plist_format_t format { };
        const auto cache = read_dictionary(file.value, original, format);
        const auto users = plist_dict_get_item(cache.get(), "User");
        if (!users || plist_get_node_type(users) != PLIST_DICT)
            return { Status::NotReady, { } };
        const std::string id { field(info, "CFBundleIdentifier") };
        for (const auto section : { "System", "Internal" }) {
            if (plist_dict_get_item(
                    plist_dict_get_item(cache.get(), section), id.c_str()))
                return { Status::InvalidPackage, { } };
        }
        const auto previous = plist_dict_get_item(users, id.c_str());
        std::string uuid;
        std::string old_name;
        if (previous) {
            auto path = without_private_prefix(field(previous, "Path"));
            if (field(previous, "ApplicationType") != "User" ||
                !path.starts_with(applications_prefix))
                return { Status::StorageError, { } };
            if (running(path))
                return { Status::Running, { } };
            path.remove_prefix(applications_prefix.size());
            const auto slash = path.find('/');
            if (slash == std::string_view::npos ||
                !is_container_uuid(path.substr(0, slash)))
                return { Status::StorageError, { } };
            uuid = path.substr(0, slash);
            old_name = path.substr(slash + 1);
            if (!component(old_name) || !old_name.ends_with(".app"))
                return { Status::StorageError, { } };
        } else {
            uuid = make_host_uuid();
        }

        if (!ensure_mobile_directory(mobile, "Applications"))
            return { Status::StorageError, { } };
        const Descriptor apps { ::openat(
            mobile, "Applications", directory_flags) };
        const auto parent = previous ? apps.value : stage;
        if (!previous && !ensure_mobile_directory(stage, uuid.c_str()))
            return { Status::StorageError, { } };
        const Descriptor data { ::openat(
            parent, uuid.c_str(), directory_flags) };
        if (data.value < 0)
            return { Status::StorageError, { } };
        std::optional<Move> old_bundle;
        if (previous) {
            const Descriptor old { ::openat(
                data.value, old_name.c_str(), directory_flags) };
            const auto installed = manifest(old.value);
            if (!installed ||
                field(installed.get(), "CFBundleIdentifier") != id)
                return { Status::StorageError, { } };
            old_bundle.emplace(data.value, old_name, stage, "previous");
        } else {
            // Older SpringBoard versions require a binary metadata sidecar,
            // even when the archive did not carry iTunes metadata.
            const Descriptor sidecar { ::openat(data.value,
                "iTunesMetadata.plist", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                0644) };
            if (sidecar.value < 0)
                fail("create application metadata");
            const Plist metadata { plist_new_dict(), plist_free };
            write_dictionary(
                sidecar.value, metadata.get(), PLIST_FORMAT_BINARY);
        }
        struct stat target { };
        if (::fstatat(data.value, name.c_str(), &target, AT_SYMLINK_NOFOLLOW) ==
                0 ||
            errno != ENOENT)
            return { Status::StorageError, { } };
        Move bundle { stage, name, data.value, name };
        const auto path =
            std::string { applications_prefix } + uuid + "/" + name;
        auto record = user_record(info, cache.get(), path);
        if (!prepare_record(parent, record.get()))
            return { Status::StorageError, { } };
        plist_dict_set_item(users, id.c_str(), record.release());

        std::optional<Move> container;
        if (!previous)
            container.emplace(stage, uuid, apps.value, uuid);
        if (!publish_cache(
                caches.value, file.value, original, cache.get(), format))
            return { Status::NotReady, { } };
        if (container)
            container->committed = true;
        if (old_bundle)
            old_bundle->committed = true;
        bundle.committed = true;
        return { Status::Installed, path, id };
    }
} // namespace
#endif

InstalledApplication install_application_bundle(
    const std::filesystem::path& rootfs, const std::filesystem::path& stage,
    DarwinVersion version, ArmArchitectureVersion architecture,
    const std::function<bool(std::string_view)>& running)
{
#if defined(ILEMU_HAS_LIBPLIST)
    if (!supports_application_installation(version, architecture))
        return { Status::Unsupported, { } };
    auto entries = std::filesystem::directory_iterator { stage };
    if (entries == std::filesystem::directory_iterator { })
        return { Status::InvalidPackage, { } };
    const auto bundle = entries->path();
    const auto name = bundle.filename().string();
    if (++entries != std::filesystem::directory_iterator { } ||
        !component(name) || name.size() <= 4 || !name.ends_with(".app"))
        return { Status::InvalidPackage, { } };
    const Descriptor staging { ::open(stage.c_str(), directory_flags) };
    const Descriptor directory { ::openat(
        staging.value, name.c_str(), directory_flags) };
    const auto info = manifest(directory.value);
    if (!info)
        return { Status::InvalidPackage, { } };
    const auto status =
        validate(rootfs, bundle, directory.value, info.get(), architecture);
    if (status != Status::Installed)
        return { status, { } };
    const auto var = open_var(rootfs);
    const Descriptor mobile { ::openat(var.value, "mobile", directory_flags) };
    return install_legacy(
        mobile.value, staging.value, name, info.get(), running);
#else
    return { ApplicationInstallStatus::Unsupported, { } };
#endif
}

} // namespace ilemu
