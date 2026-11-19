// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ilemu {

class ImmutableFileView;

using CodeDirectoryHash = std::array<std::byte, 20>;

struct CodeSignature {
    CodeDirectoryHash hash;
    std::uint32_t flags;
    std::string identifier;
    std::vector<std::byte> entitlements;
    // Exact file bytes whose page hashes were verified by inspect().
    std::uint64_t covered_bytes { };
    // Validates the embedded directory and its executable page hashes.
    // Trust is determined separately by the firmware's trust cache.
    [[nodiscard]] static std::optional<CodeSignature> inspect(
        std::span<const std::byte> image, std::span<const std::byte> signature,
        bool allow_contiguous_scatter = false);
    // Return the page-rounded extent covered by a structurally valid embedded
    // CodeDirectory, relative to the start of its image.
    [[nodiscard]] static std::optional<std::uint64_t> covered_end_offset(
        std::span<const std::byte> signature);
    [[nodiscard]] static bool has_boolean_entitlement(
        std::span<const std::byte> entitlements, const char* name);
};

struct GuestVerifiedCodeFile {
    std::shared_ptr<const ImmutableFileView> view;
    std::uint64_t start { };
    std::uint64_t end { };

    [[nodiscard]] bool contains(std::uint64_t offset, std::uint64_t size) const
    {
        return view && offset >= start && offset < end && size <= end - offset;
    }
};

class PlatformTrustCache {
public:
    // Legacy AMFI embeds 256 count/index buckets followed by sorted 19-byte
    // SHA1 suffixes. The leading byte is implicit in the bucket number.
    [[nodiscard]] static PlatformTrustCache from_kernel(
        std::span<const std::byte> kernel);
    [[nodiscard]] static PlatformTrustCache from_kernel_file(
        const std::filesystem::path& path);
    [[nodiscard]] bool contains(const CodeDirectoryHash& hash) const;
    [[nodiscard]] std::size_t size() const { return hashes_.size(); }

private:
    std::vector<CodeDirectoryHash> hashes_;
};

} // namespace ilemu
