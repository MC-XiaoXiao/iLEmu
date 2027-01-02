// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// XNU's vm_shared_region_slide_page_v2 wire format and pointer-chain rules:
// https://github.com/apple-oss-distributions/xnu/blob/xnu-3789.1.32/osfmk/vm/vm_shared_region.c

#include "shared_region_slide_v2.hpp"

#include "foundation/address_space.hpp"
#include "foundation/file_page_transform.hpp"
#include "foundation/memory_permission.hpp"

#if defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <optional>
#include <algorithm>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace ilemu {
namespace {
    constexpr std::uint32_t invalid_argument = 22U;
    constexpr std::uint32_t header_size = 40U;
    constexpr std::uint32_t maximum_slide_info_size = 2560U * 1024U;
    constexpr std::uint16_t no_rebase = 0x4000U;
    constexpr std::uint16_t extra_chain = 0x8000U;
    constexpr std::uint16_t chain_value = 0x3fffU;

    struct SlideInfo {
        std::uint32_t page_starts_offset;
        std::uint32_t page_starts_count;
        std::uint32_t page_extras_offset;
        std::uint32_t page_extras_count;
        std::uint64_t delta_mask;
        std::uint64_t value_add;
        std::uint32_t pointer_size;
    };

    [[nodiscard]] bool within(
        std::uint32_t offset, std::uint64_t length, std::uint32_t size)
    {
        return offset <= size && length <= size - offset;
    }

    template <typename Pointer>
    [[nodiscard]] std::optional<SlideInfo> read_info(
        std::span<const std::byte> metadata, std::uint64_t mapping_size)
    {
        // Validate the header and tables from the same frozen guest copy.
        if (metadata.size() < header_size ||
            metadata.size() > maximum_slide_info_size)
            return std::nullopt;
        std::array<std::uint32_t, header_size / 4U> words;
        std::memcpy(words.data(), metadata.data(), header_size);
        if constexpr (std::endian::native != std::endian::little) {
            for (auto& word : words)
                word = __builtin_bswap32(word);
        }
        const auto size = static_cast<std::uint32_t>(metadata.size());
        const auto [version, page_size, starts_offset, starts_count,
            extras_offset, extras_count, mask, mask_high, add, add_high] = words;
        const auto delta_mask = mask | (std::uint64_t { mask_high } << 32U);
        const auto value_add = add | (std::uint64_t { add_high } << 32U);
        if (version != 2U || page_size != AddressSpace::page_size ||
            starts_count > mapping_size / AddressSpace::page_size ||
            !within(starts_offset, std::uint64_t { starts_count } * 2U, size) ||
            !within(extras_offset, std::uint64_t { extras_count } * 2U, size) ||
            !delta_mask || (delta_mask & 3U) ||
            delta_mask > std::numeric_limits<Pointer>::max() ||
            value_add > std::numeric_limits<Pointer>::max())
            return std::nullopt;
        return SlideInfo { starts_offset, starts_count, extras_offset,
            extras_count, delta_mask, value_add, sizeof(Pointer) };
    }

    template <typename Pointer>
    [[nodiscard]] std::uint32_t decode_chain(std::span<std::byte> page,
        std::uint32_t start, const SlideInfo& info, std::uint32_t slide)
    {
        constexpr auto last_pointer = AddressSpace::page_size - sizeof(Pointer);
        if (start > last_pointer)
            return invalid_argument;
        const auto little_endian = [](Pointer value) {
            if constexpr (std::endian::native == std::endian::little)
                return value;
            else if constexpr (sizeof(Pointer) == 8)
                return __builtin_bswap64(value);
            else
                return __builtin_bswap32(value);
        };
        const auto mask = static_cast<Pointer>(info.delta_mask);
        const auto shift = std::countr_zero(mask) - 2;
        auto offset = start;
        while (offset <= last_pointer) {
            Pointer encoded;
            std::memcpy(&encoded, page.data() + offset, sizeof(encoded));
            encoded = little_endian(encoded);
            // Both formats encode distances in units of four bytes.
            const auto delta = (encoded & mask) >> shift;
            auto pointer = encoded & ~mask;
            if (pointer != 0U)
                pointer += static_cast<Pointer>(info.value_add) + slide;
            pointer = little_endian(pointer);
            std::memcpy(page.data() + offset, &pointer, sizeof(pointer));
            if (delta == 0U)
                return 0U;
            if (delta > last_pointer - offset)
                return invalid_argument;
            offset += static_cast<std::uint32_t>(delta);
        }
        return invalid_argument;
    }

