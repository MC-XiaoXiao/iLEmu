/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace ilemu {
class FilePageCache;
class ImmutableFileView;
struct GuestPageBacking;

// An immutable loader recipe applied before a private file page becomes
// visible to Guest accesses or JIT tables. Return the source for an unchanged
// page, an immutable replacement, or null to fail the page fault.
class FilePageTransform {
public:
    virtual ~FilePageTransform() = default;
    // A read-only window of final bytes for this exact generation.
    // The pin owns both the mapping and its read-only descriptor.
    struct Window {
        std::shared_ptr<const std::byte> bytes;
        std::uint64_t offset = 0;
        std::uint32_t size = 0;
        int descriptor = -1;
    };
    virtual Window read_window(const ImmutableFileView&, std::uint64_t) const { return {}; }

    // Only exact loader metadata may seed a boot-wide shared region.
    virtual bool matches(std::span<const std::byte>) const { return false; }
    // Return only a fully materialized private page from this exact view
    // and recipe. A speculative lookup must not wait, read or transform.
    [[nodiscard]] virtual std::shared_ptr<GuestPageBacking> try_resident_page(
        const ImmutableFileView&, std::uint64_t) const { return {}; }

    [[nodiscard]] virtual std::shared_ptr<GuestPageBacking> apply(
        FilePageCache& cache, std::shared_ptr<GuestPageBacking> source,
        std::uint64_t file_offset) const = 0;
};
} // namespace ilemu
