/* SPDX-License-Identifier: MPL-2.0 */
#include "sandbox.hpp"

#include "foundation/code_signature.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/macho.hpp"
#include "foundation/platform_code.hpp"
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

    // Darwin 14 sandboxd carries two parallel, null-terminated pointer
    // arrays in __DATA,__const. Locate the requested name in the array and
    // use its index in the descriptor array, without assuming VM addresses.
    std::span<const std::byte> embedded_policy(const MachOImage64& daemon,
        std::string_view name)
    {
        constexpr std::size_t width = sizeof(std::uint64_t);
        for (const auto& segment : daemon.segments()) {
            if (segment.name != "__DATA" && segment.name != "__DATA_CONST")
                continue;
            for (const auto& section : segment.sections) {
                if (section.name != "__const")
                    continue;
                const auto table = file_range(daemon, section.address, section.size);
                for (std::size_t offset = 0; offset + width <= table.size(); offset += width) {
                    const auto pointer = read_pointer(table, offset);
                    if (!pointer || read_name(file_range(daemon, *pointer, 128), 0) != name)
                        continue;
                    auto first = offset;
                    while (first >= width) {
                        const auto previous = read_pointer(table, first - width);
                        if (!previous || !read_name(file_range(daemon, *previous, 128), 0))
                            break;
                        first -= width;
                    }
                    auto end = offset;
                    while (end < table.size() && read_pointer(table, end).value_or(0))
                        end += width;
                    const auto descriptor = read_pointer(table, end + width + offset - first);
                    if (!descriptor)
                        return {};
                    const auto record = file_range(daemon, *descriptor, 2 * width);
                    const auto address = read_pointer(record, 0);
                    const auto size = read_pointer(record, width);
                    if (!address || !size || *size > 65536)
                        return {};
                    return file_range(daemon, *address, *size);
                }
            }
        }
        return {};
    }

    // Individual Darwin 14 profiles have 114 operation roots. Only name
    // operations understood by the kernel. Unknown operations fail closed.
    constexpr auto darwin14_operations = [] {
        std::array<std::string_view, 114> names {};
        names[0] = "default";
        names[9] = "file-ioctl";
        names[10] = "file-issue-extension";
        names[14] = "file-read-data";
        names[15] = "file-read-metadata";
        names[16] = "file-read-xattr";
        names[21] = "file-write-create";
        names[22] = "file-write-data";
        names[23] = "file-write-flags";
        names[24] = "file-write-mode";
        names[25] = "file-write-owner";
        names[26] = "file-write-setugid";
        names[27] = "file-write-times";
        names[28] = "file-write-unlink";
        names[29] = "file-write-xattr";
        names[37] = "iokit-open";
        names[39] = "iokit-get-properties";
        names[46] = "ipc-posix-shm-read-data";
        names[47] = "ipc-posix-shm-read-metadata";
        names[49] = "ipc-posix-shm-write-create";
        names[50] = "ipc-posix-shm-write-data";
        names[51] = "ipc-posix-shm-write-unlink";
        names[58] = "load-unsigned-code";
        names[60] = "mach-bootstrap";
        names[62] = "mach-lookup";
        names[72] = "network-outbound";
        names[81] = "process-info-listpids";
        names[82] = "process-info-pidinfo";
        names[87] = "process-info-rusage";
        names[89] = "signal";
        names[91] = "sysctl-read";
        names[106] = "system-socket";
        return names;
    }();

    // Darwin 15 libsandbox emits the same six-byte individual header and
    // eight-byte nodes, but has 119 operation roots. The indices are from
    // its operation table, independent of the order of named profiles.
    constexpr auto darwin15_operations = [] {
        std::array<std::string_view, 119> names {};
        names[0] = "default";
        names[9] = "file-ioctl";
        names[10] = "file-issue-extension";
        names[11] = "file-map-executable";
        names[15] = "file-read-data";
        names[16] = "file-read-metadata";
        names[17] = "file-read-xattr";
        names[22] = "file-write-create";
        names[23] = "file-write-data";
        names[24] = "file-write-flags";
        names[25] = "file-write-mode";
        names[26] = "file-write-owner";
        names[27] = "file-write-setugid";
        names[28] = "file-write-times";
        names[29] = "file-write-unlink";
        names[30] = "file-write-xattr";
        names[38] = "iokit-open";
        names[40] = "iokit-get-properties";
        names[47] = "ipc-posix-shm-read-data";
        names[48] = "ipc-posix-shm-read-metadata";
        names[50] = "ipc-posix-shm-write-create";
        names[51] = "ipc-posix-shm-write-data";
        names[52] = "ipc-posix-shm-write-unlink";
        names[57] = "job-creation";
        names[58] = "load-unsigned-code";
        names[61] = "mach-bootstrap";
        names[63] = "mach-lookup";
        names[68] = "mach-register";
        names[73] = "network-outbound";
        names[79] = "user-preference-read";
        names[80] = "user-preference-write";
        names[86] = "process-info-listpids";
        names[87] = "process-info-pidinfo";
        names[92] = "process-info-rusage";
        names[94] = "signal";
        names[96] = "sysctl-read";
        names[97] = "sysctl-write";
        names[104] = "system-info";
        names[112] = "system-reboot";
        names[115] = "system-socket";
        names[116] = "system-suspend-resume";
        return names;
    }();
} // namespace

const FirmwareProfileIdentity* named_profile_identity(std::string_view name)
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

std::shared_ptr<const SeatbeltProfile> load_firmware_profile(
    const std::filesystem::path& rootfs, const PlatformTrustCache& trust,
    std::string_view name, DarwinVersion version, std::span<const std::byte> declaration)
{
    const auto* expected = firmware_profile(name);
    if (!expected)
        return { };
    if (version == DarwinGeneration::Ios8 || version == DarwinGeneration::Ios9) {
        if (expected->compiled_only != !declaration.empty())
            return {};
        const auto path = RootfsPathResolver { rootfs }.resolve("/usr/libexec/sandboxd");
        const auto daemon = MachOImage::cached_arm64(path);
        const auto signature = daemon->code_signature();
        if (!signature || signature->identifier != "com.apple.sandboxd" ||
            !trusted_platform_code(trust, *signature, rootfs, path))
            return {};
        const auto policy = embedded_policy(*daemon, name);
        // Compiled declarations must exactly match the bytes in the same
        // trusted image that supplied the operation's policy.
        if (expected->compiled_only && !std::ranges::equal(declaration, policy))
            return {};
        using Operations = std::span<const std::string_view>;
        const auto operations = version == DarwinGeneration::Ios9
            ? Operations { darwin15_operations } : Operations { darwin14_operations };
        const auto decoded = SeatbeltProfile::decode_individual(policy, operations);
        return decoded ? std::shared_ptr<const SeatbeltProfile>(new SeatbeltProfile(
                             decoded->policy_, expected->identity.signing_identifier))
                       : nullptr;
    }
    if (version != DarwinGeneration::Ios7)
        return {};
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
    const auto decoded = SeatbeltProfile::decode_individual(profile, operations);
    return decoded ? std::shared_ptr<const SeatbeltProfile>(new SeatbeltProfile(
                         decoded->policy_, expected->identity.signing_identifier))
                   : nullptr;
}

} // namespace ilemu::bsd::sandbox
