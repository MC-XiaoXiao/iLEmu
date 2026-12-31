// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement the guest sandbox compatibility query boundary.

#include "sandbox.hpp"

#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace ilemu::bsd::sandbox {
namespace {

    constexpr std::uint32_t initialize_compiled_profile = 0U;
    constexpr std::uint32_t initialize_named_profile = 1U;
    constexpr std::uint32_t submit_policy_update = 15U;
    constexpr std::uint32_t path_filter = 1U;
    constexpr std::size_t request_word_count = 6U;
    constexpr std::size_t maximum_operation_size = 256U;
    constexpr std::size_t maximum_path_size = 4096U;
    constexpr std::size_t maximum_policy_update_size = 1U << 20U;

    // Legacy 32-bit declarations live above. Native ARM64 installs a
    // signed firmware profile only after all execution scopes can check it.
    constexpr std::uint32_t required_enforcement =
        static_cast<std::uint32_t>(Enforcement::Vfs) |
        static_cast<std::uint32_t>(Enforcement::Network) |
        static_cast<std::uint32_t>(Enforcement::MachAndIpc) |
        static_cast<std::uint32_t>(Enforcement::Iokit) |
        static_cast<std::uint32_t>(Enforcement::Process) |
        static_cast<std::uint32_t>(Enforcement::System) |
        static_cast<std::uint32_t>(Enforcement::VerifiedExecution);

    std::uint64_t read_slot(std::span<const std::byte> bytes, std::size_t index)
    {
        constexpr std::size_t width = sizeof(std::uint64_t);
        std::uint64_t value = 0;
        for (std::size_t byte = 0; byte < width; ++byte) {
            value |= std::to_integer<std::uint64_t>(bytes[index * width + byte])
                << (byte * 8U);
        }
        return value;
    }

    bool code_identity(const KernelSharedState::ProcessRecord& process,
        std::string_view expected)
    {
        constexpr std::uint32_t code_signing_valid = 1U;
        return (process.code_signing_flags & code_signing_valid) != 0U &&
            process.code_signing_identity == expected;
    }

} // namespace

bool is_preferences_manager_locked(const KernelSharedState& state, std::uint32_t pid)
{
    const auto manager = state.processes.find(pid);
    return manager != state.processes.end() && !manager->second.exited &&
        manager->second.effective_uid == 0 &&
        code_identity(manager->second, "com.apple.cfprefsd");
}

