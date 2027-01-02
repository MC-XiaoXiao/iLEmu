// SPDX-License-Identifier: GPL-3.0-or-later
#include "foundation/dyld_cache_lookup_hle.hpp"
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/file_page_cache.hpp"
#include "foundation/firmware_routine.hpp"
#include "foundation/userland_hle.hpp"
#include <algorithm>
#include <array>
#include <utility>
#include <vector>

namespace ilemu {
namespace {
constexpr auto lookup_symbol =
    "__ZN4dyldL22findInSharedCacheImageEPKcPK4statPPK12macho_headerPS1_Pl";
// This static function's optimized ABI is r0=path, r1/r2/r3=header/path/slide
// outputs. Its unused stat argument was removed despite remaining in the name.
constexpr FirmwareRoutine lookup_routine { 116U,
    { 0x84, 0x73, 0xeb, 0x9b, 0xc8, 0xa6, 0x82, 0x5c, 0xab, 0xf9, 0x4d,
      0xb6, 0xb1, 0x5b, 0x13, 0x4e, 0x11, 0x7c, 0x25, 0x4c, 0x54, 0xf0,
      0x85, 0x06, 0x91, 0xdb, 0xd9, 0x30, 0xf8, 0xe6, 0x90, 0x39 } };
constexpr FirmwareRoutine compare_routine { 176U,
    { 0xf5, 0xc4, 0x88, 0x63, 0x51, 0x59, 0xdc, 0x39, 0x49, 0x11, 0xed,
      0x47, 0xd7, 0xb3, 0x3a, 0x42, 0x4b, 0x87, 0xef, 0xc2, 0x61, 0x73,
      0xb1, 0x14, 0xa9, 0xd9, 0x59, 0x66, 0x8c, 0x37, 0x11, 0x43 } };
std::uint32_t word(std::span<const std::byte> bytes, std::size_t offset)
{
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i)
        result |= std::to_integer<std::uint32_t>(bytes[offset + i]) << (8U * i);
    return result;
}
bool overlaps(std::uint32_t address, std::size_t size,
    std::uint32_t other, std::size_t other_size)
{
    return std::uint64_t { address } < std::uint64_t { other } + other_size &&
        std::uint64_t { other } < std::uint64_t { address } + size;
}
std::optional<std::string> private_string(AddressSpace& memory, std::uint32_t address)
{
    std::string result;
    while (result.size() < 4096U) {
        const auto current = std::uint64_t { address } + result.size();
        if (current > UINT32_MAX) return std::nullopt;
        const auto size = std::min<std::size_t>(4096U - result.size(),
            AddressSpace::page_size - (current & (AddressSpace::page_size - 1U)));
        const auto bytes = memory.try_read_private_data(static_cast<std::uint32_t>(current), size);
        if (!bytes) return std::nullopt;
        for (const auto byte : *bytes) {
            if (byte == std::byte{}) return result;
            result.push_back(std::to_integer<char>(byte));
        }
    }
    return std::nullopt;
}
struct LookupState {
    std::shared_ptr<const DyldSharedCache> cache;
    std::shared_ptr<const ImmutableFileView> file;
    std::vector<AddressSpace::ImmutableFileDataRange> ranges;
    std::uint32_t base{}, table{};
    std::uint64_t validated_generation{};
    bool layout_ready{};

    bool prepare(AddressSpace& memory, std::shared_ptr<const DyldSharedCache> current,
        std::uint32_t cache_base)
    {
        if (cache != current || base != cache_base) {
            cache = std::move(current);
            base = cache_base;
            layout_ready = false;
            validated_generation = 0;
            file = cache->immutable_file_view_at(0);
        }
        if (!layout_ready) {
            ranges.clear();
            if (!file || file->size() < 32U) return false;
            const auto bytes = file->bytes();
            table = word(bytes, 24U);
            const auto count = word(bytes, 28U);
            if (count != cache->images().size() || count > 65536U ||
                std::uint64_t { table } + std::uint64_t { count } * 32U > bytes.size())
                return false;
            const auto include = [&](std::uint64_t offset, std::size_t size) {
                if (offset + size > file->size() ||
                    offset + size > (std::uint64_t { 1 } << 32U) - base) return false;
                if (size != 0U)
                    ranges.push_back({ static_cast<std::uint32_t>(offset),
                        static_cast<std::uint32_t>(size) });
                return true;
            };
            if (!include(0U, 32U) || !include(table, std::size_t { count } * 32U)) return false;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto image = cache->images()[i];
                const auto path = word(bytes, table + std::size_t { i } * 32U + 24U);
                if (!include(path, image.path.size() + 1U)) return false;
                const auto text = bytes.subspan(path, image.path.size() + 1U);
                if (text.back() != std::byte{} ||
                    std::string_view { reinterpret_cast<const char*>(text.data()), image.path.size() } != image.path)
                    return false;
            }
            std::ranges::sort(ranges, {}, &AddressSpace::ImmutableFileDataRange::offset);
            std::size_t retained = 0;
            for (const auto& range : ranges) {
                if (retained != 0U && range.offset <=
                        std::uint64_t { ranges[retained - 1U].offset } + ranges[retained - 1U].size) {
                    auto& previous = ranges[retained - 1U];
                    previous.size = static_cast<std::uint32_t>(std::max(
                        std::uint64_t { previous.offset } + previous.size,
                        std::uint64_t { range.offset } + range.size) - previous.offset);
                } else {
                    ranges[retained++] = range;
                }
            }
            ranges.resize(retained);
            layout_ready = true;
        }
        if (!file || ranges.empty()) return false;
        const auto generation = memory.executable_content_generation();
        if (validated_generation == generation) return true;
        if (!memory.matches_immutable_file_data(base, ranges, *file)) return false;
        validated_generation = generation;
        return true;
    }
};

