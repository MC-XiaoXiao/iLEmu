// SPDX-License-Identifier: MPL-2.0
#include "shared_region_slide_v1.hpp"

#include "../support.hpp"
#include "foundation/address_space.hpp"
#include "foundation/file_page_transform.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace ilemu {
namespace {
    constexpr auto page_size = AddressSpace::page_size;
    constexpr auto bitmap_size = page_size / sizeof(std::uint32_t) / 8U;
    constexpr auto header_size = 5U * sizeof(std::uint32_t);
    constexpr auto maximum_slide_info_size = 1024U * 1024U;
    static_assert(bitmap_size == 16U * sizeof(std::uint64_t));

    // Metadata offsets need not be naturally aligned.
    template <class T>
    [[nodiscard]] T little_endian(T value)
    {
        if constexpr (std::endian::native == std::endian::little)
            return value;
        else if constexpr (sizeof(T) == 2U)
            return __builtin_bswap16(value);
        else if constexpr (sizeof(T) == 4U)
            return __builtin_bswap32(value);
        else
            return __builtin_bswap64(value);
    }

    template <class T>
    [[nodiscard]] T load(const std::byte* bytes)
    {
        T value;
        std::memcpy(&value, bytes, sizeof(value));
        return little_endian(value);
    }

    struct SlideInfo {
        std::uint32_t table_offset, table_count, entries_offset, entries_count;

        [[nodiscard]] std::uint16_t entry(const std::byte* metadata, std::uint32_t page) const
        {
            return load<std::uint16_t>(metadata + table_offset + page * sizeof(std::uint16_t));
        }

        [[nodiscard]] const std::byte* bitmap(const std::byte* metadata, std::uint32_t page) const
        {
            return metadata + entries_offset + entry(metadata, page) * bitmap_size;
        }
    };

    template <class Visit>
    void for_each_pointer(const std::byte* bitmap, Visit visit)
    {
        for (std::size_t i = 0; i < bitmap_size; i += sizeof(std::uint64_t)) {
            auto word = load<std::uint64_t>(bitmap + i);
            while (word) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(word));
                visit((i * 8U + bit) * sizeof(std::uint32_t));
                word &= word - 1U;
            }
        }
    }
} // namespace

class SharedRegionSlideV1 final : public FilePageTransform {
public:
    SharedRegionSlideV1(std::vector<std::byte> metadata, SlideInfo info,
        std::uint64_t file_offset, std::uint32_t slide)
        : metadata_ { std::move(metadata) }
        , info_ { info }
        , file_offset_ { file_offset }
        , slide_ { slide }
    {
    }

    std::shared_ptr<GuestPageBacking> apply(FilePageCache& cache,
        std::shared_ptr<GuestPageBacking> source,
        std::uint64_t file_offset) const override
    {
        const auto page = (file_offset - file_offset_) / page_size;
        if (page >= info_.table_count)
            return source;
        const auto* bitmap = marked_bitmap(static_cast<std::uint32_t>(page));
        if (!bitmap)
            return source;
        auto bytes = source->copy_bytes();
        rebase(bytes.data(), bitmap);
        return cache.intern_immutable_page(bytes);
    }

    std::uint32_t apply_eager(AddressSpace& memory, std::uint32_t address,
        std::uint32_t start, std::uint32_t end) const
    {
        for (std::uint64_t offset = start; offset < end; offset += page_size) {
            const auto* bitmap = marked_bitmap(static_cast<std::uint32_t>(offset / page_size));
            if (!bitmap)
                continue;
            // Read only marked pages, including zero-filled tails. A marked
            // write-only page must fault even though loader copy-in is privileged.
            const auto destination = address + static_cast<std::uint32_t>(offset);
            const auto size = std::min(page_size, end - static_cast<std::uint32_t>(offset));
            auto bytes = memory.read_bytes(destination, size);
            if (!bytes)
                return bsd_support::bad_address;
            rebase(bytes->data(), bitmap);
            // Detach from the original file identity even if a later
            // protection change makes this page executable.
            if (!memory.copy_in(destination, *bytes))
                return bsd_support::bad_address;
        }
        return 0U;
    }

private:
    const std::byte* marked_bitmap(std::uint32_t page) const
    {
        const auto* bitmap = info_.bitmap(metadata_.data(), page);
        std::uint64_t any = 0;
        for (std::size_t i = 0; i < bitmap_size; i += sizeof(std::uint64_t))
            any |= load<std::uint64_t>(bitmap + i);
        return any ? bitmap : nullptr;
    }

