/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sandbox.hpp"

#include "foundation/code_signature.hpp"
#include "foundation/macho.hpp"
#include "foundation/platform_code.hpp"
#include "foundation/rootfs_path_resolver.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>

namespace ilemu::bsd::sandbox {
namespace {
    constexpr std::array named_profiles {
        FirmwareProfileIdentity { "mDNSResponder", "com.apple.mDNSResponder" },
        FirmwareProfileIdentity { "com.apple.discoveryd", "com.apple.discoveryd" },
        FirmwareProfileIdentity { "com.apple.tccd", "com.apple.tccd" },
    };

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

    std::optional<std::string_view> read_name(std::span<const std::byte> data)
    {
        if (data.empty())
            return std::nullopt;
        const auto* first = reinterpret_cast<const char*>(data.data());
        const auto* end = std::find(first, first + data.size(), '\0');
        if (end == first || end == first + data.size())
            return std::nullopt;
        return std::string_view(first, static_cast<std::size_t>(end - first));
    }

    std::span<const std::byte> file_range(const MachOImage64& image,
        std::span<const std::byte> bytes, std::uint64_t address, std::size_t size)
    {
        for (const auto& segment : image.segments()) {
            if (address < segment.vm_address)
                continue;
            const auto relative = address - segment.vm_address;
            if (relative >= segment.file_size ||
                size > segment.file_size - relative)
                continue;
            if (segment.file_offset > bytes.size() || relative > bytes.size() - segment.file_offset)
                return {};
            const auto offset = segment.file_offset + relative;
            if (size > bytes.size() - offset)
                return { };
            return bytes.subspan(static_cast<std::size_t>(offset), size);
        }
        return { };
    }

    // sandboxd carries parallel name and descriptor arrays in __DATA,__const.
    // Resolve their pointers relative to the image and stay inside the bytes
    // verified by the CodeDirectory, including when following indirect data.
    std::span<const std::byte> embedded_policy(const MachOImage64& daemon,
        std::span<const std::byte> verified, std::string_view name)
    {
        constexpr std::size_t width = sizeof(std::uint64_t);
        for (const auto& segment : daemon.segments()) {
            if (segment.name != "__DATA" && segment.name != "__DATA_CONST")
                continue;
            for (const auto& section : segment.sections) {
                if (section.name != "__const")
                    continue;
                const auto table = file_range(daemon, verified, section.address, section.size);
                for (std::size_t offset = 0; offset + width <= table.size(); offset += width) {
                    const auto pointer = read_pointer(table, offset);
                    if (!pointer ||
                        read_name(file_range(daemon, verified, *pointer, 128)) != name)
                        continue;
                    auto first = offset;
                    while (first >= width) {
                        const auto previous = read_pointer(table, first - width);
                        if (!previous ||
                            !read_name(file_range(daemon, verified, *previous, 128)))
                            break;
                        first -= width;
                    }
                    auto end = offset;
                    while (end < table.size() && read_pointer(table, end).value_or(0))
                        end += width;
                    const auto descriptor = read_pointer(table, end + width + offset - first);
                    if (!descriptor)
                        return {};
                    const auto record = file_range(daemon, verified, *descriptor, 2 * width);
                    const auto address = read_pointer(record, 0);
                    const auto size = read_pointer(record, width);
                    if (!address || !size || *size > 65536)
                        return {};
                    return file_range(daemon, verified, *address, *size);
                }
            }
        }
        return {};
    }