    [[nodiscard]] std::uint16_t table_entry(
        std::span<const std::byte> metadata, std::uint32_t offset)
    {
        return static_cast<std::uint16_t>(
            std::to_integer<std::uint16_t>(metadata[offset]) |
            (std::to_integer<std::uint16_t>(metadata[offset + 1U]) << 8U));
    }

    [[nodiscard]] std::uint32_t decode_page(std::span<const std::byte> metadata,
        std::span<std::byte> page, std::uint16_t entry, const SlideInfo& info,
        std::uint32_t slide)
    {
        const auto chain = info.pointer_size == 8 ? decode_chain<std::uint64_t>
                                                  : decode_chain<std::uint32_t>;
        if ((entry & extra_chain) == 0U)
            return chain(
                page, static_cast<std::uint32_t>(entry) << 2U, info, slide);
        auto index = static_cast<std::uint32_t>(entry & chain_value);
        while (index < info.page_extras_count) {
            const auto extra =
                table_entry(metadata, info.page_extras_offset + index * 2U);
            const auto error = chain(page,
                static_cast<std::uint32_t>(extra & chain_value) << 2U, info,
                slide);
            if (error != 0U)
                return error;
            if ((extra & extra_chain) != 0U)
                return 0U;
            ++index;
        }
        return invalid_argument;
    }

    [[nodiscard]] bool validate_tables(
        std::span<const std::byte> metadata, const SlideInfo& info)
    {
        const auto last_pointer = AddressSpace::page_size - info.pointer_size;
        // Pages can reference overlapping suffixes of the same extra chain.
        // Walk each extra at most once, even for repeated guest offsets.
        std::vector<bool> validated(info.page_extras_count);
        for (std::uint32_t page = 0; page < info.page_starts_count; ++page) {
            const auto entry =
                table_entry(metadata, info.page_starts_offset + page * 2U);
            if (entry == no_rebase)
                continue;
            if ((entry & extra_chain) == 0U) {
                if ((static_cast<std::uint32_t>(entry) << 2U) > last_pointer)
                    return false;
                continue;
            }
            auto index = static_cast<std::uint32_t>(entry & chain_value);
            bool terminated = false;
            while (index < info.page_extras_count) {
                if (validated[index]) {
                    terminated = true;
                    break;
                }
                const auto extra =
                    table_entry(metadata, info.page_extras_offset + index * 2U);
                if ((static_cast<std::uint32_t>(extra & chain_value) << 2U) >
                    last_pointer)
                    return false;
                validated[index] = true;
                if ((extra & extra_chain) != 0U) {
                    terminated = true;
                    break;
                }
                ++index;
            }
            if (!terminated)
                return false;
        }
        return true;
    }

#if defined(__linux__)
    struct ReadOnlyWindow {
        int descriptor = -1;
        void* mapping = MAP_FAILED;
        std::size_t size = 0;

        ~ReadOnlyWindow()
        {
            if (mapping != MAP_FAILED)
                munmap(mapping, size);
            if (descriptor >= 0)
                close(descriptor);
        }

