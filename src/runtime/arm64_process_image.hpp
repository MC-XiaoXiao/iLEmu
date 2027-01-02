// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>

#include "foundation/code_signature.hpp"
#include "foundation/process_image_request.hpp"

namespace ilemu {

class AddressSpace64;
struct BootOptions;

struct Arm64ProcessStart {
    std::uint64_t pc { };
    std::uint64_t sp { };
    std::uint64_t main_header { };
    std::array<std::byte, 16> executable_uuid { };
    std::optional<CodeSignature> trusted_signature;
    std::uint64_t dyld_image_info { };
};

[[nodiscard]] Arm64ProcessStart load_arm64_process(
    AddressSpace64& memory, const BootOptions& options,
    const PlatformTrustCache* trust = nullptr);
[[nodiscard]] Arm64ProcessStart load_arm64_process(AddressSpace64& memory,
    const std::filesystem::path& rootfs, const ProcessImageRequest& request,
    const PlatformTrustCache* trust = nullptr);

} // namespace ilemu
