// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstdint>
#include <memory>

namespace ilemu {
class AddressSpace;
class FilePageTransform;
class SharedRegionSlideV1;

struct SharedRegionSlideV1Result {
    std::shared_ptr<const SharedRegionSlideV1> recipe;
    std::uint32_t error;
    std::uint32_t covered_bytes { };

    [[nodiscard]] std::shared_ptr<const FilePageTransform> transform() const;

    // Only a pristine immutable file prefix is eligible for lazy faults.
    // Rebase all other marked pages before exposing them to the guest.
    [[nodiscard]] std::uint32_t install(AddressSpace& memory,
        std::uint32_t preferred_address, std::uint32_t address_slide,
        std::uint32_t immutable_file_bytes) const;
};

[[nodiscard]] SharedRegionSlideV1Result prepare_shared_region_slide_v1(
    const AddressSpace& memory, std::uint32_t mapping_size,
    std::uint64_t file_offset, std::uint32_t slide,
    std::uint32_t slide_info_address, std::uint32_t slide_info_size);
} // namespace ilemu
