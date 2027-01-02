// SPDX-License-Identifier: GPL-3.0-or-later
//
// Parse ARM Mach-O images, sections, symbols, relocations and
// embedded entitlements.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/EXTERNAL_HEADERS/mach-o/loader.h

#include "foundation/macho.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/host_process_image.hpp"
#include "dyld_cache_local_symbols.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <list>
#include <mutex>
#include <span>
#include <sstream>
#include <stdexcept>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "foundation/file_page_cache.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t mh_magic = 0xfeedfaceU;
    constexpr std::uint32_t mh_magic_64 = 0xfeedfacfU;
    constexpr std::uint32_t fat_magic = 0xcafebabeU;
    constexpr std::uint32_t fat_magic_64 = 0xcafebabfU;
    constexpr auto cpu_type_arm = arm_mach_cpu_type;
    constexpr auto cpu_type_arm64 = arm64_mach_cpu_type;
    constexpr std::uint32_t cpu_subtype_arm64_v8 = 1U;
    constexpr std::uint32_t cpu_subtype_mask = 0x00ffffffU;
    constexpr std::uint32_t cpu_subtype_arm_v6 = 6U;
    constexpr std::uint32_t cpu_subtype_arm_v7 = 9U;
    constexpr std::uint32_t cpu_subtype_arm_v7s = 11U;
    constexpr std::uint32_t lc_segment = 0x1;
    constexpr std::uint32_t lc_symtab = 0x2;
    constexpr std::uint32_t lc_dysymtab = 0xb;
    constexpr std::uint32_t lc_thread = 0x4;
    constexpr std::uint32_t lc_unixthread = 0x5;
    constexpr std::uint32_t lc_load_dylib = 0xc;
    constexpr std::uint32_t lc_id_dylib = 0xd;
    constexpr std::uint32_t lc_load_dylinker = 0xe;
    constexpr std::uint32_t lc_id_dylinker = 0xf;
    constexpr std::uint32_t lc_prebound_dylib = 0x10;
    constexpr std::uint32_t lc_load_weak_dylib = 0x80000018U;
    constexpr std::uint32_t lc_reexport_dylib = 0x8000001fU;
    constexpr std::uint32_t lc_lazy_load_dylib = 0x20;
    constexpr std::uint32_t lc_segment_64 = 0x19;
    constexpr std::uint32_t lc_encryption_info = 0x21;
    constexpr std::uint32_t lc_load_upward_dylib = 0x80000023U;
    constexpr std::uint32_t lc_code_signature = 0x1d;
    constexpr std::uint32_t lc_uuid = 0x1b;
    constexpr std::uint32_t lc_function_starts = 0x26;
    constexpr std::uint32_t lc_main = 0x80000028U;
    constexpr std::uint32_t arm_thread_state = 1;
    constexpr std::uint32_t arm_thread_state64 = 6;
    constexpr std::uint32_t section_type_mask = 0xff;
    constexpr std::uint32_t s_symbol_stubs = 0x8;
    constexpr std::uint32_t indirect_symbol_local = 0x80000000U;
    constexpr std::uint32_t indirect_symbol_abs = 0x40000000U;
    constexpr std::uint32_t code_signature_super_blob_magic = 0xfade0cc0U;
    constexpr std::uint32_t code_signature_entitlements_magic = 0xfade7171U;
    constexpr std::uint32_t code_signature_entitlements_slot = 5U;
    constexpr std::size_t maximum_function_starts = 65'536U;

    std::uint32_t read_u32(std::span<const std::byte> bytes, std::size_t offset)
    {
        if (offset > bytes.size() || bytes.size() - offset < 4) {
            throw std::runtime_error { "truncated Mach-O integer" };
        }
        return std::to_integer<std::uint32_t>(bytes[offset]) |
               (std::to_integer<std::uint32_t>(bytes[offset + 1]) << 8U) |
               (std::to_integer<std::uint32_t>(bytes[offset + 2]) << 16U) |
               (std::to_integer<std::uint32_t>(bytes[offset + 3]) << 24U);
    }

    std::int32_t read_i32(std::span<const std::byte> bytes, std::size_t offset)
    {
        return static_cast<std::int32_t>(read_u32(bytes, offset));
    }

    std::uint64_t read_u64(std::span<const std::byte> bytes, std::size_t offset)
    {
        return static_cast<std::uint64_t>(read_u32(bytes, offset)) |
               (static_cast<std::uint64_t>(read_u32(bytes, offset + 4U))
                   << 32U);
    }

    std::optional<std::uint32_t> read_be_u32(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        if (offset > bytes.size() || bytes.size() - offset < 4U)
            return std::nullopt;
        return (std::to_integer<std::uint32_t>(bytes[offset]) << 24U) |
               (std::to_integer<std::uint32_t>(bytes[offset + 1U]) << 16U) |
               (std::to_integer<std::uint32_t>(bytes[offset + 2U]) << 8U) |
               std::to_integer<std::uint32_t>(bytes[offset + 3U]);
    }

    std::uint64_t read_fat_slice_field(std::span<const std::byte> bytes,
        std::size_t offset, bool wide)
    {
        const auto high_or_value = read_be_u32(bytes, offset).value();
        if (!wide)
            return high_or_value;
        return (static_cast<std::uint64_t>(high_or_value) << 32U) |
            read_be_u32(bytes, offset + 4U).value();
    }

    bool supported_arm64_subtype(std::uint32_t subtype)
    {
        return (subtype & cpu_subtype_mask) <= cpu_subtype_arm64_v8;
    }

    enum class FatGrade { Unsupported, Generic, Compatible, Preferred };

    FatGrade grade_arm32_fat_subtype(
        ArmArchitectureVersion architecture, std::uint32_t subtype)
    {
        switch (architecture) {
        case ArmArchitectureVersion::Armv8:
            subtype &= cpu_subtype_mask;
            if (subtype == cpu_subtype_arm_v7s)
                return FatGrade::Preferred;
            if (subtype == cpu_subtype_arm_v7)
                return FatGrade::Compatible;
            break;
        case ArmArchitectureVersion::Armv7:
            subtype &= 0xffU;
            if (subtype == cpu_subtype_arm_v7)
                return FatGrade::Preferred;
            if (subtype == cpu_subtype_arm_v6)
                return FatGrade::Compatible;
            break;
        case ArmArchitectureVersion::Armv6K:
            subtype &= 0xffU;
            if (subtype == cpu_subtype_arm_v6)
                return FatGrade::Preferred;
            break;
        }
        return subtype == 0 ? FatGrade::Generic : FatGrade::Unsupported;
    }

    std::pair<std::size_t, std::size_t> arm64_fat_slice(
        std::span<const std::byte> container, bool wide)
    {
        constexpr std::size_t fat_header_size = 8U;
        const auto architecture_count = read_be_u32(container, 4U);
        const auto record_size = wide ? 32U : 20U;
        if (!architecture_count ||
            *architecture_count >
                (container.size() - fat_header_size) / record_size) {
            throw std::runtime_error { "truncated FAT Mach-O header" };
        }

        std::optional<std::pair<std::size_t, std::size_t>> compatible;
        for (std::size_t index = 0; index < *architecture_count; ++index) {
            const auto record = fat_header_size + index * record_size;
            if (read_be_u32(container, record) != cpu_type_arm64)
                continue;
            const auto subtype = read_be_u32(container, record + 4U).value();
            if (!supported_arm64_subtype(subtype))
                continue;
            const auto offset =
                read_fat_slice_field(container, record + 8U, wide);
            const auto size =
                read_fat_slice_field(container, record + (wide ? 16U : 12U),
                    wide);
            if (offset > container.size() || size > container.size() - offset)
                continue;
            const std::pair slice { static_cast<std::size_t>(offset),
                static_cast<std::size_t>(size) };
            if ((subtype & cpu_subtype_mask) == cpu_subtype_arm64_v8)
                return slice;
            if (!compatible)
                compatible = slice;
        }
        if (!compatible) {
            throw std::runtime_error {
                "FAT Mach-O has no compatible ARM64 slice"
            };
        }
        return *compatible;
    }

    std::vector<std::byte> extract_code_signature_entitlements(
        std::span<const std::byte> image, std::uint32_t signature_offset,
        std::uint32_t signature_size)
    {
        constexpr std::size_t super_blob_header_size = 12U;
        constexpr std::size_t blob_index_size = 8U;
        constexpr std::size_t generic_blob_header_size = 8U;
        if (signature_offset > image.size() ||
            signature_size > image.size() - signature_offset)
            return { };
        const auto signature = image.subspan(signature_offset, signature_size);
        const auto magic = read_be_u32(signature, 0U);
        const auto encoded_size = read_be_u32(signature, 4U);
        const auto blob_count = read_be_u32(signature, 8U);
        if (!magic || !encoded_size || !blob_count ||
            *magic != code_signature_super_blob_magic ||
            *encoded_size < super_blob_header_size ||
            *encoded_size > signature.size() ||
            *blob_count >
                (*encoded_size - super_blob_header_size) / blob_index_size) {
            return { };
        }
        const auto super_blob = signature.first(*encoded_size);
        for (std::uint32_t index = 0; index < *blob_count; ++index) {
            const auto entry_offset =
                super_blob_header_size + index * blob_index_size;
            const auto type = read_be_u32(super_blob, entry_offset);
            const auto blob_offset = read_be_u32(super_blob, entry_offset + 4U);
            if (!type || !blob_offset ||
                *type != code_signature_entitlements_slot) {
                continue;
            }
            const auto blob_header_offset =
                static_cast<std::size_t>(*blob_offset);
            const auto blob_magic = read_be_u32(super_blob, blob_header_offset);
            const auto blob_size =
                read_be_u32(super_blob, blob_header_offset + 4U);
            if (!blob_magic || !blob_size ||
                *blob_magic != code_signature_entitlements_magic ||
                *blob_size < generic_blob_header_size ||
                blob_header_offset > super_blob.size() ||
                *blob_size > super_blob.size() - blob_header_offset) {
                return { };
            }
            const auto payload = super_blob.subspan(
                blob_header_offset + generic_blob_header_size,
                *blob_size - generic_blob_header_size);
            return { payload.begin(), payload.end() };
        }
        return { };
    }

    template <typename Segment>
    std::optional<std::size_t> vm_file_offset(std::span<const Segment> segments,
        decltype(Segment::vm_address) address, std::size_t required_size)
    {
        for (const auto& segment : segments) {
            if (address < segment.vm_address ||
                address - segment.vm_address >= segment.file_size) {
                continue;
            }
            const auto delta = address - segment.vm_address;
            if (required_size > segment.file_size - delta)
                return std::nullopt;
            return static_cast<std::size_t>(segment.file_offset) + delta;
        }
        return std::nullopt;
    }

    template <typename Segment>
    std::optional<decltype(Segment::vm_address)> vm_address_for_file_offset(
        const std::vector<Segment>& segments, std::uint64_t file_offset)
    {
        using Address = decltype(Segment::vm_address);
        for (const auto& segment : segments) {
            const auto segment_file_offset =
                static_cast<std::uint64_t>(segment.file_offset);
            const auto segment_file_size =
                static_cast<std::uint64_t>(segment.file_size);
            if (file_offset < segment_file_offset ||
                file_offset - segment_file_offset >= segment_file_size) {
                continue;
            }
            const auto delta = file_offset - segment_file_offset;
            if (delta > std::numeric_limits<Address>::max() -
                            segment.vm_address)
                return std::nullopt;
            return static_cast<Address>(segment.vm_address + delta);
        }
        return std::nullopt;
    }

    std::optional<std::string_view> vm_c_string(
        std::span<const std::byte> bytes, std::span<const MachSegment> segments,
        std::uint32_t address)
    {
        const auto offset = vm_file_offset(segments, address, 1U);
        if (!offset || *offset >= bytes.size())
            return std::nullopt;
        auto end = *offset;
        while (end < bytes.size() && bytes[end] != std::byte { 0 })
            ++end;
        if (end == bytes.size())
            return std::nullopt;
        return std::string_view {
            reinterpret_cast<const char*>(bytes.data() + *offset), end - *offset
        };
    }

    std::string fixed_string(std::span<const std::byte> bytes,
        std::size_t offset, std::size_t length)
    {
        if (offset > bytes.size() || bytes.size() - offset < length) {
            throw std::runtime_error { "truncated Mach-O string" };
        }
        std::size_t actual = 0;
        while (actual < length && bytes[offset + actual] != std::byte { 0 }) {
            ++actual;
        }
        return std::string {
            reinterpret_cast<const char*>(bytes.data() + offset), actual
        };
    }

    std::string command_string(std::span<const std::byte> bytes,
        std::size_t command_offset, std::uint32_t command_size,
        std::uint32_t string_offset)
    {
        if (string_offset >= command_size) {
            throw std::runtime_error {
                "invalid Mach-O load-command string offset"
            };
        }
        const auto start = command_offset + string_offset;
        const auto end = command_offset + command_size;
        std::size_t cursor = start;
        while (cursor < end && bytes[cursor] != std::byte { 0 }) {
            ++cursor;
        }
        if (cursor == end) {
            throw std::runtime_error {
                "unterminated Mach-O load-command string"
            };
        }
        return std::string {
            reinterpret_cast<const char*>(bytes.data() + start), cursor - start
        };
    }

    std::string table_string(std::span<const std::byte> bytes,
        std::uint32_t table_offset, std::uint32_t table_size,
        std::uint32_t string_offset)
    {
        if (string_offset >= table_size || table_offset > bytes.size() ||
            table_size > bytes.size() - table_offset) {
            throw std::runtime_error { "invalid Mach-O string-table offset" };
        }
        const auto start =
            static_cast<std::size_t>(table_offset) + string_offset;
        const auto end = static_cast<std::size_t>(table_offset) + table_size;
        std::size_t cursor = start;
        while (cursor < end && bytes[cursor] != std::byte { 0 }) {
            ++cursor;
        }
        if (cursor == end) {
            throw std::runtime_error { "unterminated Mach-O symbol name" };
        }
        return std::string {
            reinterpret_cast<const char*>(bytes.data() + start), cursor - start
        };
    }

    template <typename Symbol = MachSymbol>
    Symbol read_symbol(std::span<const std::byte> entry,
        std::span<const std::byte> strings)
    {
        Symbol result;
        const auto name_offset = read_u32(entry, 0U);
        if (name_offset != 0U)
            result.name = table_string(strings, 0U,
                static_cast<std::uint32_t>(strings.size()), name_offset);
        result.type = std::to_integer<std::uint8_t>(entry[4]);
        result.section = std::to_integer<std::uint8_t>(entry[5]);
        result.description = static_cast<std::uint16_t>(
            std::to_integer<std::uint16_t>(entry[6]) |
            (std::to_integer<std::uint16_t>(entry[7]) << 8U));
        if constexpr (sizeof(result.value) == sizeof(std::uint64_t))
            result.value = read_u64(entry, 8U);
        else
            result.value = read_u32(entry, 8U);
        return result;
    }

    bool is_dylib_command(std::uint32_t command)
    {
        return command == lc_load_dylib || command == lc_id_dylib ||
               command == lc_load_weak_dylib || command == lc_reexport_dylib ||
               command == lc_lazy_load_dylib || command == lc_load_upward_dylib;
    }

    MemoryPermission vm_protection(std::int32_t protection)
    {
        MemoryPermission result = MemoryPermission::None;
        if ((protection & 1) != 0)
            result |= MemoryPermission::Read;
        if ((protection & 2) != 0)
            result |= MemoryPermission::Write;
        if ((protection & 4) != 0)
            result |= MemoryPermission::Execute;
        return result;
    }

    std::uint32_t align_down(std::uint32_t value)
    {
        return value & ~(AddressSpace::page_size - 1U);
    }

    std::uint32_t align_up(std::uint64_t value)
    {
        const auto aligned =
            (value + AddressSpace::page_size - 1U) &
            ~(static_cast<std::uint64_t>(AddressSpace::page_size) - 1U);
        if (aligned > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error {
                "Mach-O mapping exceeds 32-bit address space"
            };
        }
        return static_cast<std::uint32_t>(aligned);
    }

    void decode_function_starts(std::span<const std::byte> bytes,
        std::uint32_t data_offset, std::uint32_t data_size,
        std::span<const MachSegment> segments,
        std::vector<std::uint32_t>& starts)
    {
        if (data_offset > bytes.size() ||
            data_size > bytes.size() - data_offset) {
            return;
        }

        std::optional<std::uint32_t> text_address;
        for (const auto& segment : segments) {
            if (segment.name == "__TEXT") {
                text_address = segment.vm_address;
                break;
            }
        }
        if (!text_address && !segments.empty()) {
            text_address = segments.front().vm_address;
        }
        if (!text_address)
            return;

        const auto data_end = static_cast<std::size_t>(data_offset) + data_size;
        std::size_t cursor = data_offset;
        std::uint64_t address = *text_address;
        std::vector<std::uint32_t> decoded;
        decoded.reserve(
            std::min<std::size_t>(data_size, maximum_function_starts));
        bool terminated = false;
        while (cursor < data_end && decoded.size() < maximum_function_starts) {
            std::uint64_t delta = 0;
            bool complete = false;
            for (unsigned byte_index = 0; byte_index < 10U && cursor < data_end;
                ++byte_index) {
                const auto value =
                    std::to_integer<std::uint8_t>(bytes[cursor++]);
                const auto payload = static_cast<std::uint64_t>(value & 0x7fU);
                if (byte_index == 9U && payload > 1U)
                    return;
                delta |= payload << (byte_index * 7U);
                if ((value & 0x80U) == 0U) {
                    complete = true;
                    break;
                }
                if (byte_index == 9U)
                    return;
            }
            if (!complete)
                return;
            if (delta == 0U) {
                terminated = true;
                break;
            }
            if (address > std::numeric_limits<std::uint32_t>::max() - delta) {
                return;
            }
            address += delta;
            decoded.push_back(static_cast<std::uint32_t>(address));
        }
        // The cap itself is a valid bounded result: once the maximum trusted
        // starts are decoded, do not scan an untrusted tail merely to find its
        // terminator.
        if (!terminated && decoded.size() != maximum_function_starts)
            return;
        starts = std::move(decoded);
    }

    struct ScopedFileDescriptor {
        int value { -1 };

        ScopedFileDescriptor() = default;

        ~ScopedFileDescriptor()
        {
            if (value >= 0)
                static_cast<void>(::close(value));
        }

        ScopedFileDescriptor(const ScopedFileDescriptor&) = delete;
        ScopedFileDescriptor& operator=(const ScopedFileDescriptor&) = delete;
    };

    GuestFileGeneration file_generation_from_stat(const struct stat& file_stat)
    {
        return GuestFileGeneration { static_cast<std::uint64_t>(
                                         file_stat.st_dev),
            static_cast<std::uint64_t>(file_stat.st_ino),
            static_cast<std::uint64_t>(file_stat.st_size),
            static_cast<std::int64_t>(file_stat.st_mtim.tv_sec),
            static_cast<std::int64_t>(file_stat.st_mtim.tv_nsec),
            static_cast<std::int64_t>(file_stat.st_ctim.tv_sec),
            static_cast<std::int64_t>(file_stat.st_ctim.tv_nsec) };
    }

    constexpr std::uint64_t mapped_snapshot_threshold = 128U * 1024U;

    // Runtime standalone images only. Keep the unslid value immutable and
    // copy it outside the lock: each process slides its own symbols/segments.
    struct ParsedImages {
        struct Entry {
            std::uint64_t architecture;
            std::shared_ptr<const MachOImage> image;
            std::uint64_t heap;
            std::uint64_t mapped;
        };
        struct Segment {
            std::size_t capacity;
            std::uint64_t mapped_budget;
            std::list<Entry> recent {};
            std::uint64_t heap {};
            std::uint64_t mapped {};

            void retire(std::list<Entry>::iterator it, std::list<Entry>& retired)
            {
                heap -= it->heap;
                mapped -= it->mapped;
                retired.splice(retired.end(), recent, it);
            }
        };
        static constexpr std::uint64_t mib = 1024U * 1024U;
        static constexpr std::uint64_t heap_budget = 16 * mib; // Per segment.
        std::mutex mutex;
        Segment regular { 64, 64 * mib };
        Segment large { 6, 128 * mib };
        // Daemons commonly exec once per boot. Remember their identities
        // without retaining a second copy of every symbol and section. Dyld
        // and libraries stay eligible on the first parse.
        std::array<ContentIdentity, 256> recent_executables {};
        std::size_t next_executable {};

        bool admit(const MachOImage& image)
        {
            constexpr std::uint32_t mh_execute = 2;
            if (image.file_type() != mh_execute)
                return true;
            std::lock_guard lock { mutex };
            if (std::ranges::find(recent_executables, image.content_identity()) !=
                recent_executables.end())
                return true;
            recent_executables[next_executable] = image.content_identity();
            next_executable = (next_executable + 1) % recent_executables.size();
            return false;
        }

        // Route by the opened container, including for selected FAT slices.
        Segment& segment(const GuestFileGeneration& generation)
        {
            return generation.file_size <= 4 * mib ? regular : large;
        }

        std::shared_ptr<const MachOImage> find(const std::filesystem::path& path,
            const GuestFileGeneration& generation, std::uint64_t architecture,
            const ContentIdentity& identity)
        {
            std::lock_guard lock { mutex };
            auto& recent = segment(generation).recent;
            for (auto it = recent.begin(); it != recent.end(); ++it) {
                const auto& image = *it->image;
                if (it->architecture == architecture && image.file_generation() == generation &&
                    image.path().native() == path.native() &&
                    image.content_identity() == identity) {
                    recent.splice(recent.begin(), recent, it);
                    return it->image;
                }
            }
            return {};
        }

        void insert(const MachOImage& image, std::uint64_t architecture,
            std::uint64_t heap, std::uint64_t mapped)
        {
            if (!image.file_generation())
                return;
            auto& target = segment(*image.file_generation());
            if (heap > heap_budget || mapped > target.mapped_budget)
                return;
            auto copy = std::make_shared<const MachOImage>(image);
            std::list<Entry> retired;
            std::lock_guard lock { mutex };
            // A replacement may have crossed the size threshold.
            for (auto* tier : { &regular, &large }) {
                for (auto it = tier->recent.begin(); it != tier->recent.end(); ++it) {
                    if (it->architecture == architecture &&
                        it->image->path().native() == image.path().native()) {
                        tier->retire(it, retired);
                        break;
                    }
                }
            }
            target.recent.push_front({ architecture, std::move(copy), heap, mapped });
            target.heap += heap;
            target.mapped += mapped;
            while (target.recent.size() > target.capacity || target.heap > heap_budget ||
                   target.mapped > target.mapped_budget)
                target.retire(std::prev(target.recent.end()), retired);
        }
    };

    ParsedImages parsed_images;

    // Standalone ARM64 images are never slid in place. Keep a bounded set of
    // immutable containers and their parsed slices, shared by all tasks.
    struct ParsedArm64Images {
        struct Entry {
            GuestFileGeneration generation;
            std::shared_ptr<const MachOImage64> image;
        };
        std::mutex mutex;
        std::list<Entry> recent;
        std::uint64_t bytes {};

        std::shared_ptr<const MachOImage64> find(const std::filesystem::path& path,
            const GuestFileGeneration& generation)
        {
            const std::lock_guard lock { mutex };
            for (auto it = recent.begin(); it != recent.end(); ++it) {
                if (it->generation == generation && it->image->path().native() == path.native()) {
                    recent.splice(recent.begin(), recent, it);
                    return it->image;
                }
            }
            return {};
        }

        void insert(const GuestFileGeneration& generation,
            const std::shared_ptr<const MachOImage64>& image)
        {
            constexpr auto budget = 64U * 1024U * 1024U;
            if (generation.file_size > budget)
                return;
            std::list<Entry> retired;
            const std::lock_guard lock { mutex };
            for (auto it = recent.begin(); it != recent.end(); ++it) {
                if (it->image->path().native() == image->path().native()) {
                    bytes -= it->generation.file_size;
                    retired.splice(retired.end(), recent, it);
                    break;
                }
            }
            recent.push_front({ generation, image });
            bytes += generation.file_size;
            while (recent.size() > 32 || bytes > budget) {
                bytes -= recent.back().generation.file_size;
                retired.splice(retired.end(), recent, std::prev(recent.end()));
            }
        }
    };

    ParsedArm64Images parsed_arm64_images;

    bool valid_segment_range(const MachSegment& segment, std::size_t size)
    {
        return segment.file_size <= segment.vm_size && segment.file_offset <= size &&
               segment.file_size <= size - segment.file_offset;
    }

    std::shared_ptr<const std::vector<std::byte>> read_file_snapshot(
        const std::filesystem::path& path,
        std::optional<GuestFileGeneration>& generation,
        std::optional<ContentIdentity>& known_identity,
        std::uint64_t architecture_key = 0U,
        ImmutableSnapshotKind snapshot_kind = ImmutableSnapshotKind::RuntimeHot,
        std::optional<ContentIdentity>* cached_container = nullptr,
        std::shared_ptr<const ImmutableFileView>* mapped_view = nullptr,
        std::shared_ptr<const MachOImage>* parsed = nullptr,
        std::optional<GuestFileGeneration> expected_generation = std::nullopt,
        std::shared_ptr<const MachOImage64>* parsed64 = nullptr)
    {
        ScopedFileDescriptor input;
        std::shared_ptr<const std::vector<std::byte>> image_bytes;
        do {
            input.value = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        } while (input.value < 0 && errno == EINTR);
        if (input.value < 0) {
            throw std::runtime_error { "cannot open Mach-O: " + path.string() };
        }
        struct stat file_stat { };
        if (::fstat(input.value, &file_stat) != 0 ||
            !S_ISREG(file_stat.st_mode) || file_stat.st_size < 0 ||
            static_cast<std::uintmax_t>(file_stat.st_size) >
                std::numeric_limits<std::size_t>::max()) {
            throw std::runtime_error { "cannot determine Mach-O size: " +
                                       path.string() };
        }
        generation = file_generation_from_stat(file_stat);
        if (parsed64) {
            *parsed64 = parsed_arm64_images.find(path, *generation);
            if (*parsed64) {
                if (file_descriptor_generation(input.value) != generation)
                    throw std::runtime_error { "Mach-O changed while reading: " + path.string() };
                return {};
            }
        }
        // Validate a catalog hint against the opened descriptor. A pathname
        // replacement between catalog lookup and open invalidates the hint.
        if ((expected_generation && generation != expected_generation) ||
            (parsed && !expected_generation))
            known_identity.reset();
        if (!known_identity && cached_container) {
            *cached_container = cached_file_identity(path, *generation);
            known_identity = *cached_container;
        }
        if (parsed && known_identity) {
            *parsed = parsed_images.find(path, *generation, architecture_key, *known_identity);
            if (*parsed) {
                if (file_descriptor_generation(input.value) != generation)
                    throw std::runtime_error { "Mach-O changed while reading: " + path.string() };
                return {};
            }
        }
        // Probe the same pinned descriptor before allocating a whole snapshot.
        // A script may be arbitrarily large, even when its directive is short.
        std::array<std::byte, InterpreterScript::maximum_line> prefix {};
        std::size_t received = 0;
        if (parsed) {
            const auto length = std::min(prefix.size(), static_cast<std::size_t>(file_stat.st_size));
            while (received < length) {
                const auto count = ::pread(input.value, prefix.data() + received,
                    length - received, static_cast<off_t>(received));
                if (count < 0 && errno == EINTR)
                    continue;
                if (count <= 0)
                    throw std::runtime_error { "failed to read Mach-O: " + path.string() };
                received += static_cast<std::size_t>(count);
            }
            if (received >= 2 && prefix[0] == std::byte { '#' } && prefix[1] == std::byte { '!' }) {
                if (file_descriptor_generation(input.value) != generation)
                    throw std::runtime_error { "script changed while reading: " + path.string() };
                throw InterpreterScript { std::string {
                    reinterpret_cast<const char*>(prefix.data()), received } };
            }
        }
        if (known_identity && mapped_view && generation->file_size >= mapped_snapshot_threshold) {
            // A FAT identity covers the container, never the selected slice.
            const auto magic = read_be_u32(prefix, 0U);
            if (magic != fat_magic && magic != fat_magic_64) {
                *mapped_view = ImmutableFileView::open(path, *generation,
                    *known_identity, generation->file_size);
                if (!*mapped_view)
                    *mapped_view = ImmutableFileView::snapshot(*generation, *known_identity);
            }
        }
        if (known_identity && !(mapped_view && *mapped_view)) {
            image_bytes = find_immutable_snapshot(*generation,
                *known_identity, static_cast<std::uint64_t>(file_stat.st_size),
                architecture_key, snapshot_kind);
        }
        if (!image_bytes && !(mapped_view && *mapped_view)) {
            auto loaded_bytes = std::make_shared<std::vector<std::byte>>(
                static_cast<std::size_t>(file_stat.st_size));
            std::copy_n(prefix.begin(), received, loaded_bytes->begin());
            while (received < loaded_bytes->size()) {
                const auto remaining = loaded_bytes->size() - received;
                const auto requested =
                    std::min<std::size_t>(remaining, 64U * 1024U);
                ssize_t count = -1;
                do {
                    count =
                        ::pread(input.value, loaded_bytes->data() + received,
                            requested, static_cast<off_t>(received));
                } while (count < 0 && errno == EINTR);
                if (count <= 0) {
                    throw std::runtime_error { "failed to read Mach-O: " +
                                               path.string() };
                }
                received += static_cast<std::size_t>(count);
            }
            image_bytes = std::move(loaded_bytes);
        }
        struct stat final_file_stat { };
        if (::fstat(input.value, &final_file_stat) != 0 ||
            file_generation_from_stat(final_file_stat) !=
                *generation) {
            throw std::runtime_error { "Mach-O changed while reading: " +
                                       path.string() };
        }
        return image_bytes;
    }

    bool read_architecture_probe(
        int fd, off_t offset, std::span<std::byte> bytes)
    {
        while (!bytes.empty()) {
            const auto count = ::pread(fd, bytes.data(), bytes.size(), offset);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                return false;
            offset += count;
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        }
        return true;
    }

    template <typename Supports>
    bool probe_macho_architecture(const std::filesystem::path& path,
        std::uint32_t thin_magic, std::uint32_t cpu_type, bool allow_wide_fat,
        std::uint64_t target, Supports supports_subtype)
    {
        constexpr std::uint64_t fat_header_size = 8U;
        ScopedFileDescriptor input;
        do {
            input.value =
                ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        } while (input.value < 0 && errno == EINTR);
        struct stat file_stat { };
        if (input.value < 0 || ::fstat(input.value, &file_stat) != 0 ||
            !S_ISREG(file_stat.st_mode) || file_stat.st_size < 12)
            return false;

        // Cache only complete probes. A transient pread error must not
        // become a negative architecture decision for the entire generation.
        struct Probe {
            GuestFileGeneration generation;
            std::uint64_t target;
            bool supported;
        };
        static std::mutex mutex;
        static std::array<std::optional<Probe>, 256> probes;
        const auto generation = file_generation_from_stat(file_stat);
        // Each template instantiation has a distinct CPU/subtype predicate.
        // Collisions only evict a hint, never substitute a different file.
        auto& slot = probes[(generation.inode ^ generation.device ^ target) % probes.size()];
        {
            const std::lock_guard lock { mutex };
            if (slot && slot->target == target && slot->generation == generation)
                return slot->supported;
        }
        const auto result = [&]() -> std::optional<bool> {
            std::array<std::byte, 12> header;
            if (!read_architecture_probe(input.value, 0, header))
                return std::nullopt;
            if (read_u32(header, 0U) == thin_magic)
                return read_u32(header, 4U) == cpu_type &&
                       supports_subtype(read_u32(header, 8U), false);

            const auto magic = read_be_u32(header, 0U);
            const auto wide_fat = allow_wide_fat && magic == fat_magic_64;
            if (magic != fat_magic && !wide_fat)
                return false;
            const auto count = read_be_u32(header, 4U).value();
            const auto record_size = wide_fat ? 32U : 20U;
            if (count >
                (static_cast<std::uint64_t>(file_stat.st_size) - fat_header_size) /
                    record_size)
                return false;
            std::array<std::byte, 8> architecture;
            for (std::uint64_t index = 0; index < count; ++index) {
                const auto record =
                    static_cast<off_t>(fat_header_size + index * record_size);
                if (!read_architecture_probe(input.value, record, architecture))
                    return std::nullopt;
                if (read_be_u32(architecture, 0U) == cpu_type &&
                    supports_subtype(read_be_u32(architecture, 4U).value(), true))
                    return true;
            }
            return false;
        }();
        if (!result || file_descriptor_generation(input.value) != generation)
            return false;
        const std::lock_guard lock { mutex };
        slot = Probe { generation, target, *result };
        return *result;
    }

    MachSegment64 read_segment64(std::span<const std::byte> command,
        std::size_t file_size, bool cache_image)
    {
        constexpr std::size_t header_size = 72U;
        constexpr std::size_t section_size = 80U;
        if (command.size() < header_size)
            throw std::runtime_error { "truncated LC_SEGMENT_64" };
        MachSegment64 segment;
        segment.name = fixed_string(command, 8U, 16U);
        segment.vm_address = read_u64(command, 24U);
        segment.vm_size = read_u64(command, 32U);
        segment.file_offset = read_u64(command, 40U);
        segment.file_size = read_u64(command, 48U);
        segment.max_protection = read_i32(command, 56U);
        segment.initial_protection = read_i32(command, 60U);
        const auto section_count = read_u32(command, 64U);
        segment.flags = read_u32(command, 68U);
        if (section_count > (command.size() - header_size) / section_size)
            throw std::runtime_error { "truncated LC_SEGMENT_64 sections" };
        if (segment.file_offset > file_size ||
            segment.file_size > segment.vm_size ||
            segment.vm_size > std::numeric_limits<std::uint64_t>::max() -
                                  segment.vm_address) {
            throw std::runtime_error { "invalid LC_SEGMENT_64 range" };
        }
        const auto available = file_size - segment.file_offset;
        if (segment.file_size > available) {
            if (!cache_image || segment.name != "__LINKEDIT")
                throw std::runtime_error { "invalid LC_SEGMENT_64 file range" };
            // A legacy cache can declare a shared __LINKEDIT VM range that
            // extends beyond the file. Individual tables still need to fit
            // in the present bytes.
            segment.file_size = available;
        }
        segment.sections.reserve(section_count);
        for (std::size_t index = 0; index < section_count; ++index) {
            const auto raw = command.subspan(
                header_size + index * section_size, section_size);
            MachSection64 section;
            section.name = fixed_string(raw, 0U, 16U);
            section.segment = fixed_string(raw, 16U, 16U);
            section.address = read_u64(raw, 32U);
            section.size = read_u64(raw, 40U);
            section.file_offset = read_u32(raw, 48U);
            section.flags = read_u32(raw, 64U);
            section.reserved1 = read_u32(raw, 68U);
            section.reserved2 = read_u32(raw, 72U);
            section.reserved3 = read_u32(raw, 76U);
            if (section.size > std::numeric_limits<std::uint64_t>::max() -
                                   section.address)
                throw std::runtime_error { "invalid section_64 range" };
            segment.sections.push_back(std::move(section));
        }
        return segment;
    }

    void read_symbols64(std::span<const std::byte> bytes,
        std::span<const std::byte> command, std::vector<MachSymbol64>& symbols)
    {
        constexpr std::size_t record_size = 16U;
        if (command.size() < 24U)
            throw std::runtime_error { "truncated LC_SYMTAB" };
        const auto symbol_offset = read_u32(command, 8U);
        const auto symbol_count = read_u32(command, 12U);
        const auto string_offset = read_u32(command, 16U);
        const auto string_size = read_u32(command, 20U);
        if (symbol_offset > bytes.size() ||
            symbol_count > (bytes.size() - symbol_offset) / record_size ||
            string_offset > bytes.size() ||
            string_size > bytes.size() - string_offset)
            throw std::runtime_error { "LC_SYMTAB points outside the Mach-O" };
        const auto strings = bytes.subspan(string_offset, string_size);
        symbols.reserve(symbol_count);
        for (std::size_t index = 0; index < symbol_count; ++index) {
            const auto record = bytes.subspan(
                symbol_offset + index * record_size, record_size);
            symbols.push_back(read_symbol<MachSymbol64>(record, strings));
        }
    }

    void read_thread64(std::span<const std::byte> command,
        std::optional<std::uint64_t>& pc, std::optional<std::uint64_t>& sp)
    {
        auto state = command.subspan(8U);
        while (!state.empty()) {
            constexpr std::size_t state_header_size = 8U;
            if (state.size() < state_header_size)
                throw std::runtime_error { "truncated ARM64 thread command" };
            const auto flavor = read_u32(state, 0U);
            const auto count = read_u32(state, 4U);
            if (count > (state.size() - state_header_size) / 4U)
                throw std::runtime_error { "truncated ARM64 thread state" };
            if (flavor == arm_thread_state64) {
                constexpr std::uint32_t arm_thread_state64_count = 68U;
                if (count != arm_thread_state64_count)
                    throw std::runtime_error { "invalid ARM_THREAD_STATE64" };
                sp = read_u64(state, state_header_size + 31U * 8U);
                pc = read_u64(state, state_header_size + 32U * 8U);
            }
            state = state.subspan(state_header_size +
                static_cast<std::size_t>(count) * 4U);
        }
    }

} // namespace

