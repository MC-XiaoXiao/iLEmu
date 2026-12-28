// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Expose the loaded executable's signing status and entitlements via csops(2).
// https://github.com/apple-oss-distributions/xnu/blob/xnu-3248.20.55/bsd/kern/kern_proc.c

#include "foundation/address_space64.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"

#include <array>
#include <limits>
#include <mutex>
#include <span>
#include <vector>

namespace ilemu {
namespace {
    constexpr std::uint32_t entitlements_blob = 7U;
    constexpr std::uint32_t identity_blob = 11U;
    constexpr std::uint32_t entitlement_magic = 0xfade7171U;
    constexpr std::size_t header_size = 8U;

    std::vector<std::byte> encode_code_signing_blob(
        std::span<const std::byte> payload, bool entitlements, bool short_buffer)
    {
        std::vector<std::byte> blob(header_size);
        const auto encode_word = [&blob](std::size_t offset, std::uint32_t value) {
            for (unsigned byte = 0; byte < 4U; ++byte)
                blob[offset + byte] =
                    static_cast<std::byte>(value >> ((3U - byte) * 8U));
        };
        // An absent entitlement blob and the short-buffer probe both use
        // zero magic. The probe still publishes the required size.
        if (!payload.empty()) {
            if (entitlements && !short_buffer)
                encode_word(0U, entitlement_magic);
            encode_word(
                4U, static_cast<std::uint32_t>(header_size + payload.size()));
        }
        if (!short_buffer)
            blob.insert(blob.end(), payload.begin(), payload.end());
        return blob;
    }
} // namespace

void CompatibilityKernel::dispatch_bsd_code_signing(
    Cpu& cpu, bool require_audit_token)
{
    const auto& registers = cpu.registers();
    const auto target_pid = registers[0] == 0U ? process_.pid : registers[0];
    const auto operation = registers[1];
    const auto address = registers[2];
    const auto capacity = registers[3];
    const auto audit_address = require_audit_token ? registers[4] : 0U;
    if (require_audit_token && audit_address == 0U) {
        bsd_error(cpu, darwin::error::invalid_argument);
        return;
    }
    std::vector<std::byte> payload;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(target_pid);
        if (target == shared_state_->processes.end() || target->second.exited) {
            bsd_error(cpu, darwin::error::no_such_process);
            return;
        }
        if (require_audit_token) {
            constexpr std::uint32_t audit_token_size =
                8U * sizeof(std::uint32_t);
            if (!memory_.accessible(
                    audit_address, audit_token_size, MemoryPermission::Read)) {
                bsd_error(cpu, darwin::error::bad_address);
                return;
            }
            const auto token_pid = memory_.read32(audit_address + 20U);
            const auto token_version = memory_.read32(audit_address + 28U);
            if (token_pid != target_pid ||
                token_version != target->second.audit_identity_version) {
                bsd_error(cpu, darwin::error::no_such_process);
                return;
            }
        }
        if (operation == 0U) { // CS_OPS_STATUS ignores usersize, as XNU does.
            if (address != 0U) {
                if (!memory_.accessible(address, sizeof(std::uint32_t),
                        MemoryPermission::Write)) {
                    bsd_error(cpu, darwin::error::bad_address);
                    return;
                }
                memory_.write32(address, target->second.code_signing_flags);
            }
            bsd_success(cpu, 0U);
            return;
        }
        if (operation == identity_blob) {
            if ((target->second.code_signing_flags & 0x10000001U) == 0U) {
                bsd_error(cpu, darwin::error::invalid_argument);
                return;
            }
            const auto& identity = target->second.code_signing_identity;
            if (identity.empty()) {
                bsd_error(cpu, darwin::error::no_entry);
                return;
            }
            const auto bytes =
                std::as_bytes(std::span { identity.c_str(), identity.size() + 1U });
            payload.assign(bytes.begin(), bytes.end());
        } else if (operation == entitlements_blob) {
            // Share the Mach-O payload already used by the AMFI user client.
            payload = target->second.code_signature_entitlements;
        } else {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
    }
    if (capacity < header_size) {
        bsd_error(cpu, darwin::error::result_too_large);
        return;
    }
    if (payload.size() >
        std::numeric_limits<std::uint32_t>::max() - header_size) {
        bsd_error(cpu, darwin::error::value_too_large);
        return;
    }
    const auto size = header_size + payload.size();
    const auto short_buffer = capacity < size;
    const auto blob = encode_code_signing_blob(
        payload, operation == entitlements_blob, short_buffer);
    if (!memory_.copy_in(address, blob)) {
        bsd_error(cpu, darwin::error::bad_address);
        return;
    }
    if (short_buffer) {
        bsd_error(cpu, darwin::error::result_too_large);
        return;
    }
    bsd_success(cpu, 0U);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::code_signing_operations(
    const Arguments& args, bool require_audit_token)
{
    namespace error = darwin::error;
    constexpr std::uint32_t status = 0U;
    constexpr std::uint32_t cdhash = 5U;
    constexpr std::uint32_t image_offset = 6U;
    constexpr std::uint32_t signature_blob = 10U;
    constexpr std::uint32_t cs_valid = 1U;
    const auto requested_pid = static_cast<std::uint32_t>(args[0]);
    const auto pid = requested_pid == 0U ? process_->pid : requested_pid;
    const auto operation = static_cast<std::uint32_t>(args[1]);
    const auto address = args[2];
    const auto capacity = args[3];
    const auto audit_address = args[4];

    if (require_audit_token && audit_address == 0U)
        return ReturnValue::failure(error::invalid_argument);
    const auto unrestricted = operation == status || operation == cdhash ||
                              operation == image_offset ||
                              operation == entitlements_blob ||
                              operation == signature_blob;
    if (!unrestricted && pid != process_->pid && process_->effective_uid != 0U)
        return ReturnValue::failure(error::operation_not_permitted);

    std::vector<std::byte> payload;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(pid);
        if (target == shared_state_->processes.end() || target->second.exited)
            return ReturnValue::failure(error::no_such_process);
        const auto& record = target->second;
        if (require_audit_token) {
            std::array<std::byte, 8U * sizeof(std::uint32_t)> token;
            if (!memory_.copy_out(audit_address, token))
                return ReturnValue::failure(error::bad_address);
            const auto word = [&](std::size_t index) {
                std::uint32_t value = 0;
                for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
                    value |= std::to_integer<std::uint32_t>(
                                 token[index * sizeof(value) + byte])
                             << (byte * 8U);
                }
                return value;
            };
            if (word(5U) != pid || word(7U) != record.audit_identity_version)
                return ReturnValue::failure(error::no_such_process);
        }

        if (operation == status) {
            if (address != 0 && !memory_.write32(address, record.code_signing_flags))
                return ReturnValue::failure(error::bad_address);
            return { };
        }
        if (operation != entitlements_blob && operation != identity_blob)
            return ReturnValue::failure(error::invalid_argument);
        if (operation == identity_blob && capacity < header_size)
            return ReturnValue::failure(error::result_too_large);
        if ((record.code_signing_flags & cs_valid) == 0U)
            return ReturnValue::failure(error::invalid_argument);
        if (operation == identity_blob) {
            const auto& identity = record.code_signing_identity;
            if (identity.empty())
                return ReturnValue::failure(error::no_entry);
            const auto bytes =
                std::as_bytes(std::span { identity.c_str(), identity.size() + 1U });
            payload.assign(bytes.begin(), bytes.end());
        } else {
            payload = record.code_signature_entitlements;
        }
    }

    if (capacity < header_size)
        return ReturnValue::failure(error::result_too_large);
    if (payload.size() > std::numeric_limits<std::uint32_t>::max() - header_size)
        return ReturnValue::failure(error::value_too_large);
    const auto short_buffer = capacity < payload.size() + header_size;
    const auto blob = encode_code_signing_blob(
        payload, operation == entitlements_blob, short_buffer);
    if (!memory_.copy_to_user(address, blob))
        return ReturnValue::failure(error::bad_address);
    return short_buffer ? ReturnValue::failure(error::result_too_large)
                        : ReturnValue { };
}

} // namespace ilemu