CallResult dispatch(AddressSpace& memory, DarwinVersion version,
    std::uint32_t operation, std::uint32_t argument, bool lane)
{
    const auto policy_update = operation == submit_policy_update;
    if (operation != check_operation && operation != initialize_named_profile &&
        operation != initialize_compiled_profile && !policy_update)
        return CallResult::Unsupported;
    if (policy_update && (version < DarwinGeneration::Ios6))
        return CallResult::Unsupported;
    const auto slot_size = (version >= DarwinGeneration::Ios6) ? 8U : 4U;
    const auto slot_count = operation == initialize_named_profile ? 1U
        : operation == initialize_compiled_profile ? 2U
        : policy_update ? 3U : request_word_count;
    const auto request_size = static_cast<std::uint32_t>(slot_count) * slot_size;
    if (argument == 0U ||
        argument >
            std::numeric_limits<std::uint32_t>::max() -
                (request_size - 1U)) {
        return CallResult::BadAddress;
    }

    if (lane && (!memory.private_anonymous_range(argument, request_size) ||
            !memory.accessible(argument, request_size, MemoryPermission::Read)))
        return CallResult::BadAddress;
    const auto read_string = [&](std::uint32_t address, std::size_t limit) {
        return lane ? memory.read_resident_c_string(address, limit) : memory.read_c_string(address, limit);
    };
    std::array<std::uint64_t, request_word_count> request { };
    for (std::size_t index = 0; index < slot_count; ++index) {
        const auto address = argument + static_cast<std::uint32_t>(index) * slot_size;
        const std::optional<std::uint64_t> value = slot_size == 8U
            ? memory.read64(address)
            : std::optional<std::uint64_t> { memory.read32(address) };
        if (!value)
            return CallResult::BadAddress;
        request[index] = *value;
    }

    if (operation == initialize_compiled_profile) {
        // The compiled declaration carries a profile pointer and byte length
        // in ABI-sized slots. Validate the complete guest buffer without
        // allocating a host copy or installing a host policy. Like named
        // initialization below, this belongs to the existing non-enforcing
        // compatibility provider; it is not a compiled-policy interpreter.
        const auto profile_address = request[0];
        const auto profile_size = request[1];
        if (profile_size == 0U)
            return CallResult::InvalidArgument;
        if (profile_address == 0U || profile_address > UINT32_MAX ||
            profile_size > UINT32_MAX ||
            profile_size > (std::uint64_t { 1 } << 32U) - profile_address ||
            !memory.accessible(static_cast<std::uint32_t>(profile_address),
                static_cast<std::size_t>(profile_size), MemoryPermission::Read))
            return CallResult::BadAddress;
        return CallResult::Success;
    }

    if (operation == initialize_named_profile) {
        if (request[0] == 0U || request[0] > UINT32_MAX)
            return CallResult::BadAddress;
        const auto name = read_string(
            static_cast<std::uint32_t>(request[0]), maximum_path_size);
        if (!name)
            return CallResult::BadAddress;
        if (name->empty())
            return CallResult::InvalidArgument;
        // Named-profile initialization uses the same non-enforcing guest
        // provider as checks below. No host sandbox policy is installed.
        return CallResult::Success;
    }

    if (operation == submit_policy_update) {
        const auto payload_address = request[0];
        const auto payload_size = request[1];
        // The last slot packs the identifier pointer in its low word and the
        // target user's ID in its high word.
        const auto identifier_address =
            static_cast<std::uint32_t>(request[2] & UINT32_MAX);
        if (payload_size == 0U || payload_size > maximum_policy_update_size)
            return CallResult::InvalidArgument;
        if (payload_address == 0U || payload_address > UINT32_MAX ||
            payload_size > (std::uint64_t { 1 } << 32U) - payload_address ||
            !memory.accessible(static_cast<std::uint32_t>(payload_address),
                static_cast<std::size_t>(payload_size), MemoryPermission::Read) ||
            identifier_address == 0U)
            return CallResult::BadAddress;
        const auto identifier = read_string(
            identifier_address, maximum_path_size);
        if (!identifier)
            return CallResult::BadAddress;
        // The native serialized request is valid. This provider does not
        // install or enforce a host Sandbox policy.
        return identifier->empty() ? CallResult::InvalidArgument
                                   : CallResult::Success;
    }

    if (request[0] == 0U || request[0] > UINT32_MAX ||
        request[2] == 0U || request[2] > UINT32_MAX ||
        (request[3] == path_filter && request[4] > UINT32_MAX))
        return CallResult::BadAddress;
    const auto decision_address = static_cast<std::uint32_t>(request[0]);
    const auto operation_name_address = static_cast<std::uint32_t>(request[2]);
    const auto filter_kind = request[3];
    const auto filter_address = static_cast<std::uint32_t>(request[4]);
    if (!read_string(operation_name_address, maximum_operation_size))
        return CallResult::BadAddress;
    if (filter_kind == path_filter &&
        !read_string(filter_address, maximum_path_size)) {
        return CallResult::BadAddress;
    }

    // The compatibility kernel does not install or enforce a Sandbox MAC
    // policy. A check therefore has no policy denial to report. Returning
    // ENOSYS here makes libsandbox treat that absence as a denied operation.
    constexpr std::array<std::uint32_t, 2> allowed { 0U, 0U };
    if (lane && (!memory.private_anonymous_range(decision_address, sizeof(allowed)) ||
            !memory.accessible(decision_address, sizeof(allowed), MemoryPermission::Write) ||
            memory.has_executable_pages(decision_address, sizeof(allowed))))
        return CallResult::BadAddress;
    if (!memory.copy_in(decision_address, std::as_bytes(std::span { allowed })))
        return CallResult::BadAddress;
    return CallResult::Success;
}