// Loader-only fast path. Probe the LRU before opening so cold misses still
// use the parser's single descriptor for script detection and snapshotting.
// A catalog generation is a hint until checked against the opened vnode.
std::shared_ptr<const MachOImage> cached_process_image(const std::filesystem::path& path,
    ArmArchitectureVersion architecture, const GuestFileGeneration& generation,
    const ContentIdentity& identity)
{
    auto image = parsed_images.find(path, generation,
        static_cast<std::uint64_t>(architecture), identity);
    if (!image)
        return {};
    ScopedFileDescriptor input;
    do {
        input.value = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    } while (input.value < 0 && errno == EINTR);
    if (input.value < 0 || file_descriptor_generation(input.value) != generation)
        return {};
    return image;
}

bool MachOImage64::supports(const std::filesystem::path& path)
{
    return probe_macho_architecture(path, mh_magic_64, cpu_type_arm64, true, 0,
        [](std::uint32_t subtype, bool) {
            return supported_arm64_subtype(subtype);
        });
}

bool MachOImage::supports_arm32(
    const std::filesystem::path& path, ArmArchitectureVersion architecture)
{
    const auto armv8_compatibility =
        architecture == ArmArchitectureVersion::Armv8;
    return probe_macho_architecture(path, mh_magic, cpu_type_arm,
        armv8_compatibility, static_cast<std::uint64_t>(architecture),
        [&](std::uint32_t subtype, bool fat) {
            return (!fat && !armv8_compatibility) ||
                   grade_arm32_fat_subtype(architecture, subtype) !=
                       FatGrade::Unsupported;
        });
}

