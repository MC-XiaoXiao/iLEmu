// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_shared_region.hpp"

#include "bsd/vm/shared_region_slide_v2.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/file_page_transform.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <unistd.h>
#include <span>
#include <vector>

namespace ilemu {
void Arm64SharedRegion::inherit_from(const Arm64SharedRegion& parent)
{
    if (this == &parent)
        return;
    const std::scoped_lock lock { mutex_, parent.mutex_ };
    start_ = parent.start_;
    slide_ = parent.slide_;
}

namespace {

constexpr auto region_base = AddressSpace64::shared_region_base;
constexpr std::uint64_t slide_page_size = 4096;
constexpr std::uint64_t slide_alignment = 16 * 1024;
constexpr std::uint64_t maximum_slide_info_size = 4 * 1024 * 1024;
constexpr std::size_t bitmap_size = slide_page_size / sizeof(std::uint32_t) / 8;
constexpr std::size_t maximum_mapping_count = 8;
constexpr std::uint32_t permission_bits = 7;
constexpr std::uint32_t copy_on_write = 0x08;
constexpr std::uint32_t zero_fill = 0x10;
constexpr std::uint32_t slide_pointers = 0x20;
constexpr auto mapping_bits = permission_bits | copy_on_write | zero_fill | slide_pointers;

struct Mapping {
    std::uint64_t address;
    std::uint64_t size;
    std::uint64_t file_offset;
    std::uint32_t max_protection;
    std::uint32_t protection;
};

struct SlideInfoV1 {
    std::uint32_t version;
    std::uint32_t toc_offset;
    std::uint32_t toc_count;
    std::uint32_t entries_offset;
    std::uint32_t entries_count;
    std::uint32_t entry_size;
};

static_assert(sizeof(Mapping) == 32 && sizeof(SlideInfoV1) == 24);
static_assert(std::endian::native == std::endian::little);

bool map_aligned(std::uint64_t value)
{
    return value % AddressSpace64::page_size == 0;
}

bool valid_mapping(const Mapping& mapping, std::uint64_t region_end)
{
    const auto maximum = mapping.max_protection & permission_bits;
    const auto initial = mapping.protection & permission_bits;
    return mapping.address >= region_base && mapping.address < region_end &&
        mapping.size != 0 && mapping.size <= region_end - mapping.address &&
        map_aligned(mapping.address) && map_aligned(mapping.size) &&
        ((mapping.protection & zero_fill) != 0 || map_aligned(mapping.file_offset)) &&
        ((mapping.max_protection | mapping.protection) & ~mapping_bits) == 0 &&
        (initial & ~maximum) == 0;
}

// Decode each distinct bitmap once. Repeated TOC entries reference the
// same list, keeping even dense or adversarial slide tables bounded by the
// metadata size rather than the size of the entire shared region.
struct RebasePlan {
    std::optional<GuestFileGeneration> generation;
    std::uint32_t slide;
    std::vector<std::byte> metadata;
    struct Page {
        std::uint32_t index;
        std::uint16_t entry;
    };
    std::vector<Page> pages;
    std::vector<std::vector<std::uint16_t>> offsets;
    std::uint32_t page_count {};
};

std::shared_ptr<const RebasePlan> decode_plan(std::vector<std::byte> metadata,
    std::optional<GuestFileGeneration> generation, std::uint32_t slide)
{
    SlideInfoV1 header;
    std::memcpy(&header, metadata.data(), sizeof(header));
    const auto toc_end = header.toc_offset + sizeof(std::uint16_t) *
        static_cast<std::uint64_t>(header.toc_count);
    const auto entries_end = header.entries_offset + bitmap_size *
        static_cast<std::uint64_t>(header.entries_count);
    if (header.version != 1 || header.entry_size != bitmap_size ||
        header.toc_count == 0 || header.toc_count > (AddressSpace64::user_address_end - region_base) / slide_page_size ||
        header.toc_offset < sizeof(header) || header.entries_offset < toc_end ||
        entries_end > metadata.size()) {
        return {};
    }

    auto plan = std::make_shared<RebasePlan>();
    plan->generation = generation;
    plan->slide = slide;
    plan->page_count = header.toc_count;
    plan->offsets.resize(header.entries_count);
    std::vector<bool> decoded(header.entries_count);
    for (std::uint32_t page = 0; page < header.toc_count; ++page) {
        std::uint16_t entry;
        const auto toc_offset = header.toc_offset + page * sizeof(entry);
        std::memcpy(&entry, metadata.data() + toc_offset, sizeof(entry));
        if (entry >= header.entries_count)
            return {};
        auto& offsets = plan->offsets[entry];
        if (!decoded[entry]) {
            const auto bitmap = std::span(metadata).subspan(
                header.entries_offset + entry * bitmap_size, bitmap_size);
            for (std::size_t byte = 0; byte < bitmap.size(); ++byte) {
                auto bits = std::to_integer<unsigned int>(bitmap[byte]);
                while (bits) {
                    const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                    offsets.push_back(static_cast<std::uint16_t>(byte * 8 + bit));
                    bits &= bits - 1;
                }
            }
            decoded[entry] = true;
        }
        if (!offsets.empty())
            plan->pages.push_back({ page, entry });
    }
    plan->metadata = std::move(metadata);
    return plan;
}

int rebase(AddressSpace64& memory, const Mapping& data, std::uint32_t slide,
    std::uint64_t info_address, std::uint64_t info_size,
    const std::filesystem::path& file, int descriptor,
    const std::shared_ptr<const ImmutableFileView>& view)
{
    using namespace darwin::error;
    if (info_size < sizeof(SlideInfoV1) || info_size > maximum_slide_info_size)
        return invalid_argument;

    // A caller may supply guest-owned metadata outside the cache. Even for
    // matching generations compare the exact bytes before reusing a plan.
    std::vector<std::byte> metadata(static_cast<std::size_t>(info_size));
    if (!memory.copy_out(info_address, metadata))
        return bad_address;
    std::uint32_t version;
    std::memcpy(&version, metadata.data(), sizeof(version));
    if (version == 2) {
        // V2 stores chain links in the pointer itself, even at slide zero.
        auto transform = prepare_shared_region_slide_v2_64(
            std::move(metadata), data.size, data.file_offset, slide, view);
        return memory.transform_file_mapping(data.address, std::move(transform))
                   ? 0
                   : invalid_argument;
    }
    if (version == 1 && slide == 0)
        return 0;
    std::optional<GuestFileGeneration> generation;
    if (descriptor >= 0) {
        generation = file_descriptor_generation(descriptor);
    } else {
        const auto fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd >= 0) {
            generation = file_descriptor_generation(fd);
            ::close(fd);
        }
    }