std::shared_ptr<const SeatbeltProfile> active_profile(
    KernelSharedState& state, std::uint32_t subject)
{
    const std::lock_guard lock { state.mach_mutex };
    const auto found = state.processes.find(subject);
    return found == state.processes.end() ? nullptr : found->second.seatbelt_profile;
}

std::uint32_t evaluate(const std::shared_ptr<const SeatbeltProfile>& profile,
    const Request& request)
{
    return !profile || profile->decide(request) == Decision::Allow
        ? 0U : darwin::error::operation_not_permitted;
}

std::uint32_t enforce_locked(const KernelSharedState& state, std::uint32_t subject,
    const Request& request)
{
    const auto found = state.processes.find(subject);
    if (found == state.processes.end() || found->second.exited)
        return darwin::error::no_such_process;
    return evaluate(found->second.seatbelt_profile, request);
}

std::uint32_t enforce(KernelSharedState& state, std::uint32_t subject,
    const Request& request)
{
    const std::lock_guard lock { state.mach_mutex };
    return enforce_locked(state, subject, request);
}

void configure_arm64_enforcement_locked(KernelSharedState& state)
{
    if (state.darwin_version >= DarwinGeneration::Ios7)
        state.seatbelt_enforcement = required_enforcement;
}

// Darwin 15 can carry the built-in policies exclusively in the kernel.
// Only a missing directory entry selects the rootfs-only provider. Never
// downgrade a present (even dangling), unreadable or untrusted carrier.
bool use_compatibility_provider(DarwinVersion version, const std::filesystem::path& rootfs)
{
    if (version < DarwinGeneration::Ios9 || rootfs.empty())
        return false;
    const auto path = RootfsPathResolver { rootfs }.resolve("/usr/libexec/sandboxd", "/", false);
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    return status.type() == std::filesystem::file_type::not_found &&
        error == std::errc::no_such_file_or_directory;
}

namespace {
std::uint32_t accept_compatibility_profile(KernelSharedState& state, std::uint32_t caller)
{
    const std::lock_guard lock { state.mach_mutex };
    const auto subject = state.processes.find(caller);
    if (subject == state.processes.end() || subject->second.exited)
        return darwin::error::no_such_process;
    // Like dispatch(), validate declarations without installing a label.
    return subject->second.seatbelt_profile ? darwin::error::operation_not_permitted : 0U;
}

std::uint32_t validate_parameters(AddressSpace64& memory, std::uint64_t address)
{
    namespace error = darwin::error;
    // A NULL key terminates the array of alternating key/value pointers.
    constexpr std::size_t maximum_pairs = 256;
    for (std::size_t i = 0; i <= 2 * maximum_pairs; ++i) {
        const auto item = memory.read64(address);
        if (!item)
            return error::bad_address;
        if (!*item)
            return i % 2 == 0 ? 0U : error::invalid_argument;
        const auto text = memory.read_c_string(*item, maximum_path_size);
        if (!text || address > UINT64_MAX - sizeof(*item))
            return error::bad_address;
        if (i % 2 == 0 && text->empty())
            return error::invalid_argument;
        address += sizeof(*item);
    }
    return error::invalid_argument;
}

std::uint32_t install_firmware_profile(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t caller, const std::filesystem::path& rootfs,
    const FirmwareProfileIdentity& identity, std::string_view* installed_name,
    std::span<const std::byte> declaration = {})
{
    namespace error = darwin::error;
    std::uint32_t generation;
    try {
        std::optional<PlatformTrustCache> trust;
        {
            const std::lock_guard lock { state.mach_mutex };
            const auto found = state.processes.find(caller);
            if (found == state.processes.end() || found->second.exited)
                return error::no_such_process;
            if ((state.seatbelt_enforcement & required_enforcement) !=
                    required_enforcement ||
                state.darwin_version < DarwinGeneration::Ios7 ||
                !state.platform_trust_cache)
                return error::no_syscall;
            if (found->second.seatbelt_profile ||
                !code_identity(found->second, identity.signing_identifier))
                return error::operation_not_permitted;
            generation = found->second.audit_identity_version;
            trust = state.platform_trust_cache;
        }
        auto profile = load_firmware_profile(
            rootfs, *trust, identity.name, state.darwin_version, declaration);
        if (!profile)
            return error::invalid_argument;
        const auto execution = profile->decide({ .operation = "load-unsigned-code" });
        if (execution == Decision::Unavailable)
            return error::not_supported;
        const std::lock_guard lock { state.mach_mutex };
        const auto found = state.processes.find(caller);
        if (found == state.processes.end() || found->second.exited ||
            found->second.audit_identity_version != generation)
            return error::no_such_process;
        if (found->second.seatbelt_profile ||
            (state.seatbelt_enforcement & required_enforcement) != required_enforcement)
            return error::operation_not_permitted;
        if (execution == Decision::Deny)
            memory.require_verified_execution(true);
        found->second.seatbelt_profile = std::move(profile);
        if (installed_name)
            *installed_name = identity.name;
        return 0;
    } catch (const std::bad_alloc&) {
        return error::no_memory;
    } catch (const std::exception&) {
        return error::invalid_argument;
    }
}
} // namespace