struct MachOImage64::SignatureCache {
    std::once_flag once;
    std::optional<CodeSignature> result;
};

std::shared_ptr<const MachOImage64> MachOImage::cached_arm64(const std::filesystem::path& path)
{
    MachOImage64 image;
    image.path_ = path;
    std::optional<GuestFileGeneration> generation;
    std::optional<ContentIdentity> identity;
    std::shared_ptr<const MachOImage64> cached;
    image.bytes_ = read_file_snapshot(path, generation, identity, cpu_type_arm64,
        ImmutableSnapshotKind::RuntimeHot, nullptr, nullptr, nullptr, std::nullopt, &cached);
    if (cached)
        return cached;
    image.slice_size_ = image.bytes_->size();
    image = parse_arm64_image(std::move(image), std::nullopt);
    if (image.code_signature_range_)
        image.signature_cache_ = std::make_shared<MachOImage64::SignatureCache>();
    if (generation->file_size >= guest_memory_page_size) {
        // The pager's identity and offset are container-relative, even for FAT.
        // Publish from the bytes already read, never reopen the guest path
        // for demand faults. Check any pre-existing backing against the
        // exact snapshot used for parsing before trusting its contents.
        auto view = ImmutableFileView::publish(*image.bytes_);
        if (view && std::ranges::equal(view->bytes(), *image.bytes_)) {
            seed_shared_file_identity(path, *generation, view->content_identity());
            image.immutable_file_view_ = std::move(view);
            image.bytes_.reset();
        }
    }
    auto parsed = std::make_shared<const MachOImage64>(std::move(image));
    parsed_arm64_images.insert(*generation, parsed);
    return parsed;
}

