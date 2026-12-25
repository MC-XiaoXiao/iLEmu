// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Map guest dyld shared regions and apply firmware-provided
// relocation metadata.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/vm/vm_unix.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/vm/vm_shared_memory_server.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/bsd/vm/vm_unix.c

#include "foundation/file_page_transform.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"
#include "shared_region_slide_v2.hpp"

#include "../support.hpp"

#include <unistd.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace ilemu {

struct LegacySharedRegionPlan {
    struct Mapping {
        std::uint32_t address { };
        std::uint32_t size { };
        std::uint64_t file_offset { };
        std::uint32_t maximum_protection { };
        std::uint32_t initial_protection { };
    };

    std::shared_ptr<const DyldSharedCache> generation;
    std::vector<Mapping> mappings;
    std::uint32_t data_address { };
    std::shared_ptr<const FilePageTransform> transform;
};

namespace {

    // Legacy ARM calls use natural_t fields, independently of the desktop
    // XNU mach_vm_* declarations. The ARM kernel copies 20 bytes per mapping,
    // 8 per private range, and 4 for the slide result. Map-and-slide uses the
    // later 32-byte mach_vm mapping contract.
    constexpr std::uint32_t arm_mapping_size = 5U * sizeof(std::uint32_t);
    constexpr std::uint32_t mach_vm_mapping_size =
        (3U * sizeof(std::uint64_t)) + (2U * sizeof(std::uint32_t));
    constexpr std::uint32_t arm_shared_half_size = 0x0800'0000U;
    constexpr std::uint32_t vm_protection_copy_on_write = 0x08U;
    constexpr std::uint32_t vm_protection_zero_fill = 0x10U;
    constexpr std::uint32_t vm_protection_slide = 0x20U;
    constexpr std::uint32_t shared_region_range_size =
        2U * sizeof(std::uint32_t);
    constexpr std::uint32_t map_and_slide_maximum_mapping_count = 8U;
    // V1 bitmaps can exceed 1 MiB (the armv7s 13A344 cache uses 1040 KiB).
    // Bound the copy as for V2, then validate the table and every bitmap index.
    constexpr std::uint32_t maximum_slide_info_size = 2560U * 1024U;
    constexpr std::uint32_t slide_info_header_size =
        5U * sizeof(std::uint32_t);
    constexpr std::uint32_t slide_bitmap_size =
        AddressSpace::page_size / sizeof(std::uint32_t) / 8U;
    constexpr std::uint32_t maximum_mapping_count =
        (2U * arm_shared_half_size) / AddressSpace::page_size;

    using Mapping = LegacySharedRegionPlan::Mapping;

    struct AppliedMapping {
        std::uint32_t address { };
        std::uint32_t size { };
    };

    struct SharedRegionRange {
        std::uint32_t address { };
        std::uint32_t end { };
    };

    struct SharedRegionRangeRead {
        std::vector<SharedRegionRange> ranges;
        std::uint32_t error { };
    };

    struct MappingSource {
        std::filesystem::path path;
        std::uint64_t file_offset { };
        std::uintmax_t file_size { };
        std::optional<GuestFileGeneration> expected_generation;
        std::optional<ContentIdentity> expected_content_identity;
        std::shared_ptr<const ImmutableFileView> immutable_file_view;
    };

    struct SlideInfoHeaderV1 {
        std::uint32_t version { };
        std::uint32_t table_offset { };
        std::uint32_t table_count { };
        std::uint32_t entries_offset { };
        std::uint32_t entries_count { };
    };

    enum class MappingLayout {
        Arm32Words,
        MachVm64,
    };

    enum class SharedRegionDiagnosticPhase : std::uint32_t {
        Preflight = 1,
        CacheProbe,
        CacheParse,
        ReadMappings,
        ChooseSlide,
        ResolveSource,
        Map,
        InstallImage,
        ApplySlide,
    };

    class SharedRegionDiagnostics {
    public:
        explicit SharedRegionDiagnostics(std::uint32_t process_id)
            : enabled_ {
                performance_counters().cpu_source_diagnostics_enabled()
            }
            , process_id_ { process_id }
        {
            if (enabled_)
                phase_started_ = std::chrono::steady_clock::now();
        }

        void checkpoint(SharedRegionDiagnosticPhase phase)
        {
            if (!enabled_)
                return;
            const auto now = std::chrono::steady_clock::now();
            record(phase, now - phase_started_);
            phase_started_ = now;
        }

        template <typename Duration>
        void record(SharedRegionDiagnosticPhase phase, Duration elapsed)
        {
            if (!enabled_)
                return;
            const auto nanoseconds =
                std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
            performance_counters().record_diagnostic_svc_dispatch(
                PerfDiagnosticSourceKind::SharedRegionPhase, process_id_,
                static_cast<std::uint32_t>(phase),
                static_cast<std::uint64_t>(nanoseconds.count()));
        }

        [[nodiscard]] bool enabled() const { return enabled_; }

    private:
        bool enabled_ { };
        std::uint32_t process_id_ { };
        std::chrono::steady_clock::time_point phase_started_;
    };

    [[nodiscard]] bool add_overflows(std::uint32_t left, std::uint32_t right)
    {
        return right > std::numeric_limits<std::uint32_t>::max() - left;
    }

    [[nodiscard]] bool readable_user_array(const AddressSpace& memory,
        std::uint32_t address, std::uint32_t count, std::uint32_t entry_size)
    {
        const auto size = static_cast<std::uint64_t>(count) * entry_size;
        return size <= (1ULL << 32U) - address &&
               memory.accessible(address, static_cast<std::size_t>(size),
                   MemoryPermission::Read);
    }

    [[nodiscard]] bool page_aligned(std::uint64_t value)
    {
        return value % AddressSpace::page_size == 0;
    }

    [[nodiscard]] bool in_arm_shared_region(
        std::uint32_t address, std::uint32_t size, DarwinAddressBounds bounds)
    {
        if (size == 0 || add_overflows(address, size))
            return false;
        const auto end = address + size;
        // XNU validates these mappings against the complete ARM shared-region
        // VM map.  The pmap nesting boundary is an implementation detail, not
        // a forbidden gap: newer unslid caches legitimately have a mapping
        // that crosses the older 0x38000000 nesting boundary.
        return address >= bounds.shared_region_base &&
               end <= bounds.shared_region_end;
    }

