// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_process_image.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <random>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "foundation/address_space64.hpp"
#include "foundation/darwin_address_layout.hpp"
#include "foundation/macho.hpp"
#include "foundation/platform_code.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "runtime/boot_options.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t mh_execute = 2U;
    constexpr std::uint32_t mh_dylinker = 7U;
    constexpr std::uint64_t default_stack_top = 0x16fe00000ULL;
    constexpr std::uint64_t dyld_slide_alignment = 0x4000U;
    constexpr std::uint64_t page_mask = AddressSpace64::page_size - 1U;
    constexpr auto address_limit = std::numeric_limits<std::uint64_t>::max();
    constexpr auto stack_permissions =
        MemoryPermission::Read | MemoryPermission::Write;

    struct Range {
        std::uint64_t start;
        std::uint64_t end;

        [[nodiscard]] std::uint64_t size() const { return end - start; }
    };

    std::uint64_t checked_add(std::uint64_t address, std::uint64_t offset)
    {
        if (offset > address_limit - address)
            throw std::runtime_error { "ARM64 image address overflows" };
        return address + offset;
    }

    std::uint64_t align_up(std::uint64_t address, std::uint64_t alignment)
    {
        const auto adjustment =
            (alignment - (address & (alignment - 1U))) & (alignment - 1U);
        return checked_add(address, adjustment);
    }

    MemoryPermission vm_protection(std::int32_t protection)
    {
        return static_cast<MemoryPermission>(protection & 7);
    }

    // Exec installs only its own mappings. Roll back on parse or mapping
    // failure so the caller may reuse the address space.
    class ProcessMappings {
    public:
        explicit ProcessMappings(AddressSpace64& memory)
            : memory_ { memory }
        {
        }

        ProcessMappings(const ProcessMappings&) = delete;
        ProcessMappings& operator=(const ProcessMappings&) = delete;

        ~ProcessMappings()
        {
            for (auto range = ranges_.rbegin(); range != ranges_.rend();
                ++range)
                static_cast<void>(memory_.unmap(range->start, range->size()));
        }

        void map(Range range, MemoryPermission permission,
            MemoryPermission maximum, std::string_view name)
        {
            ranges_.push_back(range);
            if (!memory_.map(range.start, range.size(), permission,
                    AddressSpace64::MappingMode::Exclusive, { maximum })) {
                ranges_.pop_back();
                throw std::runtime_error { "cannot map ARM64 " +
                                           std::string { name } };
            }
        }

        bool map_file(Range range, MemoryPermission permission, MemoryPermission maximum,
            const MachOImage64& image, int descriptor, std::uint64_t offset,
            std::uint64_t verified_size)
        {
            const auto& view = image.file_view();
            // Private mappings retain the parsed container, including when
            // mprotect later allows writes. An empty proof is data only.
            auto source = std::make_shared<const GuestVerifiedCodeFile>(
                GuestVerifiedCodeFile { view, offset, offset + verified_size });
            ranges_.push_back(range);
            if (memory_.map_file(range.start, range.size(), permission, view->backing_path(),
                    offset, AddressSpace64::MappingMode::Exclusive, descriptor,
                    { maximum }, source)) {
                // The VM drops the proof on a descriptor fallback. Only
                // accept authenticated mappings that retained our proof.
                if (!verified_size || source.use_count() > 1)
                    return true;
                static_cast<void>(memory_.unmap(range.start, range.size()));
            }
            ranges_.pop_back();
            return false;
        }

        void commit() { ranges_.clear(); }

    private:
        AddressSpace64& memory_;
        std::vector<Range> ranges_;
    };

    Range mapped_range(const MachSegment64& segment, std::uint64_t slide)
    {
        const auto start = checked_add(segment.vm_address, slide);
        const auto end = align_up(
            checked_add(start, segment.vm_size), AddressSpace64::page_size);
        return { start & ~page_mask, end };
    }

    Range image_range(const MachOImage64& image)
    {
        Range bounding_range { address_limit, 0 };
        for (const auto& segment : image.segments()) {
            if (segment.name == "__PAGEZERO" || segment.vm_size == 0)
                continue;
            const auto range = mapped_range(segment, 0);
            bounding_range.start = std::min(bounding_range.start, range.start);
            bounding_range.end = std::max(bounding_range.end, range.end);
        }
        if (bounding_range.end == 0)
            throw std::runtime_error { "ARM64 image has no mapped segments" };
        return bounding_range;
    }

    std::uint64_t find_dyld_slide(const AddressSpace64& memory, Range preferred,
        std::uint64_t main_image_end)
    {
        auto slide = preferred.start == 0
                         ? align_up(main_image_end, dyld_slide_alignment)
                         : 0U;
        while (true) {
            const auto start = checked_add(preferred.start, slide);
            const auto end = checked_add(preferred.end, slide);
            const auto mapping = memory.region_at_or_after(start);
            if (!mapping || mapping->address >= end)
                return slide;
            slide =
                align_up(mapping->end - preferred.start, dyld_slide_alignment);
        }
    }

    std::uint64_t map_image(AddressSpace64& memory, ProcessMappings& mappings,
        const MachOImage64& image, std::uint64_t slide, bool is_main,
        std::uint64_t verified_file_size)
    {
        std::optional<std::uint64_t> header;
        const auto bytes = image.bytes();
        const auto source = image.file_view()
            ? image.file_view()->acquire_read_only_descriptor() : nullptr;
        for (const auto& segment : image.segments()) {
            if (segment.vm_size == 0)
                continue;
            if (segment.name == "__PAGEZERO") {
                if (segment.vm_address != 0 || segment.file_size != 0 ||
                    segment.initial_protection != 0 ||
                    segment.max_protection != 0)
                    throw std::runtime_error { "invalid ARM64 __PAGEZERO" };
                if (is_main)
                    mappings.map(mapped_range(segment, 0),
                        MemoryPermission::None, MemoryPermission::None,
                        segment.name);
                continue;
            }

            auto range = mapped_range(segment, slide);
            const auto address = checked_add(segment.vm_address, slide);
            const auto initial = vm_protection(segment.initial_protection);
            const auto maximum = vm_protection(segment.max_protection);
            if (segment.file_size && segment.file_offset == 0)
                header = address;
            const auto verified = has_permission(maximum, MemoryPermission::Execute) &&
                    segment.file_offset < verified_file_size
                ? std::min(segment.file_size, verified_file_size - segment.file_offset) : 0;
            const auto offset = image.slice_offset() + segment.file_offset;
            // Only complete pages can be faulted without exposing adjacent
            // file data. Keep misaligned segments and the partial tail private.
            auto mapped = segment.file_size & ~page_mask;
            if (!source || !mapped || address != range.start || (offset & page_mask) ||
                !mappings.map_file({ address, address + mapped }, initial, maximum,
                    image, *source, offset, std::min(mapped, verified)))
                mapped = 0;
            range.start += mapped;
            if (range.start < range.end)
                mappings.map(range, initial, maximum, segment.name);
            if (mapped == segment.file_size)
                continue;
            const auto data = bytes.subspan(segment.file_offset + mapped, segment.file_size - mapped);
            if (!memory.copy_in(address + mapped, data))
                throw std::runtime_error { "cannot populate ARM64 segment " + segment.name };
            if (verified > mapped && !memory.mark_verified_code(address + mapped,
                    verified - mapped, segment.file_offset + mapped))
                throw std::runtime_error { "cannot record authenticated ARM64 code" };
        }
        if (!header)
            throw std::runtime_error { "cannot locate ARM64 Mach-O header" };
        return *header;
    }

    std::string hex_word(std::uint64_t word)
    {
        std::array<char, 16> digits;
        const auto end = std::to_chars(
            digits.data(), digits.data() + digits.size(), word, 16);
        return "0x" + std::string { digits.data(), end.ptr };
    }

    std::array<std::string, 3> apple_vector(const std::string& executable)
    {
        std::random_device random;
        std::uniform_int_distribution<std::uint64_t> word;
        return { executable,
            "stack_guard=" + hex_word(word(random) & ~(0xffULL << 8U)),
            "malloc_entropy=" + hex_word(word(random)) + "," +
                hex_word(word(random)) };
    }

    std::uint64_t populate_stack(AddressSpace64& memory, Range stack,
        const ProcessImageRequest& request,
        std::optional<std::uint64_t> dyld_main)
    {
        const auto apple = apple_vector(request.path);
        auto cursor = stack.end;
        const auto stack_error = [] {
            return std::runtime_error { "ARM64 initial vectors exceed stack" };
        };
        const auto push_string = [&](std::string_view value) {
            if (value.size() >= cursor - stack.start)
                throw stack_error();
            cursor -= value.size() + 1U;
            const auto data = std::as_bytes(std::span { value });
            // Anonymous pages already contain the terminating zero byte.
            if (!memory.copy_in(cursor, data))
                throw std::runtime_error { "cannot write ARM64 stack string" };
            return cursor;
        };

        std::vector<std::uint64_t> words;
        if (dyld_main)
            words.push_back(*dyld_main);
        words.push_back(request.arguments.size());
        for (const auto& value : request.arguments)
            words.push_back(push_string(value));
        words.push_back(0);
        for (const auto& value : request.environment)
            words.push_back(push_string(value));
        words.push_back(0);
        for (const auto& value : apple)
            words.push_back(push_string(value));
        words.push_back(0);

        constexpr std::uint64_t word_size = sizeof(std::uint64_t);
        if (words.size() > (cursor - stack.start) / word_size)
            throw stack_error();
        const auto stack_pointer = (cursor - words.size() * word_size) & ~15ULL;
        if (stack_pointer < stack.start)
            throw stack_error();
        auto destination = stack_pointer;
        for (auto word : words) {
            if (!memory.write64(destination, word))
                throw std::runtime_error { "cannot write ARM64 stack vector" };
            destination += word_size;
        }
        return stack_pointer;
    }

} // namespace