MachOImage64 MachOImage::parse_arm64(const std::filesystem::path& path)
{
    return *cached_arm64(path);
}

MachOImage64 MachOImage::parse_arm64_cache_image(
    const std::filesystem::path& path,
    std::shared_ptr<const ImmutableFileView> cache,
    std::uint64_t image_header_offset)
{
    MachOImage64 image;
    image.path_ = path;
    image.immutable_file_view_ = std::move(cache);
    return parse_arm64_image(std::move(image), image_header_offset);
}

MachOImage64 MachOImage::parse_arm64_image(
    MachOImage64 image, std::optional<std::uint64_t> image_header_offset)
{
    const auto container = image.bytes();
    image.slice_size_ = container.size();
    const auto magic = read_be_u32(container, 0U);
    if (!image_header_offset && (magic == fat_magic || magic == fat_magic_64)) {
        image.fat_container_ = true;
        const auto [offset, size] = arm64_fat_slice(
            container, magic == fat_magic_64);
        image.slice_offset_ = offset;
        image.slice_size_ = size;
    }

    constexpr std::size_t header_size = 32U;
    const auto bytes = image.bytes();
    const auto offset = image_header_offset.value_or(0);
    if (offset > bytes.size() || bytes.size() - offset < header_size ||
        read_u32(bytes, offset) != mh_magic_64)
        throw std::runtime_error { "expected a little-endian 64-bit Mach-O: " +
                                   image.path_.string() };
    const auto header = bytes.subspan(static_cast<std::size_t>(offset));
    image.cpu_type_ = read_u32(header, 4U);
    image.cpu_subtype_ = read_u32(header, 8U);
    if (image.cpu_type_ != cpu_type_arm64 ||
        !supported_arm64_subtype(image.cpu_subtype_))
        throw std::runtime_error { "unsupported ARM64 Mach-O architecture: " +
                                   image.path_.string() };
    image.file_type_ = read_u32(header, 12U);
    image.command_count_ = read_u32(header, 16U);
    const auto command_bytes = read_u32(header, 20U);
    image.flags_ = read_u32(header, 24U);
    if (command_bytes > header.size() - header_size)
        throw std::runtime_error { "Mach-O load command area is truncated" };

    std::optional<std::uint64_t> main_entry_offset;
    auto commands = header.subspan(header_size, command_bytes);
    for (std::uint32_t index = 0; index < image.command_count_; ++index) {
        if (commands.size() < 8U)
            throw std::runtime_error { "truncated Mach-O load command header" };
        const auto type = read_u32(commands, 0U);
        const auto size = read_u32(commands, 4U);
        if (size < 8U || size % 8U != 0U || size > commands.size())
            throw std::runtime_error { "invalid ARM64 load command size" };
        const auto command = commands.first(size);
        switch (type) {
        case lc_segment_64: {
            auto segment = read_segment64(
                command, bytes.size(), image_header_offset.has_value());
            if (image_header_offset && segment.name == "__TEXT" &&
                segment.file_offset == 0) {
                // Legacy dyld cache text starts at the image header. Other
                // segments and LINKEDIT tables use absolute cache positions.
                if (segment.file_size > bytes.size() - offset)
                    throw std::runtime_error {
                        "ARM64 cache text exceeds file"
                    };
                segment.file_offset = offset;
                for (auto& section : segment.sections) {
                    if (offset > std::numeric_limits<std::uint32_t>::max() -
                                     section.file_offset)
                        throw std::runtime_error {
                            "ARM64 cache section file offset overflows"
                        };
                    section.file_offset += static_cast<std::uint32_t>(offset);
                }
            }
            image.segments_.push_back(std::move(segment));
            break;
        }
        case lc_symtab:
            read_symbols64(bytes, command, image.symbols_);
            break;
        case lc_thread:
        case lc_unixthread:
            read_thread64(command, image.entry_point_,
                image.thread_stack_pointer_);
            break;
        case lc_main:
            if (size < 24U)
                throw std::runtime_error { "truncated LC_MAIN" };
            main_entry_offset = read_u64(command, 8U);
            image.stack_size_ = read_u64(command, 16U);
            break;
        case lc_load_dylinker:
        case lc_id_dylinker:
            if (size < 12U || read_u32(command, 8U) < 12U)
                throw std::runtime_error { "invalid dylinker load command" };
            image.dynamic_linker_ =
                command_string(command, 0U, size, read_u32(command, 8U));
            break;
        case lc_uuid:
            if (size < 24U)
                throw std::runtime_error { "truncated LC_UUID" };
            image.uuid_.emplace();
            std::copy_n(command.begin() + 8U, image.uuid_->size(),
                image.uuid_->begin());
            break;
        case lc_code_signature:
            if (size < 16U)
                throw std::runtime_error { "truncated LC_CODE_SIGNATURE" };
            if (!image_header_offset) {
                image.code_signature_range_ = std::pair { read_u32(command, 8U),
                    read_u32(command, 12U) };
            }
            break;
        default:
            if (!is_dylib_command(type))
                break;
            if (size < 24U || read_u32(command, 8U) < 24U)
                throw std::runtime_error { "invalid dylib load command" };
            image.dylibs_.push_back(
                MachDylib { command_string(command, 0U, size,
                                read_u32(command, 8U)),
                    type, false, MachDylibVersion { read_u32(command, 16U),
                                     read_u32(command, 20U) } });
            break;
        }
        commands = commands.subspan(size);
    }
    if (!commands.empty())
        throw std::runtime_error {
            "Mach-O load command sizes do not match sizeofcmds"
        };
    if (main_entry_offset) {
        if (*main_entry_offset >
            std::numeric_limits<std::uint64_t>::max() - offset)
            throw std::runtime_error {
                "LC_MAIN entryoff overflows file offset"
            };
        image.entry_point_ = vm_address_for_file_offset(
            image.segments_, *main_entry_offset + offset);
        if (!image.entry_point_)
            throw std::runtime_error {
                "LC_MAIN entryoff is outside a file-backed segment"
            };
    }
    return image;
}

const MachSymbol64* MachOImage64::find_symbol(std::string_view name) const
{
    const auto symbol = std::find_if(symbols_.begin(), symbols_.end(),
        [&](const MachSymbol64& candidate) { return candidate.name == name; });
    return symbol == symbols_.end() ? nullptr : &*symbol;
}