    [[nodiscard]] SharedRegionRangeRead read_shared_region_ranges(
        const AddressSpace& memory, std::uint32_t range_count,
        std::uint32_t ranges_address, DarwinAddressBounds bounds)
    {
        const auto maximum_range_count =
            (bounds.shared_region_end - bounds.shared_region_base) /
            AddressSpace::page_size;
        if (range_count > maximum_range_count) {
            return { { }, bsd_support::invalid_argument };
        }
        if (range_count != 0 && !readable_user_array(memory, ranges_address,
                                    range_count, shared_region_range_size)) {
            return { { }, bsd_support::bad_address };
        }

        std::vector<SharedRegionRange> ranges;
        ranges.reserve(range_count);
        for (std::uint32_t index = 0; index < range_count; ++index) {
            const auto offset =
                static_cast<std::uint64_t>(index) * shared_region_range_size;
            const auto address =
                ranges_address + static_cast<std::uint32_t>(offset);
            const auto range_address = memory.read32(address);
            const auto range_size =
                memory.read32(address + sizeof(std::uint32_t));
            if (!range_address || !range_size) {
                return { { }, bsd_support::bad_address };
            }
            // shared_region_cleanup rounds and clips the supplied intervals;
            // empty or out-of-region intervals are not argument errors. Keep
            // the ARM kernel's natural-width arithmetic before clipping.
            constexpr auto page_mask = AddressSpace::page_size - 1U;
            const auto start = std::clamp(*range_address & ~page_mask,
                bounds.shared_region_base, bounds.shared_region_end);
            const std::uint32_t rounded_end =
                (*range_address + *range_size + page_mask) & ~page_mask;
            const auto end = std::clamp(rounded_end,
                bounds.shared_region_base, bounds.shared_region_end);
            if (start < end)
                ranges.push_back({ start, end });
        }

        std::sort(ranges.begin(), ranges.end(),
            [](const SharedRegionRange& left, const SharedRegionRange& right) {
                return left.address < right.address;
            });
        std::vector<SharedRegionRange> merged;
        merged.reserve(ranges.size());
        for (const auto& range : ranges) {
            if (!merged.empty() && range.address <= merged.back().end) {
                merged.back().end = std::max(merged.back().end, range.end);
            } else {
                merged.push_back(range);
            }
        }
        return { std::move(merged), 0 };
    }

    [[nodiscard]] std::vector<SharedRegionRange> ranges_to_release(
        const AddressSpace& memory, const std::vector<SharedRegionRange>& keep,
        DarwinAddressBounds bounds)
    {
        std::vector<SharedRegionRange> release;
        std::size_t keep_index = 0;
        for (std::uint64_t cursor = bounds.shared_region_base;
            cursor < bounds.shared_region_end;) {
            const auto region = memory.mapping_region_at_or_after(
                static_cast<std::uint32_t>(cursor));
            if (!region)
                break;
            const auto mapped_start = std::max<std::uint64_t>(
                cursor, std::max<std::uint64_t>(
                            region->address, bounds.shared_region_base));
            if (mapped_start >= bounds.shared_region_end)
                break;
            const auto mapped_end =
                std::min<std::uint64_t>(region->end, bounds.shared_region_end);
            if (mapped_end <= mapped_start) {
                cursor = std::max<std::uint64_t>(
                    cursor + AddressSpace::page_size, region->end);
                continue;
            }

            while (keep_index < keep.size() &&
                   keep[keep_index].end <= mapped_start)
                ++keep_index;
            auto position = mapped_start;
            for (std::size_t index = keep_index;
                index < keep.size() && keep[index].address < mapped_end;
                ++index) {
                if (keep[index].address > position) {
                    release.push_back({ static_cast<std::uint32_t>(position),
                        static_cast<std::uint32_t>(std::min<std::uint64_t>(
                            keep[index].address, mapped_end)) });
                }
                position = std::max<std::uint64_t>(position, keep[index].end);
                if (position >= mapped_end)
                    break;
            }
            if (position < mapped_end) {
                release.push_back({ static_cast<std::uint32_t>(position),
                    static_cast<std::uint32_t>(mapped_end) });
            }
            cursor = mapped_end;
        }
        return release;
    }

    [[nodiscard]] MemoryPermission permissions(std::uint32_t protection)
    {
        MemoryPermission result = MemoryPermission::None;
        if ((protection & 1U) != 0)
            result |= MemoryPermission::Read;
        if ((protection & 2U) != 0)
            result |= MemoryPermission::Write;
        if ((protection & 4U) != 0)
            result |= MemoryPermission::Execute;
        return result;
    }

    [[nodiscard]] std::optional<Mapping> read_mapping(
        const AddressSpace& memory, std::uint32_t base, std::uint32_t index,
        MappingLayout layout)
    {
        const auto entry_size = layout == MappingLayout::Arm32Words
                                    ? arm_mapping_size
                                    : mach_vm_mapping_size;
        const auto offset = static_cast<std::uint64_t>(index) * entry_size;
        if (offset > std::numeric_limits<std::uint32_t>::max() - base) {
            return std::nullopt;
        }
        const auto address = base + static_cast<std::uint32_t>(offset);
        if (layout == MappingLayout::Arm32Words) {
            const auto mapping_address = memory.read32(address);
            const auto size = memory.read32(address + 4U);
            const auto file_offset = memory.read32(address + 8U);
            const auto maximum_protection = memory.read32(address + 12U);
            const auto initial_protection = memory.read32(address + 16U);
            if (!mapping_address || !size || !file_offset ||
                !maximum_protection || !initial_protection) {
                return std::nullopt;
            }
            return Mapping { *mapping_address, *size, *file_offset,
                *maximum_protection, *initial_protection };
        }

        const auto mapping_address = memory.read64(address);
        const auto size = memory.read64(address + 8U);
        const auto file_offset = memory.read64(address + 16U);
        const auto maximum_protection = memory.read32(address + 24U);
        const auto initial_protection = memory.read32(address + 28U);
        if (!mapping_address || !size || !file_offset || !maximum_protection ||
            !initial_protection ||
            *mapping_address > std::numeric_limits<std::uint32_t>::max() ||
            *size > std::numeric_limits<std::uint32_t>::max()) {
            return std::nullopt;
        }
        return Mapping { static_cast<std::uint32_t>(*mapping_address),
            static_cast<std::uint32_t>(*size), *file_offset,
            *maximum_protection, *initial_protection };
    }

    [[nodiscard]] bool fits_page_rounded_file_range(std::uint64_t file_offset,
        std::uint32_t size, std::uintmax_t file_size)
    {
        if (file_offset > file_size)
            return false;
        const auto available = file_size - file_offset;
        if (size <= available)
            return true;
        const auto remainder = available % AddressSpace::page_size;
        const auto padding = remainder == 0U
                                 ? 0U
                                 : AddressSpace::page_size - remainder;
        return available <=
                   std::numeric_limits<std::uintmax_t>::max() - padding &&
               size <= available + padding;
    }

    [[nodiscard]] std::uint32_t cache_mapping_alignment(
        const Mapping& mapping, std::uint32_t slide)
    {
        // ARM dyld rounds the signature to the cache's alignment before
        // adding a possibly smaller, page-granular ASLR slide.
        const auto address = mapping.address >= slide && page_aligned(slide)
            ? mapping.address - slide : mapping.address;
        constexpr auto maximum_alignment = 16U * 1024U;
        auto alignment = AddressSpace::page_size;
        while (alignment < maximum_alignment) {
            const auto next_alignment = alignment * 2U;
            if (address % next_alignment != 0U ||
                mapping.size % next_alignment != 0U ||
                mapping.file_offset % next_alignment != 0U) {
                break;
            }
            alignment = next_alignment;
        }
        return alignment;
    }