        bool create(const ImmutableFileView& view, std::span<const std::byte> bytes)
        {
            // Android app domains may neither chmod nor reopen a memfd.
            // Use the private generation cache, never the guest file. Pin
            // the same inode read-only and unlink before publishing bytes.
            auto path = (view.backing_path().parent_path() / "ilemu-slide-v2-XXXXXX").string();
            const int writer = mkostemp(path.data(), O_CLOEXEC);
            if (writer < 0)
                return false;
            descriptor = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            struct stat source {}, target {};
            size = bytes.size();
            const bool ready = unlink(path.c_str()) == 0 && descriptor >= 0 &&
                fstat(writer, &source) == 0 && fstat(descriptor, &target) == 0 &&
                source.st_dev == target.st_dev && source.st_ino == target.st_ino &&
                !source.st_nlink && fchmod(writer, 0400) == 0 &&
                write(writer, bytes.data(), size) == static_cast<ssize_t>(size);
            close(writer);
            if (!ready)
                return false;
            mapping = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, descriptor, 0);
            return mapping != MAP_FAILED;
        }
    };
#endif

    class SharedRegionSlideV2 final : public FilePageTransform {
    public:
        SharedRegionSlideV2(std::vector<std::byte> metadata, SlideInfo info,
            std::uint64_t file_offset, std::uint32_t slide,
            std::shared_ptr<const ImmutableFileView> view)
            : metadata_ { std::move(metadata) }
            , info_ { info }
            , file_offset_ { file_offset }
            , slide_ { slide }
            , view_ { std::move(view) }
#if defined(__linux__)
            , windows_(view_ ? (info.page_starts_count + window_pages - 1U) / window_pages : 0)
#endif
            , relocated_(view_ ? info.page_starts_count : 0)
        {
        }

        Window read_window(const ImmutableFileView& view, std::uint64_t offset) const override
        {
#if defined(__linux__)
            constexpr auto page_size = AddressSpace::page_size;
            constexpr auto pages = window_pages;
            if (&view != view_.get() || offset < file_offset_ ||
                offset % page_size || file_offset_ % page_size)
                return {};
            const auto index = (offset - file_offset_) / page_size;
            if (index >= relocated_.size())
                return {};
            const auto first = index - index % pages;
            const auto count = std::min<std::size_t>(pages, relocated_.size() - first);
            const auto start = file_offset_ + first * page_size;
            auto& window = windows_[first / pages];
            // Independent windows can fault concurrently. A failed build
            // leaves this slot empty and retains the per-page fallback.
            std::call_once(window.once, [&] {
                const auto source = view.range(start, count * page_size);
                if (source.size() != count * page_size)
                    return;
                std::vector<std::byte> bytes(source.begin(), source.end());
                for (unsigned i = 0; i < count; ++i) {
                    const auto entry = table_entry(metadata_,
                        info_.page_starts_offset + static_cast<std::uint32_t>(first + i) * 2U);
                    if (entry != no_rebase && decode_page(metadata_,
                            std::span { bytes }.subspan(i * page_size, page_size),
                            entry, info_, slide_))
                        return;
                }
                auto backing = std::make_shared<ReadOnlyWindow>();
                if (backing->create(view, bytes))
                    window.backing = std::move(backing);
            });
            if (const auto& backing = window.backing)
                return { { backing, static_cast<const std::byte*>(backing->mapping) },
                    start, static_cast<std::uint32_t>(backing->size), backing->descriptor };
#endif
            return {};
        }

        bool matches(std::span<const std::byte> metadata) const override
        {
            return std::ranges::equal(metadata_, metadata);
        }

        bool matches_mapping(const ImmutableFileView& view,
            std::uint64_t file_offset, std::uint32_t slide,
            std::span<const std::byte> metadata) const
        {
            return view_.get() == &view && file_offset_ == file_offset &&
                   slide_ == slide && matches(metadata);
        }

        std::shared_ptr<GuestPageBacking> try_resident_page(
            const ImmutableFileView& view, std::uint64_t offset) const override
        {
            if (&view != view_.get() || offset < file_offset_ ||
                offset % AddressSpace::page_size || file_offset_ % AddressSpace::page_size)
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
            if (file_offset < file_offset_)
                return source;
            const auto page =
                (file_offset - file_offset_) / AddressSpace::page_size;
            // The mapping can extend beyond the firmware's rebase table.
            if (page >= info_.page_starts_count)
                return source;
            const auto entry = table_entry(
                metadata_, info_.page_starts_offset +
                               static_cast<std::uint32_t>(page) * 2U);
            if (entry == no_rebase)
                return source;
            const bool cacheable = view_ && file_offset_ % AddressSpace::page_size == 0U &&
                (file_offset & (AddressSpace::page_size - 1U)) == 0U &&
                source->bytes().size() == AddressSpace::page_size &&
                source->bytes().data() ==
                    view_->range(file_offset, AddressSpace::page_size).data();
            if (cacheable) {
                const std::lock_guard lock { mutex_ };
                if (auto existing = relocated_[page].lock())
                    return existing;
            }
            auto bytes = source->copy_bytes();
            if (decode_page(metadata_, bytes, entry, info_, slide_) != 0U)
                return { };
            auto result = cache.intern_immutable_page(bytes);
            // Only remember full pages borrowed from the pinned cache. A
            // mutable descriptor or a zero-padded tail must fault normally.
            if (cacheable) {
                const std::lock_guard lock { mutex_ };
                relocated_[page] = result;
            }
            return result;
        }

    private:
        std::vector<std::byte> metadata_;
        SlideInfo info_;
        std::uint64_t file_offset_;
        std::uint32_t slide_;
        std::shared_ptr<const ImmutableFileView> view_;
#if defined(__linux__)
        static constexpr unsigned window_pages = 64;
        struct WindowSlot {
            std::once_flag once;
            std::shared_ptr<ReadOnlyWindow> backing;
        };
        mutable std::vector<WindowSlot> windows_;
#endif
        mutable std::mutex mutex_;
        mutable std::vector<std::weak_ptr<GuestPageBacking>> relocated_;
    };
} // namespace