std::optional<std::uint64_t> MachOImage64::find_objc_instance_method(
    std::string_view class_name, std::string_view selector,
    const VmStringResolver& external_string) const
{
    if (class_name.empty() || selector.empty())
        return std::nullopt;
    const auto* symbol =
        find_symbol("_OBJC_CLASS_$_" + std::string { class_name });
    if (!symbol || !symbol->section)
        return std::nullopt;
    const auto contents = bytes();
    const auto segments = std::span { segments_ };
    const auto matches = [&](std::uint64_t address, std::string_view text) {
        if (const auto offset =
                vm_file_offset(segments, address, text.size() + 1))
            return contents[*offset + text.size()] == std::byte { 0 } &&
                   std::memcmp(contents.data() + *offset, text.data(),
                       text.size()) == 0;
        // dyld can unique selectors into a different image in the cache.
        return external_string && external_string(address) == text;
    };

    // On LP64, class_t::data and class_ro_t::baseMethods are both at +32.
    // Follow only file-backed records in this image, before runtime fixups.
    const auto cache =
        immutable_file_view_
            ? DyldSharedCache::generation_for_view(*immutable_file_view_)
            : nullptr;
    const auto pointer = [&](std::uint64_t address, std::size_t offset) {
        return cache ? cache->read_vm_u64(address).value_or(0)
                     : read_u64(contents, offset);
    };
    const auto object = vm_file_offset(segments, symbol->value, 40U);
    if (!object)
        return std::nullopt;
    const auto data =
        pointer(symbol->value + 32U, *object + 32U) & ~std::uint64_t { 7 };
    const auto ro = vm_file_offset(segments, data, 40U);
    if (!ro || !matches(pointer(data + 24U, *ro + 24U), class_name))
        return std::nullopt;
    const auto list = pointer(data + 32U, *ro + 32U);
    constexpr std::size_t header_size = 8;
    constexpr std::size_t method_size = 24;
    const auto header = vm_file_offset(segments, list, header_size);
    if (!header)
        return std::nullopt;
    // The low two bits are fixup flags. Reject relative method lists.
    const auto stride = read_u32(contents, *header) & ~3U;
    const auto count = read_u32(contents, *header + 4U);
    if (stride != method_size || count > 4096U ||
        !vm_file_offset(segments, list, header_size + count * method_size))
        return std::nullopt;
    for (std::size_t i = 0; i < count; ++i) {
        const auto entry = *header + header_size + i * method_size;
        const auto address = list + header_size + i * method_size;
        if (!matches(pointer(address, entry), selector))
            continue;
        const auto imp = pointer(address + 16U, entry + 16U);
        if (imp % 4 == 0 &&
            std::ranges::any_of(segments, [imp](const auto& segment) {
                return (segment.initial_protection & 4) != 0 &&
                       imp >= segment.vm_address && segment.file_size >= 4 &&
                       imp - segment.vm_address <= segment.file_size - 4;
            }))
            return imp;
    }
    return std::nullopt;
}

std::shared_ptr<const MachOImage> MachOImage::cached_executable(
    const std::filesystem::path& path, int descriptor, ArmArchitectureVersion architecture)
{
    const auto generation = file_descriptor_generation(descriptor);
    if (!generation)
        return {};
    const auto identity = cached_file_identity(path, *generation);
    if (!identity)
        return {};
    auto image = parsed_images.find(path, *generation,
        static_cast<std::uint64_t>(architecture), *identity);
    if (image && file_descriptor_generation(descriptor) != generation)
        return {};
    return image;
}

struct MachOImage::SignatureCache {
    std::once_flag once;
    std::optional<CodeSignature> result;
};

// Charge the retained copy's metadata, including nested allocations. Vector
// copies retain the live elements, while a shared byte snapshot keeps capacity.
std::uint64_t MachOImage::cache_heap_bytes() const
{
    const auto storage = [](const auto& items) -> std::uint64_t {
        return std::uint64_t { items.size() } * sizeof(items.front());
    };
    std::uint64_t total = sizeof(*this) + path_.native().size() +
        storage(segments_) + storage(encryption_info_) + storage(dylibs_) +
        storage(symbols_) + storage(symbol_file_locations_) + storage(stubs_) +
        storage(function_starts_) + storage(code_signature_entitlements_) +
        storage(unknown_commands_);
    if (bytes_)
        total += bytes_->capacity();
    if (signature_cache_)
        total += sizeof(SignatureCache);
    if (dynamic_linker_)
        total += dynamic_linker_->size();
    for (const auto& segment : segments_) {
        total += segment.name.size() + storage(segment.sections);
        for (const auto& section : segment.sections)
            total += section.name.size() + section.segment.size();
    }
    for (const auto& dylib : dylibs_)
        total += dylib.path.size();
    for (const auto& symbol : symbols_)
        total += symbol.name.size();
    for (const auto& stub : stubs_)
        total += stub.symbol.size();
    return total;
}