    [[nodiscard]] bool fits_cache_mapping_file_range(const Mapping& mapping,
        std::uintmax_t file_size, std::uint32_t slide)
    {
        if (mapping.file_offset > file_size)
            return false;
        const auto available = file_size - mapping.file_offset;
        if (mapping.size <= available)
            return true;
        const auto alignment = cache_mapping_alignment(mapping, slide);
        const auto remainder = available % alignment;
        const auto padding = remainder == 0U ? 0U : alignment - remainder;
        return available <=
                   std::numeric_limits<std::uintmax_t>::max() - padding &&
               mapping.size <= available + padding;
    }

    [[nodiscard]] std::uint32_t file_backed_mapping_size(
        const Mapping& mapping, std::uintmax_t file_size)
    {
        if (mapping.file_offset >= file_size)
            return 0;
        const auto available = file_size - mapping.file_offset;
        const auto remainder = available % AddressSpace::page_size;
        const auto padding =
            remainder == 0U ? 0U : AddressSpace::page_size - remainder;
        const auto page_rounded_available =
            available <= std::numeric_limits<std::uintmax_t>::max() - padding
                ? available + padding
                : available;
        return static_cast<std::uint32_t>(
            std::min<std::uintmax_t>(mapping.size, page_rounded_available));
    }

    [[nodiscard]] bool valid_mapping(
        const Mapping& mapping, std::uintmax_t file_size, DarwinAddressBounds bounds)
    {
        return in_arm_shared_region(mapping.address, mapping.size, bounds) &&
               page_aligned(mapping.address) &&
               page_aligned(mapping.file_offset) &&
               (mapping.initial_protection &
                   ~(1U | 2U | 4U | vm_protection_copy_on_write |
                       vm_protection_zero_fill | vm_protection_slide)) == 0 &&
               (mapping.initial_protection & ~mapping.maximum_protection &
                   (1U | 2U | 4U)) == 0 &&
               ((mapping.initial_protection & vm_protection_zero_fill) != 0 ||
                   fits_page_rounded_file_range(mapping.file_offset,
                       mapping.size, file_size));
    }

    [[nodiscard]] bool looks_like_dyld_shared_cache(
        const std::filesystem::path& path)
    {
        std::ifstream input { path, std::ios::binary };
        if (!input)
            return false;
        std::array<char, 7> magic { };
        input.read(magic.data(), static_cast<std::streamsize>(magic.size()));
        return input.gcount() == static_cast<std::streamsize>(magic.size()) &&
               std::string_view { magic.data(), magic.size() } == "dyld_v1";
    }