Arm64ProcessStart load_arm64_process(
    AddressSpace64& memory, const BootOptions& options, const PlatformTrustCache* trust)
{
    return load_arm64_process(memory, options.rootfs,
        ProcessImageRequest { options.binary, options.initial_arguments(),
            { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/var/root",
                "SHELL=/bin/sh" } }, trust);
}

Arm64ProcessStart load_arm64_process(AddressSpace64& memory,
    const std::filesystem::path& rootfs, const ProcessImageRequest& request,
    const PlatformTrustCache* trust)
{
    const RootfsPathResolver resolver { rootfs };
    const auto main_path = resolver.resolve(request.path, request.working_directory);
    const auto main_image = MachOImage::cached_arm64(main_path);
    const auto& executable = *main_image;
    if (executable.file_type() != mh_execute || !executable.entry_point())
        throw std::runtime_error { "ARM64 executable has no entry point" };

    std::filesystem::path dyld_path;
    std::shared_ptr<const MachOImage64> dyld;
    if (const auto& linker = executable.dynamic_linker(); linker) {
        if (linker->empty() || linker->front() != '/')
            throw std::runtime_error { "invalid ARM64 dynamic linker path" };
        dyld_path = resolver.resolve(*linker);
        dyld = MachOImage::cached_arm64(dyld_path);
        if (dyld->file_type() != mh_dylinker || !dyld->entry_point())
            throw std::runtime_error {
                "ARM64 dynamic linker has no entry point"
            };
    } else if (!executable.thread_stack_pointer() || executable.stack_size()) {
        throw std::runtime_error {
            "static ARM64 executable requires thread state"
        };
    }

    const auto custom_stack = executable.thread_stack_pointer().value_or(0);
    const auto stack_top = custom_stack != 0 ? custom_stack : default_stack_top;
    const auto requested_size = executable.stack_size().value_or(0);
    const auto stack_size = requested_size != 0 ? align_up(requested_size,
                                                      AddressSpace64::page_size)
                                                : initial_user_stack_size;
    if (stack_size > stack_top)
        throw std::runtime_error { "invalid ARM64 initial stack size" };
    const Range stack { stack_top - stack_size, stack_top };

    const auto platform_signature = [&](const MachOImage64& image,
                                         const std::filesystem::path& path) {
        auto signature = trust ? image.code_signature() : std::nullopt;
        if (signature && !trusted_platform_code(*trust, *signature, rootfs, path))
            signature.reset();
        return signature;
    };
    auto signed_code = platform_signature(executable, main_path);
    ProcessMappings mappings { memory };
    const auto main_header = map_image(memory, mappings, executable, 0, true,
        signed_code ? signed_code->covered_bytes : 0);
    mappings.map(stack, stack_permissions, stack_permissions, "initial stack");

    auto entry = *executable.entry_point();
    std::uint64_t dyld_image_info = 0;
    if (dyld) {
        const auto slide = find_dyld_slide(
            memory, image_range(*dyld), image_range(executable).end);
        const auto signature = platform_signature(*dyld, dyld_path);
        static_cast<void>(map_image(memory, mappings, *dyld, slide, false,
            signature ? signature->covered_bytes : 0));
        entry = checked_add(*dyld->entry_point(), slide);
        for (const auto& segment : dyld->segments()) {
            const auto info = std::ranges::find(segment.sections, "__all_image_info",
                &MachSection64::name);
            if (info != segment.sections.end()) {
                dyld_image_info = checked_add(info->address, slide);
                break;
            }
        }
    }
    if ((entry & 3U) != 0U ||
        !memory.accessible(entry, 4U, MemoryPermission::Execute))
        throw std::runtime_error {
            "ARM64 entry point is outside executable memory"
        };

    const auto stack_pointer = populate_stack(memory, stack, request,
        dyld ? std::optional { main_header } : std::nullopt);
    mappings.commit();
    return { entry, stack_pointer, main_header,
        executable.uuid().value_or(std::array<std::byte, 16> { }),
        std::move(signed_code), dyld_image_info };
}

} // namespace ilemu