MachOImage MachOImage::parse(const std::filesystem::path& path,
    ArmArchitectureVersion architecture,
    std::optional<ContentIdentity> known_identity,
    ImmutableSnapshotKind snapshot_kind,
    std::optional<std::uint64_t> image_header_offset,
    std::shared_ptr<const std::vector<std::byte>> immutable_snapshot,
    std::optional<GuestFileGeneration> known_generation,
    std::shared_ptr<const ImmutableFileView> immutable_file_view)
{
    MachOImage image;
    image.path_ = path;
    std::shared_ptr<const std::vector<std::byte>> image_bytes =
        std::move(immutable_snapshot);
    image.immutable_file_view_ = std::move(immutable_file_view);
    if (image.immutable_file_view_) {
        if (!known_identity || !known_generation ||
            image.immutable_file_view_->content_identity() != *known_identity ||
            image.immutable_file_view_->generation() != *known_generation) {
            throw std::runtime_error { "immutable Mach-O file view requires "
                                       "matching identity and generation" };
        }
        image.file_generation_ = *known_generation;
    } else if (image_bytes) {
        if (!known_identity || !known_generation) {
            throw std::runtime_error {
                "immutable Mach-O snapshot requires identity and generation"
            };
        }
        image.file_generation_ = *known_generation;
    }

    std::optional<ContentIdentity> cached_container;
    const bool read_from_file = !image_bytes && !image.immutable_file_view_;
    const bool map_snapshot = read_from_file && !image_header_offset &&
        snapshot_kind == ImmutableSnapshotKind::RuntimeHot;
    if (read_from_file) {
        std::shared_ptr<const MachOImage> parsed;
        image_bytes = read_file_snapshot(path, image.file_generation_,
            known_identity, static_cast<std::uint64_t>(architecture),
            snapshot_kind, &cached_container,
            map_snapshot ? &image.immutable_file_view_ : nullptr,
            map_snapshot ? &parsed : nullptr, known_generation);
        if (parsed)
            return *parsed;
    }

    const auto header_offset = image_header_offset.value_or(0U);
    const auto source_bytes = image.immutable_file_view_
                                  ? image.immutable_file_view_->bytes()
                                  : std::span<const std::byte> { *image_bytes };
    if (header_offset > source_bytes.size() ||
        source_bytes.size() - static_cast<std::size_t>(header_offset) < 28U) {
        throw std::runtime_error {
            "Mach-O header offset is outside the file: " + path.string()
        };
    }
    if (image_header_offset &&
        *image_header_offset > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error {
            "shared-cache Mach-O header offset exceeds 32-bit file offsets"
        };
    }

    // App bundles may carry a classic FAT container. Select the best slice for
    // the guest architecture instead of making each caller know how to unpack
    // it; ARMv7 remains compatible with an ARMv6 slice when no v7 slice exists.
    // A shared-cache image is already an ARM slice inside a larger container,
    // so its header offset must remain absolute and FAT selection is skipped.
    const std::span<const std::byte> container = source_bytes;
    // ContentIdentity names the bytes on disk, not the architecture-specific
    // view selected below.  The watcher and file identity cache hash the
    // complete container, so using the same identity here is required for
    // cold catalog scans, loader lookups, and hot refreshes to agree. Only
    // reuse a generation-validated container identity for FAT images: an
    // older caller-provided catalog identity may name a selected slice.
    const auto container_magic = read_be_u32(container, 0U);
    // An ARMv8 process can request this ARM32 parser after the runtime has
    // selected its compatibility ABI.
    const bool armv8_compatibility =
        architecture == ArmArchitectureVersion::Armv8;
    const bool wide_fat_container =
        armv8_compatibility && container_magic == fat_magic_64;
    const bool fat_container =
        !image_header_offset.has_value() &&
        (container_magic == fat_magic || wide_fat_container);
    if (fat_container && image.immutable_file_view_) {
        throw std::runtime_error {
            "FAT Mach-O cannot use a shared cache file view"
        };
    }
    if (fat_container && read_from_file && !cached_container)
        cached_container = cached_file_identity(path, *image.file_generation_);
    const auto& identity = fat_container ? cached_container : known_identity;
    const ContentIdentity container_identity = identity ? *identity : sha256(container);
    if (fat_container) {
        image.fat_container_ = true;
        const auto architecture_count = read_be_u32(container, 4U);
        const std::size_t fat_arch_size = wide_fat_container ? 32U : 20U;
        if (container.size() < 8U || !architecture_count ||
            *architecture_count > (container.size() - 8U) / fat_arch_size) {
            throw std::runtime_error { "truncated FAT Mach-O header" };
        }
        using Slice = std::pair<std::size_t, std::size_t>;
        std::optional<Slice> selected;
        auto best_grade = FatGrade::Unsupported;
        for (std::uint32_t index = 0; index < *architecture_count; ++index) {
            const auto offset =
                8U + static_cast<std::size_t>(index) * fat_arch_size;
            const auto fat_architecture = read_be_u32(container, offset);
            if (fat_architecture != cpu_type_arm)
                continue;
            const auto subtype = read_be_u32(container, offset + 4U).value();
            const auto grade = grade_arm32_fat_subtype(architecture, subtype);
            if (grade <= best_grade)
                continue;
            const auto slice_offset = read_fat_slice_field(
                container, offset + 8U, wide_fat_container);
            const auto slice_size = read_fat_slice_field(container,
                offset + (wide_fat_container ? 16U : 12U), wide_fat_container);
            if (slice_offset > container.size() ||
                slice_size > container.size() - slice_offset) {
                continue;
            }
            selected = Slice { static_cast<std::size_t>(slice_offset),
                static_cast<std::size_t>(slice_size) };
            best_grade = grade;
            if (grade == FatGrade::Preferred)
                break;
        }
        if (!selected) {
            throw std::runtime_error {
                "FAT Mach-O has no compatible 32-bit ARM slice"
            };
        }
        const auto [slice_offset, slice_size] = *selected;
        image_bytes = std::make_shared<std::vector<std::byte>>(
            image_bytes->begin() + static_cast<std::ptrdiff_t>(slice_offset),
            image_bytes->begin() +
                static_cast<std::ptrdiff_t>(slice_offset + slice_size));
    }

    image.bytes_ = std::move(image_bytes);
    image.content_identity_ = container_identity;
    if (image.file_generation_ && image.bytes_) {
        if (!image.fat_container_ && map_snapshot &&
            image.bytes_->size() >= mapped_snapshot_threshold) {
            // read_file_snapshot already tried this view for a validated
            // identity. Only a newly computed identity needs the first open.
            if (!known_identity)
                image.immutable_file_view_ = ImmutableFileView::open(path,
                    *image.file_generation_, image.content_identity_, image.bytes_->size());
            if (!image.immutable_file_view_)
                image.immutable_file_view_ = ImmutableFileView::snapshot(
                    *image.file_generation_, image.content_identity_, *image.bytes_);
            if (image.immutable_file_view_)
                image.bytes_.reset();
        }
        if (!image.fat_container_ && image.bytes_) {
            image.bytes_ = share_immutable_snapshot(*image.file_generation_,
                image.content_identity_, image.bytes_,
                static_cast<std::uint64_t>(architecture), snapshot_kind);
        }
        seed_shared_file_identity(
            path, *image.file_generation_, image.content_identity_);
    }
    // share_immutable_snapshot may return an older shared_ptr held by another
    // parser. Rebind the span after that publication so it can never retain a
    // pointer into a replaced vector.
    const auto bytes = image.byte_span();
    if (read_u32(bytes, static_cast<std::size_t>(header_offset)) != mh_magic) {
        throw std::runtime_error { "expected a little-endian 32-bit Mach-O: " +
                                   path.string() };
    }
    const auto header = static_cast<std::size_t>(header_offset);
    image.cpu_type_ = read_u32(bytes, header + 4U);
    image.cpu_subtype_ = read_u32(bytes, header + 8U);
    image.file_type_ = read_u32(bytes, header + 12U);
    image.command_count_ = read_u32(bytes, header + 16U);
    const auto command_bytes = read_u32(bytes, header + 20U);
    image.flags_ = read_u32(bytes, header + 24U);
    if (image.cpu_type_ != cpu_type_arm) {
        throw std::runtime_error {
            "only 32-bit ARM Mach-O images are supported"
        };
    }
    if (armv8_compatibility && grade_arm32_fat_subtype(architecture,
                                   image.cpu_subtype_) == FatGrade::Unsupported)
        throw std::runtime_error { "unsupported ARM32 compatibility subtype" };
    if (command_bytes > bytes.size() - header - 28U) {
        throw std::runtime_error { "Mach-O load command area is truncated" };
    }

    std::size_t offset = header + 28U;
    const auto commands_end = offset + command_bytes;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> indirect_symbols;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> code_signature;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> function_starts;
    std::optional<std::uint64_t> main_entry_offset;
    std::size_t addressed_symbols = 0;
    static constexpr std::uint32_t known_generic[] {
        0x2, 0x3, 0x6, 0x7, 0x8, 0x9, 0xa, 0xb, 0x11, 0x12, 0x13, 0x14,
        0x15, 0x16, 0x17, 0x19, 0x1a, 0x1b, 0x1d, 0x1e, 0x24, 0x25, 0x26,
        0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x32, 0x34,
        0x35, 0x80000022U, 0x80000033U,
    };
    static_assert(std::ranges::is_sorted(known_generic));

    for (std::uint32_t index = 0; index < image.command_count_; ++index) {
        if (offset > commands_end || commands_end - offset < 8) {
            throw std::runtime_error { "truncated Mach-O load command header" };
        }
        const auto command = read_u32(bytes, offset);
        const auto command_size = read_u32(bytes, offset + 4);
        if (command_size < 8 || command_size > commands_end - offset) {
            throw std::runtime_error { "invalid Mach-O load command size" };
        }

        if (command == lc_segment) {
            if (command_size < 56) {
                throw std::runtime_error { "truncated LC_SEGMENT" };
            }
            MachSegment segment;
            segment.name = fixed_string(bytes, offset + 8, 16);
            segment.vm_address = read_u32(bytes, offset + 24);
            segment.vm_size = read_u32(bytes, offset + 28);
            segment.file_offset = read_u32(bytes, offset + 32);
            segment.file_size = read_u32(bytes, offset + 36);
            segment.max_protection = read_i32(bytes, offset + 40);
            segment.initial_protection = read_i32(bytes, offset + 44);
            const auto section_count = read_u32(bytes, offset + 48);
            segment.flags = read_u32(bytes, offset + 52);
            if (section_count > (command_size - 56) / 68) {
                throw std::runtime_error {
                    "LC_SEGMENT section array is truncated"
                };
            }
            segment.sections.reserve(section_count);
            for (std::uint32_t section_index = 0; section_index < section_count;
                ++section_index) {
                const auto section_offset = offset + 56 + section_index * 68;
                MachSection section;
                section.name = fixed_string(bytes, section_offset, 16);
                section.segment = fixed_string(bytes, section_offset + 16, 16);
                section.address = read_u32(bytes, section_offset + 32);
                section.size = read_u32(bytes, section_offset + 36);
                section.file_offset = read_u32(bytes, section_offset + 40);
                section.flags = read_u32(bytes, section_offset + 56);
                section.reserved1 = read_u32(bytes, section_offset + 60);
                section.reserved2 = read_u32(bytes, section_offset + 64);
                segment.sections.push_back(std::move(section));
            }
            if (image_header_offset && segment.name == "__TEXT") {
                const auto header_offset_32 =
                    static_cast<std::uint32_t>(*image_header_offset);
                if (segment.file_offset >
                    std::numeric_limits<std::uint32_t>::max() -
                        header_offset_32) {
                    throw std::runtime_error {
                        "shared-cache __TEXT file offset overflows"
                    };
                }
                segment.file_offset += header_offset_32;
                for (auto& section : segment.sections) {
                    if (section.file_offset >
                        std::numeric_limits<std::uint32_t>::max() -
                            header_offset_32) {
                        throw std::runtime_error {
                            "shared-cache __TEXT section offset overflows"
                        };
                    }
                    section.file_offset += header_offset_32;
                }
            }
            image.segments_.push_back(std::move(segment));
        } else if (command == lc_symtab) {
            if (command_size < 24) {
                throw std::runtime_error { "truncated LC_SYMTAB" };
            }
            const auto symbol_offset = read_u32(bytes, offset + 8);
            const auto symbol_count = read_u32(bytes, offset + 12);
            const auto string_offset = read_u32(bytes, offset + 16);
            const auto string_size = read_u32(bytes, offset + 20);
            const auto symbol_bytes =
                static_cast<std::uint64_t>(symbol_count) * 12U;
            if (symbol_offset > bytes.size() ||
                symbol_bytes > bytes.size() - symbol_offset ||
                string_offset > bytes.size() ||
                string_size > bytes.size() - string_offset) {
                throw std::runtime_error {
                    "LC_SYMTAB points outside the Mach-O"
                };
            }
            image.symbols_.reserve(symbol_count);
            for (std::uint32_t symbol_index = 0; symbol_index < symbol_count;
                ++symbol_index) {
                const auto symbol = static_cast<std::size_t>(symbol_offset) +
                                    symbol_index * 12U;
                image.symbols_.push_back(read_symbol(bytes.subspan(symbol, 12U),
                    bytes.subspan(string_offset, string_size)));
                addressed_symbols += image.symbols_.back().value != 0;
            }
        } else if (command == lc_dysymtab) {
            if (command_size < 80) {
                throw std::runtime_error { "truncated LC_DYSYMTAB" };
            }
            indirect_symbols = std::pair { read_u32(bytes, offset + 56),
                read_u32(bytes, offset + 60) };
        } else if (command == lc_thread || command == lc_unixthread) {
            std::size_t cursor = offset + 8;
            const auto end_offset = offset + command_size;
            while (cursor + 8 <= end_offset) {
                const auto flavor = read_u32(bytes, cursor);
                const auto count = read_u32(bytes, cursor + 4);
                cursor += 8;
                const auto state_bytes = static_cast<std::uint64_t>(count) * 4U;
                if (state_bytes > end_offset - cursor) {
                    throw std::runtime_error {
                        "truncated LC_UNIXTHREAD state"
                    };
                }
                if (flavor == arm_thread_state && count >= 17) {
                    image.entry_point_ = read_u32(bytes, cursor + 15 * 4U);
                }
                cursor += static_cast<std::size_t>(state_bytes);
            }
        } else if (command == lc_main) {
            if (command_size < 24U) {
                throw std::runtime_error { "truncated LC_MAIN" };
            }
            main_entry_offset = read_u64(bytes, offset + 8U);
        } else if (is_dylib_command(command)) {
            if (command_size < 24) {
                throw std::runtime_error { "truncated dylib load command" };
            }
            image.dylibs_.push_back(
                MachDylib { command_string(bytes, offset, command_size,
                                read_u32(bytes, offset + 8)),
                    command, false,
                    MachDylibVersion { read_u32(bytes, offset + 16),
                        read_u32(bytes, offset + 20) } });
        } else if (command == lc_prebound_dylib) {
            if (command_size < 20) {
                throw std::runtime_error { "truncated LC_PREBOUND_DYLIB" };
            }
            image.dylibs_.push_back(
                MachDylib { command_string(bytes, offset, command_size,
                                read_u32(bytes, offset + 8)),
                    command, true, std::nullopt });
        } else if (command == lc_load_dylinker || command == lc_id_dylinker) {
            if (command_size < 12) {
                throw std::runtime_error { "truncated dylinker load command" };
            }
            image.dynamic_linker_ = command_string(
                bytes, offset, command_size, read_u32(bytes, offset + 8));
        } else if (command == lc_code_signature) {
            if (command_size < 16U) {
                throw std::runtime_error { "truncated LC_CODE_SIGNATURE" };
            }
            code_signature = std::pair { read_u32(bytes, offset + 8U),
                read_u32(bytes, offset + 12U) };
        } else if (command == lc_encryption_info) {
            if (command_size < 20U) {
                throw std::runtime_error { "truncated LC_ENCRYPTION_INFO" };
            }
            image.encryption_info_.push_back({ read_u32(bytes, offset + 8U),
                read_u32(bytes, offset + 12U), read_u32(bytes, offset + 16U) });
        } else if (command == lc_function_starts) {
            if (command_size < 16U) {
                throw std::runtime_error { "truncated LC_FUNCTION_STARTS" };
            }
            function_starts = std::pair { read_u32(bytes, offset + 8U),
                read_u32(bytes, offset + 12U) };
        } else if (command == lc_uuid) {
            if (command_size < 24U) {
                throw std::runtime_error { "truncated LC_UUID" };
            }
            std::array<std::byte, 16> uuid { };
            std::copy_n(
                bytes.begin() + static_cast<std::ptrdiff_t>(offset + 8U),
                uuid.size(), uuid.begin());
            image.uuid_ = uuid;
        } else if (!std::ranges::binary_search(known_generic, command)) {
            image.unknown_commands_.push_back(command);
        }
        offset += command_size;
    }
    if (offset != commands_end) {
        throw std::runtime_error {
            "Mach-O load command sizes do not match sizeofcmds"
        };
    }
    if (main_entry_offset) {
        const auto entry_point = vm_address_for_file_offset(
            image.segments_, *main_entry_offset);
        if (!entry_point) {
            throw std::runtime_error {
                "LC_MAIN entryoff is outside a file-backed segment"
            };
        }
        image.entry_point_ = *entry_point;
    }
    if (function_starts) {
        decode_function_starts(bytes, function_starts->first,
            function_starts->second, image.segments_, image.function_starts_);
    }
    if (indirect_symbols) {
        const auto [table_offset, table_count] = *indirect_symbols;
        const auto table_bytes = static_cast<std::uint64_t>(table_count) * 4U;
        if (table_offset > bytes.size() ||
            table_bytes > bytes.size() - table_offset) {
            throw std::runtime_error {
                "LC_DYSYMTAB indirect table points outside the Mach-O"
            };
        }
        for (const auto& segment : image.segments_) {
            for (const auto& section : segment.sections) {
                if ((section.flags & section_type_mask) != s_symbol_stubs ||
                    section.reserved2 == 0) {
                    continue;
                }
                const auto stub_count = section.size / section.reserved2;
                if (section.reserved1 > table_count ||
                    stub_count > table_count - section.reserved1) {
                    throw std::runtime_error {
                        "symbol stub section exceeds indirect symbol table"
                    };
                }
                for (std::uint32_t stub_index = 0; stub_index < stub_count;
                    ++stub_index) {
                    const auto indirect_index = read_u32(bytes,
                        table_offset + (section.reserved1 + stub_index) * 4U);
                    if ((indirect_index & (indirect_symbol_local |
                                              indirect_symbol_abs)) != 0 ||
                        indirect_index >= image.symbols_.size()) {
                        continue;
                    }
                    image.stubs_.push_back(MachStub {
                        section.address + stub_index * section.reserved2,
                        section.reserved2,
                        image.symbols_[indirect_index].name });
                }
            }
        }
    }
    image.code_signature_range_ = code_signature;
    if (code_signature) {
        image.code_signature_entitlements_ =
            extract_code_signature_entitlements(
                bytes, code_signature->first, code_signature->second);
    }
    if (image_header_offset) {
        if (const auto locals = Arm32DyldCacheLocalSymbols::find(
                bytes, *image_header_offset)) {
            // Append after resolving indirect indices: LC_DYSYMTAB indices
            // refer only to the original LC_SYMTAB ordering.
            for (std::size_t entry = 0; entry < locals->entries.size();
                entry += 12U) {
                auto symbol = read_symbol(
                    locals->entries.subspan(entry, 12U), locals->strings);
                symbol.cache_local = true;
                addressed_symbols += symbol.value != 0;
                image.symbols_.push_back(std::move(symbol));
            }
        }
    }
    // Undefined imports have no address. Avoid retaining a full location
    // array for stripped executables whose symbol table is mostly imports.
    image.symbol_file_locations_.reserve(addressed_symbols);
    for (std::size_t index = 0; index < image.symbols_.size(); ++index) {
        const auto& symbol = image.symbols_[index];
        if (symbol.value == 0U)
            continue;
        const auto segment = std::find_if(image.segments_.begin(),
            image.segments_.end(), [&](const MachSegment& candidate) {
                return symbol.value >= candidate.vm_address &&
                       symbol.value - candidate.vm_address <
                           candidate.file_size;
            });
        if (segment == image.segments_.end())
            continue;
        image.symbol_file_locations_.push_back(
            MachSymbolFileLocation { static_cast<std::uint32_t>(index),
                static_cast<std::uint64_t>(segment->file_offset) +
                    (symbol.value - segment->vm_address) });
    }
    std::sort(image.symbol_file_locations_.begin(),
        image.symbol_file_locations_.end(),
        [](const MachSymbolFileLocation& left,
            const MachSymbolFileLocation& right) {
            if (left.file_offset != right.file_offset)
                return left.file_offset < right.file_offset;
            return left.symbol_index < right.symbol_index;
        });
    if (map_snapshot && !image.segments_.empty()) {
        // A slide never changes the file ranges. Preserve map_into's error
        // timing for malformed images and keep them out of the runtime LRU.
        image.segment_ranges_validated_ = std::ranges::all_of(image.segments_,
            [&](const auto& segment) {
                return !segment.vm_size || segment.name == "__PAGEZERO" ||
                    valid_segment_range(segment, bytes.size());
            });
        if (image.segment_ranges_validated_) {
            if (code_signature)
                image.signature_cache_ = std::make_shared<SignatureCache>();
            if (parsed_images.admit(image))
                parsed_images.insert(image, static_cast<std::uint64_t>(architecture),
                    image.cache_heap_bytes(), image.immutable_file_view_ ? image.file_size() : 0U);
        }
    }
    return image;
}