std::shared_ptr<const FilePageTransform> prepare_shared_region_slide_v2(
    const AddressSpace& memory, std::uint32_t mapping_size,
    std::uint64_t file_offset, std::uint32_t slide,
    std::uint32_t slide_info_address, std::uint32_t slide_info_size,
    std::shared_ptr<const ImmutableFileView> view)
{
    if (!mapping_size || !slide_info_address || slide_info_size < header_size ||
        slide_info_size > maximum_slide_info_size ||
        slide_info_size > UINT32_MAX - slide_info_address)
        return { };
    auto metadata = memory.read_bytes(slide_info_address, slide_info_size);
    if (!metadata)
        return { };
    const auto info = read_info<std::uint32_t>(*metadata, mapping_size);
    if (!info || !validate_tables(*metadata, *info))
        return { };
    return std::make_shared<SharedRegionSlideV2>(
        std::move(*metadata), *info, file_offset, slide, std::move(view));
}

std::shared_ptr<const FilePageTransform> prepare_shared_region_slide_v2_64(
    std::vector<std::byte> metadata, std::uint64_t mapping_size,
    std::uint64_t file_offset, std::uint32_t slide,
    std::shared_ptr<const ImmutableFileView> view)
{
    const auto info = read_info<std::uint64_t>(metadata, mapping_size);
    if (!info)
        return { };

    // Share the relocated page index across tasks mapping the same pinned
    // image. Each caller still has to supply valid bounds and identical
    // slide tables. A weak reference lets the last mapping free the index.
    static std::mutex mutex;
    static std::weak_ptr<const SharedRegionSlideV2> recent;
    if (view) {
        std::shared_ptr<const SharedRegionSlideV2> candidate;
        {
            const std::lock_guard lock { mutex };
            candidate = recent.lock();
        }
        if (candidate &&
            candidate->matches_mapping(*view, file_offset, slide, metadata))
            return candidate;
    }
    if (!validate_tables(metadata, *info))
        return { };
    auto transform = std::make_shared<SharedRegionSlideV2>(
        std::move(metadata), *info, file_offset, slide, view);
    if (view) {
        const std::lock_guard lock { mutex };
        recent = transform;
    }
    return transform;
}
} // namespace ilemu
