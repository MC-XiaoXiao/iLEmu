// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "foundation/process_image_request.hpp"
#include "kernel/process_execution_policy.hpp"

namespace ilemu {

class AddressSpace64;

enum class Arm64ProcessOperation { Exec, Spawn };

struct Arm64SpawnFileAction {
    enum class Kind : std::uint32_t { Open, Close, Duplicate, Inherit };
    Kind kind { };
    std::int32_t descriptor { };
    // The wire format reuses the open flags field for the dup2 destination.
    std::uint32_t open_flags_or_destination { };
    std::uint16_t mode { };
    std::string path;
};

struct Arm64SpawnPortAction {
    enum class Kind : std::uint32_t { Special, Exception, AuditSession, Watch };
    Kind kind { };
    std::uint32_t exception_mask { };
    std::uint32_t port_name { };
    std::int32_t behavior { };
    std::int32_t flavor { };
    std::int32_t which { };
};

struct Arm64SpawnPolicyExtension {
    std::string name;
    std::vector<std::byte> data;
};

struct Arm64SpawnAttributes {
    static constexpr std::uint16_t reset_ids = 0x0001U;
    static constexpr std::uint16_t close_on_exec_default = 0x4000U;
    std::uint16_t flags { };
    std::uint32_t signal_defaults { };
    std::optional<std::uint32_t> signal_mask;
    std::optional<std::int32_t> process_group;
    DarwinProcessType process_type { };
    XnuQosTier qos_clamp { XnuQosTier::Unspecified };
    std::uint64_t resource_coalition {};
    std::array<std::uint32_t, 4> binary_preferences { };
    std::vector<Arm64SpawnFileAction> file_actions;
    std::vector<Arm64SpawnPortAction> port_actions;
    std::vector<Arm64SpawnPolicyExtension> mac_extensions;
};

struct Arm64ProcessRequest {
    ProcessImageRequest image;
    bool replace { };
    bool start_suspended { };
    std::uint64_t pid_address { };
    Arm64SpawnAttributes attributes;
};

struct Arm64ProcessRequestResult {
    std::optional<Arm64ProcessRequest> request;
    std::uint32_t error { };
};

[[nodiscard]] Arm64ProcessRequestResult decode_arm64_process_request(
    const AddressSpace64& memory, Arm64ProcessOperation operation,
    std::span<const std::uint64_t, 8> arguments,
    const std::filesystem::path& working_directory, DarwinVersion version);

} // namespace ilemu