std::optional<CodeSignature> MachOImage::code_signature() const
{
    const auto bytes = byte_span();
    if (!code_signature_range_)
        return std::nullopt;
    const auto [offset, size] = *code_signature_range_;
    if (offset > bytes.size() || size > bytes.size() - offset)
        return std::nullopt;
    const auto inspect = [&] {
        auto signature = CodeSignature::inspect(bytes.first(offset), bytes.subspan(offset, size));
#if defined(__linux__) && !defined(__x86_64__)
        // Drop translations after verification. The immutable bytes remain
        // in the file cache and guest accesses fault them back on demand.
        if (immutable_file_view_)
            ::madvise(const_cast<std::byte*>(bytes.data()), bytes.size(), MADV_DONTNEED);
#endif
        return signature;
    };
    if (!signature_cache_)
        return inspect();
    std::call_once(signature_cache_->once, [&] { signature_cache_->result = inspect(); });
    return signature_cache_->result;
}

std::optional<CodeSignature> MachOImage64::code_signature() const
{
    if (!code_signature_range_)
        return std::nullopt;
    const auto image = bytes();
    const auto [offset, size] = *code_signature_range_;
    if (offset > image.size() || size > image.size() - offset)
        return std::nullopt;
    const auto inspect = [&] {
        return CodeSignature::inspect(image.first(offset), image.subspan(offset, size));
    };
    if (!signature_cache_)
        return inspect();
    std::call_once(signature_cache_->once, [&] { signature_cache_->result = inspect(); });
    return signature_cache_->result;
}

std::span<const std::byte> MachOImage::byte_span() const noexcept
{
    if (bytes_)
        return *bytes_;
    if (immutable_file_view_)
        return immutable_file_view_->bytes();
    return { };
}

const MachDylib* MachOImage::dylib_identity() const
{
    for (const auto& dylib : dylibs_) {
        if (dylib.command == lc_id_dylib)
            return &dylib;
    }
    return nullptr;
}

const MachEncryptionInfo* MachOImage::encrypted_range() const
{
    const auto found =
        std::find_if(encryption_info_.begin(), encryption_info_.end(),
            [](const MachEncryptionInfo& info) { return info.crypt_id != 0U; });
    return found == encryption_info_.end() ? nullptr : &*found;
}

void MachOImage::require_supported_encryption() const
{
    if (const auto* info = encrypted_range()) {
        throw std::runtime_error {
            "cannot map protected Mach-O " + path_.string() +
            " (LC_ENCRYPTION_INFO cryptid=" + std::to_string(info->crypt_id) +
            "): no protected page provider is available"
        };
    }
}

const MachSymbol* MachOImage::find_symbol(std::string_view name) const
{
    const auto it = std::find_if(symbols_.begin(), symbols_.end(),
        [name](const MachSymbol& symbol) { return symbol.name == name; });
    return it == symbols_.end() ? nullptr : &*it;
}

const MachStub* MachOImage::find_stub(std::uint32_t address) const
{
    const auto it = std::find_if(
        stubs_.begin(), stubs_.end(), [address](const MachStub& stub) {
            return address >= stub.address &&
                   address - stub.address < stub.size;
        });
    return it == stubs_.end() ? nullptr : &*it;
}

std::optional<std::uint32_t> MachOImage::read_vm_u32(
    std::uint32_t address) const
{
    for (const auto& segment : segments_) {
        if (address < segment.vm_address ||
            address - segment.vm_address > segment.file_size ||
            segment.file_size - (address - segment.vm_address) < 4) {
            continue;
        }
        const auto offset = static_cast<std::size_t>(segment.file_offset) +
                            (address - segment.vm_address);
        return read_u32(byte_span(), offset);
    }
    return std::nullopt;
}

std::optional<std::uint16_t> MachOImage::read_vm_u16(
    std::uint32_t address) const
{
    for (const auto& segment : segments_) {
        if (address < segment.vm_address ||
            address - segment.vm_address > segment.file_size ||
            segment.file_size - (address - segment.vm_address) < 2) {
            continue;
        }
        const auto offset = static_cast<std::uint64_t>(segment.file_offset) +
                            (address - segment.vm_address);
        const auto bytes = byte_span();
        if (offset > bytes.size() || bytes.size() - offset < 2U)
            return std::nullopt;
        return static_cast<std::uint16_t>(
            std::to_integer<std::uint16_t>(bytes[offset]) |
            (std::to_integer<std::uint16_t>(bytes[offset + 1]) << 8U));
    }
    return std::nullopt;
}

std::optional<std::uint32_t> MachOImage::find_objc_instance_method(
    std::string_view class_name, std::string_view selector,
    VmStringResolver external_string, VmWordResolver external_word) const
{
    return find_objc_method(
        class_name, selector, false, external_string, external_word);
}

std::optional<std::uint32_t> MachOImage::find_objc_class_method(
    std::string_view class_name, std::string_view selector,
    VmStringResolver external_string, VmWordResolver external_word) const
{
    return find_objc_method(
        class_name, selector, true, external_string, external_word);
}

std::optional<std::uint32_t> MachOImage::find_objc_method(
    std::string_view class_name, std::string_view selector, bool class_method,
    const VmStringResolver& external_string,
    const VmWordResolver& external_word) const
{
    constexpr std::uint32_t objc1_class_name_offset = 8U;
    constexpr std::uint32_t objc1_class_method_lists_offset = 28U;
    constexpr std::uint32_t objc2_class_data_offset = 16U;
    constexpr std::uint32_t objc2_class_ro_name_offset = 16U;
    constexpr std::uint32_t objc2_class_ro_methods_offset = 20U;
    constexpr std::uint32_t objc2_data_pointer_flags = 0x3U;
    constexpr std::uint32_t objc2_category_class_offset = 4U;
    constexpr std::uint32_t objc2_category_instance_methods_offset = 8U;
    constexpr std::uint32_t objc2_category_class_methods_offset = 12U;
    constexpr std::uint32_t method_list_header_size = 8U;
    constexpr std::uint32_t method_size = 12U;
    constexpr std::uint32_t method_entry_size_mask = 0x0000fffcU;
    constexpr std::uint32_t maximum_method_lists = 4096U;
    constexpr std::uint32_t maximum_methods_per_list = 4096U;

    // The immutable file still contains preferred addresses. Walk Objective-C
    // metadata in that coordinate system, translating only local reads and
    // the returned IMP. Shared-cache strings keep their original addresses.
    const auto read_word = [&](std::uint32_t address)
        -> std::optional<std::uint32_t> {
        if (external_word) {
            if (const auto resolved = external_word(address))
                return resolved;
        }
        if (address > std::numeric_limits<std::uint32_t>::max() - load_slide_)
            return std::nullopt;
        return read_vm_u32(address + load_slide_);
    };
    const auto string_equals = [&](std::uint32_t address,
                                   std::string_view expected) {
        if (address <= std::numeric_limits<std::uint32_t>::max() - load_slide_) {
            if (const auto local =
                    vm_c_string(byte_span(), segments_, address + load_slide_))
                return *local == expected;
        }
        if (!external_string)
            return false;
        const auto external = external_string(address);
        return external && *external == expected;
    };

    const auto executable = [&](std::uint32_t implementation) {
        if (implementation > std::numeric_limits<std::uint32_t>::max() - load_slide_)
            return false;
        const auto address = (implementation + load_slide_) & ~1U;
        return std::any_of(segments_.begin(), segments_.end(),
            [&](const MachSegment& segment) {
                return (segment.initial_protection & 4) != 0 &&
                       address >= segment.vm_address &&
                       address - segment.vm_address < segment.file_size;
            });
    };
    const auto search_list =
        [&](std::uint32_t list,
            std::uint32_t entry_size) -> std::optional<std::uint32_t> {
        if (entry_size < method_size || entry_size > maximum_methods_per_list) {
            return std::nullopt;
        }
        if (list > std::numeric_limits<std::uint32_t>::max() - 4U) {
            return std::nullopt;
        }
        const auto count = read_word(list + 4U);
        if (!count || *count > maximum_methods_per_list)
            return std::nullopt;
        for (std::uint32_t index = 0; index < *count; ++index) {
            const auto entry64 = static_cast<std::uint64_t>(list) +
                                 method_list_header_size +
                                 static_cast<std::uint64_t>(index) * entry_size;
            if (entry64 > std::numeric_limits<std::uint32_t>::max() - 8U) {
                return std::nullopt;
            }
            const auto entry = static_cast<std::uint32_t>(entry64);
            const auto name = read_word(entry);
            const auto implementation = read_word(entry + 8U);
            if (!name || !implementation)
                continue;
            if (string_equals(*name, selector) && executable(*implementation)) {
                return *implementation + load_slide_;
            }
        }
        return std::nullopt;
    };
    const auto class_has_name = [&](std::uint32_t object) {
        if (object == 0U || object > std::numeric_limits<std::uint32_t>::max() -
                                         objc2_class_data_offset) {
            return false;
        }
        const auto data = read_word(object + objc2_class_data_offset);
        if (!data)
            return false;
        const auto class_ro = *data & ~objc2_data_pointer_flags;
        if (class_ro == 0U ||
            class_ro > std::numeric_limits<std::uint32_t>::max() -
                           objc2_class_ro_name_offset) {
            return false;
        }
        const auto name = read_word(class_ro + objc2_class_ro_name_offset);
        if (!name)
            return false;
        return string_equals(*name, class_name);
    };

    // Objective-C 2 stores pointers to class_t records in a dedicated
    // class-list section. Follow class_t -> class_ro_t -> method_list_t and
    // honor the entry stride published by the runtime metadata.
    for (const auto& segment : segments_) {
        for (const auto& section : segment.sections) {
            if (section.name != "__objc_classlist")
                continue;
            for (std::uint64_t section_offset = 0;
                section_offset + sizeof(std::uint32_t) <= section.size;
                section_offset += sizeof(std::uint32_t)) {
                const auto pointer64 =
                    static_cast<std::uint64_t>(section.address - load_slide_) +
                    section_offset;
                if (pointer64 > std::numeric_limits<std::uint32_t>::max()) {
                    break;
                }
                auto object =
                    read_word(static_cast<std::uint32_t>(pointer64));
                if (!object || *object == 0U ||
                    *object > std::numeric_limits<std::uint32_t>::max() -
                                  objc2_class_data_offset) {
                    continue;
                }
                if (class_method) {
                    object = read_word(*object);
                    if (!object || *object == 0U ||
                        *object > std::numeric_limits<std::uint32_t>::max() -
                                      objc2_class_data_offset) {
                        continue;
                    }
                }
                const auto data =
                    read_word(*object + objc2_class_data_offset);
                if (!data)
                    continue;
                const auto class_ro = *data & ~objc2_data_pointer_flags;
                if (class_ro == 0U ||
                    class_ro > std::numeric_limits<std::uint32_t>::max() -
                                   objc2_class_ro_methods_offset) {
                    continue;
                }
                const auto name =
                    read_word(class_ro + objc2_class_ro_name_offset);
                if (!name)
                    continue;
                if (!string_equals(*name, class_name))
                    continue;
                const auto methods =
                    read_word(class_ro + objc2_class_ro_methods_offset);
                if (!methods || *methods == 0U)
                    break;
                const auto entsize_and_flags = read_word(*methods);
                if (!entsize_and_flags)
                    break;
                const auto entry_size =
                    *entsize_and_flags & method_entry_size_mask;
                if (const auto method = search_list(*methods, entry_size)) {
                    return method;
                }
                break;
            }
        }
    }

    // Objective-C 2 categories carry additional methods outside the class's
    // primary method list.  Framework-private API is commonly published this
    // way, so include category lists in semantic HLE lookup as well.
    for (const auto& segment : segments_) {
        for (const auto& section : segment.sections) {
            if (section.name != "__objc_catlist")
                continue;
            for (std::uint64_t section_offset = 0;
                section_offset + sizeof(std::uint32_t) <= section.size;
                section_offset += sizeof(std::uint32_t)) {
                const auto pointer64 =
                    static_cast<std::uint64_t>(section.address - load_slide_) +
                    section_offset;
                if (pointer64 > std::numeric_limits<std::uint32_t>::max()) {
                    break;
                }
                const auto category =
                    read_word(static_cast<std::uint32_t>(pointer64));
                if (!category || *category == 0U ||
                    *category > std::numeric_limits<std::uint32_t>::max() -
                                    objc2_category_class_methods_offset) {
                    continue;
                }
                const auto object =
                    read_word(*category + objc2_category_class_offset);
                if (!object || !class_has_name(*object))
                    continue;
                const auto methods_offset =
                    class_method ? objc2_category_class_methods_offset
                                 : objc2_category_instance_methods_offset;
                const auto methods = read_word(*category + methods_offset);
                if (!methods || *methods == 0U)
                    continue;
                const auto entsize_and_flags = read_word(*methods);
                if (!entsize_and_flags)
                    continue;
                const auto entry_size =
                    *entsize_and_flags & method_entry_size_mask;
                if (const auto method = search_list(*methods, entry_size)) {
                    return method;
                }
            }
        }
    }

    for (const auto& segment : segments_) {
        for (const auto& section : segment.sections) {
            if (section.segment != "__OBJC" || section.name != "__class") {
                continue;
            }
            // Objective-C 1 class records retained the offsets used below,
            // but their trailing runtime fields make the total record stride
            // vary between old toolchains. Scan aligned record candidates so
            // semantic lookup does not bake in either the 40- or 48-byte form.
            for (std::uint64_t section_offset = 0;
                section_offset + objc1_class_method_lists_offset +
                    sizeof(std::uint32_t) <=
                section.size;
                section_offset += alignof(std::uint32_t)) {
                const auto object64 =
                    static_cast<std::uint64_t>(section.address - load_slide_) +
                    section_offset;
                if (object64 > std::numeric_limits<std::uint32_t>::max()) {
                    break;
                }
                const auto object = static_cast<std::uint32_t>(object64);
                const auto name = read_word(object + objc1_class_name_offset);
                if (!name)
                    continue;
                if (!string_equals(*name, class_name))
                    continue;
                const auto method_object =
                    class_method ? read_word(object)
                                 : std::optional<std::uint32_t> { object };
                if (!method_object || *method_object == 0U ||
                    *method_object > std::numeric_limits<std::uint32_t>::max() -
                                         objc1_class_method_lists_offset) {
                    continue;
                }
                const auto lists = read_word(
                    *method_object + objc1_class_method_lists_offset);
                if (!lists || *lists == 0U || *lists == 0xffffffffU) {
                    continue;
                }
                // The common Objective-C 1.x form points directly at one
                // method list. Some images instead use a null-terminated array
                // of list pointers; accept both layouts.
                if (const auto direct = search_list(*lists, method_size))
                    return direct;
                for (std::uint32_t list_index = 0;
                    list_index < maximum_method_lists; ++list_index) {
                    const auto pointer_address =
                        static_cast<std::uint64_t>(*lists) +
                        static_cast<std::uint64_t>(list_index) *
                            sizeof(std::uint32_t);
                    if (pointer_address >
                        std::numeric_limits<std::uint32_t>::max()) {
                        break;
                    }
                    const auto pointer = read_word(
                        static_cast<std::uint32_t>(pointer_address));
                    if (!pointer || *pointer == 0U || *pointer == 0xffffffffU) {
                        break;
                    }
                    if (const auto found = search_list(*pointer, method_size)) {
                        return found;
                    }
                }
                continue;
            }
        }
    }
    return std::nullopt;
}