bool admit_routine(UserlandHleCall& call, std::uint32_t address,
    const FirmwareRoutine& routine)
{
    if (!call.memory().try_read_private_data(address, routine.size)) {
        call.resume_original_persistently();
        return false;
    }
    if (!routine.matches(call.memory(), address)) {
        call.resume_original();
        return false;
    }
    return true;
}

void lookup(UserlandHleCall& call, LookupState& state,
    const std::function<std::shared_ptr<const DyldSharedCache>()>& get_cache)
{
    auto& memory = call.memory();
    const AddressSpace::ExclusiveAccess access { memory };
    const auto entry = call.symbol_address(lookup_symbol);
    if (call.cpu().guest_debugging_enabled() || (call.cpu().cpsr() & (1U << 9U)) ||
        !entry) {
        call.resume_original();
        return;
    }
    // Check the entry contract before touching version-specific offsets.
    if (!admit_routine(call, *entry, lookup_routine) ||
        !admit_routine(call, *entry + 0x13820U, compare_routine))
        return;
    const auto cache = get_cache();
    const auto base = memory.read32(*entry + 0x20540U);
    if (!cache || !base || *base == 0U) {
        call.resume_original_persistently();
        return;
    }
    if (!state.prepare(memory, cache, *base)) {
        call.resume_original_persistently();
        return;
    }
    const auto path = private_string(memory, call.argument(0U));
    const auto sp = call.cpu().registers()[13];
    if (!path || sp < 68U || (sp & 3U) ||
        !memory.accessible(sp - 68U, 68U, MemoryPermission::Write) ||
        !memory.try_read_private_data(sp - 68U, 68U) ||
        overlaps(call.argument(0U), path->size() + 1U, sp - 68U, 68U) ||
        overlaps(*entry + 0x20540U, 12U, sp - 68U, 68U)) {
        call.resume_original_persistently();
        return;
    }
    // Reuse generation-owned paths and first-match ordering. No process-local
    // duplicate path index, and no replacement of dyld's surrounding load logic.
    const auto image = cache->find_image(*path);
    if (!image) {
        call.set_return(0U);
        return;
    }
    const auto slide = memory.read32(*entry + 0x20548U);
    if (!slide) {
        call.resume_original_persistently();
        return;
    }
    const auto bytes = state.file->bytes();
    const auto path_offset = word(bytes, state.table + std::size_t { image->index } * 32U + 24U);
    const std::array values { static_cast<std::uint32_t>(image->unslid_load_address) + *slide,
        *base + path_offset, *slide };
    std::array<std::array<std::byte, 4>, 3> output;
    std::array<AddressSpace::CopyInOperation, 3> operations;
    for (std::size_t i = 0; i < output.size(); ++i) {
        const auto destination = call.argument(i + 1U);
        if (overlaps(destination, 4U, *entry + 0x20540U, 12U) ||
            overlaps(destination, 4U, sp - 68U, 68U)) {
            call.resume_original_persistently();
            return;
        }
        for (unsigned byte = 0; byte < 4U; ++byte)
            output[i][byte] = static_cast<std::byte>(values[i] >> (byte * 8U));
        operations[i] = { destination, output[i] };
    }
    // Preflight all stores before publishing any output. Unsupported/faulting
    // destinations execute the original routine, including partial-store faults.
    // Aliasing output pointers retain the firmware's header, path, slide order.
    if (!memory.try_copy_to_private_data(operations)) {
        call.resume_original_persistently();
        return;
    }
    call.set_return(1U);
}
} // namespace

void register_dyld_cache_lookup_hle(UserlandHleRegistry& registry,
    ArmArchitectureVersion architecture,
    std::function<std::shared_ptr<const DyldSharedCache>()> cache)
{
    if (architecture != ArmArchitectureVersion::Armv7) return;
    auto state = std::make_shared<LookupState>();
    registry.register_function("/dyld", lookup_symbol,
        [state = std::move(state), cache = std::move(cache)](UserlandHleCall& call) {
            lookup(call, *state, cache);
        }, UserlandHleRegistry::SymbolLookup::Image,
        UserlandHleRegistry::EntryPatch::InstructionFetch,
        UserlandHleRegistry::RoutineKind::Acceleration);
}
} // namespace ilemu
