/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sandbox.hpp"

#include "extensions.hpp"
#include "foundation/address_space64.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <array>
#include <exception>
#include <new>
#include <span>
#include <sys/stat.h>

namespace ilemu {
namespace {

bool signed_policy_issuer(const KernelSharedState& state,
    const KernelSharedState::ProcessRecord& process,
    const bsd::sandbox::SeatbeltProfile& profile)
{
    constexpr std::uint32_t code_signing_valid = 1U;
    return state.platform_trust_cache &&
        (process.code_signing_flags & code_signing_valid) != 0U &&
        !profile.firmware_signing_identifier().empty() &&
        process.code_signing_identity == profile.firmware_signing_identifier();
}

} // namespace

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sandbox_extension(
    std::uint32_t operation, std::uint64_t argument)
{
    namespace error = darwin::error;
    namespace sandbox = bsd::sandbox;

    SeatbeltLabel label;
    sandbox::AuditToken issuer;
    std::uint64_t incarnation;
    // The rootfs-only provider has no label to authenticate the issuer.
    // Keep the signed platform identity requirement for TCC file grants.
    const bool compatibility = operation == sandbox::issue_extension_operation &&
        sandbox::use_compatibility_provider(shared_state_->darwin_version, rootfs_);
    constexpr std::string_view tcc_identity = "com.apple.tccd";
    const auto authorized = [&](const KernelSharedState::ProcessRecord& process) {
        if (label)
            return signed_policy_issuer(*shared_state_, process, *label);
        constexpr std::uint32_t cs_valid = 1U;
        return compatibility && shared_state_->platform_trust_cache &&
            (process.code_signing_flags & cs_valid) && process.code_signing_identity == tcc_identity;
    };
    bool signed_issuer;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (shared_state_->darwin_version < DarwinGeneration::Ios7)
            return ReturnValue::failure(error::no_syscall);
        const auto process = shared_state_->processes.find(pid());
        if (process == shared_state_->processes.end() || process->second.exited)
            return ReturnValue::failure(error::no_such_process);
        label = process->second.seatbelt_profile;
        issuer = process->second.audit_token(pid());
        incarnation = process->second.incarnation;
        signed_issuer = operation == sandbox::issue_extension_operation &&
            authorized(process->second);
    }

    // Darwin 13 release does no work for a credential without a sandbox label.
    if (operation == sandbox::release_extension_operation)
        return ReturnValue::failure(label ? error::no_syscall : 0U);

    if (operation == sandbox::consume_extension_operation) {
        std::array<std::uint64_t, 3> request;
        if (argument == 0 || !memory_.copy_out(argument,
                std::as_writable_bytes(std::span { request })))
            return ReturnValue::failure(error::bad_address);
        if (label)
            return ReturnValue::failure(error::no_syscall);
        // Darwin copies out zero before examining the caller's string.
        return ReturnValue::failure(memory_.write64(request[2], 0)
            ? 0U : error::bad_address);
    }

    std::array<std::uint64_t, 5> request;
    if (argument == 0 || !memory_.copy_out(argument,
            std::as_writable_bytes(std::span { request })))
        return ReturnValue::failure(error::bad_address);
    // Recognize the file resource ABI used by the stock issuer.
    if (request[1] != 0 || request[3] != 0)
        return ReturnValue::failure(error::no_syscall);
    if (!signed_issuer)
        return ReturnValue::failure(error::operation_not_permitted);

    try {
        const auto extension_class = memory_.read_c_string(request[0], 256);
        const auto requested_path = memory_.read_c_string(request[2], 1024);
        if (!extension_class || !requested_path || request[4] == 0)
            return ReturnValue::failure(error::bad_address);
        if (!requested_path->starts_with('/'))
            return ReturnValue::failure(error::invalid_argument);
        // The stock TCC daemon requests file extensions for these
        // services. Its loaded profile still decides each class and vnode.
        if (*extension_class != "com.apple.tcc.kTCCServiceAddressBook" &&
            *extension_class != "com.apple.tcc.kTCCServiceMediaLibrary" &&
            *extension_class != "com.apple.tcc.kTCCServicePhotos")
            return ReturnValue::failure(error::no_syscall);

        sandbox::FileExtensionIssue claims;
        std::string canonical;
        std::filesystem::path host;
        {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            if (const auto denied = check_assumed_guest_search_locked(*requested_path))
                return ReturnValue::failure(denied);
            host = resolve_guest_path(*requested_path);
            if (host.empty())
                return ReturnValue::failure(error::permission_denied);
            if (const auto denied = check_guest_search_locked(host))
                return ReturnValue::failure(denied);
            const auto metadata = guest_vnode_metadata_locked(host, true);
            if (!metadata)
                return ReturnValue::failure(error::no_entry);
            if (!S_ISREG(metadata->mode) && !S_ISDIR(metadata->mode))
                return ReturnValue::failure(error::no_syscall);
            const auto relative = host.lexically_relative(rootfs_);
            if (relative.empty() || *relative.begin() == "..")
                return ReturnValue::failure(error::permission_denied);
            canonical = ("/" / relative).lexically_normal().generic_string();
            if (label && label->decide({ .operation = "file-issue-extension",
                    .guest_path = canonical,
                    .file_mode = static_cast<std::uint16_t>(metadata->mode),
                    .extension_class = *extension_class }) != sandbox::Decision::Allow)
                return ReturnValue::failure(error::operation_not_permitted);
            claims = {
                .issuer = issuer,
                .issuer_incarnation = incarnation,
                .issuer_signing_identifier = label ? label->firmware_signing_identifier() : tcc_identity,
                .extension_class = *extension_class,
                .guest_path = canonical,
                .mount_device = 0,
                .catalog_id = metadata->catalog_id,
                .permanent_id = metadata->permanent_id,
                .vnode_type = metadata->object_type,
                .host_vnode_identity = metadata->host_identity,
                .host_change_seconds =
                    static_cast<std::uint32_t>(metadata->host_change_time.seconds),
                .host_change_nanoseconds =
                    static_cast<std::uint32_t>(metadata->host_change_time.nanoseconds),
            };
        }
        claims.mount_device = mounted_device_for_path(host);

        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto process = shared_state_->processes.find(pid());
        if (process == shared_state_->processes.end() || process->second.exited ||
            process->second.incarnation != incarnation ||
            process->second.audit_token(pid()) != issuer)
            return ReturnValue::failure(error::no_such_process);
        if (process->second.seatbelt_profile != label ||
            !authorized(process->second))
            return ReturnValue::failure(error::operation_not_permitted);
        auto& extensions = shared_state_->sandbox_extensions;
        if (!extensions)
            extensions = std::make_shared<sandbox::Extensions>();
        auto& file_issuer = extensions->arm64_file_issuer;
        if (!file_issuer)
            file_issuer = sandbox::Arm64FileExtensionIssuer::create();
        const auto record = file_issuer ? file_issuer->issue(claims) : std::nullopt;
        if (!record)
            return ReturnValue::failure(error::io);
        // Check the entire output mapping before publishing any record bytes.
        if (!memory_.write(request[4], std::as_bytes(
                std::span { record->c_str(), record->size() + 1U })))
            return ReturnValue::failure(error::bad_address);
        return { };
    } catch (const std::bad_alloc&) {
        return ReturnValue::failure(error::no_memory);
    } catch (const std::exception&) {
        return ReturnValue::failure(error::io);
    }
}

} // namespace ilemu
