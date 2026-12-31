// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/darwin_version.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>

namespace ilemu {

class AddressSpace64;
struct GuestVerifiedCodeFile;

class Arm64SharedRegion {
public:
    explicit Arm64SharedRegion(AddressSpace64& memory, DarwinVersion version = {});
    void reset();
    void inherit_from(const Arm64SharedRegion& parent);
    [[nodiscard]] int check(std::uint64_t destination) const;
    [[nodiscard]] std::optional<std::uint32_t> mapped_slide() const;
    [[nodiscard]] int map(const std::filesystem::path& file, std::uint32_t count,
        std::uint64_t records, std::uint32_t slide, std::uint64_t slide_info,
        std::uint64_t slide_size, int source_descriptor = -1,
        std::shared_ptr<const GuestVerifiedCodeFile> verified = { });

private:
    AddressSpace64& memory_;
    const std::uint64_t region_end_;
    mutable std::mutex mutex_;
    std::uint64_t start_ { };
    std::uint32_t slide_ { };
};

} // namespace ilemu