    // One cache generation and slide normally serve the entire boot. Never
    // hold the publication lock across guest accesses or plan destruction.
    static std::mutex mutex;
    static std::shared_ptr<const RebasePlan> recent;
    std::shared_ptr<const RebasePlan> plan;
    if (generation) {
        const std::lock_guard lock { mutex };
        plan = recent;
    }
    if (!plan || plan->generation != generation || plan->slide != slide ||
        plan->metadata != metadata) {
        plan = decode_plan(std::move(metadata), generation, slide);
        if (!plan)
            return invalid_argument;
        if (generation) {
            auto replacement = plan;
            const std::lock_guard lock { mutex };
            recent.swap(replacement);
        }
    }
    if (plan->page_count > data.size / slide_page_size)
        return invalid_argument;

    std::array<std::uint32_t, slide_page_size / sizeof(std::uint32_t)> words;
    for (const auto& page : plan->pages) {
        const auto address = data.address + page.index * slide_page_size;
        if (!memory.copy_out(address, std::as_writable_bytes(std::span(words))))
            return bad_address;
        for (const auto offset : plan->offsets[page.entry]) {
            auto& word = words[offset];
            // XNU v1 changes only the low word and rejects any carry.
            if (slide > std::numeric_limits<std::uint32_t>::max() - word)
                return invalid_argument;
            word += slide;
        }
        if (!memory.copy_in(address, std::as_bytes(std::span(words))))
            return bad_address;
    }
    return 0;
}

} // namespace