std::uint32_t install_compiled_arm64(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t caller, std::uint64_t argument, const std::filesystem::path& rootfs)
{
    namespace error = darwin::error;
    std::array<std::byte, 2 * sizeof(std::uint64_t)> raw;
    if (!argument || !memory.copy_out(argument, raw))
        return error::bad_address;
    // The original service supplies its own compiled policy. Accept only a
    // declaration identical to the supported profile in the trusted firmware.
    const auto size = read_slot(raw, 1);
    if (use_compatibility_provider(state.darwin_version, rootfs)) {
        const auto address = read_slot(raw, 0);
        if (!size)
            return error::invalid_argument;
        if (!address || size > UINT64_MAX - address ||
            !memory.accessible(address, size, MemoryPermission::Read))
            return error::bad_address;
        return accept_compatibility_profile(state, caller);
    }
    const bool embedded = state.darwin_version >= DarwinGeneration::Ios8;
    if (!size || size > 64 * 1024 || (!embedded && size != ios7_daemon_profile_size))
        return error::no_syscall;
    try {
        std::vector<std::byte> declaration(size);
        if (!read_slot(raw, 0) || !memory.copy_out(read_slot(raw, 0), declaration))
            return error::bad_address;
        if (embedded) {
            constexpr FirmwareProfileIdentity daemon { "com.apple.sandboxd", "com.apple.sandboxd" };
            return install_firmware_profile(
                memory, state, caller, rootfs, daemon, nullptr, declaration);
        }
        const auto* identity = ios7_compiled_profile(declaration);
        return identity ? install_firmware_profile(memory, state, caller, rootfs, *identity, nullptr)
                        : error::no_syscall;
    } catch (const std::bad_alloc&) {
        return error::no_memory;
    } catch (const std::exception&) {
        return error::invalid_argument;
    }
}

std::uint32_t install_named_arm64(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t caller, std::uint64_t argument, const std::filesystem::path& rootfs,
    std::string_view* installed_name)
{
    namespace error = darwin::error;
    constexpr std::size_t name_limit = 1024;
    std::array<std::byte, 3 * sizeof(std::uint64_t)> raw;
    if (argument == 0 || !memory.copy_out(argument, raw))
        return error::bad_address;
    const auto name_address = read_slot(raw, 0);
    if (!name_address)
        return error::bad_address;
    const auto name = memory.read_c_string(name_address, name_limit);
    if (!name)
        return error::bad_address;
    if (name->empty() || read_slot(raw, 2) != 0)
        return error::invalid_argument;
    const auto parameters = read_slot(raw, 1);
    if (use_compatibility_provider(state.darwin_version, rootfs)) {
        if (parameters) {
            if (const auto status = validate_parameters(memory, parameters))
                return status;
        }
        if (installed_name)
            *installed_name = {};
        return accept_compatibility_profile(state, caller);
    }
    if (parameters)
        return error::invalid_argument;
    const auto* identity = named_profile_identity(*name);
    if (!identity)
        return error::no_syscall;

    return install_firmware_profile(memory, state, caller, rootfs, *identity, installed_name);
}