    [[nodiscard]] std::optional<std::vector<Mapping>> read_mappings(
        const AddressSpace& memory, std::uint32_t address, std::uint32_t count,
        std::uintmax_t file_size, MappingLayout layout, DarwinAddressBounds bounds)
    {
        std::vector<Mapping> mappings;
        mappings.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto mapping = read_mapping(memory, address, index, layout);
            if (!mapping || !valid_mapping(*mapping, file_size, bounds)) {
                return std::nullopt;
            }
            mappings.push_back(*mapping);
        }
        return mappings;
    }

    [[nodiscard]] const char* layout_name(MappingLayout layout)
    {
        switch (layout) {
        case MappingLayout::Arm32Words:
            return "arm32";
        case MappingLayout::MachVm64:
            return "mach-vm64";
        }
        return "unknown";
    }

    [[nodiscard]] std::optional<std::uint32_t> first_mapped_shared_region_page(
        const AddressSpace& memory, DarwinAddressBounds bounds)
    {
        const auto region = memory.mapping_region_at_or_after(bounds.shared_region_base);
        if (!region || region->address >= bounds.shared_region_end)
            return std::nullopt;
        return std::max(bounds.shared_region_base, region->address);
    }

    [[nodiscard]] std::optional<std::uint32_t> choose_slide(
        const AddressSpace& memory, const std::vector<Mapping>& mappings,
        bool may_slide, DarwinAddressBounds bounds)
    {
        // All segments move by one common slide. Every smaller step up to the
        // end of a colliding VM interval would still overlap that interval.
        std::uint64_t slide = 0;
        while (slide < arm_shared_half_size) {
            auto next_slide = slide;
            for (const auto& mapping : mappings) {
                const auto address = mapping.address + slide;
                const auto end = address + mapping.size;
                if (end > bounds.shared_region_end)
                    return std::nullopt;
                const auto region = memory.mapping_region_at_or_after(
                    static_cast<std::uint32_t>(address));
                if (region && region->address < end) {
                    if (!may_slide)
                        return std::nullopt;
                    next_slide = std::max(next_slide, region->end - mapping.address);
                }
            }
            if (next_slide == slide)
                return static_cast<std::uint32_t>(slide);
            slide = next_slide;
        }
        return std::nullopt;
    }

    void rollback(
        AddressSpace& memory, const std::vector<AppliedMapping>& mappings)
    {
        for (auto iterator = mappings.rbegin(); iterator != mappings.rend();
            ++iterator) {
            static_cast<void>(memory.unmap(iterator->address, iterator->size));
        }
    }

    // A cache-aligned signature may extend past the last file-backed
    // page. Both initial mapping and reuse must install the same zero tail.
    [[nodiscard]] bool map_file_range(AddressSpace& memory, std::uint32_t address,
        const Mapping& mapping, const MappingSource& source,
        std::vector<AppliedMapping>& applied, FileMappingBatchContext* batch = nullptr)
    {
        const auto protection = permissions(mapping.initial_protection);
        const auto backed = file_backed_mapping_size(mapping, source.file_size);
        if (backed) {
            if (!memory.map_file(address, backed, protection, source.path,
                    source.file_offset, source.expected_generation,
                    source.expected_content_identity, { }, source.immutable_file_view, batch))
                return false;
            applied.push_back({ address, backed });
        }
        if (backed < mapping.size) {
            const auto tail = address + backed;
            if (!memory.map_anonymous(tail, mapping.size - backed, protection,
                    AddressSpace::AnonymousMappingMode::Exclusive))
                return false;
            applied.push_back({ tail, mapping.size - backed });
        }
        return true;
    }

    [[nodiscard]] bool slide_info_range_valid(std::uint32_t offset,
        std::uint64_t byte_count, std::uint32_t slide_info_size)
    {
        return offset <= slide_info_size &&
               byte_count <= slide_info_size - offset;
    }

    template <typename T>
    [[nodiscard]] T little_endian_field(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        T value;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        if constexpr (std::endian::native == std::endian::little)
            return value;
        else if constexpr (sizeof(T) == 4)
            return __builtin_bswap32(value);
        else
            return __builtin_bswap64(value);
    }

    [[nodiscard]] std::optional<SlideInfoHeaderV1> read_slide_info_header(
        std::span<const std::byte> metadata)
    {
        const auto size = static_cast<std::uint32_t>(metadata.size());
        if (size < slide_info_header_size)
            return std::nullopt;
        const SlideInfoHeaderV1 header {
            little_endian_field<std::uint32_t>(metadata, 0U),
            little_endian_field<std::uint32_t>(metadata, 4U),
            little_endian_field<std::uint32_t>(metadata, 8U),
            little_endian_field<std::uint32_t>(metadata, 12U),
            little_endian_field<std::uint32_t>(metadata, 16U)
        };
        if (header.version != 1U ||
            !slide_info_range_valid(header.table_offset,
                static_cast<std::uint64_t>(header.table_count) *
                    sizeof(std::uint16_t), size) ||
            !slide_info_range_valid(header.entries_offset,
                static_cast<std::uint64_t>(header.entries_count) *
                    slide_bitmap_size, size))
            return std::nullopt;
        return header;
    }

    class SharedRegionSlideV1 final : public FilePageTransform {
    public:
        SharedRegionSlideV1(std::vector<std::byte> metadata,
            SlideInfoHeaderV1 header, std::uint64_t file_offset,
            std::uint32_t slide, std::shared_ptr<const ImmutableFileView> view)
            : metadata_ { std::move(metadata) }
            , header_ { header }
            , file_offset_ { file_offset }
            , slide_ { slide }
            , view_ { std::move(view) }
            , relocated_(view_ ? header.table_count : 0)
        {
        }

        [[nodiscard]] bool matches(std::span<const std::byte> metadata) const
        {
            return std::ranges::equal(metadata_, metadata);
        }

        [[nodiscard]] std::uint32_t bitmap_index(std::uint32_t page) const
        {
            const auto offset = header_.table_offset + page * 2U;
            return std::to_integer<std::uint32_t>(metadata_[offset]) |
                   (std::to_integer<std::uint32_t>(metadata_[offset + 1U]) << 8U);
        }

        [[nodiscard]] bool has_pointers_past(
            std::uint32_t entry, std::uint32_t byte_count) const
        {
            const auto start = header_.entries_offset + entry * slide_bitmap_size;
            for (auto word = byte_count / sizeof(std::uint32_t);
                word < slide_bitmap_size * 8U; ++word) {
                if (std::to_integer<unsigned>(metadata_[start + word / 8U]) &
                    (1U << (word % 8U)))
                    return true;
            }
            return false;
        }

        std::shared_ptr<GuestPageBacking> try_resident_page(
            const ImmutableFileView& view, std::uint64_t offset) const override
        {
            if (&view != view_.get() || offset < file_offset_ || !page_aligned(offset))
                return {};
            const auto page = (offset - file_offset_) / AddressSpace::page_size;
            if (page >= relocated_.size())
                return {};
            std::unique_lock lock { mutex_, std::try_to_lock };
            return lock ? relocated_[page].lock() : nullptr;
        }

        std::shared_ptr<GuestPageBacking> apply(FilePageCache& cache,
            std::shared_ptr<GuestPageBacking> source,
            std::uint64_t file_offset) const override
        {
            const auto page =
                (file_offset - file_offset_) / AddressSpace::page_size;
            if (page >= header_.table_count)
                return source;
            const auto entry = bitmap_index(static_cast<std::uint32_t>(page));
            const auto start = header_.entries_offset + entry * slide_bitmap_size;
            const auto bitmap =
                std::span { metadata_ }.subspan(start, slide_bitmap_size);
            if (std::all_of(bitmap.begin(), bitmap.end(),
                    [](std::byte byte) { return byte == std::byte { }; }))
                return source;

            // Each set bit marks a little-endian ARM pointer. Keep the
            // original file cache immutable across processes and slides.
            auto bytes = source->copy_bytes();
            for (std::size_t index = 0; index < bitmap.size(); ++index) {
                auto bits = std::to_integer<unsigned>(bitmap[index]);
                for (; bits; bits &= bits - 1U) {
                    const auto word = index * 8U +
                        static_cast<unsigned>(std::countr_zero(bits));
                    auto* pointer = bytes.data() + word * sizeof(std::uint32_t);
                    std::uint32_t value;
                    std::memcpy(&value, pointer, sizeof(value));
                    if constexpr (std::endian::native != std::endian::little)
                        value = __builtin_bswap32(value);
                    value += slide_;
                    if constexpr (std::endian::native != std::endian::little)
                        value = __builtin_bswap32(value);
                    std::memcpy(pointer, &value, sizeof(value));
                }
            }
            auto result = cache.intern_immutable_page(bytes);
            // Only remember full pages borrowed from the pinned cache. A
            // mutable descriptor or a zero-padded tail must fault normally.
            if (view_ && page_aligned(file_offset) &&
                source->bytes().data() == view_->range(file_offset, bytes.size()).data()) {
                const std::lock_guard lock { mutex_ };
                relocated_[page] = result;
            }
            return result;
        }

    private:
        std::vector<std::byte> metadata_;
        SlideInfoHeaderV1 header_;
        std::uint64_t file_offset_;
        std::uint32_t slide_;
        // The plan fixes both the slide and its validated bitmap. Preserve
        // the existing page cache budget by retaining no strong page owners.
        std::shared_ptr<const ImmutableFileView> view_;
        mutable std::mutex mutex_;
        mutable std::vector<std::weak_ptr<GuestPageBacking>> relocated_;
    };

    [[nodiscard]] std::uint32_t apply_slide_info_v1(AddressSpace& memory,
        const Mapping& mapping, std::uint32_t slide,
        std::uint32_t slide_info_address, std::uint32_t slide_info_size,
        std::shared_ptr<const SharedRegionSlideV1>* installed,
        const DyldSharedCache* cache)
    {
        if (slide_info_address == 0U || slide_info_size < slide_info_header_size ||
            slide_info_size > maximum_slide_info_size ||
            add_overflows(slide_info_address, slide_info_size))
            return bsd_support::invalid_argument;
        // Validate exactly the bytes retained by the lazy transform, even
        // if another thread changes the guest buffer during this syscall.
        auto metadata = memory.read_bytes(slide_info_address, slide_info_size);
        if (!metadata)
            return bsd_support::invalid_argument;
        const auto header = read_slide_info_header(*metadata);
        const auto page_count = (std::uint64_t { mapping.size } +
            AddressSpace::page_size - 1U) / AddressSpace::page_size;
        if (!header || header->table_count > page_count)
            return bsd_support::invalid_argument;
        auto transform = std::make_shared<SharedRegionSlideV1>(
            std::move(*metadata), *header, mapping.file_offset, slide,
            cache && cache->files().size() == 1 ? cache->immutable_file_view_at(0) : nullptr);
        // Validate every index at syscall time, before publishing any page.
        for (std::uint32_t page = 0; page < header->table_count; ++page) {
            if (transform->bitmap_index(page) >= header->entries_count)
                return bsd_support::bad_address;
        }
        const auto tail = mapping.size % AddressSpace::page_size;
        if (tail && header->table_count == page_count) {
            const auto last = transform->bitmap_index(header->table_count - 1U);
            if (transform->has_pointers_past(last, tail))
                return bsd_support::invalid_argument;
        }
        if (!memory.transform_file_mapping(mapping.address, transform))
            return bsd_support::invalid_argument;
        if (installed)
            *installed = std::move(transform);
        return 0U;
    }

    // Rebuild the legacy ARM layout from the pinned cache, never from a
    // task's private pages or its mapping array. dyld maps the code signature
    // immediately after the last segment, outside the cache mapping table.
    [[nodiscard]] std::shared_ptr<LegacySharedRegionPlan>
    make_legacy_region_plan(std::shared_ptr<const DyldSharedCache> generation,
        std::uint32_t slide, std::uint32_t data_address,
        std::shared_ptr<const FilePageTransform> transform,
        DarwinAddressBounds bounds)
    {
        if (!transform || generation->files().size() != 1)
            return { };
        const auto file = generation->files()[0];
        const auto view = generation->immutable_file_view_at(0);
        if (!view || file.mappings.empty() || file.mappings.front().file_offset ||
            !(file.mappings.front().initial_protection & 4U))
            return { };

        const auto header = view->range(0, 72);
        if (header.empty())
            return { };
        const auto mapping_offset = little_endian_field<std::uint32_t>(header, 16);
        const auto signature_offset = little_endian_field<std::uint64_t>(header, 40);
        auto signature_size = little_endian_field<std::uint64_t>(header, 48);
        const auto info_offset = little_endian_field<std::uint64_t>(header, 56);
        const auto info_size = little_endian_field<std::uint64_t>(header, 64);
        const auto slide_metadata = view->range(info_offset, info_size);
        const auto* v1 = dynamic_cast<const SharedRegionSlideV1*>(transform.get());
        const bool metadata_matches = v1
            ? v1->matches(slide_metadata)
            : shared_region_slide_v2_matches(*transform, slide_metadata);
        if (mapping_offset < header.size() || !metadata_matches)
            return { };
        auto plan = std::make_shared<LegacySharedRegionPlan>();
        plan->generation = std::move(generation);
        plan->data_address = data_address;
        plan->transform = std::move(transform);
        bool found_data_mapping = false;
        for (const auto& range : file.mappings) {
            if (range.address > UINT32_MAX - slide || range.size > UINT32_MAX ||
                (range.initial_protection & ~7U) != 0 ||
                range.address < file.mappings.front().address)
                return { };
            Mapping mapping { static_cast<std::uint32_t>(range.address) + slide,
                static_cast<std::uint32_t>(range.size), range.file_offset,
                range.maximum_protection, range.initial_protection };
            if (!valid_mapping(mapping, file.file_size, bounds))
                return { };
            if (mapping.address == data_address &&
                (mapping.initial_protection & 2U) != 0U)
                found_data_mapping = true;
            plan->mappings.push_back(mapping);
        }
        if (!found_data_mapping)
            return { };
        if (signature_offset <= file.file_size) {
            if (!signature_size)
                signature_size = file.file_size - signature_offset;
            if (signature_size && signature_size <= UINT32_MAX) {
                const auto& last = plan->mappings.back();
                Mapping tail { last.address + last.size,
                    static_cast<std::uint32_t>(signature_size), signature_offset,
                    1U, 1U };
                if (valid_mapping(tail, file.file_size, bounds))
                    plan->mappings.push_back(tail);
            }
        }
        return plan;
    }

    // Only publish the layout independently reconstructed from the pinned
    // cache. A partial mapping, a second slide target or a zero-fill range
    // belongs to the calling task alone.
    [[nodiscard]] bool validate_fixed_region(LegacySharedRegionPlan& plan,
        std::span<const Mapping> requested, std::uint32_t slide)
    {
        const auto cache_mapping_count =
            plan.generation->files()[0].mappings.size();
        if (requested.size() == cache_mapping_count &&
            plan.mappings.size() == cache_mapping_count + 1U) {
            // Newer dyld releases (iOS 10+) map only the declared cache
            // segments without appending the code-signature tail.
            plan.mappings.pop_back();
        }
        if (requested.size() != plan.mappings.size())
            return false;
        for (std::size_t i = 0; i < requested.size(); ++i) {
            const auto& actual = requested[i];
            auto& expected = plan.mappings[i];
            const auto slide_flag = expected.address == plan.data_address ? vm_protection_slide : 0U;
            const auto actual_init = actual.initial_protection & ~vm_protection_copy_on_write;
            const auto actual_max = actual.maximum_protection & ~(slide_flag | vm_protection_copy_on_write);
            if (actual.address != expected.address ||
                actual.file_offset != expected.file_offset ||
                actual_init != (expected.initial_protection | slide_flag) ||
                actual_max != expected.maximum_protection)
                return false;
            if (actual.size == expected.size)
                continue;
            const auto alignment = cache_mapping_alignment(actual, slide);
            const auto rounded = (std::uint64_t { expected.size } + alignment - 1U) &
                                 ~std::uint64_t { alignment - 1U };
            if (i + 1 != requested.size() || actual.size != rounded ||
                i != cache_mapping_count)
                return false;
            // Preserve all pages of the validated signature, including
            // complete zero pages after the file-backed portion.
            expected.size = actual.size;
        }
        return true;
    }

    [[nodiscard]] bool map_legacy_region(AddressSpace& memory,
        const LegacySharedRegionPlan& plan, DarwinAddressBounds bounds,
        ArmArchitectureVersion architecture)
    {
        const auto file = plan.generation->files()[0];
        const auto view = plan.generation->immutable_file_view_at(0);
        DyldSharedCacheOptions options;
        options.architecture = architecture == ArmArchitectureVersion::Armv7
                                   ? "armv7" : "armv6k";
        // A retained immutable view may outlive its pathname. Revalidate the
        // generation before installing it into a newly exec'd address space.
        if (!view || DyldSharedCache::parse(file.path, options).shared() !=
                         plan.generation ||
            !choose_slide(memory, plan.mappings, false, bounds))
            return false;

        std::vector<AppliedMapping> applied;
        applied.reserve(plan.mappings.size() + 1U);
        for (const auto& mapping : plan.mappings) {
            const MappingSource source { file.path, mapping.file_offset, file.file_size,
                file.file_generation, file.content_identity, view };
            if (!map_file_range(memory, mapping.address, mapping, source, applied)) {
                rollback(memory, applied);
                return false;
            }
        }
        if (!memory.transform_file_mapping(plan.data_address, plan.transform)) {
            rollback(memory, applied);
            return false;
        }
        return true;
    }

} // namespace

