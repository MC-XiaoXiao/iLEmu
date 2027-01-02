/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sandbox.hpp"

#include "foundation/code_signature.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/macho.hpp"
#include "foundation/rootfs_path_resolver.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace ilemu::bsd::sandbox {
namespace {
    // These offsets identify the prelinked tables and named policy list in
    // the original iPhone6,1 11A470a builds, after verifying their inputs.
    constexpr std::size_t kernel_size = 17'117'184;
    constexpr std::string_view kernel_digest =
        "36b711a7efe3c40c341afc4ea14a4cdc700c8f0da3c90ae12aa72abac197ba90";
    constexpr std::size_t kernel_names = 0xaf2548;
    constexpr std::size_t second_kernel_names = 0xaf28d8;
    constexpr std::size_t operation_count =
        (second_kernel_names - kernel_names) / sizeof(std::uint64_t);
    constexpr std::uint64_t kernel_address_to_file =
        0xffffff80006e9000ULL - 0x483000U;
    constexpr std::uint64_t daemon_names = 0x10000cad0ULL;
    constexpr std::uint64_t daemon_descriptors = 0x10000ccd0ULL;
    constexpr std::size_t daemon_profile_count = 63;

    struct FirmwareProfile {
        FirmwareProfileIdentity identity;
        std::size_t size;
        std::string_view digest;
        bool compiled_only { false };
    };

    constexpr std::array profiles {
        FirmwareProfile { { "com.apple.sandboxd", "com.apple.sandboxd" }, ios7_daemon_profile_size,
            "60562536507002356017907db89d7bf6408930d6d99545720927b195d333457e", true },
        FirmwareProfile { { "mDNSResponder", "com.apple.mDNSResponder" }, 4058,
            "7817b2bc87e90e9bde7bffb770ec8050cbd439908685c1c1a20d6d423c49f80c" },
        FirmwareProfile { { "com.apple.tccd", "com.apple.tccd" }, 1283,
            "420eda765e7e1519ab0a459a11c69e3c7799f8ae38e95049beb508f2c046d7fd" },
    };

    const FirmwareProfile* firmware_profile(std::string_view name)
    {
        const auto found = std::ranges::find_if(profiles, [name](const auto& entry) {
            return entry.identity.name == name;
        });
        return found == profiles.end() ? nullptr : &*found;
    }

    std::optional<std::uint64_t> read_pointer(
        std::span<const std::byte> data, std::uint64_t offset)
    {
        constexpr std::size_t size = sizeof(std::uint64_t);
        if (offset > data.size() || size > data.size() - offset)
            return std::nullopt;
        std::uint64_t pointer = 0;
        for (std::size_t byte = 0; byte < size; ++byte) {
            pointer |=
                std::to_integer<std::uint64_t>(data[offset + byte]) << (byte * 8U);
        }
        return pointer;
    }

    std::optional<std::string_view> read_name(
        std::span<const std::byte> data, std::uint64_t offset)
    {
        if (offset >= data.size())
            return std::nullopt;
        const auto* first = reinterpret_cast<const char*>(data.data() + offset);
        const auto size = std::min<std::size_t>(128, data.size() - offset);
        const auto* end = std::find(first, first + size, '\0');
        if (end == first || end == first + size)
            return std::nullopt;
        return std::string_view(first, static_cast<std::size_t>(end - first));
    }

    std::span<const std::byte> file_range(
        const MachOImage64& image, std::uint64_t address, std::size_t size)
    {
        const auto bytes = image.bytes();
        for (const auto& segment : image.segments()) {
            if (address < segment.vm_address)
                continue;
            const auto relative = address - segment.vm_address;
            if (relative >= segment.file_size ||
                size > segment.file_size - relative)
                continue;
            const auto offset = segment.file_offset + relative;
            if (offset > bytes.size() || size > bytes.size() - offset)
                return { };
            return bytes.subspan(static_cast<std::size_t>(offset), size);
        }
        return { };
    }

    std::span<const std::byte> named_policy(const MachOImage64& daemon,
        const FirmwareProfile& profile)
    {
        constexpr std::size_t width = sizeof(std::uint64_t);
        const auto name_pointers =
            file_range(daemon, daemon_names, daemon_profile_count * width);
        const auto descriptors =
            file_range(daemon, daemon_descriptors, daemon_profile_count * width);
        for (std::size_t index = 0; index < daemon_profile_count; ++index) {
            const auto pointer = read_pointer(name_pointers, index * width);
            if (!pointer)
                return { };
            const auto name = read_name(file_range(daemon, *pointer, 128), 0);
            if (name != profile.identity.name)
                continue;
            const auto descriptor = read_pointer(descriptors, index * width);
            if (!descriptor)
                return { };
            const auto record = file_range(daemon, *descriptor, width * 2);
            const auto address = read_pointer(record, 0);
            const auto size = read_pointer(record, width);
            if (!address || size != profile.size)
                return { };
            return file_range(daemon, *address, profile.size);
        }
        return { };
    }
} // namespace

const FirmwareProfileIdentity* ios7_named_profile(std::string_view name)
{
    const auto* profile = firmware_profile(name);
    return profile && !profile->compiled_only ? &profile->identity : nullptr;
}

const FirmwareProfileIdentity* ios7_compiled_profile(std::span<const std::byte> declaration)
{
    for (const auto& profile : profiles) {
        if (profile.compiled_only && profile.size == declaration.size() &&
            sha256(declaration).hex() == profile.digest)
            return &profile.identity;
    }
    return nullptr;
}

std::shared_ptr<const SeatbeltProfile> load_ios7_named_profile(
    const std::filesystem::path& rootfs, const PlatformTrustCache& trust,
    std::string_view name)
{
    const auto* expected = firmware_profile(name);
    if (!expected)
        return { };
    const auto path = rootfs.parent_path() / "firmware" / "kernelcache.macho";
    std::ifstream file { path, std::ios::binary | std::ios::ate };
    if (!file || file.tellg() != kernel_size)
        return { };
    std::vector<std::byte> kernel(kernel_size);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(kernel.data()), kernel_size) ||
        sha256(kernel).hex() != kernel_digest)
        return { };

    std::array<std::string_view, operation_count> operations;
    for (std::size_t index = 0; index < operations.size(); ++index) {
        const auto offset = index * sizeof(std::uint64_t);
        const auto first = read_pointer(kernel, kernel_names + offset);
        const auto second = read_pointer(kernel, second_kernel_names + offset);
        if (!first || first != second || *first < kernel_address_to_file)
            return { };
        const auto operation = read_name(kernel, *first - kernel_address_to_file);
        if (!operation)
            return { };
        operations[index] = *operation;
    }

    const auto daemon = MachOImage::parse_arm64(
        RootfsPathResolver { rootfs }.resolve("/usr/libexec/sandboxd"));
    const auto signature = daemon.code_signature();
    if (!signature || signature->identifier != "com.apple.sandboxd" ||
        !trust.contains(signature->hash))
        return { };
    const auto profile = named_policy(daemon, *expected);
    if (profile.empty() || sha256(profile).hex() != expected->digest)
        return { };
    const auto decoded = SeatbeltProfile::decode_ios7(profile, operations);
    return decoded ? std::shared_ptr<const SeatbeltProfile>(new SeatbeltProfile(
                         decoded->policy_, expected->identity.signing_identifier))
                   : nullptr;
}

} // namespace ilemu::bsd::sandbox