std::uint32_t container_path_arm64(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t caller, std::uint64_t argument)
{
    namespace error = darwin::error;
    const std::lock_guard lock { state.mach_mutex };
    if (state.darwin_version < DarwinGeneration::Ios7)
        return error::no_syscall;

    // sandbox_container_path_for_pid supplies the PID, output address and
    // capacity as three LP64 slots. The user wrapper resolves PID 0 to self.
    std::array<std::byte, 3 * sizeof(std::uint64_t)> raw;
    if (argument == 0 || !memory.copy_out(argument, raw))
        return error::bad_address;
    const auto pid = read_slot(raw, 0);
    if (pid > std::numeric_limits<std::int32_t>::max())
        return error::no_such_process;

    const auto target = state.processes.find(static_cast<std::uint32_t>(pid));
    const auto source = state.processes.find(caller);
    if ((pid != 0 && (target == state.processes.end() || target->second.exited)) ||
        source == state.processes.end() || source->second.exited)
        return error::no_such_process;
    // A direct syscall for PID 0 targets Darwin's kernel process, whose
    // credential has effective UID 0 and carries no container.
    const auto target_uid = pid == 0 ? 0U : target->second.effective_uid;
    if (source->second.effective_uid != 0 &&
        source->second.effective_uid != target_uid)
        return error::operation_not_permitted;

    // Darwin obtains this path from the target's credential label. The
    // supported stock profiles carry no active container parameter. An
    // installd signing-ID entry alone never supplies this process property.
    return error::not_supported;
}