const DyldSharedCache* CompatibilityKernel::dyld_shared_cache_for(
    const std::filesystem::path& path, int descriptor)
{
    // Only exclude the container format. Standalone image registration,
    // catalog notifications and ABI detection must still run, even for RO
    // data. Read offset zero on the pinned mapping on every call, so a
    // rewrite, nonzero segment offset or descriptor reuse cannot poison it.
    if (descriptor >= 0 && !dyld_shared_cache_attempted_) {
        std::array<char, 7> magic;
        if (::pread(descriptor, magic.data(), magic.size(), 0) == 7 &&
            std::string_view { magic.data(), magic.size() } != "dyld_v1")
            return nullptr;
    }

    if (dyld_shared_cache_attempted_ && dyld_shared_cache_path_ != path) {
        std::error_code equivalent_error;
        if (!std::filesystem::equivalent(
                dyld_shared_cache_path_, path, equivalent_error)) {
            return nullptr;
        }
    }

    if (!looks_like_dyld_shared_cache(path)) {
        dyld_shared_cache_.reset();
        return nullptr;
    }

    dyld_shared_cache_attempted_ = true;
    dyld_shared_cache_path_ = path;
    DyldSharedCacheOptions options;
    options.architecture =
        arm_architecture_for_model(device_model_.processor.model) ==
                ArmArchitectureVersion::Armv7
            ? "armv7"
            : "armv6k";
    if (const auto parsed = DyldSharedCache::parse(path, options)) {
        const auto previous_generation = dyld_shared_cache_;
        dyld_shared_cache_ = parsed.shared();
        if (previous_generation != parsed.shared()) {
            output_.write(
                "[shared-region] parsed dyld cache generation files=" +
                std::to_string(dyld_shared_cache_->files().size()) +
                " images=" +
                std::to_string(dyld_shared_cache_->images().size()) + "\n");
        }
        userland_hle_.prepare_shared_cache_plan(*dyld_shared_cache_,
            arm_architecture_for_model(device_model_.processor.model));
    } else {
        // Never publish a stale generation after a failed revalidation.
        dyld_shared_cache_.reset();
    }
    return dyld_shared_cache_.get();
}