void MachOImage::apply_load_slide(std::uint32_t slide)
{
    if (slide == 0U)
        return;
    const auto shifted = [slide](std::uint32_t address) {
        const auto result = static_cast<std::uint64_t>(address) + slide;
        if (result > std::numeric_limits<std::uint32_t>::max())
            throw std::runtime_error { "Mach-O load slide overflows address space" };
        return static_cast<std::uint32_t>(result);
    };
    for (const auto& segment : segments_) {
        if (segment.name != "__PAGEZERO" &&
            static_cast<std::uint64_t>(segment.vm_address) +
                    segment.vm_size + slide >
                static_cast<std::uint64_t>(
                    std::numeric_limits<std::uint32_t>::max()) + 1U)
            throw std::runtime_error { "Mach-O load slide overflows address space" };
    }
    for (auto& segment : segments_) {
        if (segment.name == "__PAGEZERO")
            continue;
        segment.vm_address = shifted(segment.vm_address);
        for (auto& section : segment.sections)
            section.address = shifted(section.address);
    }
    for (auto& symbol : symbols_) {
        if (symbol.section != 0U && symbol.value != 0U)
            symbol.value = shifted(symbol.value);
    }
    for (auto& stub : stubs_)
        stub.address = shifted(stub.address);
    for (auto& address : function_starts_)
        address = shifted(address);
    if (entry_point_)
        *entry_point_ = shifted(*entry_point_);
    load_slide_ = shifted(load_slide_);
}

void MachOImage::map_into(
    AddressSpace& memory, FileMappingBatchContext* batch_context) const
{
    require_supported_encryption();
    const auto bytes = byte_span();
    for (const auto& segment : segments_) {
        if (segment.vm_size == 0 || segment.name == "__PAGEZERO") {
            continue;
        }
        if (!segment_ranges_validated_ && !valid_segment_range(segment, bytes.size())) {
            throw std::runtime_error { "invalid file range in segment " +
                                       segment.name };
        }
        const auto base = align_down(segment.vm_address);
        const auto prefix = segment.vm_address - base;
        const auto mapping_size =
            align_up(static_cast<std::uint64_t>(prefix) + segment.vm_size);
        const auto permissions = vm_protection(segment.initial_protection);
        const VmMappingAttributes attributes {
            vm_protection(segment.max_protection), VmInheritance::Copy };

        const auto map_anonymous = [&](std::uint32_t range_start,
                                       std::uint32_t range_end) {
            if (range_start >= range_end)
                return;
            if (!memory.map(
                    range_start, range_end - range_start, permissions,
                    attributes)) {
                throw std::runtime_error { "failed to map segment " +
                                           segment.name };
            }

            const auto copy_start =
                std::max<std::uint64_t>(range_start, segment.vm_address);
            const auto copy_end = std::min<std::uint64_t>(
                range_end, static_cast<std::uint64_t>(segment.vm_address) +
                               segment.file_size);
            if (copy_start >= copy_end)
                return;
            const auto file_offset =
                static_cast<std::uint64_t>(segment.file_offset) +
                (copy_start - segment.vm_address);
            const auto copy_size = copy_end - copy_start;
            if (file_offset > bytes.size() ||
                copy_size > bytes.size() - file_offset) {
                throw std::runtime_error { "invalid file range in segment " +
                                           segment.name };
            }
            if (!memory.copy_in(static_cast<std::uint32_t>(copy_start),
                    bytes.subspan(static_cast<std::size_t>(file_offset),
                        static_cast<std::size_t>(copy_size)))) {
                throw std::runtime_error { "failed to populate segment " +
                                           segment.name };
            }
        };

        const bool immutable_file_segment =
            !fat_container_ && segment.file_size != 0 &&
            (immutable_file_view_ || !has_permission(permissions, MemoryPermission::Write)) &&
            segment.file_offset % AddressSpace::page_size ==
                segment.vm_address % AddressSpace::page_size;
        const auto mapping_end = base + mapping_size;
        if (!immutable_file_segment) {
            map_anonymous(base, mapping_end);
        } else {
            const auto file_guest_start =
                (static_cast<std::uint64_t>(segment.vm_address) +
                    AddressSpace::page_size - 1U) &
                ~(static_cast<std::uint64_t>(AddressSpace::page_size) - 1U);
            const auto file_guest_end =
                (static_cast<std::uint64_t>(segment.vm_address) +
                    segment.file_size) &
                ~(static_cast<std::uint64_t>(AddressSpace::page_size) - 1U);
            if (file_guest_end <= file_guest_start ||
                file_guest_start > mapping_end ||
                file_guest_end > mapping_end) {
                map_anonymous(base, mapping_end);
            } else {
                map_anonymous(
                    base, static_cast<std::uint32_t>(file_guest_start));
                const auto file_offset =
                    static_cast<std::uint64_t>(segment.file_offset) +
                    (file_guest_start - segment.vm_address);
                if (!memory.map_file(
                        static_cast<std::uint32_t>(file_guest_start),
                        static_cast<std::uint32_t>(
                            file_guest_end - file_guest_start),
                        permissions, path_, file_offset, file_generation_,
                        content_identity_, bytes_,
                        immutable_file_view_, batch_context, attributes)) {
                    // Use the parsed bytes when file backing is unavailable,
                    // including when the source generation has changed.
                    map_anonymous(static_cast<std::uint32_t>(file_guest_start),
                        static_cast<std::uint32_t>(file_guest_end));
                }
                map_anonymous(
                    static_cast<std::uint32_t>(file_guest_end), mapping_end);
            }
        }
        if (has_permission(permissions, MemoryPermission::Execute)) {
            memory.mark_translation_profile_stable(base, mapping_size);
        }
    }
}

std::string mach_file_type_name(std::uint32_t file_type)
{
    switch (file_type) {
    case 1:
        return "object";
    case 2:
        return "executable";
    case 3:
        return "fixed-vm shared library";
    case 4:
        return "core";
    case 5:
        return "preloaded executable";
    case 6:
        return "dynamic library";
    case 7:
        return "dynamic linker";
    case 8:
        return "bundle";
    default:
        return "type-" + std::to_string(file_type);
    }
}

std::string mach_cpu_name(std::uint32_t cpu_type, std::uint32_t cpu_subtype)
{
    if (cpu_type == cpu_type_arm64)
        return "ARM64";
    if (cpu_type != cpu_type_arm) {
        return "cpu-" + std::to_string(cpu_type);
    }
    switch (cpu_subtype & 0xffU) {
    case 5:
        return "ARMv4T";
    case 6:
        return "ARMv6";
    case 7:
        return "ARMv5TEJ";
    case 8:
        return "ARM-XScale";
    case 9:
        return "ARMv7";
    case 11:
        return "ARMv7s";
    default:
        return "ARM-subtype-" + std::to_string(cpu_subtype & 0xffU);
    }
}

} // namespace ilemu