std::uint32_t check_arm64(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t caller, std::uint64_t argument,
    std::span<const AuditToken> authenticated_senders,
    const FilePathQuery& check_file_path, const std::filesystem::path& rootfs)
{
    namespace error = darwin::error;
    constexpr std::size_t darwin_path_max = 1024;
    constexpr std::uint64_t global_name_filter = 6;
    constexpr std::uint64_t local_name_filter = 7;
    constexpr std::uint64_t preference_domain_filter = 0x1c;
    constexpr std::uint64_t information_type_filter = 0x22;
    constexpr std::uint64_t by_pid_version = 1ULL << 30U;
    constexpr std::uint64_t by_unique_id = 1ULL << 31U;
    constexpr auto identity_mask = by_pid_version | by_unique_id;
    // The guest submits a verdict pointer, PID, operation, filter,
    // filter argument and flags in six 64-bit slots.
    std::array<std::byte, request_word_count * sizeof(std::uint64_t)> raw;
    if (argument == 0 || !memory.copy_out(argument, raw))
        return error::bad_address;
    const auto verdict_address = read_slot(raw, 0);
    const auto raw_pid = read_slot(raw, 1);
    const auto operation_address = read_slot(raw, 2);
    const auto filter = read_slot(raw, 3);
    const auto filter_argument_address = read_slot(raw, 4);
    const auto flags = read_slot(raw, 5);
    const auto identity_kind = flags & identity_mask;
    if (raw_pid == 0 || raw_pid > std::numeric_limits<std::int32_t>::max() ||
        (flags & ~(identity_mask | 3U)) != 0 || identity_kind == identity_mask ||
        (identity_kind && state.darwin_version < DarwinGeneration::Ios9))
        return error::invalid_argument;
    // sandbox_check_by_audit_token and sandbox_check_by_uniqueid append a
    // seventh slot. It constrains the subject, never authenticates the sender.
    std::uint64_t identity_value = 0;
    if (identity_kind) {
        if (argument > UINT64_MAX - raw.size())
            return error::bad_address;
        const auto value = memory.read64(argument + raw.size());
        if (!value)
            return error::bad_address;
        identity_value = *value;
    }
    const auto matches_identity = [&](const KernelSharedState::ProcessRecord& subject) {
        if (identity_kind == by_pid_version)
            return subject.audit_identity_version == identity_value;
        return identity_kind != by_unique_id || subject.incarnation == identity_value;
    };
    const auto pid = static_cast<std::uint32_t>(raw_pid);
    // A null operation asks whether the subject has a sandbox label.
    if (!filter && !operation_address && use_compatibility_provider(state.darwin_version, rootfs)) {
        const std::lock_guard lock { state.mach_mutex };
        const auto subject = state.processes.find(pid);
        if (subject == state.processes.end() || subject->second.exited ||
            !matches_identity(subject->second))
            return error::no_such_process;
        return memory.write64(verdict_address, subject->second.seatbelt_profile ? 1 : 0)
            ? 0U : error::bad_address;
    }
    const auto operation =
        memory.read_c_string(operation_address, maximum_operation_size);
    if (!operation)
        return memory.accessible(operation_address, maximum_operation_size,
                   MemoryPermission::Read)
                   ? error::name_too_long : error::bad_address;
    if (operation->empty())
        return error::invalid_argument;

    if (filter == path_filter && *operation == "file-write-data") {
        if (pid != caller)
            return error::operation_not_permitted;
        std::shared_ptr<const SeatbeltProfile> profile;
        bool verified_subject = false;
        {
            const std::lock_guard lock { state.mach_mutex };
            const auto subject = state.processes.find(pid);
            if (subject == state.processes.end() || subject->second.exited ||
                !matches_identity(subject->second))
                return error::no_such_process;
            profile = subject->second.seatbelt_profile;
            if (profile) {
                const auto identity = profile->firmware_signing_identifier();
                verified_subject = !identity.empty() && code_identity(subject->second, identity);
            }
        }
        std::uint32_t verdict = 0;
        if (profile) {
            verdict = error::operation_not_permitted;
            if (verified_subject && check_file_path) {
                const auto path = memory.read_c_string(filter_argument_address, darwin_path_max);
                if (!path)
                    return memory.accessible(filter_argument_address, darwin_path_max,
                               MemoryPermission::Read)
                               ? error::name_too_long : error::bad_address;
                verdict = check_file_path(profile, *operation, *path);
            }
        }
        // Darwin copies out zero for a credential without a label before
        // looking up the path. This verdict does not authorize VFS writes.
        return memory.write64(verdict_address, verdict) ? 0U : error::bad_address;
    }

    const bool named_operation = *operation == "mach-lookup" ||
                                 *operation == "mach-register";
    // launchd checks the requesting credential before enumerating jobs
    // and processing application jobs. These checks have no filter argument.
    const bool launchd_operation = named_operation || *operation == "job-creation" ||
        (filter == 0 && (*operation == "forbidden-launchd-control" ||
                         *operation == "process-info-pidinfo"));
    const bool file_query = filter == path_filter && *operation == "file-read-data";
    const bool preference_query = filter == preference_domain_filter &&
        (*operation == "user-preference-read" || *operation == "user-preference-write");
    const bool information_query = filter == information_type_filter &&
                                   *operation == "system-info" && pid == caller;
    // distnoted queries the sender without a filter. Like file-read-data,
    // an unlabelled subject has no denial in the rootfs-only provider.
    const bool notification_query = !filter && *operation == "distributed-notification-post";
    const bool compatibility_query = (notification_query || file_query) &&
        use_compatibility_provider(state.darwin_version, rootfs);
    if (!launchd_operation && !file_query && !information_query && !preference_query &&
        !compatibility_query)
        return error::not_supported;

    std::optional<std::string> argument_text;
    if (file_query || information_query || preference_query ||
        (named_operation &&
            (filter == global_name_filter || filter == local_name_filter))) {
        argument_text = memory.read_c_string(filter_argument_address, darwin_path_max);
        if (!argument_text)
            return memory.accessible(filter_argument_address, darwin_path_max,
                       MemoryPermission::Read)
                       ? error::name_too_long : error::bad_address;
        if (argument_text->empty())
            return error::invalid_argument;
    }

    std::shared_ptr<const SeatbeltProfile> profile;
    bool verified_file_subject = false;
    bool source_proved = pid == caller;
    {
        const std::lock_guard lock { state.mach_mutex };
        const auto subject = state.processes.find(pid);
        if (subject == state.processes.end() || subject->second.exited ||
            !matches_identity(subject->second))
            return error::no_such_process;
        profile = subject->second.seatbelt_profile;
        if (compatibility_query && !profile)
            return memory.write64(verdict_address, 0) ? 0U : error::bad_address;
        if (file_query && source_proved && profile) {
            const auto identity = profile->firmware_signing_identifier();
            verified_file_subject = !identity.empty() &&
                code_identity(subject->second, identity);
        }
        if (!source_proved) {
            const auto manager = state.processes.find(caller);
            if (preference_query) {
                if (!is_preferences_manager_locked(state, caller))
                    return error::operation_not_permitted;
            } else if (!launchd_operation || caller != 1U ||
                manager == state.processes.end() || manager->second.exited ||
                manager->second.effective_uid != 0 ||
                !(code_identity(manager->second, "com.apple.launchd") ||
                    (state.darwin_version >= DarwinGeneration::Ios8 &&
                        code_identity(manager->second, "com.apple.xpc.launchd"))))
                return file_query ? error::operation_not_permitted : error::not_supported;
            // The service extracts the PID from its Mach trailer before making
            // sandbox_check. Only the matching kernel-delivered generation
            // proves that this is the subject whose request it is servicing.
            source_proved = std::ranges::any_of(authenticated_senders,
                [&](const AuditToken& token) {
                    return token[5] == pid &&
                        token[7] == subject->second.audit_identity_version;
                });
        }
    }
    if (preference_query) {
        // cfprefsd requests the client's verdict for a preference domain.
        // A missing or stale audit token must never authorize a write.
        const auto verdict = source_proved
            ? evaluate(profile, { .operation = *operation, .preference_domain = *argument_text })
            : error::operation_not_permitted;
        return memory.write64(verdict_address, verdict) ? 0U : error::bad_address;
    }
    // MobileGestalt checks its own system-info policy before reading link
    // addresses. An unlabelled credential has no policy denial to report.
    if (information_query) {
        const auto verdict = evaluate(profile,
            { .operation = *operation, .information_type = *argument_text });
        return memory.write64(verdict_address, verdict) ? 0U
                                                        : error::bad_address;
    }
    // launchd checks the sender's credential before servicing a bootstrap
    // lookup. An authenticated subject without a sandbox label has no policy
    // denial. Returning ENOTSUP makes sandbox_check report an error, which
    // launchd treats as a denial even for the sender's own Mach services.
    if (launchd_operation && source_proved && !profile)
        return memory.write64(verdict_address, 0) ? 0U : error::bad_address;

    auto verdict = Decision::Deny;
    if (file_query) {
        if (verified_file_subject && check_file_path &&
            check_file_path(profile, *operation, *argument_text) == 0)
            verdict = Decision::Allow;
    } else if (profile && source_proved) {
        Request request { .operation = *operation };
        if (named_operation && filter == global_name_filter)
            request.global_name = *argument_text;
        else if (named_operation && filter == local_name_filter)
            request.local_name = *argument_text;
        verdict = profile->decide(request);
    }
    // launchd recognizes a positive denial verdict. An unevaluable active
    // policy must be represented as a denial rather than an errno fallback.
    return memory.write64(verdict_address, verdict == Decision::Allow ? 0U : 1U)
        ? 0U : error::bad_address;
}

} // namespace ilemu::bsd::sandbox