    // Darwin 13 and 14 share the individual profile layout and root count,
    // but their operation numbers diverge after load-unsigned-code. Only
    // name operations implemented by the kernel. Unnamed roots fail closed.
    constexpr auto legacy_operations(bool darwin14)
    {
        std::array<std::string_view, 114> names {};
        names[0] = "default";
        names[9] = "file-ioctl";
        names[10] = "file-issue-extension";
        names[12] = "file-mount";
        names[14] = "file-read-data";
        names[15] = "file-read-metadata";
        names[16] = "file-read-xattr";
        names[19] = "file-unmount";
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
        names[38] = "iokit-set-properties";
        names[39] = "iokit-get-properties";
        names[43] = "ipc-posix-sem";
        names[46] = "ipc-posix-shm-read-data";
        names[47] = "ipc-posix-shm-read-metadata";
        names[49] = "ipc-posix-shm-write-create";
        names[50] = "ipc-posix-shm-write-data";
        names[51] = "ipc-posix-shm-write-unlink";
        names[56] = "job-creation";
        names[57] = "load-unsigned-code";
        names[darwin14 ? 60 : 59] = "mach-bootstrap";
        names[darwin14 ? 62 : 61] = "mach-lookup";
        names[darwin14 ? 65 : 63] = "mach-priv-host-port";
        names[darwin14 ? 66 : 64] = "mach-priv-task-port";
        names[darwin14 ? 67 : 65] = "mach-register";
        names[darwin14 ? 68 : 66] = "mach-task-name";
        names[darwin14 ? 70 : 68] = "network-inbound";
        names[darwin14 ? 71 : 69] = "network-bind";
        names[darwin14 ? 72 : 70] = "network-outbound";
        names[darwin14 ? 74 : 72] = "user-preference-read";
        names[darwin14 ? 75 : 73] = "user-preference-write";
        if (!darwin14)
            names[79] = "process-exec";
        names[darwin14 ? 79 : 80] = "process-fork";
        names[darwin14 ? 81 : 82] = "process-info-listpids";
        names[darwin14 ? 82 : 83] = "process-info-pidinfo";
        names[darwin14 ? 87 : 88] = "process-info-rusage";
        names[darwin14 ? 89 : 90] = "signal";
        names[darwin14 ? 91 : 92] = "sysctl-read";
        names[darwin14 ? 92 : 93] = "sysctl-write";
        names[98] = "system-fsctl";
        names[99] = "system-info";
        names[darwin14 ? 107 : 106] = "system-reboot";
        names[darwin14 ? 108 : 107] = "system-sched";
        names[darwin14 ? 110 : 109] = "system-socket";
        names[darwin14 ? 111 : 110] = "system-suspend-resume";
        return names;
    }
    constexpr auto darwin13_operations = legacy_operations(false);
    constexpr auto darwin14_operations = legacy_operations(true);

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
    const auto found = std::ranges::find(named_profiles, name, &FirmwareProfileIdentity::name);
    return found == named_profiles.end() ? nullptr : &*found;
}

std::shared_ptr<const SeatbeltProfile> load_firmware_profile(
    const std::filesystem::path& rootfs, const PlatformTrustCache& trust,
    std::string_view name, DarwinVersion version, std::span<const std::byte> declaration,
    std::span<const std::byte> entitlements)
{
    const auto* expected = declaration.empty() ? named_profile_identity(name) : &compiled_daemon_profile;
    if (!expected || expected->name != name)
        return {};

    std::span<const std::string_view> operations;
    switch (version.generation()) {
    case DarwinGeneration::Ios7:
        operations = darwin13_operations;
        break;
    case DarwinGeneration::Ios8:
        operations = darwin14_operations;
        break;
    case DarwinGeneration::Ios9:
        operations = darwin15_operations;
        break;
    default:
        return {};
    }

    const auto path = RootfsPathResolver { rootfs }.resolve("/usr/libexec/sandboxd");
    const auto daemon = MachOImage::cached_arm64(path);
    const auto signature = daemon->code_signature();
    if (!signature || signature->covered_bytes > daemon->bytes().size() ||
        signature->identifier != compiled_daemon_profile.signing_identifier ||
        !trusted_platform_code(trust, *signature, rootfs, path))
        return {};
    const auto policy = embedded_policy(*daemon, daemon->bytes().first(signature->covered_bytes), name);
    // Compiled declarations must match the policy in the same trusted image.
    if (policy.empty() || (!declaration.empty() && !std::ranges::equal(declaration, policy)))
        return {};
    const auto decoded = SeatbeltProfile::decode_individual(policy, operations, entitlements);
    return decoded ? std::shared_ptr<const SeatbeltProfile>(new SeatbeltProfile(
                         decoded->policy_, expected->signing_identifier))
                   : nullptr;
}

} // namespace ilemu::bsd::sandbox