bool CompatibilityKernel::dispatch_bsd_shared_region(
    Cpu& cpu, std::uint32_t number)
{
    auto& registers = cpu.registers();
    const auto bounds = darwin_address_bounds(shared_state_->darwin_version);
    if (number == 294) { // shared_region_check_np
        auto start_address = first_mapped_shared_region_page(memory_, bounds);
        if (!start_address &&
            !dyld_shared_cache_attempted_ &&
            memory_.accessible(registers[0], sizeof(std::uint64_t),
                MemoryPermission::Write)) {
            std::shared_ptr<const LegacySharedRegionPlan> plan;
            {
                std::lock_guard lock { shared_state_->mach_mutex };
                plan = shared_state_->legacy_shared_region;
            }
            const auto architecture =
                arm_architecture_for_model(device_model_.processor.model);
            if (plan && map_legacy_region(memory_, *plan, bounds, architecture)) {
                const auto path =
                    std::filesystem::path { plan->generation->files()[0].path };
                // map_legacy_region already validated the generation. Pin it
                // before the executable mapping installs the shared HLE plan.
                dyld_shared_cache_attempted_ = true;
                dyld_shared_cache_path_ = path;
                dyld_shared_cache_ = plan->generation;
                userland_hle_.prepare_shared_cache_plan(*dyld_shared_cache_, architecture);
                for (const auto& mapping : plan->mappings) {
                    if (mapping.initial_protection & 4U) {
                        memory_.mark_translation_profile_stable(
                            mapping.address, mapping.size);
                        static_cast<void>(install_mapped_user_image(cpu, path,
                            mapping.address, mapping.size, mapping.file_offset,
                            true));
                    } else {
                        static_cast<void>(
                            userland_hle_.resolve_mapped_shared_cache_data_symbols(
                                path, mapping.address, mapping.size,
                                mapping.file_offset));
                    }
                }
                start_address = plan->mappings.front().address;
                output_.write("[shared-region] reuse pid=" +
                              std::to_string(process_.pid) + " file=" +
                              path.string() + "\n");
            }
        }
        if (!start_address) {
            bsd_error(cpu, 12); // ENOMEM: shared region exists but is empty.
        } else if (!memory_.write64(registers[0], *start_address)) {
            bsd_error(cpu, bsd_support::bad_address);
        } else {
            bsd_success(cpu, 0);
        }
        return true;
    }
    const auto publish_region = [&](std::shared_ptr<const LegacySharedRegionPlan> plan) {
        std::lock_guard lock { shared_state_->mach_mutex };
        auto& published = shared_state_->legacy_shared_region;
        if (!published || published->generation != plan->generation)
            published.swap(plan);
    };
    if (number == 437) { // shared_region_slide_np
        // Legacy ARM dyld maps the cache at its chosen addresses with 295,
        // then passes (slide, data address, size, slide info, info size).
        // Recover the backing offset from the unslid cache mapping. The
        // bitmap describes pointer contents, not a second address slide.
        const auto slide = registers[0];
        const auto address = registers[1];
        const auto size = registers[2];
        if (dyld_shared_cache_ && page_aligned(slide) && page_aligned(address) &&
            page_aligned(size) && in_arm_shared_region(address, size, bounds)) {
            for (const auto file : dyld_shared_cache_->files()) {
                for (const auto& range : file.mappings) {
                    if (range.address + slide != address || range.size != size ||
                        !(range.initial_protection & 2U))
                        continue;
                    std::shared_ptr<const SharedRegionSlideV1> transform;
                    const auto error = apply_slide_info_v1(memory_,
                        Mapping { address, size, range.file_offset }, slide,
                        registers[3], registers[4], &transform,
                        dyld_shared_cache_.get());
                    if (error) {
                        bsd_error(cpu, error);
                        return true;
                    }
                    if (auto plan = make_legacy_region_plan(
                            dyld_shared_cache_, slide, address,
                            std::move(transform), bounds)) {
                        publish_region(std::move(plan));
                    }
                    bsd_success(cpu, 0);
                    return true;
                }
            }
        }
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    if (number == 300) { // shared_region_make_private_np
        // The old ARM ABI passes (rangeCount, ranges), where each range
        // contains two natural_t (32-bit) fields. AddressSpace is already
        // process-local; map_file() gives retained file pages private-on-write
        // semantics.  The observable part of privatization is therefore
        // releasing every mapped shared-region interval outside the requested
        // ranges.
        const auto parsed =
            read_shared_region_ranges(memory_, registers[0], registers[1], bounds);
        if (parsed.error != 0) {
            bsd_error(cpu, parsed.error);
            return true;
        }
        const auto release = ranges_to_release(memory_, parsed.ranges, bounds);
        for (const auto& range : release) {
            static_cast<void>(
                memory_.unmap(range.address, range.end - range.address));
        }
        std::uint64_t released_bytes = 0;
        for (const auto& range : release)
            released_bytes += range.end - range.address;
        output_.write(
            "[shared-region] private pid=" + std::to_string(process_.pid) +
            " keep-ranges=" + std::to_string(parsed.ranges.size()) +
            " released-bytes=" + std::to_string(released_bytes) + "\n");
        bsd_success(cpu, 0);
        return true;
    }
    if (number != 299 && number != 295 && number != 438)
        return false;

    SharedRegionDiagnostics diagnostics { process_.pid };
    const auto fixed_mapping_contract = number == 438;

    const auto mapping_count = registers[1];
    const auto mappings_address = registers[2];
    // Map-and-slide validates the copied array before looking up its file.
    // The older entry points validate the vnode before touching user input.
    if (fixed_mapping_contract) {
        if (mapping_count == 0) {
            bsd_success(cpu, 0);
            return true;
        }
        if (mapping_count > map_and_slide_maximum_mapping_count) {
            bsd_error(cpu, 5); // The native wrapper returns KERN_FAILURE.
            return true;
        }
        if (!readable_user_array(memory_, mappings_address, mapping_count,
                mach_vm_mapping_size)) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
    }

    auto descriptor_number = registers[0];
    if (const auto duplicate = duplicated_descriptors_.find(descriptor_number);
        duplicate != duplicated_descriptors_.end()) {
        descriptor_number = duplicate->second;
    }
    const auto descriptor = file_descriptors_.find(descriptor_number);
    if (descriptor == file_descriptors_.end()) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return true;
    }
    const auto flags = file_status_flags_.find(descriptor_number);
    const auto descriptor_flags = flags != file_status_flags_.end()
                                      ? flags->second
                                      : darwin::open_flag::read_only;
    if ((descriptor_flags & darwin::open_flag::access_mode) ==
        darwin::open_flag::write_only) {
        bsd_error(cpu, darwin::error::operation_not_permitted);
        return true;
    }
    std::error_code file_error;
    const auto file_size =
        std::filesystem::file_size(descriptor->second, file_error);
    if (file_error) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    const auto slide_address = number == 299 ? registers[3] : 0U;
    const auto content_slide = fixed_mapping_contract ? registers[3] : 0U;
    const auto slide_info_address =
        fixed_mapping_contract ? registers[4] : 0U;
    const auto slide_info_size = fixed_mapping_contract ? registers[5] : 0U;
    if (mapping_count == 0) {
        // XNU returns before touching either user buffer for an empty list.
        bsd_success(cpu, 0);
        return true;
    }
    if (!fixed_mapping_contract && mapping_count > maximum_mapping_count) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }

    const auto layout = fixed_mapping_contract ? MappingLayout::MachVm64
                                               : MappingLayout::Arm32Words;
    // copyin covers the entire wire array before any entry is interpreted.
    if (!fixed_mapping_contract && !readable_user_array(
            memory_, mappings_address, mapping_count, arm_mapping_size)) {
        bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    diagnostics.checkpoint(SharedRegionDiagnosticPhase::Preflight);

    const auto is_shared_cache =
        looks_like_dyld_shared_cache(descriptor->second);
    diagnostics.checkpoint(SharedRegionDiagnosticPhase::CacheProbe);
    const auto* shared_cache =
        is_shared_cache ? dyld_shared_cache_for(descriptor->second) : nullptr;
    diagnostics.checkpoint(SharedRegionDiagnosticPhase::CacheParse);
    // A split cache can place an executable mapping in a subcache. The parser
    // validates each file independently; use an intentionally permissive bound
    // here and perform the source-file bounds check after correlating the
    // range.
    const auto mapping_validation_size =
        shared_cache ? std::numeric_limits<std::uintmax_t>::max() : file_size;

    const auto mappings = read_mappings(memory_, mappings_address, mapping_count,
        mapping_validation_size, layout, bounds);
    if (!mappings) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    diagnostics.checkpoint(SharedRegionDiagnosticPhase::ReadMappings);

    const auto address_slide = choose_slide(
        memory_, *mappings, !fixed_mapping_contract && slide_address != 0, bounds);
    if (!address_slide) {
        bsd_error(cpu, 12); // ENOMEM / KERN_NO_SPACE
        return true;
    }
    diagnostics.checkpoint(SharedRegionDiagnosticPhase::ChooseSlide);

    const auto mapping_source =
        [&](const Mapping& mapping) -> std::optional<MappingSource> {
        if (shared_cache == nullptr) {
            return MappingSource { descriptor->second, mapping.file_offset,
                file_size, std::nullopt, std::nullopt, { } };
        }
        const auto files = shared_cache->files();
        for (std::size_t file_index = 0; file_index < files.size();
            ++file_index) {
            const auto file = files[file_index];
            for (const auto& range : file.mappings) {
                if (mapping.address < range.address ||
                    mapping.address - range.address > range.size ||
                    mapping.size >
                        range.size - (mapping.address - range.address) ||
                    mapping.file_offset < range.file_offset ||
                    mapping.file_offset - range.file_offset > range.size ||
                    mapping.size > range.size - (mapping.file_offset -
                                                    range.file_offset)) {
                    continue;
                }
                const auto source_offset = mapping.file_offset;
                std::error_code source_error;
                const auto source_path = std::filesystem::path { file.path };
                const auto source_size =
                    std::filesystem::file_size(source_path, source_error);
                if (source_error || source_offset > source_size ||
                    mapping.size > source_size - source_offset) {
                    return std::nullopt;
                }
                return MappingSource { source_path, source_offset,
                    source_size, file.file_generation, file.content_identity,
                    shared_cache->immutable_file_view_at(file_index) };
            }
        }

        // dyld can include an auxiliary, aligned tail range that is not listed
        // in the cache member's VM mapping table. Keep it tied to the same
        // immutable cache generation; the map loop backs file bytes and
        // zero-fills only the range beyond EOF.
        const auto descriptor_file = std::find_if(files.begin(), files.end(),
            [&](const DyldCacheFileView& file) {
                // Parsed generations may retain an absolute catalog path
                // while the guest descriptor was opened through a relative
                // rootfs or a symlink. Match the file, not its spelling.
                std::error_code equivalent_error;
                return std::filesystem::equivalent(
                    std::filesystem::path { file.path }, descriptor->second,
                    equivalent_error);
            });
        if (descriptor_file != files.end()) {
            const auto cache_file = *descriptor_file;
            const auto source_size = cache_file.file_size;
            const auto file_index = static_cast<std::size_t>(
                std::distance(files.begin(), descriptor_file));
            const auto view = shared_cache->immutable_file_view_at(file_index);
            // Only the read-only signature at the end of the slid cache can
            // use the pre-slide alignment to extend a mapping beyond EOF.
            if (!fits_cache_mapping_file_range(mapping, source_size, 0)) {
                if (!view || cache_file.mappings.empty() || !content_slide ||
                    mapping.initial_protection != 1U || mapping.maximum_protection != 1U ||
                    !fits_cache_mapping_file_range(mapping, source_size, content_slide))
                    return std::nullopt;
                const auto& last = cache_file.mappings.back();
                const auto header = view->range(0, 48);
                if (header.empty() || mapping.address != last.address + last.size + content_slide ||
                    mapping.file_offset != little_endian_field<std::uint64_t>(header, 40))
                    return std::nullopt;
            }
            return MappingSource { cache_file.path, mapping.file_offset,
                source_size, cache_file.file_generation, cache_file.content_identity, view };
        }
        return std::nullopt;
    };

    std::vector<AppliedMapping> applied;
    applied.reserve(mappings->size() * 2U);
    // Non-cache shared-region calls describe several ranges of the same
    // descriptor. Reuse the first validated backing across those ranges so a
    // cold App launch does not reopen, canonicalize, and re-identify the same
    // executable for every segment. Dyld-cache mappings already carry their
    // immutable file view and keep the ordinary path disabled.
    FileMappingBatchContext file_mapping_context;
    std::chrono::nanoseconds source_resolution_time { };
    std::chrono::nanoseconds map_time { };
    std::chrono::nanoseconds install_time { };
    for (const auto& mapping : *mappings) {
        const auto address = mapping.address + *address_slide;
        const auto zero_fill =
            (mapping.initial_protection & vm_protection_zero_fill) != 0;
        const auto mapping_permissions =
            permissions(mapping.initial_protection);
        const auto source_started =
            diagnostics.enabled() ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point { };
        const auto source = zero_fill ? std::optional<MappingSource> { }
                                      : mapping_source(mapping);
        if (diagnostics.enabled()) {
            source_resolution_time +=
                std::chrono::steady_clock::now() - source_started;
        }
        if (!zero_fill && !source) {
            rollback(memory_, applied);
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        const auto map_started =
            diagnostics.enabled() ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point { };
        bool mapped = true;
        if (zero_fill) {
            mapped = memory_.map_anonymous(address, mapping.size, mapping_permissions,
                AddressSpace::AnonymousMappingMode::Exclusive);
            if (mapped)
                applied.push_back({ address, mapping.size });
        } else {
            mapped = map_file_range(memory_, address, mapping, *source, applied,
                shared_cache == nullptr ? &file_mapping_context : nullptr);
        }
        if (diagnostics.enabled())
            map_time += std::chrono::steady_clock::now() - map_started;
        if (!mapped) {
            rollback(memory_, applied);
            bsd_error(cpu, zero_fill ? 12 : bsd_support::invalid_argument);
            return true;
        }
        if (*address_slide == 0U &&
            has_permission(mapping_permissions, MemoryPermission::Execute)) {
            memory_.mark_translation_profile_stable(address, mapping.size);
        }
    }

    if (fixed_mapping_contract) {
        const auto slide_started =
            diagnostics.enabled() ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point { };
        const auto version = memory_.read32(slide_info_address);
        const auto slide_mapping = std::find_if(
            mappings->begin(), mappings->end(), [](const Mapping& mapping) {
                return (mapping.initial_protection & vm_protection_slide) != 0U;
            });
        std::uint32_t slide_error;
        if (version && *version == 2U && slide_mapping != mappings->end()) {
            auto pinned_view =
                shared_cache && shared_cache->files().size() == 1
                    ? shared_cache->immutable_file_view_at(0)
                    : nullptr;
            auto transform = prepare_shared_region_slide_v2(memory_,
                slide_mapping->size, slide_mapping->file_offset, content_slide,
                slide_info_address, slide_info_size, std::move(pinned_view));
            slide_error =
                transform && memory_.transform_file_mapping(
                                 slide_mapping->address + *address_slide,
                                 transform)
                    ? 0U
                    : bsd_support::invalid_argument;
            if (!slide_error && shared_cache && *address_slide == 0U &&
                page_aligned(content_slide)) {
                auto plan = make_legacy_region_plan(dyld_shared_cache_, content_slide,
                    slide_mapping->address, std::move(transform), bounds);
                if (plan && validate_fixed_region(*plan, *mappings, content_slide))
                    publish_region(std::move(plan));
            }
        } else if (content_slide == 0U) {
            slide_error = 0U;
        } else if (slide_mapping != mappings->end()) {
            std::shared_ptr<const SharedRegionSlideV1> transform;
            slide_error = apply_slide_info_v1(memory_, *slide_mapping,
                content_slide, slide_info_address, slide_info_size, &transform,
                shared_cache);
            if (!slide_error && shared_cache && *address_slide == 0U &&
                page_aligned(content_slide)) {
                auto plan = make_legacy_region_plan(dyld_shared_cache_, content_slide,
                    slide_mapping->address, std::move(transform), bounds);
                if (plan && validate_fixed_region(*plan, *mappings, content_slide))
                    publish_region(std::move(plan));
            }
        } else {
            slide_error = bsd_support::invalid_argument;
        }
        if (diagnostics.enabled())
            diagnostics.record(SharedRegionDiagnosticPhase::ApplySlide,
                std::chrono::steady_clock::now() - slide_started);
        if (slide_error != 0) {
            rollback(memory_, applied);
            bsd_error(cpu, slide_error);
            return true;
        }
    }

    // A late copyout fault leaves both the mappings and their executable
    // bookkeeping committed. Report it after completing image installation.
    const auto slide_copyout_failed =
        slide_address != 0 && !memory_.write32(slide_address, *address_slide);
    for (const auto& mapping : *mappings) {
        if ((mapping.initial_protection & vm_protection_zero_fill) != 0)
            continue;
        const auto executable = has_permission(
            permissions(mapping.initial_protection), MemoryPermission::Execute);
        const auto source_started =
            diagnostics.enabled() ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point { };
        const auto source = mapping_source(mapping);
        if (diagnostics.enabled()) {
            source_resolution_time +=
                std::chrono::steady_clock::now() - source_started;
        }
        if (!source)
            continue;
        if (shared_cache != nullptr) {
            static_cast<void>(
                userland_hle_.resolve_mapped_shared_cache_data_symbols(
                    source->path, mapping.address + *address_slide,
                    mapping.size,
                    source->file_offset));
        }
        // Image installation discovers and patches guest functions, publishes
        // executable catalog hints, and detects framework ABI profiles. Keep it
        // restricted to executable ranges except for standalone images with an
        // explicitly registered data export: those symbols reside in __DATA and
        // still need their runtime address published. Shared-cache data exports
        // were resolved above without parsing or patching the data mapping.
        if (!executable && (shared_cache != nullptr ||
                               !userland_hle_.needs_data_symbol_mapping(
                                   source->path.generic_string()))) {
            continue;
        }
        const auto install_started =
            diagnostics.enabled() ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point { };
        static_cast<void>(install_mapped_user_image(cpu, source->path,
            mapping.address + *address_slide, mapping.size,
            source->file_offset,
            shared_cache != nullptr));
        if (diagnostics.enabled())
            install_time += std::chrono::steady_clock::now() - install_started;
    }
    diagnostics.record(
        SharedRegionDiagnosticPhase::ResolveSource, source_resolution_time);
    diagnostics.record(SharedRegionDiagnosticPhase::Map, map_time);
    diagnostics.record(SharedRegionDiagnosticPhase::InstallImage, install_time);
    output_.write("[shared-region] map pid=" + std::to_string(process_.pid) +
                  " file=" + descriptor->second.string() +
                  " entries=" + std::to_string(mapping_count) +
                  " layout=" + layout_name(layout) +
                  " address-slide=" + std::to_string(*address_slide) +
                  " content-slide=" + std::to_string(content_slide) + "\n");
    if (slide_copyout_failed)
        bsd_error(cpu, bsd_support::bad_address);
    else
        bsd_success(cpu, 0);
    return true;
}

} // namespace ilemu