Arm64SharedRegion::Arm64SharedRegion(AddressSpace64& memory, DarwinVersion version)
    : memory_ { memory }
    , region_end_ { version >= DarwinGeneration::Ios9
          ? AddressSpace64::user_address_end : region_base + 512U * 1024U * 1024U }
{
}

void Arm64SharedRegion::reset()
{
    const std::scoped_lock lock { mutex_ };
    start_ = 0;
    slide_ = 0;
}

int Arm64SharedRegion::check(std::uint64_t destination) const
{
    const std::scoped_lock lock { mutex_ };
    if (start_ == 0)
        return darwin::error::no_memory;
    return memory_.write64(destination, start_) ? 0 : darwin::error::bad_address;
}

std::optional<std::uint32_t> Arm64SharedRegion::mapped_slide() const
{
    const std::scoped_lock lock { mutex_ };
    if (start_ == 0)
        return std::nullopt;
    return slide_;
}

int Arm64SharedRegion::map(const std::filesystem::path& file, std::uint32_t count,
    std::uint64_t records, std::uint32_t slide, std::uint64_t slide_info,
    std::uint64_t slide_size, int source_descriptor,
    std::shared_ptr<const GuestVerifiedCodeFile> verified)
{
    using namespace darwin::error;
    if (count == 0)
        return 0;
    if (count > maximum_mapping_count || slide % slide_alignment != 0 ||
        slide >= region_end_ - region_base) {
        return invalid_argument;
    }

    const std::scoped_lock lock { mutex_ };
    if (start_ != 0)
        return slide == slide_ ? 0 : invalid_argument;

    std::array<Mapping, maximum_mapping_count> storage;
    const auto mappings = std::span(storage).first(count);
    if (!memory_.copy_out(records, std::as_writable_bytes(mappings)))
        return bad_address;

    const Mapping* slide_mapping = nullptr;
    for (const auto& mapping : mappings) {
        if (!valid_mapping(mapping, region_end_))
            return invalid_argument;
        if ((mapping.protection & slide_pointers) != 0) {
            if (slide_mapping || (mapping.protection & zero_fill) != 0)
                return invalid_argument;
            slide_mapping = &mapping;
        }
    }
    if (slide != 0 && !slide_mapping)
        return invalid_argument;

    // Data and text come from the same cache generation. Only text carries a
    // verified instruction range, including when data has executable maxprot.
    const auto data_source = verified && verified->view
        ? std::make_shared<const GuestVerifiedCodeFile>(
              GuestVerifiedCodeFile { .view = verified->view })
        : nullptr;
    std::size_t installed = 0;
    const auto rollback = [&] {
        while (installed != 0) {
            const auto& mapping = mappings[--installed];
            static_cast<void>(memory_.unmap(mapping.address, mapping.size));
        }
    };

    for (const auto& mapping : mappings) {
        const auto permissions =
            static_cast<MemoryPermission>(mapping.protection & permission_bits);
        const VmMappingAttributes attributes {
            .maximum_permissions =
                static_cast<MemoryPermission>(mapping.max_protection & permission_bits),
        };
        constexpr auto mode = AddressSpace64::MappingMode::Exclusive;
        const auto& source = has_permission(permissions, MemoryPermission::Execute)
            ? verified : data_source;
        const bool mapped = (mapping.protection & zero_fill) != 0
            ? memory_.map(mapping.address, mapping.size, permissions, mode, attributes)
            : memory_.map_file(mapping.address, mapping.size, permissions, file,
                mapping.file_offset, mode, source_descriptor, attributes, source);
        if (!mapped) {
            rollback();
            return invalid_argument;
        }
        ++installed;
    }

    if (slide_mapping && (slide != 0 || slide_size != 0)) {
        const auto error = rebase(memory_, *slide_mapping, slide, slide_info, slide_size,
            file, source_descriptor, verified ? verified->view : nullptr);
        if (error != 0) {
            rollback();
            return error;
        }
    }

    start_ = mappings.front().address;
    slide_ = slide;
    return 0;
}

} // namespace ilemu