    void rebase(std::byte* bytes, const std::byte* bitmap) const
    {
        for_each_pointer(bitmap, [&](std::size_t offset) {
            auto* pointer = bytes + offset;
            const auto value = little_endian(load<std::uint32_t>(pointer) + slide_);
            std::memcpy(pointer, &value, sizeof(value));
        });
    }

    std::vector<std::byte> metadata_;
    SlideInfo info_;
    std::uint64_t file_offset_;
    std::uint32_t slide_;
};

SharedRegionSlideV1Result prepare_shared_region_slide_v1(const AddressSpace& memory,
    std::uint32_t mapping_size, std::uint64_t file_offset, std::uint32_t slide,
    std::uint32_t slide_info_address, std::uint32_t slide_info_size)
{
    if (!slide)
        return { nullptr, 0U };
    if (!slide_info_address || slide_info_size < header_size ||
        slide_info_size > maximum_slide_info_size ||
        slide_info_size > std::numeric_limits<std::uint32_t>::max() - slide_info_address ||
        !memory.accessible(slide_info_address, slide_info_size, MemoryPermission::Read))
        return { nullptr, bsd_support::invalid_argument };

    // Validate exactly the bytes that will be retained across guest writes.
    auto metadata = memory.read_bytes(slide_info_address, slide_info_size);
    if (!metadata)
        return { nullptr, bsd_support::bad_address };
    const auto* bytes = metadata->data();
    const SlideInfo info { load<std::uint32_t>(bytes + 4U), load<std::uint32_t>(bytes + 8U),
        load<std::uint32_t>(bytes + 12U), load<std::uint32_t>(bytes + 16U) };
    const auto pages = (static_cast<std::uint64_t>(mapping_size) + page_size - 1U) / page_size;
    if (load<std::uint32_t>(bytes) != 1U || info.table_count > pages ||
        info.table_offset > slide_info_size ||
        info.table_count > (slide_info_size - info.table_offset) / sizeof(std::uint16_t) ||
        info.entries_offset > slide_info_size ||
        info.entries_count > (slide_info_size - info.entries_offset) / bitmap_size)
        return { nullptr, bsd_support::invalid_argument };
    for (std::uint32_t page = 0; page < info.table_count; ++page) {
        if (info.entry(bytes, page) >= info.entries_count)
            return { nullptr, bsd_support::bad_address };
    }
    const auto tail = mapping_size % page_size;
    if (tail && info.table_count == pages) {
        bool valid = true;
        for_each_pointer(info.bitmap(bytes, info.table_count - 1U), [&](std::size_t offset) {
            if (offset + sizeof(std::uint32_t) > tail)
                valid = false;
        });
        if (!valid)
            return { nullptr, bsd_support::invalid_argument };
    }
    const auto covered = std::min<std::uint64_t>(mapping_size,
        static_cast<std::uint64_t>(info.table_count) * page_size);
    return { std::make_shared<SharedRegionSlideV1>(
                 std::move(*metadata), info, file_offset, slide),
        0U, static_cast<std::uint32_t>(covered) };
}

std::shared_ptr<const FilePageTransform> SharedRegionSlideV1Result::transform() const
{
    return recipe;
}

std::uint32_t SharedRegionSlideV1Result::install(AddressSpace& memory,
    std::uint32_t preferred_address, std::uint32_t address_slide,
    std::uint32_t immutable_file_bytes) const
{
    if (error || !recipe || !covered_bytes)
        return error;
    const auto address = preferred_address + address_slide;
    // Reading metadata inside the file mapping can fault a page in. Attachment
    // is all-or-nothing, so on rejection the entire range still needs rebasing.
    const bool lazy = immutable_file_bytes &&
        memory.accessible(address, covered_bytes, MemoryPermission::Read) &&
        memory.transform_file_mapping(address, transform());
    return recipe->apply_eager(memory, address, lazy ? immutable_file_bytes : 0U, covered_bytes);
}
} // namespace ilemu
