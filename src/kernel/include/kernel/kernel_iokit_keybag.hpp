// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement virtual keybag user-client operations backed by device
// key state.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ilemu {

class AddressSpace64;
struct KernelSharedState;
struct ProcessContext;

namespace kernel_iokit::keybag {

    inline constexpr std::string_view aes_service_class { "IOAESAccelerator" };
    inline constexpr std::string_view service_class { "AppleKeyStore" };
    inline constexpr std::string_view user_client_class { "AppleKeyStoreUserClient" };
    inline constexpr std::uint32_t arm64_connection_type = 0U;
    inline constexpr std::uint32_t init_user_client_selector = 0U;
    inline constexpr std::uint32_t get_device_lock_state_selector = 17U;
    inline constexpr std::uint32_t copy_keybag_uuid_selector = 23U;
    inline constexpr std::string_view effaceable_storage_service_class {
        "AppleEffaceableStorage"
    };

    struct MethodResult {
        std::uint32_t return_code { };
        std::vector<std::uint64_t> scalar_output;
        std::vector<std::byte> inband_output;
    };

    [[nodiscard]] bool matches_service(std::span<const std::byte> matching);

    [[nodiscard]] bool matches_effaceable_storage_service(
        std::span<const std::byte> matching);

    // The caller holds KernelSharedState::mach_mutex.
    [[nodiscard]] std::uint32_t ensure_service_locked(
        KernelSharedState& state, std::uint32_t parent_object);

    [[nodiscard]] std::uint32_t ensure_aes_service_locked(
        KernelSharedState& state, std::uint32_t parent_object);
    [[nodiscard]] bool can_use_backup_key_locked(
        const KernelSharedState& state, std::uint32_t pid);
    [[nodiscard]] MethodResult dispatch_arm64_aes_method_locked(
        AddressSpace64& memory, const KernelSharedState& state, std::uint32_t pid,
        std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input, std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

    [[nodiscard]] std::uint32_t ensure_effaceable_storage_service_locked(
        KernelSharedState& state, std::uint32_t parent_object);

    [[nodiscard]] std::optional<MethodResult>
    dispatch_device_state_method_locked(const KernelSharedState& state,
        std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

    [[nodiscard]] std::optional<MethodResult> dispatch_connect_method_locked(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection_object, std::uint32_t selector,
        std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

    [[nodiscard]] std::optional<MethodResult> dispatch_connect_method(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection_object, std::uint32_t selector,
        std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

    [[nodiscard]] std::optional<MethodResult>
    dispatch_effaceable_storage_connect_method(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection_object, std::uint32_t selector,
        std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

} // namespace kernel_iokit::keybag
} // namespace ilemu
