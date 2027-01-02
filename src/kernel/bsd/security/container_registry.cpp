/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/macho.hpp"
#include "foundation/platform_code.hpp"
#include "foundation/process_loader.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <sys/stat.h>

#if defined(ILEMU_HAS_LIBPLIST)
#include <plist/plist.h>
#endif

namespace ilemu {
namespace {
    constexpr std::size_t native_string_limit = 1024;
    constexpr std::string_view bundle_id_attribute =
        "com.apple.installd.container_bundle_id";
    namespace error = darwin::error;

    bool hexadecimal(char c)
    {
        return (c >= '0' && c <= '9') ||
            (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    bool container_uuid(std::string_view value)
    {
        if (value.size() != 36)
            return false;
        for (std::size_t index = 0; index < value.size(); ++index) {
            const auto c = value[index];
            if (index == 8 || index == 13 || index == 18 || index == 23) {
                if (c != '-')
                    return false;
            } else if (!hexadecimal(c)) {
                return false;
            }
        }
        return true;
    }

    struct BundleInfo {
        std::string identifier;
        std::string executable;
    };

    std::optional<BundleInfo> read_bundle_info(const std::filesystem::path& path)
    {
#if defined(ILEMU_HAS_LIBPLIST)
        constexpr std::streamoff maximum_plist_size = 1024 * 1024;
        std::ifstream file { path, std::ios::binary | std::ios::ate };
        if (!file)
            return std::nullopt;
        const auto size = file.tellg();
        if (size <= 0 || size > maximum_plist_size)
            return std::nullopt;
        std::string data(static_cast<std::size_t>(size), '\0');
        file.seekg(0);
        if (!file.read(data.data(), static_cast<std::streamsize>(data.size())))
            return std::nullopt;
        plist_t raw = nullptr;
        plist_format_t format = PLIST_FORMAT_NONE;
        plist_from_memory(data.data(), static_cast<std::uint32_t>(data.size()),
            &raw, &format);
        const std::unique_ptr<void, decltype(&plist_free)> info { raw, plist_free };
        if (!info || plist_get_node_type(info.get()) != PLIST_DICT)
            return std::nullopt;
        const auto text = [&](const char* key) -> std::optional<std::string> {
            const auto item = plist_dict_get_item(info.get(), key);
            std::uint64_t length = 0;
            const char* value = item ? plist_get_string_ptr(item, &length) : nullptr;
            if (!value || length == 0 || length >= native_string_limit)
                return std::nullopt;
            return std::string { value, static_cast<std::size_t>(length) };
        };
        const auto identifier = text("CFBundleIdentifier");
        const auto executable = text("CFBundleExecutable");
        if (!identifier || !executable || *executable == "." ||
            *executable == ".." || executable->find('/') != std::string::npos ||
            executable->find('\0') != std::string::npos)
            return std::nullopt;
        return BundleInfo { *identifier, *executable };
#else
        static_cast<void>(path);
        return std::nullopt;
#endif
    }

    std::optional<std::string_view> container_bundle_id(
        const std::optional<std::vector<std::byte>>& attribute)
    {
        if (!attribute || attribute->empty() || attribute->size() > native_string_limit)
            return std::nullopt;
        std::string_view id { reinterpret_cast<const char*>(attribute->data()),
            attribute->size() };
        if (id.back() == '\0')
            id.remove_suffix(1);
        if (id.empty() || id.find('\0') != std::string_view::npos)
            return std::nullopt;
        return id;
    }
} // namespace

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::set_container_path(
    std::uint64_t argument)
{
    try {
        std::optional<PlatformTrustCache> trust;
        {
            const std::lock_guard lock { shared_state_->mach_mutex };
            const auto& process = shared_state_->processes.at(pid());
            constexpr std::uint32_t cs_valid = 1;
            if ((process.code_signing_flags & cs_valid) == 0 ||
                !CodeSignature::has_boolean_entitlement(
                    process.code_signature_entitlements,
                    "com.apple.private.security.container-manager"))
                return ReturnValue::failure(error::operation_not_permitted);
            trust = shared_state_->platform_trust_cache;
        }
        if (!trust)
            return ReturnValue::failure(error::operation_not_permitted);

        // The original installd passes two LP64 string pointers. A null
        // path removes the signing ID registration on uninstall.
        if (!memory_.accessible(argument, 16, MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        const auto identifier_address = memory_.read64(argument);
        const auto path_address = memory_.read64(argument + 8U);
        if (!identifier_address || !path_address)
            return ReturnValue::failure(error::bad_address);
        const auto signing_id = memory_.read_c_string(*identifier_address, native_string_limit);
        if (!signing_id)
            return ReturnValue::failure(error::bad_address);
        if (signing_id->empty())
            return ReturnValue::failure(error::invalid_argument);

        const std::lock_guard lock { shared_state_->filesystem_mutex };
        auto& containers = shared_state_->seatbelt_container_paths;
        if (*path_address == 0U) {
            containers.erase(*signing_id);
            return { };
        }
        const auto path = memory_.read_c_string(*path_address, native_string_limit);
        if (!path)
            return ReturnValue::failure(error::bad_address);
        if (path->empty() || path->front() != '/')
            return ReturnValue::failure(error::invalid_argument);
        const auto host = resolve_guest_path(*path);
        const auto expected_parent = rootfs_ / "private/var/mobile/Applications";
        if (host.parent_path() != expected_parent ||
            !container_uuid(host.filename().string()))
            return ReturnValue::failure(error::permission_denied);

        const auto metadata = guest_vnode_metadata_locked(host, true);
        if (!metadata)
            return ReturnValue::failure(error::no_entry);
        if (!S_ISDIR(metadata->mode) || metadata->owner != 501U)
            return ReturnValue::failure(error::permission_denied);
        const auto attribute = named_attribute_locked(*metadata, bundle_id_attribute, true);
        const auto bundle_id = container_bundle_id(attribute);
        if (!bundle_id)
            return ReturnValue::failure(error::invalid_argument);

        // Validate the registration against the app actually present in this
        // container. Original system app aliases are guest-rooted symlinks.
        const auto guest = "/" / host.lexically_relative(rootfs_);
        std::error_code traversal_error;
        std::filesystem::directory_iterator entries(host, traversal_error);
        if (traversal_error)
            return ReturnValue::failure(error::io);
        bool verified = false;
        for (const auto& entry : entries) {
            const auto filename = entry.path().filename();
            if (filename.extension() != ".app")
                continue;
            const auto app = guest / filename;
            const auto plist = resolve_guest_path((app / "Info.plist").generic_string());
            if (plist.empty())
                continue;
            const auto info = read_bundle_info(plist);
            if (!info || info->identifier != *bundle_id)
                continue;
            const auto executable =
                resolve_guest_path((app / info->executable).generic_string());
            if (executable.empty())
                continue;
            const auto architecture = arm_architecture_for_model(device_.processor.model);
            const auto abi = select_process_image_abi(executable, architecture);
            const auto signature = abi == ProcessImageAbi::Arm64
                ? MachOImage::parse_arm64(executable).code_signature()
                : MachOImage::parse(executable, architecture).code_signature();
            if (signature && signature->identifier == *signing_id &&
                trusted_platform_code(*trust, *signature, rootfs_, executable)) {
                verified = true;
                break;
            }
        }
        if (!verified)
            return ReturnValue::failure(error::permission_denied);

        const auto duplicate = std::ranges::any_of(containers, [&](const auto& entry) {
            return entry.first != *signing_id &&
                (entry.second.path == guest || entry.second.vnode == metadata->host_identity);
        });
        if (duplicate)
            return ReturnValue::failure(error::file_exists);
        containers.insert_or_assign(*signing_id,
            KernelSharedState::SeatbeltContainerPath { guest, metadata->host_identity });
        return { };
    } catch (const std::bad_alloc&) {
        return ReturnValue::failure(error::no_memory);
    } catch (const std::exception&) {
        return ReturnValue::failure(error::invalid_argument);
    }
}

} // namespace ilemu
