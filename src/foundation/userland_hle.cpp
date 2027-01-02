// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Register and dispatch guest userland call adapters with access to
// native fallback paths.

#include "foundation/userland_hle.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/macho.hpp"
#include "foundation/output.hpp"
#include "foundation/performance.hpp"
#include "hle_measurement.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t arm_svc_opcode = 0xef000000U;
    constexpr std::uint32_t arm_thumb_state_bit = 1U << 5U;
    constexpr std::uint16_t continuation_hle_call = userland_hle_call_mask;
    constexpr std::uint16_t thread_callback_return_hle_call =
        userland_hle_call_mask - 1U;
    constexpr std::string_view continuation_symbol { "<guest-continuation>" };
    constexpr std::string_view thread_callback_symbol {
        "<guest-thread-callback>"
    };
    constexpr std::uint32_t first_string_page_candidate = 0x3fff0000U;
    constexpr std::uint32_t lowest_string_page_candidate = 0x3f000000U;
    constexpr std::uint32_t first_data_page_candidate = 0x50000000U;
    constexpr std::uint32_t data_region_end = 0x60000000U;
    constexpr std::size_t maximum_traced_hle_symbols = 512;

    std::atomic<std::uint64_t> hle_image_plan_builds { };
    std::atomic<std::uint64_t> hle_image_plan_hits { };
    std::atomic<std::uint64_t> hle_generation_plan_builds { };
    std::atomic<std::uint64_t> hle_generation_plan_hits { };
    std::atomic<std::uint64_t> hle_generation_plan_artifact_builds { };
    std::atomic<std::uint64_t> hle_generation_plan_artifact_hits { };
    std::atomic<std::uint64_t> hle_relevant_images { };
    std::atomic<std::uint64_t> hle_expected_patches { };
    std::atomic<std::uint64_t> hle_installed_patches { };
    std::atomic<std::uint64_t> hle_batch_applies { };
    std::atomic<std::uint64_t> hle_invalidation_ranges { };
    std::atomic<std::uint64_t> hle_batch_failures { };

    void append_plan_u8(std::vector<std::byte>& bytes, std::uint8_t value)
    {
        bytes.push_back(static_cast<std::byte>(value));
    }

    void append_plan_u32(std::vector<std::byte>& bytes, std::uint32_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index)
            bytes.push_back(static_cast<std::byte>(value >> (index * 8U)));
    }

    void append_plan_u64(std::vector<std::byte>& bytes, std::uint64_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index)
            bytes.push_back(static_cast<std::byte>(value >> (index * 8U)));
    }

    constexpr std::string_view hle_plan_magic_v2 { "ILEMU-HLE-PLAN" };
    constexpr std::uint32_t hle_plan_artifact_version_v2 = 3U;
    // Increment when metadata lookup semantics change without changing the
    // serialized plan layout, so persisted plans are rebuilt from the firmware.
    constexpr std::uint32_t hle_plan_builder_version = 10U;
    constexpr std::size_t hle_plan_header_size_v2 = 123U;
    constexpr std::size_t hle_plan_patch_record_size_v2 = 70U;
    constexpr std::size_t hle_plan_range_record_size_v2 = 12U;

    [[nodiscard]] std::optional<std::uint32_t> plan_artifact_u32(
        std::span<const std::byte> bytes, std::uint64_t offset) noexcept
    {
        if (offset > bytes.size() ||
            sizeof(std::uint32_t) > bytes.size() - offset)
            return std::nullopt;
        std::uint32_t value = 0;
        for (std::size_t index = 0; index < sizeof(value); ++index)
            value |= static_cast<std::uint32_t>(
                         std::to_integer<std::uint8_t>(bytes[offset + index]))
                     << static_cast<unsigned>(index * 8U);
        return value;
    }

    [[nodiscard]] std::optional<std::uint64_t> plan_artifact_u64(
        std::span<const std::byte> bytes, std::uint64_t offset) noexcept
    {
        if (offset > bytes.size() ||
            sizeof(std::uint64_t) > bytes.size() - offset)
            return std::nullopt;
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < sizeof(value); ++index)
            value |= static_cast<std::uint64_t>(
                         std::to_integer<std::uint8_t>(bytes[offset + index]))
                     << static_cast<unsigned>(index * 8U);
        return value;
    }

    [[nodiscard]] bool plan_artifact_table_fits(
        std::span<const std::byte> bytes, std::uint64_t offset,
        std::uint64_t count, std::uint64_t element_size) noexcept
    {
        return element_size != 0U && count <= bytes.size() / element_size &&
               offset <= bytes.size() &&
               count * element_size <= bytes.size() - offset;
    }

    void write_plan_u32(
        std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index)
            bytes[offset + index] =
                static_cast<std::byte>(value >> (index * 8U));
    }

    void write_plan_u64(
        std::vector<std::byte>& bytes, std::size_t offset, std::uint64_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index)
            bytes[offset + index] =
                static_cast<std::byte>(value >> (index * 8U));
    }

    [[nodiscard]] std::optional<std::string_view> plan_artifact_string(
        std::span<const std::byte> bytes, std::uint64_t string_offset,
        std::uint64_t string_size, std::uint32_t offset,
        std::uint32_t size) noexcept
    {
        if (offset > string_size || size > string_size - offset ||
            string_offset > bytes.size() ||
            static_cast<std::uint64_t>(offset) + size >
                bytes.size() - string_offset)
            return std::nullopt;
        return std::string_view { reinterpret_cast<const char*>(
                                      bytes.data() + string_offset + offset),
            size };
    }

    [[nodiscard]] std::string hle_plan_artifact_name(std::string_view plan_key)
    {
        const auto key_bytes = std::span<const std::byte> {
            reinterpret_cast<const std::byte*>(plan_key.data()), plan_key.size()
        };
        return "hle-plan-v2-" + sha256(key_bytes).hex() + ".artifact";
    }

    bool path_has_suffix(std::string_view path, std::string_view suffix)
    {
        return path.size() >= suffix.size() &&
               path.substr(path.size() - suffix.size()) == suffix;
    }

    std::array<std::byte, 4> little_endian_word(std::uint32_t value)
    {
        return {
            static_cast<std::byte>(value & 0xffU),
            static_cast<std::byte>((value >> 8U) & 0xffU),
            static_cast<std::byte>((value >> 16U) & 0xffU),
            static_cast<std::byte>((value >> 24U) & 0xffU),
        };
    }

    std::array<std::byte, 2> little_endian_halfword(std::uint16_t value)
    {
        return {
            static_cast<std::byte>(value & 0xffU),
            static_cast<std::byte>((value >> 8U) & 0xffU),
        };
    }

    std::uint16_t halfword_from_little_endian(
        std::span<const std::byte, 2> bytes)
    {
        return static_cast<std::uint16_t>(
            std::to_integer<std::uint16_t>(bytes[0]) |
            (std::to_integer<std::uint16_t>(bytes[1]) << 8U));
    }

    std::uint32_t word_from_little_endian(std::span<const std::byte, 4> bytes)
    {
        return std::to_integer<std::uint32_t>(bytes[0]) |
               (std::to_integer<std::uint32_t>(bytes[1]) << 8U) |
               (std::to_integer<std::uint32_t>(bytes[2]) << 16U) |
               (std::to_integer<std::uint32_t>(bytes[3]) << 24U);
    }

    bool thumb_instruction_is_32_bit(std::uint16_t instruction) noexcept
    {
        // Thumb-2 instructions have one of the 11101, 11110, or 11111 first
        // halfword prefixes. Thumb-1's unconditional branch occupies 11100.
        return (instruction & 0xf800U) >= 0xe800U;
    }

    // Build once per image, before registration filtering can hide local
    // symbols. Only section and absolute definitions carry addresses.
    class FrontendPatchExtents {
    public:
        explicit FrontendPatchExtents(const MachOImage& image) : image_(image) { }

        bool allows_eight_bytes(std::uint32_t address)
        {
            if (!definitions_) {
                auto& values = definitions_.emplace();
                values.reserve(image_.symbols().size());
                for (const auto& symbol : image_.symbols()) {
                    const auto type = symbol.type & 0x0eU;
                    if (!(symbol.type & 0xe0U) && (type == 0x0eU || type == 0x02U))
                        values.push_back(symbol.value);
                }
                std::ranges::sort(values);
            }
            const auto next = std::ranges::upper_bound(*definitions_, address);
            if (next != definitions_->end() && *next - address < 8U)
                return false;
            const auto fits = [address](std::uint32_t start, std::uint32_t size) {
                return address >= start && size >= 8U && address - start <= size - 8U;
            };
            for (const auto& segment : image_.segments()) {
                if (!(segment.initial_protection & 4) ||
                    !fits(segment.vm_address, segment.vm_size))
                    continue;
                for (const auto& section : segment.sections)
                    if (fits(section.address, section.size))
                        return true;
            }
            return false;
        }

    private:
        const MachOImage& image_;
        std::optional<std::vector<std::uint32_t>> definitions_;
    };

    std::size_t thumb_patch_size(const MachOImage& image, std::uint32_t address,
        ArmArchitectureVersion architecture)
    {
        if (architecture == ArmArchitectureVersion::Armv6K)
            return sizeof(std::uint16_t);
        const auto instruction = image.read_vm_u16(address & ~1U);
        return instruction && thumb_instruction_is_32_bit(*instruction)
                   ? 2U * sizeof(std::uint16_t)
                   : sizeof(std::uint16_t);
    }

    std::vector<std::byte> make_thumb_hle_patch(std::size_t patch_size)
    {
        const auto svc = little_endian_halfword(
            static_cast<std::uint16_t>(0xdf00U | userland_hle_thumb_svc));
        std::vector<std::byte> patch { svc.begin(), svc.end() };
        if (patch_size == 4U) {
            const auto nop = little_endian_halfword(0xbf00U);
            patch.insert(patch.end(), nop.begin(), nop.end());
        }
        return patch;
    }

    std::vector<std::byte> make_persistent_arm_trampoline(
        std::span<const std::byte> original, std::uint32_t entry)
    {
        const auto instruction = word_from_little_endian(
            std::span<const std::byte, 4> { original.data(), 4U });
        constexpr std::uint32_t literal_load_mask = 0x0f7f0000U;
        constexpr std::uint32_t literal_word_load = 0x051f0000U;
        const auto target_register = (instruction >> 12U) & 0xfU;
        if (original.size() == 4U &&
            (instruction & literal_load_mask) == literal_word_load &&
            target_register != 15U) {
            const auto condition = instruction & 0xf0000000U;
            const auto immediate = instruction & 0xfffU;
            const auto original_pc = entry + 8U;
            const auto literal_address = (instruction & (1U << 23U)) != 0U
                                             ? original_pc + immediate
                                             : original_pc - immediate;
            // A PC-relative first instruction cannot simply be copied to the
            // trampoline: its literal address would move with the PC. Load the
            // original absolute literal address first, then execute the
            // equivalent register-indirect load before returning to the second
            // instruction.
            const std::array words {
                condition | 0x059f0008U | (target_register << 12U),
                condition | 0x05900000U | (target_register << 16U) |
                    (target_register << 12U),
                0xe59ff004U,
                0xe1a00000U,
                literal_address,
                entry + 4U,
            };
            std::vector<std::byte> code;
            code.reserve(words.size() * sizeof(std::uint32_t));
            for (const auto word : words) {
                const auto encoded = little_endian_word(word);
                code.insert(code.end(), encoded.begin(), encoded.end());
            }
            return code;
        }

        std::vector<std::byte> code;
        code.reserve(original.size() + 2U * sizeof(std::uint32_t));
        code.insert(code.end(), original.begin(), original.end());
        const auto jump = little_endian_word(0xe51ff004U);
        const auto target = little_endian_word(
            entry + static_cast<std::uint32_t>(original.size()));
        code.insert(code.end(), jump.begin(), jump.end());
        code.insert(code.end(), target.begin(), target.end());
        return code;
    }

    std::vector<std::byte> make_persistent_thumb_trampoline(
        std::span<const std::byte> original, std::uint32_t entry)
    {
        const auto append_halfword = [](std::vector<std::byte>& code,
                                         std::uint16_t value) {
            const auto encoded = little_endian_halfword(value);
            code.insert(code.end(), encoded.begin(), encoded.end());
        };
        const auto append_word = [](std::vector<std::byte>& code,
                                     std::uint32_t value) {
            const auto encoded = little_endian_word(value);
            code.insert(code.end(), encoded.begin(), encoded.end());
        };
        const auto append_arm_return = [&](std::vector<std::byte>& code,
                                           std::uint32_t target) {
            // BX pc enters ARM state at the next aligned word. The ARM literal
            // load then returns to the requested Thumb address without
            // borrowing a guest register or changing condition flags.
            append_halfword(code, 0x4778U); // bx pc
            append_halfword(code, 0x46c0U); // nop / ARM alignment
            append_word(code, 0xe51ff004U); // ldr pc, [pc, #-4]
            append_word(code, target | 1U);
        };

        if (original.size() == 4U) {
            // ARMv7 may start a Thumb entry with a Thumb-2 instruction. Keep
            // both halfwords together; resuming at entry + 2 would execute the
            // second halfword as an unrelated instruction and can corrupt the
            // guest stack.
            std::vector<std::byte> code;
            code.reserve(original.size() + 3U * sizeof(std::uint32_t));
            code.insert(code.end(), original.begin(), original.end());
            append_arm_return(code, entry + 4U);
            return code;
        }

        if (original.size() != sizeof(std::uint16_t))
            return { };
        const auto instruction = halfword_from_little_endian(
            std::span<const std::byte, 2> { original.data(), 2U });

        constexpr std::uint16_t literal_load_mask = 0xf800U;
        constexpr std::uint16_t literal_word_load = 0x4800U;
        if ((instruction & literal_load_mask) == literal_word_load) {
            const auto target_register = (instruction >> 8U) & 0x7U;
            const auto original_pc = (entry + 4U) & ~3U;
            const auto literal_address =
                original_pc + ((instruction & 0xffU) << 2U);
            std::vector<std::byte> code;
            code.reserve(5U * sizeof(std::uint32_t));
            // Load the original absolute literal address into the destination,
            // then perform the load that the relocated Thumb instruction
            // intended.
            append_halfword(code, static_cast<std::uint16_t>(
                                      0x4800U | (target_register << 8U) | 3U));
            append_halfword(
                code, static_cast<std::uint16_t>(
                          0x6800U | (target_register << 3U) | target_register));
            append_arm_return(code, entry + 2U);
            append_word(code, literal_address);
            return code;
        }

        constexpr std::uint16_t address_load_mask = 0xf800U;
        constexpr std::uint16_t address_load = 0xa000U;
        if ((instruction & address_load_mask) == address_load) {
            const auto target_register = (instruction >> 8U) & 0x7U;
            const auto original_pc = (entry + 4U) & ~3U;
            const auto address = original_pc + ((instruction & 0xffU) << 2U);
            std::vector<std::byte> code;
            code.reserve(5U * sizeof(std::uint32_t));
            append_halfword(code, static_cast<std::uint16_t>(
                                      0x4800U | (target_register << 8U) | 3U));
            append_halfword(code, 0x46c0U); // nop
            append_arm_return(code, entry + 2U);
            append_word(code, address);
            return code;
        }

        constexpr std::uint16_t unconditional_branch_mask = 0xf800U;
        constexpr std::uint16_t unconditional_branch = 0xe000U;
        if ((instruction & unconditional_branch_mask) == unconditional_branch) {
            auto displacement = static_cast<std::int32_t>(instruction & 0x7ffU)
                                << 1U;
            if (displacement >= 0x800)
                displacement -= 0x1000;
            std::vector<std::byte> code;
            code.reserve(3U * sizeof(std::uint32_t));
            append_arm_return(code,
                static_cast<std::uint32_t>(
                    static_cast<std::int64_t>(entry + 4U) + displacement));
            return code;
        }

        constexpr std::uint16_t conditional_branch_mask = 0xf000U;
        constexpr std::uint16_t conditional_branch = 0xd000U;
        const auto condition = (instruction >> 8U) & 0xfU;
        if ((instruction & conditional_branch_mask) == conditional_branch &&
            condition < 0xeU) {
            auto displacement = static_cast<std::int32_t>(instruction & 0xffU)
                                << 1U;
            if (displacement >= 0x100)
                displacement -= 0x200;
            const auto taken = static_cast<std::uint32_t>(
                static_cast<std::int64_t>(entry + 4U) + displacement);
            std::vector<std::byte> code;
            code.reserve(7U * sizeof(std::uint32_t));
            append_halfword(
                code, static_cast<std::uint16_t>(0xd006U | (condition << 8U)));
            append_halfword(code, 0x46c0U); // nop
            append_arm_return(code, entry + 2U);
            append_arm_return(code, taken);
            return code;
        }

        std::vector<std::byte> code;
        code.reserve(4U * sizeof(std::uint32_t));
        code.insert(code.end(), original.begin(), original.end());
        append_halfword(code, 0x46c0U); // align the state transition
        append_arm_return(code, entry + 2U);
        return code;
    }

    bool append_utf8(std::string& output, std::uint32_t codepoint)
    {
        if (codepoint <= 0x7fU) {
            output.push_back(static_cast<char>(codepoint));
        } else if (codepoint <= 0x7ffU) {
            output.push_back(static_cast<char>(0xc0U | (codepoint >> 6U)));
            output.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
        } else if (codepoint <= 0xffffU) {
            output.push_back(static_cast<char>(0xe0U | (codepoint >> 12U)));
            output.push_back(
                static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
            output.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
        } else if (codepoint <= 0x10ffffU) {
            output.push_back(static_cast<char>(0xf0U | (codepoint >> 18U)));
            output.push_back(
                static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3fU)));
            output.push_back(
                static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
            output.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
        } else {
            return false;
        }
        return true;
    }

    std::optional<std::string> read_utf16_string(const AddressSpace& memory,
        std::uint32_t address, std::size_t maximum_size,
        std::optional<std::size_t> expected_units = std::nullopt)
    {
        std::string result;
        const auto limit = expected_units.value_or(maximum_size);
        if (limit > maximum_size)
            return std::nullopt;
        for (std::size_t index = 0; index < limit; ++index) {
            const auto offset = static_cast<std::uint64_t>(index) * 2U;
            if (offset > std::numeric_limits<std::uint32_t>::max() - address)
                return std::nullopt;
            const auto first =
                memory.read16(address + static_cast<std::uint32_t>(offset));
            if (!first)
                return std::nullopt;
            if (*first == 0)
                return expected_units ? std::nullopt : std::optional { result };
            std::uint32_t codepoint = *first;
            if (*first >= 0xd800U && *first <= 0xdbffU) {
                if (++index >= limit)
                    return std::nullopt;
                const auto second_offset =
                    static_cast<std::uint64_t>(index) * 2U;
                if (second_offset >
                    std::numeric_limits<std::uint32_t>::max() - address) {
                    return std::nullopt;
                }
                const auto second = memory.read16(
                    address + static_cast<std::uint32_t>(second_offset));
                if (!second || *second < 0xdc00U || *second > 0xdfffU)
                    return std::nullopt;
                codepoint =
                    0x10000U +
                    ((static_cast<std::uint32_t>(*first) - 0xd800U) << 10U) +
                    (static_cast<std::uint32_t>(*second) - 0xdc00U);
            } else if (*first >= 0xdc00U && *first <= 0xdfffU) {
                return std::nullopt;
            }
            if (!append_utf8(result, codepoint) || result.size() > maximum_size)
                return std::nullopt;
        }
        return expected_units ? std::optional { result } : std::nullopt;
    }

} // namespace

std::size_t UserlandHleRegistry::SharedHlePlan::patch_count() const noexcept
{
    return artifact_view_ ? mapped_patch_count_ : patches.size();
}

UserlandHleRegistry::SharedHlePatchView
UserlandHleRegistry::SharedHlePlan::patch_view(std::size_t index) const
{
    if (!artifact_view_) {
        if (index >= patches.size())
            return { };
        const auto& patch = patches[index];
        std::optional<HleRuleView> rule;
        if (patch.rule) {
            const auto& source = *patch.rule;
            rule = HleRuleView { source.image_suffix, source.symbol,
                source.prefix, source.virtual_address,
                source.objc_method
                    ? std::optional { std::pair<std::string_view,
                          std::string_view> { source.objc_method->first,
                          source.objc_method->second } }
                    : std::nullopt,
                source.objc_class_method, source.guest_function };
        }
        return SharedHlePatchView { patch.image_index, patch.file_index,
            patch.file_offset, patch.patch_size, patch.thumb,
            patch.guest_function, patch.symbol, std::move(rule),
            patch.patchable_8 };
    }
    const auto bytes = artifact_view_->bytes();
    if (index >= mapped_patch_count_)
        return { };
    const auto base =
        mapped_patch_records_offset_ +
        static_cast<std::uint64_t>(index) * hle_plan_patch_record_size_v2;
    const auto image_index = plan_artifact_u32(bytes, base);
    const auto file_index = plan_artifact_u32(bytes, base + 4U);
    const auto file_offset = plan_artifact_u64(bytes, base + 8U);
    const auto symbol_offset = plan_artifact_u32(bytes, base + 19U);
    const auto symbol_size = plan_artifact_u32(bytes, base + 23U);
    if (!image_index || !file_index || !file_offset || !symbol_offset ||
        !symbol_size)
        return { };
    const auto symbol = plan_artifact_string(bytes, mapped_string_offset_,
        mapped_string_size_, *symbol_offset, *symbol_size);
    if (!symbol)
        return { };
    SharedHlePatchView result { *image_index, *file_index, *file_offset,
        std::to_integer<std::uint8_t>(bytes[base + 16U]),
        std::to_integer<std::uint8_t>(bytes[base + 17U]) != 0U,
        std::to_integer<std::uint8_t>(bytes[base + 18U]) != 0U, *symbol,
        std::nullopt, bytes[base + 69U] == std::byte { 1 } };
    const auto rule_present = std::to_integer<std::uint8_t>(bytes[base + 27U]);
    if (rule_present > 1U)
        return { };
    if (rule_present != 0U) {
        const auto rule_image_offset = plan_artifact_u32(bytes, base + 28U);
        const auto rule_image_size = plan_artifact_u32(bytes, base + 32U);
        const auto rule_symbol_offset = plan_artifact_u32(bytes, base + 36U);
        const auto rule_symbol_size = plan_artifact_u32(bytes, base + 40U);
        const auto address = plan_artifact_u32(bytes, base + 46U);
        const auto class_offset = plan_artifact_u32(bytes, base + 51U);
        const auto class_size = plan_artifact_u32(bytes, base + 55U);
        const auto selector_offset = plan_artifact_u32(bytes, base + 59U);
        const auto selector_size = plan_artifact_u32(bytes, base + 63U);
        if (!rule_image_offset || !rule_image_size || !rule_symbol_offset ||
            !rule_symbol_size || !address || !class_offset || !class_size ||
            !selector_offset || !selector_size)
            return { };
        const auto rule_image =
            plan_artifact_string(bytes, mapped_string_offset_,
                mapped_string_size_, *rule_image_offset, *rule_image_size);
        const auto rule_symbol =
            plan_artifact_string(bytes, mapped_string_offset_,
                mapped_string_size_, *rule_symbol_offset, *rule_symbol_size);
        if (!rule_image || !rule_symbol)
            return { };
        const auto address_present =
            std::to_integer<std::uint8_t>(bytes[base + 45U]);
        const auto objc_present =
            std::to_integer<std::uint8_t>(bytes[base + 50U]);
        const auto class_method =
            std::to_integer<std::uint8_t>(bytes[base + 67U]);
        const auto rule_guest_function =
            std::to_integer<std::uint8_t>(bytes[base + 68U]);
        if (address_present > 1U || objc_present > 1U || class_method > 1U ||
            rule_guest_function > 1U)
            return { };
        std::optional<std::pair<std::string_view, std::string_view>>
            objc_method;
        if (objc_present != 0U) {
            const auto class_name =
                plan_artifact_string(bytes, mapped_string_offset_,
                    mapped_string_size_, *class_offset, *class_size);
            const auto selector =
                plan_artifact_string(bytes, mapped_string_offset_,
                    mapped_string_size_, *selector_offset, *selector_size);
            if (!class_name || !selector)
                return { };
            objc_method = std::pair { *class_name, *selector };
        }
        result.rule = HleRuleView { *rule_image, *rule_symbol,
            std::to_integer<std::uint8_t>(bytes[base + 44U]) != 0U,
            address_present != 0U ? std::optional { *address } : std::nullopt,
            std::move(objc_method), class_method != 0U,
            rule_guest_function != 0U };
    }
    return result;
}

std::optional<std::pair<std::size_t, std::size_t>>
UserlandHleRegistry::SharedHlePlan::file_range(std::uint32_t file_index) const
{
    if (!artifact_view_) {
        const auto found = file_ranges.find(file_index);
        return found == file_ranges.end() ? std::nullopt
                                          : std::optional { found->second };
    }
    const auto bytes = artifact_view_->bytes();
    std::size_t first = 0;
    std::size_t last = mapped_range_count_;
    while (first < last) {
        const auto middle = first + (last - first) / 2U;
        const auto base =
            mapped_range_records_offset_ +
            static_cast<std::uint64_t>(middle) * hle_plan_range_record_size_v2;
        const auto candidate = plan_artifact_u32(bytes, base);
        if (!candidate)
            return std::nullopt;
        if (*candidate < file_index)
            first = middle + 1U;
        else
            last = middle;
    }
    if (first >= mapped_range_count_)
        return std::nullopt;
    const auto base =
        mapped_range_records_offset_ +
        static_cast<std::uint64_t>(first) * hle_plan_range_record_size_v2;
    const auto candidate = plan_artifact_u32(bytes, base);
    if (!candidate || *candidate != file_index)
        return std::nullopt;
    const auto begin = plan_artifact_u32(bytes, base + 4U);
    const auto end = plan_artifact_u32(bytes, base + 8U);
    if (!begin || !end || *begin > *end || *end > mapped_patch_count_)
        return std::nullopt;
    return std::pair { static_cast<std::size_t>(*begin),
        static_cast<std::size_t>(*end) };
}

void UserlandHleRegistry::SharedHlePlan::build_image_patch_index()
{
    image_patch_indices_.clear();
    for (std::size_t index = 0; index < patch_count(); ++index) {
        const auto patch = patch_view(index);
        image_patch_indices_[{ patch.file_index, patch.image_index }].push_back(
            index);
    }
}

const std::vector<std::size_t>*
UserlandHleRegistry::SharedHlePlan::patches_for_image(
    std::uint32_t file_index, std::uint32_t image_index) const
{
    const auto found = image_patch_indices_.find({ file_index, image_index });
    return found == image_patch_indices_.end() ? nullptr : &found->second;
}

UserlandHleCall::UserlandHleCall(UserlandHleRegistry& registry, Cpu& cpu,
    AddressSpace& memory, Output& output, std::uint32_t process_id,
    std::string_view symbol, std::uint8_t prefix_arguments)
    : registry_ { registry }
    , cpu_ { cpu }
    , memory_ { memory }
    , output_ { output }
    , process_id_ { process_id }
    , symbol_ { symbol }
    , prefix_argument_count_ { prefix_arguments }
{
    std::copy_n(cpu_.registers().begin(), prefix_argument_count_,
        prefix_arguments_.begin());
}

bool UserlandHleCall::arguments_would_fault(std::size_t count) const
{
    const auto words = count + prefix_argument_count_;
    return words > 4U && would_fault(cpu_.registers()[13], (words - 4U) * 4U);
}

std::uint32_t UserlandHleCall::argument(std::size_t index) const
{
    if (saved_arguments_ && index < saved_arguments_->size())
        return (*saved_arguments_)[index];
    if (index > std::numeric_limits<std::size_t>::max() -
                    prefix_argument_count_)
        return 0U;
    index += prefix_argument_count_;
    const auto& registers = cpu_.registers();
    if (index < 4)
        return registers[index];
    const auto stack_offset = static_cast<std::uint64_t>(index - 4U) * 4U;
    if (stack_offset >
        std::numeric_limits<std::uint32_t>::max() - registers[13]) {
        return 0;
    }
    return memory_
        .read32(registers[13] + static_cast<std::uint32_t>(stack_offset))
        .value_or(0);
}

std::optional<std::uint32_t> UserlandHleCall::prefix_argument(
    std::size_t index) const
{
    return index < prefix_argument_count_
               ? std::optional { prefix_arguments_[index] }
               : std::nullopt;
}

std::vector<std::string> UserlandHleCall::installed_functions(
    std::string_view prefix) const
{
    std::vector<std::string> result;
    if (!registry_.installed_symbols_)
        return result;
    // Only prefix enumeration needs lexical order. Keep row numbers stable
    // across image publications and sort just the requested exports here.
    for (const auto& item : *registry_.installed_symbols_)
        if (item->name.starts_with(prefix) && registry_.has_call(item->binding.address))
            result.push_back(item->name);
    std::ranges::sort(result);
    return result;
}

std::optional<std::vector<std::byte>> UserlandHleCall::original_function_code(
    std::string_view symbol, std::size_t size) const
{
    const auto address = symbol_address(symbol);
    if (!address)
        return std::nullopt;
    auto bytes = memory_.read_bytes(*address, size);
    if (!bytes)
        return std::nullopt;
    if (const auto installed = registry_.installed_call(*address)) {
        const auto& original = installed->original;
        std::copy_n(original.begin(), std::min(original.size(), bytes->size()),
            bytes->begin());
    }
    return bytes;
}

std::optional<std::uint32_t> UserlandHleCall::callable_alias(
    std::string_view symbol, std::uint8_t prefix_arguments)
{
    const auto source = symbol_address(symbol);
    if (!source)
        return std::nullopt;
    const auto installed = registry_.installed_call(*source);
    if (!installed)
        return std::nullopt;
    return callable_entry(installed->id, symbol, prefix_arguments);
}

std::optional<std::uint32_t> UserlandHleCall::callable_handler(
    std::string_view image_suffix, std::string_view symbol,
    std::uint8_t prefix_arguments)
{
    const auto* registration = registry_.select_registration(image_suffix, symbol);
    if (registration == nullptr || registration->prefix ||
        registration->image_suffix != image_suffix ||
        !registry_.installs_registration(*registration))
        return std::nullopt;
    return callable_entry(registration->id, symbol, prefix_arguments);
}

bool UserlandHleRegistry::owns_trampoline(std::uint32_t address) const
{
    const auto page = address & ~(AddressSpace::page_size - 1U);
    const auto found = trampoline_pages_.find(page);
    return found != trampoline_pages_.end() && found->second.valid();
}

std::optional<std::uint32_t> UserlandHleRegistry::allocate_trampoline(Cpu& cpu,
    std::uint32_t& cursor, std::uint32_t limit, std::span<const std::byte> code)
{
    constexpr auto size = AddressSpace::page_size;
    while (cursor < limit) {
        const auto page = cursor & ~(size - 1U);
        if (code.size() <= page + size - cursor) {
            auto& owner = trampoline_pages_[page];
            if (memory_.write_code_page(cursor, code, owner)) {
                const auto address = cursor;
                cursor += static_cast<std::uint32_t>(code.size());
                cpu.invalidate_cache_range(address, code.size());
                return address;
            }
            if (owner.valid())
                return std::nullopt;
            trampoline_pages_.erase(page);
        }
        cursor = page + size;
    }
    return std::nullopt;
}

std::optional<std::uint32_t> UserlandHleCall::callable_entry(
    std::uint16_t id, std::string_view symbol, std::uint8_t prefix_arguments)
{
    if (defer_parallel_call())
        return {};
    if (prefix_arguments > prefix_arguments_.size())
        return std::nullopt;
    const auto key = std::tuple { id, std::string { symbol }, prefix_arguments };
    if (const auto alias = registry_.callable_aliases_.find(key);
        alias != registry_.callable_aliases_.end()) {
        if (registry_.owns_trampoline(alias->second))
            return alias->second;
        registry_.dispatch_cache_ = {};
        registry_.register_calls_image_.clear();
        registry_.mutable_installed_calls().erase(alias->second);
        registry_.callable_aliases_.erase(alias);
    }
    const auto instruction = little_endian_word(
        arm_svc_opcode | userland_hle_svc_namespace | id);
    const auto address = registry_.allocate_trampoline(cpu_,
        registry_.persistent_trampoline_cursor_, 0x61000000U, instruction);
    if (!address)
        return std::nullopt;
    // A newly allocated alias cannot replace a learned ARM entry.
    registry_.mutable_installed_calls().emplace(*address,
        UserlandHleRegistry::InstalledCall { id,
            std::string { symbol }, false, { }, prefix_arguments });
    registry_.callable_aliases_.emplace(key, *address);
    return address;
}

std::optional<std::string> UserlandHleCall::string_argument(
    std::size_t index, std::size_t maximum_size) const
{
    const auto address = argument(index);
    return address == 0 ? std::nullopt
                        : memory_.read_c_string(address, maximum_size);
}

std::optional<std::string> UserlandHleCall::objc_string_argument(
    std::size_t index, std::size_t maximum_size) const
{
    const auto object = argument(index);
    if (object == 0 || maximum_size == 0)
        return std::nullopt;

    // Objective-C 1.x NSString objects used by the firmware have either an
    // external byte/UTF-16 buffer with a length word, or an inline null-
    // terminated UTF-16 payload immediately after the isa/info words.
    const auto data = memory_.read32(object + 8U);
    const auto length = memory_.read32(object + 12U);
    if (data && length && *data != 0 && *length <= maximum_size) {
        if (const auto bytes = memory_.read_bytes(*data, *length)) {
            const auto embedded_null =
                std::find(bytes->begin(), bytes->end(), std::byte { 0 });
            if (embedded_null == bytes->end()) {
                return std::string {
                    reinterpret_cast<const char*>(bytes->data()), bytes->size()
                };
            }
        }
        if (const auto unicode =
                read_utf16_string(memory_, *data, maximum_size, *length)) {
            return unicode;
        }
    }
    return read_utf16_string(memory_, object + 8U, maximum_size);
}

bool UserlandHleCall::write32(std::uint32_t address, std::uint32_t value)
{
    return address == 0 || memory_.write32(address, value);
}

std::uint32_t UserlandHleCall::intern_string(std::string_view value)
{
    return registry_.intern_string(value);
}

std::uint32_t UserlandHleCall::allocate_data(
    std::size_t size, std::size_t alignment)
{
    return registry_.allocate_data(size, alignment);
}

std::uint64_t UserlandHleCall::symbol_generation() const
{
    return registry_.symbol_generation_;
}

std::optional<std::uint32_t> UserlandHleCall::symbol_address(
    std::string_view symbol) const
{
    return registry_.symbol_address(symbol);
}

bool UserlandHleCall::image_loaded(std::string_view image_suffix) const
{
    return registry_.image_loaded(image_suffix);
}

bool UserlandHleCall::image_loaded_beneath(std::string_view directory) const
{
    return registry_.image_loaded_beneath(directory);
}

void UserlandHleCall::set_return(std::uint32_t value)
{
    cpu_.registers()[0] = value;
}

bool UserlandHleCall::tail_call_registered(std::string_view symbol)
{
    if (defer_parallel_call())
        return false;
    const auto* target = registry_.binding(symbol);
    if (!target || !target->thumb || entry_address_ == target->address)
        return false;
    tail_call_address_ = target->address | static_cast<std::uint32_t>(*target->thumb);
    return true;
}

bool UserlandHleCall::call_guest_function(
    std::string_view symbol, Continuation continuation)
{
    if (defer_parallel_call())
        return false;
    if (!continuation)
        return false;
    const auto* target = registry_.binding(symbol);
    if (!target || !target->thumb) {
        return false;
    }
    const auto return_gate = registry_.install_continuation(
        cpu_, cpu_.registers()[14], std::move(continuation));
    if (!return_gate)
        return false;
    cpu_.registers()[14] = *return_gate;
    tail_call_address_ = target->address | (*target->thumb ? 1U : 0U);
    return true;
}

bool UserlandHleCall::call_guest_callback(
    std::uint32_t address, Continuation continuation)
{
    if (defer_parallel_call())
        return false;
    if (!continuation || address == 0U ||
        !memory().accessible(address & ~1U, (address & 1U) ? 2U : 4U,
            MemoryPermission::Execute)) {
        return false;
    }
    const auto return_gate = registry_.install_continuation(
        cpu_, cpu_.registers()[14], std::move(continuation));
    if (!return_gate)
        return false;
    cpu_.registers()[14] = *return_gate;
    tail_call_address_ = address;
    return true;
}

bool UserlandHleCall::defer_guest_function(
    std::string_view symbol, Continuation setup, Continuation completion)
{
    if (defer_parallel_call())
        return false;
    return registry_.defer_guest_function(symbol, cpu_.processor_id(), true,
        std::move(setup), std::move(completion));
}

bool UserlandHleCall::continue_deferred_guest_function(
    std::string_view symbol, Continuation setup, Continuation completion)
{
    if (defer_parallel_call())
        return false;
    return registry_.defer_guest_function(symbol, cpu_.processor_id(), false,
        std::move(setup), std::move(completion));
}

bool UserlandHleCall::continue_deferred_guest_callback(
    std::uint32_t address, Continuation setup, Continuation completion)
{
    if (defer_parallel_call())
        return false;
    return registry_.defer_guest_callback(address, cpu_.processor_id(), false,
        std::move(setup), std::move(completion));
}

void UserlandHleCall::resume_original()
{
    if (!defer_parallel_call())
        resume_original_ = true;
}

void UserlandHleCall::resume_original_at(
    std::uint32_t address, bool remove_interception)
{
    if (defer_parallel_call())
        return;
    tail_call_address_ = address;
    resume_original_ = remove_interception;
}

void UserlandHleCall::resume_original_persistently()
{
    if (defer_parallel_call())
        return;
    resume_original_persistently_ = true;
}

void UserlandHleCall::resume_original_persistently(Continuation continuation)
{
    if (defer_parallel_call())
        return;
    resume_original_persistently_ = true;
    original_continuation_ = std::move(continuation);
}

struct UserlandHleRegistry::RegistrationNames {
    static std::shared_ptr<RegistrationNames> acquire()
    {
        static std::mutex mutex;
        static std::weak_ptr<RegistrationNames> current;
        std::lock_guard lock { mutex };
        auto names = current.lock();
        if (!names) {
            names = std::make_shared<RegistrationNames>();
            current = names;
        }
        return names;
    }

    struct TransparentHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const noexcept
        {
            return std::hash<std::string_view> {}(name);
        }
    };

    std::string_view intern(std::string_view name)
    {
        {
            std::shared_lock lock { mutex };
            if (const auto it = names.find(name); it != names.end())
                return *it;
        }
        std::unique_lock lock { mutex };
        return *names.emplace(name).first;
    }

    std::shared_mutex mutex;
    std::unordered_set<std::string, TransparentHash, std::equal_to<>> names;

    // Most children register exactly the same sequence. Publish the first
    // completed registry's interned keys once. No handler or task state is
    // shared, and a different sequence falls back to local duplicate checks.
    struct Entry {
        RegistrationKey key;
        bool prefix;
        bool exact;
    };
    std::once_flag publish;
    std::atomic<bool> ready {};
    std::vector<Entry> sequence;

    bool matches(const UserlandHleRegistry& registry, RegistrationKey key) const
    {
        const auto index = registry.registrations_.size();
        if (!ready.load(std::memory_order_acquire) || index >= sequence.size() ||
            !sequence[index].exact || sequence[index].key != key)
            return false;
        // Prefix, address and Objective-C registrations bypass register_function.
        // They must also match before relying on the original uniqueness check.
        for (auto i = registry.indexed_registrations_; i < index; ++i) {
            const auto& entry = registry.registrations_[i];
            if (entry.prefix != sequence[i].prefix ||
                sequence[i].key != RegistrationKey { entry.image_suffix, entry.symbol })
                return false;
        }
        return true;
    }
};

UserlandHleRegistry::UserlandHleRegistry(AddressSpace& memory, Output& output,
    RoutinePolicy routine_policy)
    : memory_ { memory }
    , output_ { output }
    , routine_policy_ { routine_policy }
    , registration_names_ { RegistrationNames::acquire() }
{
    // The shared name sequence describes another image's bindings. Grow
    // this image's registrations only as its own handlers are installed.
    constexpr std::size_t initial_capacity = 64;
    registrations_.reserve(initial_capacity);
    if (!registration_names_->ready.load(std::memory_order_acquire))
        exact_names_.reserve(initial_capacity);
}

std::size_t UserlandHleRegistry::RegistrationHash::operator()(
    const RegistrationKey& key) const noexcept
{
    const std::hash<std::string_view> hash;
    return hash(key.first) ^ (hash(key.second) << 1U);
}

bool UserlandHleRegistry::installs_registration(
    const Registration& registration) const noexcept
{
    return routine_policy_ == RoutinePolicy::AllowHostAcceleration ||
           registration.kind == RoutineKind::Bridge;
}

void UserlandHleRegistry::add_registration(Registration registration)
{
    // One registration covers local calls, aliases and shared-plan rows.
    // Map nodes remain stable across subsequent gate insertions.
    if (const auto gate = call_gates_.find(registration.image_suffix); gate != call_gates_.end())
        registration.gate = &gate->second;
    registrations_.push_back(std::move(registration));
    ++registration_generation_;
}

void UserlandHleRegistry::register_function(std::string_view image_suffix,
    std::string_view symbol, Handler handler, SymbolLookup lookup, EntryPatch patch,
    RoutineKind kind, bool parallel_safe)
{
    if (!handler || registrations_.size() >= userland_hle_call_mask) {
        throw std::runtime_error {
            "invalid or exhausted userspace HLE registration"
        };
    }
    if (exact_names_.empty() && registration_names_->matches(*this, { image_suffix, symbol })) {
        const auto& key = registration_names_->sequence[registrations_.size()].key;
        image_suffix = key.first;
        symbol = key.second;
    } else {
        // Rebuild once on divergence or after compaction, then index only
        // intervening address/ObjC registrations on each subsequent call.
        if (exact_names_.empty())
            indexed_registrations_ = 0;
        for (; indexed_registrations_ < registrations_.size(); ++indexed_registrations_) {
            const auto& entry = registrations_[indexed_registrations_];
            if (!entry.prefix)
                exact_names_.emplace(entry.image_suffix, entry.symbol);
        }
        image_suffix = registration_names_->intern(image_suffix);
        symbol = registration_names_->intern(symbol);
        if (!exact_names_.emplace(image_suffix, symbol).second)
            throw std::runtime_error { "duplicate userspace HLE function: " + std::string { symbol } };
    }
    add_registration(
        Registration { static_cast<std::uint16_t>(registrations_.size() + 1U),
            image_suffix, symbol, false, std::nullopt, nullptr, false,
            std::move(handler), lookup, patch, kind, StateAbi::None, parallel_safe });
    indexed_registrations_ = registrations_.size();
}

void UserlandHleRegistry::register_state_function(std::string_view image_suffix,
    std::string_view symbol, Handler handler, StateAbi abi)
{
    register_function(image_suffix, symbol, std::move(handler));
    registrations_.back().state_abi = abi;
}

void UserlandHleRegistry::register_thumb_instructions(std::string_view image_suffix,
    std::string_view symbol, std::vector<FirmwareRoutine> sites, Handler handler,
    RoutineKind kind)
{
    std::ranges::sort(sites, [](const auto& left, const auto& right) {
        return left.size == right.size ? left.digest < right.digest
                                       : left.size < right.size;
    });
    if (sites.empty() ||
        std::ranges::any_of(sites,
            [](const auto& site) {
                return site.size < 4U || site.size > 4096U ||
                       (site.size & 1U) != 0U;
            }) ||
        std::adjacent_find(sites.begin(), sites.end(),
            [](const auto& left, const auto& right) {
                return left.size == right.size && left.digest == right.digest;
            }) != sites.end())
        throw std::invalid_argument { "invalid Thumb instruction site" };
    auto metadata = std::make_unique<Registration::Metadata>();
    metadata->thumb_instructions = std::move(sites);
    register_function(image_suffix, symbol,
        std::move(handler), SymbolLookup::ImageAndCacheLocals,
        EntryPatch::InstructionFetch, kind);
    registrations_.back().metadata = std::move(metadata);
}

std::optional<std::uint32_t> UserlandHleRegistry::thumb_instruction_offset(
    const FirmwareRoutine& site, const MachOImage& image,
    const MachSymbol& symbol, ArmArchitectureVersion architecture)
{
    if (architecture != ArmArchitectureVersion::Armv7 ||
        !symbol.thumb_definition() || (symbol.value & 1U) != 0U)
        return std::nullopt;

    std::uint64_t end = 0U;
    std::uint32_t section_index = 0U;
    for (const auto& segment : image.segments()) {
        for (const auto& section : segment.sections) {
            if (++section_index == symbol.section &&
                (segment.initial_protection & 4) != 0 &&
                (section.flags & 0x80000400U) != 0U &&
                symbol.value >= section.address) {
                end =
                    static_cast<std::uint64_t>(section.address) + section.size;
            }
        }
    }
    if (end <= symbol.value)
        return std::nullopt;
    end = std::min(end, static_cast<std::uint64_t>(symbol.value) + 4096U);
    end = std::min(end, std::uint64_t { 1 } << 32U);
    // Without linker function boundaries, stop at the next defined section
    // symbol. It can mark ARM code or data embedded after a Thumb routine.
    if (!image.function_starts().empty()) {
        const auto next = std::upper_bound(image.function_starts().begin(),
            image.function_starts().end(), symbol.value,
            [](std::uint32_t address, std::uint32_t start) {
                return address < (start & ~1U);
            });
        if (next != image.function_starts().end())
            end = std::min(end, static_cast<std::uint64_t>(*next & ~1U));
    } else {
        for (const auto& other : image.symbols()) {
            if (other.section == symbol.section &&
                (other.type & 0x0eU) == 0x0eU && other.value > symbol.value)
                end = std::min(end, static_cast<std::uint64_t>(other.value));
        }
    }
    const auto size =
        static_cast<std::size_t>(end - symbol.value) & ~std::size_t { 1 };
    if (size < site.size)
        return std::nullopt;
    std::vector<std::byte> code(size);
    for (std::size_t offset = 0U; offset < size; offset += 2U) {
        const auto instruction = image.read_vm_u16(
            symbol.value + static_cast<std::uint32_t>(offset));
        if (!instruction)
            return std::nullopt;
        code[offset] = static_cast<std::byte>(*instruction);
        code[offset + 1U] = static_cast<std::byte>(*instruction >> 8U);
    }
    std::optional<std::uint32_t> found;
    for (std::size_t offset = 0U; offset + site.size <= size;) {
        const auto bytes = std::span { code }.subspan(offset, site.size);
        if (std::ranges::equal(sha256(bytes).digest,
                std::as_bytes(std::span { site.digest }))) {
            if (found)
                return std::nullopt;
            found = static_cast<std::uint32_t>(offset);
        }
        const auto instruction = static_cast<std::uint16_t>(
            std::to_integer<std::uint16_t>(code[offset]) |
            (std::to_integer<std::uint16_t>(code[offset + 1U]) << 8U));
        offset += thumb_instruction_is_32_bit(instruction) ? 4U : 2U;
    }
    return found;
}

void UserlandHleRegistry::register_prefix(
    std::string_view image_suffix, std::string_view symbol_prefix, Handler handler,
    SymbolLookup lookup, EntryPatch patch, RoutineKind kind, bool parallel_safe)
{
    if (!handler || registrations_.size() >= userland_hle_call_mask) {
        throw std::runtime_error {
            "invalid or exhausted userspace HLE registration"
        };
    }
    add_registration(
        Registration { static_cast<std::uint16_t>(registrations_.size() + 1U),
            registration_names_->intern(image_suffix),
            registration_names_->intern(symbol_prefix), true,
            std::nullopt, nullptr, false, std::move(handler), lookup, patch, kind,
            StateAbi::None, parallel_safe });
}

void UserlandHleRegistry::register_dependency(std::string_view image,
    std::string_view symbol, RegistrationSet& names,
    std::vector<std::pair<std::string, std::string>>& entries)
{
    if (names.empty())
        for (const auto& [suffix, name] : entries)
            names.emplace(registration_names_->intern(suffix), registration_names_->intern(name));
    // Keep insertion order for the shared cache plan. Independent adapters
    // can depend on the same guest export.
    if (names.emplace(registration_names_->intern(image),
            registration_names_->intern(symbol)).second) {
        entries.emplace_back(image, symbol);
        ++registration_generation_;
    }
}

void UserlandHleRegistry::register_guest_function(
    std::string_view image_suffix, std::string_view symbol)
{
    if (image_suffix.empty() || symbol.empty())
        throw std::runtime_error { "invalid guest function registration" };
    register_dependency(image_suffix, symbol, guest_function_names_, guest_functions_);
}

void UserlandHleRegistry::register_guest_data_symbol(
    std::string_view image_suffix, std::string_view symbol)
{
    if (image_suffix.empty() || symbol.empty())
        throw std::runtime_error { "invalid guest data symbol registration" };
    register_dependency(image_suffix, symbol, guest_data_names_, guest_data_symbols_);
}

void UserlandHleRegistry::register_objc_instance_method(
    std::string image_suffix, std::string class_name, std::string selector,
    std::string diagnostic_name, Handler handler)
{
    if (!handler || class_name.empty() || selector.empty() ||
        diagnostic_name.empty() ||
        registrations_.size() >= userland_hle_call_mask) {
        throw std::runtime_error {
            "invalid or exhausted userspace Objective-C HLE registration"
        };
    }
    const auto duplicate = std::find_if(registrations_.begin(),
        registrations_.end(), [&](const Registration& registration) {
            const auto& method = registration.details().objc_instance_method;
            return method && registration.image_suffix == image_suffix &&
                   method->first == class_name && method->second == selector;
        });
    if (duplicate != registrations_.end()) {
        throw std::runtime_error { "duplicate userspace Objective-C method: " +
                                   diagnostic_name };
    }
    add_registration(Registration {
        static_cast<std::uint16_t>(registrations_.size() + 1U),
        registration_names_->intern(image_suffix),
        registration_names_->intern(diagnostic_name), false,
        std::nullopt, std::make_unique<Registration::Metadata>(
            Registration::Metadata { std::pair { std::move(class_name), std::move(selector) } }),
        false, std::move(handler) });
}

void UserlandHleRegistry::register_objc_class_method(std::string image_suffix,
    std::string class_name, std::string selector, std::string diagnostic_name,
    Handler handler)
{
    if (!handler || class_name.empty() || selector.empty() ||
        diagnostic_name.empty() ||
        registrations_.size() >= userland_hle_call_mask) {
        throw std::runtime_error {
            "invalid or exhausted userspace Objective-C HLE registration"
        };
    }
    const auto duplicate = std::find_if(registrations_.begin(),
        registrations_.end(), [&](const Registration& registration) {
            const auto& method = registration.details().objc_instance_method;
            return method && registration.objc_class_method &&
                   registration.image_suffix == image_suffix &&
                   method->first == class_name && method->second == selector;
        });
    if (duplicate != registrations_.end()) {
        throw std::runtime_error { "duplicate userspace Objective-C method: " +
                                   diagnostic_name };
    }
    add_registration(Registration {
        static_cast<std::uint16_t>(registrations_.size() + 1U),
        registration_names_->intern(image_suffix),
        registration_names_->intern(diagnostic_name), false,
        std::nullopt, std::make_unique<Registration::Metadata>(
            Registration::Metadata { std::pair { std::move(class_name), std::move(selector) } }),
        true, std::move(handler) });
}

void UserlandHleRegistry::register_address(std::string image_suffix,
    std::uint32_t virtual_address, std::string diagnostic_name, Handler handler,
    std::function<bool(const MachOImage&)> matches_image)
{
    if (!handler || virtual_address == 0 || diagnostic_name.empty() ||
        registrations_.size() >= userland_hle_call_mask) {
        throw std::runtime_error {
            "invalid or exhausted userspace address HLE registration"
        };
    }
    const auto duplicate = std::find_if(registrations_.begin(),
        registrations_.end(), [&](const Registration& registration) {
            return registration.image_suffix == image_suffix &&
                   registration.virtual_address == virtual_address;
        });
    if (duplicate != registrations_.end()) {
        throw std::runtime_error { "duplicate userspace HLE address: " +
                                   diagnostic_name };
    }
    std::unique_ptr<Registration::Metadata> metadata;
    if (matches_image) {
        metadata = std::make_unique<Registration::Metadata>();
        metadata->matches_image = std::move(matches_image);
    }
    add_registration(
        Registration { static_cast<std::uint16_t>(registrations_.size() + 1U),
            registration_names_->intern(image_suffix),
            registration_names_->intern(diagnostic_name), false,
            virtual_address, std::move(metadata), false, std::move(handler) });
}

bool UserlandHleRegistry::needs_image_metadata(
    std::string_view image_path) const
{
    return std::any_of(registrations_.begin(), registrations_.end(),
               [&](const Registration& registration) {
                   return path_has_suffix(
                       image_path, registration.image_suffix);
               }) ||
           std::any_of(guest_functions_.begin(), guest_functions_.end(),
               [&](const auto& dependency) {
                   return path_has_suffix(image_path, dependency.first);
               }) ||
           std::any_of(guest_data_symbols_.begin(), guest_data_symbols_.end(),
               [&](const auto& dependency) {
                   return path_has_suffix(image_path, dependency.first);
               });
}

bool UserlandHleRegistry::needs_data_symbol_mapping(
    std::string_view image_path) const
{
    return std::any_of(guest_data_symbols_.begin(), guest_data_symbols_.end(),
        [&](const auto& dependency) {
            return path_has_suffix(image_path, dependency.first);
        });
}

UserlandHleRegistry::Registration* UserlandHleRegistry::select_registration(
    std::string_view image_path, std::string_view symbol)
{
    Registration* prefix_match = nullptr;
    for (auto& registration : registrations_) {
        if (!path_has_suffix(image_path, registration.image_suffix))
            continue;
        if (registration.virtual_address)
            continue;
        if (registration.details().objc_instance_method)
            continue;
        if (!registration.prefix && registration.symbol == symbol) {
            return &registration;
        }
        if (registration.prefix && symbol.starts_with(registration.symbol) &&
            (prefix_match == nullptr ||
                registration.symbol.size() > prefix_match->symbol.size())) {
            prefix_match = &registration;
        }
    }
    return prefix_match;
}

const UserlandHleRegistry::Registration* UserlandHleRegistry::find_registration(
    std::uint16_t id) const
{
    if (id == 0 || id > registrations_.size())
        return nullptr;
    const auto& registration = registrations_[id - 1U];
    // SVC dispatch and callable aliases must obey the same policy as
    // the image and shared-cache installers, even for a numeric call ID.
    return registration.id == id && installs_registration(registration)
        ? &registration : nullptr;
}

UserlandHleRegistry::HleRuleKey UserlandHleRegistry::rule_key(
    const Registration& registration) const
{
    return HleRuleKey { std::string { registration.image_suffix }, std::string { registration.symbol },
        registration.prefix, registration.virtual_address,
        registration.details().objc_instance_method, registration.objc_class_method,
        false };
}

std::string UserlandHleRegistry::rule_key_text(const HleRuleKey& key)
{
    std::string text;
    const auto append = [&text](std::string_view value) {
        text += std::to_string(value.size());
        text.push_back(':');
        text.append(value);
        text.push_back('|');
    };
    append(key.image_suffix);
    append(key.symbol);
    text += key.prefix ? "p1|" : "p0|";
    text += key.virtual_address
                ? "a" + std::to_string(*key.virtual_address) + "|"
                : "a-|";
    if (key.objc_method) {
        text += "o";
        append(key.objc_method->first);
        append(key.objc_method->second);
    } else {
        text += "o-|";
    }
    text += key.objc_class_method ? "c1|" : "c0|";
    text += key.guest_function ? "g1|" : "g0|";
    return text;
}

std::shared_ptr<const UserlandHleRegistry::SharedHlePlan>
UserlandHleRegistry::load_shared_plan_artifact(std::string_view plan_key,
    const ContentIdentity& generation_identity,
    ArmArchitectureVersion architecture)
{
    const auto artifact = ImmutableArtifactView::open(
        shared_immutable_artifact_named_path(hle_plan_artifact_name(plan_key)));
    if (!artifact)
        return { };

    const auto bytes = artifact->bytes();
    if (bytes.size() < hle_plan_header_size_v2 ||
        std::string_view { reinterpret_cast<const char*>(bytes.data()),
            hle_plan_magic_v2.size() } != hle_plan_magic_v2 ||
        !plan_artifact_u32(bytes, 14U) ||
        *plan_artifact_u32(bytes, 14U) != hle_plan_artifact_version_v2) {
        return { };
    }
    ContentIdentity serialized_generation;
    ContentIdentity serialized_key;
    std::memcpy(serialized_generation.digest.data(), bytes.data() + 18U,
        serialized_generation.digest.size());
    std::memcpy(serialized_key.digest.data(), bytes.data() + 50U,
        serialized_key.digest.size());
    const auto serialized_architecture =
        std::to_integer<std::uint8_t>(bytes[82U]);
    const auto patch_count = plan_artifact_u32(bytes, 83U);
    const auto range_count = plan_artifact_u32(bytes, 87U);
    const auto patch_records_offset = plan_artifact_u64(bytes, 91U);
    const auto range_records_offset = plan_artifact_u64(bytes, 99U);
    const auto string_offset = plan_artifact_u64(bytes, 107U);
    const auto string_size = plan_artifact_u64(bytes, 115U);
    const auto key_bytes = std::span<const std::byte> {
        reinterpret_cast<const std::byte*>(plan_key.data()), plan_key.size()
    };
    if (!patch_count || !range_count || !patch_records_offset ||
        !range_records_offset || !string_offset || !string_size ||
        *patch_count > 1'000'000U || *range_count > 1'000'000U ||
        serialized_generation != generation_identity ||
        serialized_architecture != static_cast<std::uint8_t>(architecture) ||
        serialized_key != sha256(key_bytes) ||
        !plan_artifact_table_fits(bytes, *patch_records_offset, *patch_count,
            hle_plan_patch_record_size_v2) ||
        !plan_artifact_table_fits(bytes, *range_records_offset, *range_count,
            hle_plan_range_record_size_v2) ||
        !plan_artifact_table_fits(bytes, *string_offset, *string_size, 1U)) {
        return { };
    }
    auto mapped_plan = std::make_shared<SharedHlePlan>();
    mapped_plan->generation_identity = serialized_generation;
    mapped_plan->architecture = architecture;
    mapped_plan->artifact_view_ = artifact;
    mapped_plan->mapped_patch_count_ = *patch_count;
    mapped_plan->mapped_range_count_ = *range_count;
    mapped_plan->mapped_patch_records_offset_ = *patch_records_offset;
    mapped_plan->mapped_range_records_offset_ = *range_records_offset;
    mapped_plan->mapped_string_offset_ = *string_offset;
    mapped_plan->mapped_string_size_ = *string_size;
    for (std::uint32_t index = 0; index < *patch_count; ++index) {
        const auto patch = mapped_plan->patch_view(index);
        if (patch.symbol.empty() || patch.patch_size > 16U ||
            (patch.patch_size == 0U && !patch.guest_function)) {
            return { };
        }
    }
    for (std::uint32_t index = 0; index < *range_count; ++index) {
        const auto base =
            *range_records_offset +
            static_cast<std::uint64_t>(index) * hle_plan_range_record_size_v2;
        const auto begin = plan_artifact_u32(bytes, base + 4U);
        const auto end = plan_artifact_u32(bytes, base + 8U);
        if (!begin || !end || *begin > *end || *end > *patch_count)
            return { };
        if (index != 0U) {
            const auto previous = plan_artifact_u32(bytes,
                *range_records_offset + static_cast<std::uint64_t>(index - 1U) *
                                            hle_plan_range_record_size_v2);
            const auto current = plan_artifact_u32(bytes, base);
            if (!previous || !current || *current <= *previous)
                return { };
        }
    }
    mapped_plan->build_image_patch_index();
    return std::shared_ptr<const SharedHlePlan> { std::move(mapped_plan) };
}

void UserlandHleRegistry::publish_shared_plan_artifact(
    std::string_view plan_key, const SharedHlePlan& plan)
{
    std::vector<std::byte> patch_table;
    std::vector<std::byte> range_table;
    std::vector<std::byte> strings;
    const auto add_string = [&strings](std::string_view value) {
        const auto offset = strings.size();
        strings.insert(strings.end(),
            reinterpret_cast<const std::byte*>(value.data()),
            reinterpret_cast<const std::byte*>(value.data() + value.size()));
        return std::pair { static_cast<std::uint32_t>(offset),
            static_cast<std::uint32_t>(value.size()) };
    };
    const auto append_string_ref = [&add_string](std::vector<std::byte>& output,
                                       std::string_view value) {
        const auto reference = add_string(value);
        append_plan_u32(output, reference.first);
        append_plan_u32(output, reference.second);
    };
    for (const auto& patch : plan.patches) {
        append_plan_u32(patch_table, patch.image_index);
        append_plan_u32(patch_table, patch.file_index);
        append_plan_u64(patch_table, patch.file_offset);
        append_plan_u8(patch_table, patch.patch_size);
        append_plan_u8(patch_table, patch.thumb ? 1U : 0U);
        append_plan_u8(patch_table, patch.guest_function ? 1U : 0U);
        append_string_ref(patch_table, patch.symbol);
        append_plan_u8(patch_table, patch.rule ? 1U : 0U);
        if (patch.rule) {
            const auto& rule = *patch.rule;
            append_string_ref(patch_table, rule.image_suffix);
            append_string_ref(patch_table, rule.symbol);
            append_plan_u8(patch_table, rule.prefix ? 1U : 0U);
            append_plan_u8(patch_table, rule.virtual_address ? 1U : 0U);
            append_plan_u32(
                patch_table, rule.virtual_address ? *rule.virtual_address : 0U);
            append_plan_u8(patch_table, rule.objc_method ? 1U : 0U);
            if (rule.objc_method) {
                append_string_ref(patch_table, rule.objc_method->first);
                append_string_ref(patch_table, rule.objc_method->second);
            } else {
                append_plan_u32(patch_table, 0U);
                append_plan_u32(patch_table, 0U);
                append_plan_u32(patch_table, 0U);
                append_plan_u32(patch_table, 0U);
            }
            append_plan_u8(patch_table, rule.objc_class_method ? 1U : 0U);
            append_plan_u8(patch_table, rule.guest_function ? 1U : 0U);
        } else {
            for (std::size_t index = 0; index < 41U; ++index)
                append_plan_u8(patch_table, 0U);
        }
        append_plan_u8(patch_table, patch.patchable_8 ? 1U : 0U);
    }
    for (const auto& [file_index, range] : plan.file_ranges) {
        append_plan_u32(range_table, file_index);
        append_plan_u32(range_table, static_cast<std::uint32_t>(range.first));
        append_plan_u32(range_table, static_cast<std::uint32_t>(range.second));
    }
    const auto key_bytes = std::span<const std::byte> {
        reinterpret_cast<const std::byte*>(plan_key.data()), plan_key.size()
    };
    std::vector<std::byte> bytes(hle_plan_header_size_v2);
    std::memcpy(
        bytes.data(), hle_plan_magic_v2.data(), hle_plan_magic_v2.size());
    const auto patch_records_offset = bytes.size();
    bytes.insert(bytes.end(), patch_table.begin(), patch_table.end());
    const auto range_records_offset = bytes.size();
    bytes.insert(bytes.end(), range_table.begin(), range_table.end());
    const auto string_offset = bytes.size();
    bytes.insert(bytes.end(), strings.begin(), strings.end());
    write_plan_u32(bytes, 14U, hle_plan_artifact_version_v2);
    std::memcpy(bytes.data() + 18U, plan.generation_identity.digest.data(),
        plan.generation_identity.digest.size());
    const auto key_identity = sha256(key_bytes);
    std::memcpy(bytes.data() + 50U, key_identity.digest.data(),
        key_identity.digest.size());
    bytes[82U] = static_cast<std::byte>(plan.architecture);
    write_plan_u32(bytes, 83U, static_cast<std::uint32_t>(plan.patches.size()));
    write_plan_u32(
        bytes, 87U, static_cast<std::uint32_t>(plan.file_ranges.size()));
    write_plan_u64(bytes, 91U, patch_records_offset);
    write_plan_u64(bytes, 99U, range_records_offset);
    write_plan_u64(bytes, 107U, string_offset);
    write_plan_u64(bytes, 115U, strings.size());
    static_cast<void>(publish_shared_immutable_artifact(
        shared_immutable_artifact_named_path(hle_plan_artifact_name(plan_key)),
        bytes));
    return;
}

const UserlandHleRegistry::Registration* UserlandHleRegistry::find_registration(
    const HleRuleKey& key) const
{
    if (key.guest_function)
        return nullptr;
    const auto registration = std::find_if(registrations_.begin(),
        registrations_.end(), [&](const Registration& candidate) {
            return rule_key(candidate) == key;
        });
    return registration != registrations_.end() && installs_registration(*registration)
        ? &*registration : nullptr;
}

const UserlandHleRegistry::Registration* UserlandHleRegistry::find_registration(
    const HleRuleView& key) const
{
    if (key.guest_function)
        return nullptr;
    const auto registration = std::find_if(registrations_.begin(),
        registrations_.end(), [&](const Registration& candidate) {
            if (candidate.image_suffix != key.image_suffix ||
                candidate.symbol != key.symbol ||
                candidate.prefix != key.prefix ||
                candidate.virtual_address != key.virtual_address ||
                candidate.objc_class_method != key.objc_class_method) {
                return false;
            }
            if (candidate.details().objc_instance_method.has_value() !=
                key.objc_method.has_value()) {
                return false;
            }
            if (!candidate.details().objc_instance_method)
                return true;
            return candidate.details().objc_instance_method->first ==
                       key.objc_method->first &&
                   candidate.details().objc_instance_method->second ==
                       key.objc_method->second;
        });
    return registration != registrations_.end() && installs_registration(*registration)
        ? &*registration : nullptr;
}

std::vector<UserlandHleRegistry::SharedCacheDataSymbol>
UserlandHleRegistry::prepare_shared_cache_data_symbols(
    const DyldSharedCache& cache, ArmArchitectureVersion architecture, bool& complete)
{
    std::vector<SharedCacheDataSymbol> symbols;
    if (guest_data_symbols_.empty())
        return symbols;

    for (const auto& image : cache.images()) {
        const auto first_dependency = std::find_if(guest_data_symbols_.begin(),
            guest_data_symbols_.end(), [&](const auto& dependency) {
                return path_has_suffix(image.path, dependency.first);
            });
        if (first_dependency == guest_data_symbols_.end())
            continue;

        const auto parsed = cache.parse_image(image.index, architecture);
        if (!parsed) {
            complete = false;
            continue;
        }
        for (const auto& dependency : guest_data_symbols_) {
            if (!path_has_suffix(image.path, dependency.first))
                continue;
            const auto* symbol = parsed->find_symbol(dependency.second);
            if (symbol == nullptr || symbol->value == 0U)
                continue;

            for (const auto& file : cache.files()) {
                const auto mapping =
                    std::find_if(file.mappings.begin(), file.mappings.end(),
                        [&](const DyldCacheMapping& candidate) {
                            return symbol->value >= candidate.address &&
                                   static_cast<std::uint64_t>(symbol->value) -
                                           candidate.address <
                                       candidate.size;
                        });
                if (mapping == file.mappings.end())
                    continue;
                const auto delta = static_cast<std::uint64_t>(symbol->value) -
                                   mapping->address;
                if (mapping->file_offset >
                    std::numeric_limits<std::uint64_t>::max() - delta) {
                    continue;
                }
                symbols.push_back(SharedCacheDataSymbol {
                    std::filesystem::path { file.path }.generic_string(),
                    mapping->file_offset + delta, dependency.second });
                break;
            }
        }
    }

    std::sort(symbols.begin(),
        symbols.end(),
        [](const SharedCacheDataSymbol& left,
            const SharedCacheDataSymbol& right) {
            if (left.cache_path != right.cache_path)
                return left.cache_path < right.cache_path;
            if (left.file_offset != right.file_offset)
                return left.file_offset < right.file_offset;
            return left.symbol < right.symbol;
        });
    symbols.erase(
        std::unique(symbols.begin(),
            symbols.end(),
            [](const SharedCacheDataSymbol& left,
                const SharedCacheDataSymbol& right) {
                return left.cache_path == right.cache_path &&
                       left.file_offset == right.file_offset &&
                       left.symbol == right.symbol;
            }),
        symbols.end());
    return symbols;
}

// Canonicalize the complete registration layout once at the end of kernel
// setup. A template hit then needs only a token and generation comparison.
// Handlers remain task-local. The key is length-delimited, so equality
// never relies on a hash collision being unlikely.
void UserlandHleRegistry::compact_registrations()
{
    auto& names = *registration_names_;
    std::call_once(names.publish, [&] {
        std::vector<RegistrationNames::Entry> sequence;
        sequence.reserve(registrations_.size());
        for (const auto& entry : registrations_) {
            const bool exact = !entry.prefix && !entry.virtual_address &&
                !entry.details().objc_instance_method;
            sequence.push_back({ { entry.image_suffix, entry.symbol }, entry.prefix, exact });
        }
        names.sequence = std::move(sequence);
        names.ready.store(true, std::memory_order_release);
    });
    RegistrationSet {}.swap(exact_names_);
    RegistrationSet {}.swap(guest_function_names_);
    RegistrationSet {}.swap(guest_data_names_);
    indexed_registrations_ = 0;
    if (registrations_.size() * 8U < registrations_.capacity() * 7U)
        registrations_.shrink_to_fit();

    std::string key;
    const auto scalar = [&](auto value) {
        key.append(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto string = [&](std::string_view value) {
        scalar(value.size());
        key.append(value);
    };
    scalar(routine_policy_);
    scalar(registrations_.size());
    for (const auto& r : registrations_) {
        scalar(r.id);
        string(r.image_suffix);
        string(r.symbol);
        scalar(r.prefix);
        scalar(r.virtual_address.has_value());
        scalar(r.virtual_address.value_or(0));
        const auto& metadata = r.details();
        scalar(metadata.objc_instance_method.has_value());
        if (metadata.objc_instance_method) {
            string(metadata.objc_instance_method->first);
            string(metadata.objc_instance_method->second);
        }
        scalar(r.objc_class_method);
        scalar(r.lookup);
        scalar(r.patch);
        scalar(r.kind);
        scalar(r.state_abi);
        scalar(r.parallel_safe);
        scalar(bool(metadata.matches_image));
        scalar(metadata.thumb_instructions.size());
        for (const auto& site : metadata.thumb_instructions) {
            scalar(site.size);
            scalar(site.digest);
        }
    }
    for (const auto* dependencies : { &guest_functions_, &guest_data_symbols_ }) {
        scalar(dependencies->size());
        for (const auto& [image, symbol] : *dependencies) {
            string(image);
            string(symbol);
        }
    }
    static std::mutex mutex;
    static std::unordered_map<std::string, std::weak_ptr<const void>> tokens;
    std::lock_guard lock { mutex };
    std::erase_if(tokens, [](const auto& item) { return item.second.expired(); });
    auto& token = tokens[std::move(key)];
    configuration_ = token.lock();
    if (!configuration_)
        token = configuration_ = std::make_shared<const int>(0);
    configuration_generation_ = registration_generation_;
}

struct UserlandHleRegistry::PreparedSharedCache {
    struct Rule {
        std::uint16_t id;
        RegistrationKey names;
        bool prefix;
        std::optional<std::uint32_t> virtual_address;
        bool objc_class_method;
        std::optional<std::pair<std::string, std::string>> objc_method;
        SymbolLookup lookup;
        EntryPatch patch;
        RoutineKind kind;
        bool predicate;
        StateAbi state_abi;
        bool parallel_safe;
        std::vector<FirmwareRoutine> sites;

        static Rule from(const Registration& r)
        {
            return { r.id, { r.image_suffix, r.symbol }, r.prefix, r.virtual_address,
                r.objc_class_method, r.details().objc_instance_method, r.lookup, r.patch, r.kind,
                bool(r.details().matches_image), r.state_abi, r.parallel_safe, r.details().thumb_instructions };
        }

        bool matches(const Registration& r) const
        {
            // All registration strings are interned. Compare identities on
            // the common path, retaining value equality across name pools.
            const auto same = [](std::string_view a, std::string_view b) {
                return (a.data() == b.data() && a.size() == b.size()) || a == b;
            };
            return id == r.id && same(names.first, r.image_suffix) && same(names.second, r.symbol) &&
                prefix == r.prefix && virtual_address == r.virtual_address &&
                objc_method == r.details().objc_instance_method &&
                objc_class_method == r.objc_class_method && lookup == r.lookup &&
                patch == r.patch && kind == r.kind && predicate == bool(r.details().matches_image) &&
                state_abi == r.state_abi && parallel_safe == r.parallel_safe &&
                std::ranges::equal(sites, r.details().thumb_instructions, [](const auto& a, const auto& b) {
                    return a.size == b.size && a.digest == b.digest;
                });
        }
    };
    bool complete { };
    RoutinePolicy policy;
    std::shared_ptr<const RegistrationNames> registration_names; // Pins Rule views.
    std::vector<Rule> rules;
    std::vector<std::pair<std::string, std::string>> functions, data;
    std::vector<std::string> members;
    std::shared_ptr<const SharedHlePlan> plan;
    std::vector<SharedCacheDataSymbol> symbols;
    std::vector<std::uint16_t> registration_ids;

    struct RxPatchAtlas {
        struct Member {
            std::shared_ptr<const ImmutableFileView> source;
            std::vector<SharedInstalledCall> calls;
        };
        std::vector<Member> members;
        std::shared_ptr<GuestFileBacking> backing;
        // The plan already has dense indices and is ordered by member/offset.
        std::vector<std::uint32_t> page_by_patch;
    } atlas;
    std::shared_ptr<const void> configuration;

    void build_atlas(const DyldSharedCache& cache, const UserlandHleRegistry& registry)
    {
        constexpr auto page = AddressSpace::page_size;
        atlas.members.resize(cache.files().size());
        atlas.page_by_patch.resize(plan->patch_count(), UINT32_MAX);
        std::vector<std::byte> bytes;
        // Reject whole pages with overlapping sites, mixed images or dynamic
        // rules. Installing one image must never pre-patch another image.
        std::uint32_t last_file = UINT32_MAX;
        std::uint64_t previous_end = 0;
        for (std::size_t first = 0; first < plan->patch_count();) {
            const auto head = plan->patch_view(first);
            const auto offset = head.file_offset - head.file_offset % page;
            if (last_file != head.file_index) {
                last_file = head.file_index;
                previous_end = 0;
            }
            bool eligible = previous_end <= offset && last_file < atlas.members.size();
            std::size_t after = first;
            std::size_t count = 0;
            while (after < plan->patch_count()) {
                const auto patch = plan->patch_view(after);
                if (patch.file_index != last_file || patch.file_offset / page != offset / page)
                    break;
                const auto* r = registry.find_registration(registration_ids[after++]);
                if (!r || !patch.patch_size)
                    continue;
                ++count;
                // Objective-C methods already have a fixed implementation
                // offset and instruction width in this generation's plan.
                if (patch.image_index != head.image_index || patch.file_offset < previous_end ||
                    patch.file_offset % page + patch.patch_size > page ||
                    (patch.patch_size != 4 && !(patch.thumb && patch.patch_size == 2)) ||
                    r->patch != EntryPatch::Memory || r->details().matches_image ||
                    !r->details().thumb_instructions.empty())
                    eligible = false;
                previous_end = std::max(previous_end, patch.file_offset + patch.patch_size);
            }
            const auto begin = first;
            first = after;
            if (!eligible || !count)
                continue;
            auto& member = atlas.members[last_file];
            if (!member.source)
                member.source = cache.immutable_file_view_at(last_file);
            if (!member.source)
                continue;
            const auto original = member.source->range(offset, page);
            if (original.size() != page)
                continue;
            const auto index = static_cast<std::uint32_t>(bytes.size() / page);
            bytes.insert(bytes.end(), original.begin(), original.end());
            for (auto i = begin; i < after; ++i) {
                const auto patch = plan->patch_view(i);
                const auto id = registration_ids[i];
                if (!id || !patch.patch_size)
                    continue;
                const auto delta = patch.file_offset - offset;
                // patch.symbol is owned by plan (including mmap artifact plans).
                auto& call = member.calls.emplace_back(SharedInstalledCall {
                    patch.file_offset, id, patch.thumb, patch.patchable_8,
                    patch.patch_size, {}, patch.symbol });
                std::copy_n(original.data() + delta, patch.patch_size, call.original.begin());
                auto* dest = bytes.data() + bytes.size() - page + delta;
                if (patch.thumb)
                    std::ranges::copy(make_thumb_hle_patch(patch.patch_size), dest);
                else
                    std::ranges::copy(little_endian_word(
                        arm_svc_opcode | userland_hle_svc_namespace | id), dest);
                atlas.page_by_patch[i] = index;
            }
        }
        if (auto view = ImmutableFileView::publish(bytes)) {
            atlas.backing = std::make_shared<GuestFileBacking>(view->backing_path(), 0, view->size());
            atlas.backing->immutable_file_view = view;
            atlas.backing->generation = view->generation();
            atlas.backing->file_size = view->size();
            atlas.backing->content_identity = view->content_identity();
        } else {
            atlas = {};
        }
    }

    using Slice = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint64_t>;
    mutable std::mutex installation_mutex;
    mutable std::map<Slice, std::weak_ptr<const Installation>> installations;

    bool matches_configuration(const UserlandHleRegistry& registry) const
    {
        if (configuration && configuration == registry.configuration_ &&
            registry.configuration_generation_ == registry.registration_generation_ &&
            rules.size() == registry.registrations_.size())
            return true;
        return policy == registry.routine_policy_ && functions == registry.guest_functions_ &&
            data == registry.guest_data_symbols_ &&
            std::ranges::equal(rules, registry.registrations_,
                [](const auto& rule, const auto& r) { return rule.matches(r); });
    }

    bool current(const DyldSharedCache& cache, ArmArchitectureVersion architecture) const
    {
        if (plan->generation_identity != cache.generation_identity() ||
            plan->architecture != architecture || members.size() != cache.files().size())
            return false;
        // Data exports are indexed by the actual backing member path.
        for (std::size_t i = 0; i < members.size(); ++i)
            if (members[i] != cache.files()[i].path)
                return false;
        return true;
    }
};

const UserlandHleRegistry::SharedInstalledCall*
UserlandHleRegistry::shared_call(std::uint32_t address) const
{
    if (removed_calls_.contains(address))
        return nullptr;
    auto it = std::ranges::upper_bound(shared_calls_, address, {}, &SharedCallExtent::base);
    if (it == shared_calls_.begin())
        return nullptr;
    const auto& extent = *--it;
    if (address - extent.base >= extent.size)
        return nullptr;
    const auto offset = extent.offset + (address - extent.base);
    const auto& calls = extent.prepared->atlas.members[extent.file].calls;
    const auto call = std::ranges::lower_bound(calls, offset, {}, &SharedInstalledCall::file_offset);
    return call != calls.end() && call->file_offset == offset ? &*call : nullptr;
}

bool UserlandHleRegistry::has_call(std::uint32_t address) const
{
    return installed_calls().contains(address) || shared_call(address);
}

std::optional<UserlandHleRegistry::InstalledCall>
UserlandHleRegistry::installed_call(std::uint32_t address) const
{
    if (auto it = installed_calls().find(address); it != installed_calls().end())
        return it->second;
    if (auto* call = shared_call(address))
        return InstalledCall { call->id, std::string { call->symbol }, call->thumb,
            { call->original.begin(), call->original.begin() + call->original_size },
            0, 0, {}, call->thumb_patchable_8 };
    return {};
}

void UserlandHleRegistry::remove_call(std::uint32_t address)
{
    mutable_installed_calls().erase(address);
    if (shared_call(address))
        removed_calls_.insert(address);
}

void UserlandHleRegistry::inherit_prepared_cache(const UserlandHleRegistry& parent)
{
    if (configuration_ && configuration_ == parent.configuration_ &&
        configuration_generation_ == registration_generation_ &&
        parent.configuration_generation_ == parent.registration_generation_ &&
        parent.shared_hle_plan_registration_generation_ == parent.registration_generation_ &&
        parent.prepared_cache_ && parent.prepared_cache_->complete) {
        prepared_cache_ = parent.prepared_cache_;
        shared_hle_plan_registration_generation_ = registration_generation_;
    }
}

std::shared_ptr<const UserlandHleRegistry::Installation>
UserlandHleRegistry::prepare_installation(const DyldSharedCache& cache,
    std::uint32_t file, std::uint32_t address, std::uint32_t size,
    std::uint64_t offset, ArmArchitectureVersion architecture)
{
    if (!prepared_cache_ || !prepared_cache_->complete ||
        shared_hle_plan_registration_generation_ != registration_generation_ ||
        !prepared_cache_->current(cache, architecture) ||
        !memory_.accessible(address, size, MemoryPermission::Execute))
        return {};
    const auto& prepared = *prepared_cache_;
    std::lock_guard lock { prepared.installation_mutex };
    const PreparedSharedCache::Slice key { file, address, size, offset };
    auto& slot = prepared.installations[key];
    auto result = slot.lock();
    if (!result) {
        auto plan = std::make_shared<Installation>();
        const auto images = cache.installation_images(file, offset, size);
        plan->paths.reserve(images->size());
        for (const auto& image : *images) {
            const auto& path = image.path;
            if (prepared.plan->patches_for_image(file, image.index) ||
                path.ends_with("/UIKit.framework/UIKit") ||
                path.ends_with("/GraphicsServices.framework/GraphicsServices") ||
                path.ends_with("/QuartzCore.framework/QuartzCore") ||
                path.ends_with("/IOAccelerator.framework/IOAccelerator") ||
                architecture == ArmArchitectureVersion::Armv6K)
                plan->actions.push_back(plan->paths.size());
            plan->paths.push_back(path);
        }
        result = std::move(plan);
        std::erase_if(prepared.installations, [](const auto& item) { return item.second.expired(); });
        prepared.installations[key] = result;
    }
    if (std::ranges::find(installations_, result) == installations_.end()) {
        installations_.push_back(result);
        invalidate_image_queries();
    }
    return result;
}

std::shared_ptr<UserlandHleRegistry::PreparedSharedCache>
UserlandHleRegistry::build_prepared_cache(const DyldSharedCache& cache,
    std::shared_ptr<const SharedHlePlan> plan, bool& complete)
{
    const auto architecture = plan->architecture;
    auto prepared = std::make_shared<PreparedSharedCache>();
    prepared->plan = std::move(plan);
    prepared->policy = routine_policy_;
    prepared->functions = guest_functions_;
    prepared->data = guest_data_symbols_;
    for (const auto& file : cache.files())
        prepared->members.emplace_back(file.path);
    prepared->registration_names = registration_names_;
    prepared->rules.reserve(registrations_.size());
    for (const auto& r : registrations_)
        prepared->rules.push_back(PreparedSharedCache::Rule::from(r));
    prepared->symbols = prepare_shared_cache_data_symbols(cache, architecture, complete);
    prepared->complete = complete;
    // IDs are ordinal slots in the exact configuration checked above.
    // Never retain a pointer into another registry's registration table.
    prepared->registration_ids.reserve(prepared->plan->patch_count());
    for (std::size_t i = 0; i < prepared->plan->patch_count(); ++i) {
        const auto patch = prepared->plan->patch_view(i);
        const auto* r = patch.rule ? find_registration(*patch.rule) : nullptr;
        prepared->registration_ids.push_back(r ? r->id : 0U);
    }
    if (configuration_generation_ == registration_generation_)
        prepared->configuration = configuration_;
    if (complete)
        prepared->build_atlas(cache, *this);
    return prepared;
}

class UserlandHleRegistry::ImageSymbolBindings {
public:
    ImageSymbolBindings(const UserlandHleRegistry& registry,
        std::string_view image_path)
    {
        for (const auto& registration : registry.registrations_) {
            if (registration.virtual_address ||
                registration.details().objc_instance_method ||
                !path_has_suffix(image_path, registration.image_suffix)) {
                continue;
            }
            if (registration.prefix)
                prefixes_.push_back(&registration);
            else
                exact_.emplace(registration.symbol, &registration);
        }
        for (const auto& [suffix, symbol] : registry.guest_functions_) {
            if (path_has_suffix(image_path, suffix))
                guest_functions_.insert(symbol);
        }
        for (const auto& [suffix, symbol] : registry.guest_data_symbols_) {
            if (path_has_suffix(image_path, suffix))
                guest_data_symbols_.insert(symbol);
        }
    }

    [[nodiscard]] bool has_symbol_rules() const noexcept
    {
        return !exact_.empty() || !prefixes_.empty() || !guest_functions_.empty();
    }

    [[nodiscard]] const Registration* select_registration(
        std::string_view symbol) const
    {
        if (const auto exact = exact_.find(symbol); exact != exact_.end())
            return exact->second;
        const Registration* match = nullptr;
        for (const auto* prefix : prefixes_) {
            if (symbol.starts_with(prefix->symbol) &&
                (match == nullptr ||
                    prefix->symbol.size() > match->symbol.size())) {
                match = prefix;
            }
        }
        return match;
    }

    [[nodiscard]] bool guest_function(std::string_view symbol) const
    {
        return guest_functions_.contains(symbol);
    }

    [[nodiscard]] bool guest_data_symbol(std::string_view symbol) const
    {
        return guest_data_symbols_.contains(symbol);
    }

private:
    struct StringViewHash {
        using is_transparent = void;
        [[nodiscard]] std::size_t operator()(std::string_view value) const noexcept
        {
            return std::hash<std::string_view> { }(value);
        }
    };

    std::unordered_map<std::string_view, const Registration*, StringViewHash, std::equal_to<>> exact_;
    std::vector<const Registration*> prefixes_;
    std::unordered_set<std::string_view, StringViewHash, std::equal_to<>> guest_functions_;
    std::unordered_set<std::string_view, StringViewHash, std::equal_to<>> guest_data_symbols_;
};

void UserlandHleRegistry::prepare_shared_cache_plan(
    const DyldSharedCache& cache, ArmArchitectureVersion architecture)
{
    if (prepared_cache_ && prepared_cache_->complete &&
        shared_hle_plan_registration_generation_ == registration_generation_ &&
        prepared_cache_->current(cache, architecture))
        return;

    // Compacted registries compare canonical configuration tokens. Fall back
    // to exact rules for callers that still register handlers incrementally.
    static std::mutex shared_plan_mutex;
    static std::vector<std::weak_ptr<const PreparedSharedCache>> templates;
    std::lock_guard plan_lock { shared_plan_mutex };
    std::erase_if(templates, [](const auto& entry) { return entry.expired(); });
    for (const auto& entry : templates) {
        const auto candidate = entry.lock();
        if (!candidate || !candidate->current(cache, architecture) ||
            !candidate->matches_configuration(*this))
            continue;
        prepared_cache_ = candidate;
        shared_hle_plan_registration_generation_ = registration_generation_;
        hle_generation_plan_hits.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Partial results may serve this mapping, but must be retried even by
    // this registry. Neither the in-memory nor disk cache may retain them.
    bool complete = true;
    const auto prepare = [&](std::shared_ptr<const SharedHlePlan> plan) {
        auto prepared = build_prepared_cache(cache, std::move(plan), complete);
        if (complete)
            templates.emplace_back(prepared);
        prepared_cache_ = std::move(prepared);
        shared_hle_plan_registration_generation_ = registration_generation_;
    };
    std::string plan_key = cache.generation_identity().hex();
    plan_key.push_back('\n');
    plan_key += std::to_string(static_cast<unsigned>(architecture));
    plan_key.push_back('\n');
    plan_key += std::to_string(hle_plan_builder_version);
    plan_key.push_back('\n');
    if (routine_policy_ == RoutinePolicy::PreferFirmware)
        plan_key += "prefer-firmware-routines-v1\n";
    for (const auto& registration : registrations_) {
        // Predicates inspect standalone executable metadata and cannot be
        // represented in a shared-cache plan or its serialized rule key.
        if (registration.details().matches_image)
            continue;
        plan_key += rule_key_text(rule_key(registration));
        plan_key += registration.lookup == SymbolLookup::ImageAndCacheLocals
                        ? "locals1|" : "locals0|";
        if (!installs_registration(registration))
            plan_key += "original|";
        else
            plan_key += uses_instruction_overlay(registration.patch)
                            ? "fetch1|"
                            : "fetch0|";
        for (const auto& site : registration.details().thumb_instructions) {
            plan_key += "thumb-scan-v1|" + std::to_string(site.size) + "|";
            plan_key.append(reinterpret_cast<const char*>(site.digest.data()),
                site.digest.size());
        }
        plan_key.push_back('\n');
    }
    for (const auto& dependency : guest_functions_) {
        plan_key +=
            rule_key_text(HleRuleKey { dependency.first, dependency.second,
                false, std::nullopt, std::nullopt, false, true });
        plan_key.push_back('\n');
    }

    if (const auto persisted = load_shared_plan_artifact(
            plan_key, cache.generation_identity(), architecture)) {
        prepare(persisted);
        hle_generation_plan_hits.fetch_add(1, std::memory_order_relaxed);
        hle_generation_plan_artifact_hits.fetch_add(
            1, std::memory_order_relaxed);
        return;
    }

    auto plan = std::make_shared<SharedHlePlan>();
    plan->generation_identity = cache.generation_identity();
    plan->architecture = architecture;
    const auto file_index_for =
        [&](const DyldCacheImageView& image, std::uint64_t file_offset,
            std::size_t patch_size) -> std::optional<std::uint32_t> {
        if (file_offset >
            std::numeric_limits<std::uint64_t>::max() - patch_size) {
            return std::nullopt;
        }
        const auto file_end = file_offset + patch_size;
        for (const auto& range : image.executable_ranges) {
            const auto range_end =
                range.file_offset >
                        std::numeric_limits<std::uint64_t>::max() - range.size
                    ? std::numeric_limits<std::uint64_t>::max()
                    : range.file_offset + range.size;
            if (file_offset < range.file_offset || file_offset > range_end ||
                file_end > range_end) {
                continue;
            }
            return range.file_index;
        }
        return std::nullopt;
    };
    const auto add_patch =
        [&](const DyldCacheImageView& image, std::uint64_t file_offset,
            std::size_t patch_size, bool thumb, std::string symbol,
            std::optional<HleRuleKey> rule, bool guest_function,
            bool patchable_8 = false) {
            if (!rule && !guest_function)
                return;
            const auto file_index =
                file_index_for(image, file_offset, patch_size);
            if (!file_index)
                return;
            plan->patches.push_back(SharedHlePatch { image.index, *file_index,
                file_offset, static_cast<std::uint8_t>(patch_size), thumb,
                guest_function, std::move(symbol), std::move(rule),
                patchable_8 });
        };
    const MachOImage::VmStringResolver cache_string =
        [&cache](
            std::uint32_t address) { return cache.read_vm_c_string(address); };
    const MachOImage::VmWordResolver cache_word =
        [&cache](
            std::uint32_t address) { return cache.read_vm_u32(address); };

    for (const auto& image : cache.images()) {
        if (!needs_image_metadata(image.path))
            continue;
        const auto parsed = cache.parse_image(image.index, architecture,
            DyldSharedCache::ImageRetention::Caller);
        if (!parsed) {
            complete = false;
            continue;
        }

        const ImageSymbolBindings bindings { *this, image.path };
        FrontendPatchExtents extents { *parsed };
        if (bindings.has_symbol_rules()) {
            for (const auto& location : parsed->symbol_file_locations()) {
                if (location.symbol_index >= parsed->symbols().size())
                    continue;
                const auto& symbol = parsed->symbols()[location.symbol_index];
                const auto* registration =
                    bindings.select_registration(symbol.name);
                if (symbol.cache_local && registration &&
                    registration->lookup != SymbolLookup::ImageAndCacheLocals)
                    registration = nullptr;
                auto guest_function = bindings.guest_function(symbol.name);
                if (registration && !installs_registration(*registration)) {
                    // Keep callable symbols available to other HLE handlers.
                    guest_function |= registration->details().thumb_instructions.empty();
                    registration = nullptr;
                }
                if (registration && !registration->details().thumb_instructions.empty()) {
                    for (const auto& site : registration->details().thumb_instructions) {
                        const auto offset = thumb_instruction_offset(
                            site, *parsed, symbol, architecture);
                        if (offset) {
                            add_patch(image, location.file_offset + *offset,
                                thumb_patch_size(
                                    *parsed, symbol.value + *offset, architecture),
                                true, symbol.name, rule_key(*registration), false);
                        }
                    }
                    // Keep a callable dependency at the function entry, if any.
                    registration = nullptr;
                }
                if (registration == nullptr && !guest_function)
                    continue;
                const auto patch_size =
                    registration == nullptr ? std::size_t { 0 }
                    : symbol.thumb_definition()
                        ? thumb_patch_size(*parsed, symbol.value, architecture)
                        : sizeof(std::uint32_t);
                add_patch(image, location.file_offset, patch_size,
                    symbol.thumb_definition(), symbol.name,
                    registration ? std::optional { rule_key(*registration) }
                                 : std::nullopt,
                    guest_function, registration &&
                        extents.allows_eight_bytes(symbol.value));
            }
        }

        for (const auto& registration : registrations_) {
            if (!registration.virtual_address || registration.details().matches_image ||
                !path_has_suffix(image.path, registration.image_suffix)) {
                continue;
            }
            const bool thumb = (*registration.virtual_address & 1U) != 0;
            const auto preferred_address = *registration.virtual_address & ~1U;
            const auto segment = std::find_if(parsed->segments().begin(),
                parsed->segments().end(), [&](const MachSegment& candidate) {
                    return preferred_address >= candidate.vm_address &&
                           preferred_address - candidate.vm_address <
                               candidate.file_size;
                });
            if (segment == parsed->segments().end())
                continue;
            const auto file_offset =
                static_cast<std::uint64_t>(segment->file_offset) +
                (preferred_address - segment->vm_address);
            const auto patch_size = thumb ? thumb_patch_size(*parsed,
                                                preferred_address, architecture)
                                          : sizeof(std::uint32_t);
            add_patch(image, file_offset, patch_size, thumb,
                std::string { registration.symbol }, rule_key(registration), false,
                extents.allows_eight_bytes(preferred_address));
        }

        for (const auto& registration : registrations_) {
            if (!registration.details().objc_instance_method ||
                !path_has_suffix(image.path, registration.image_suffix)) {
                continue;
            }
            const auto& [class_name, selector] =
                *registration.details().objc_instance_method;
            const auto method = registration.objc_class_method
                                    ? parsed->find_objc_class_method(
                                          class_name, selector, cache_string,
                                          cache_word)
                                    : parsed->find_objc_instance_method(
                                          class_name, selector, cache_string,
                                          cache_word);
            if (!method)
                continue;
            const bool thumb = (*method & 1U) != 0;
            const auto preferred_address = *method & ~1U;
            const auto segment = std::find_if(parsed->segments().begin(),
                parsed->segments().end(), [&](const MachSegment& candidate) {
                    return preferred_address >= candidate.vm_address &&
                           preferred_address - candidate.vm_address <
                               candidate.file_size;
                });
            if (segment == parsed->segments().end())
                continue;
            const auto file_offset =
                static_cast<std::uint64_t>(segment->file_offset) +
                (preferred_address - segment->vm_address);
            const auto patch_size = thumb ? thumb_patch_size(*parsed,
                                                preferred_address, architecture)
                                          : sizeof(std::uint32_t);
            add_patch(image, file_offset, patch_size, thumb,
                std::string { registration.symbol }, rule_key(registration), false,
                extents.allows_eight_bytes(preferred_address));
        }
    }

    std::sort(plan->patches.begin(), plan->patches.end(),
        [](const SharedHlePatch& left, const SharedHlePatch& right) {
            if (left.file_index != right.file_index)
                return left.file_index < right.file_index;
            if (left.file_offset != right.file_offset)
                return left.file_offset < right.file_offset;
            if (left.image_index != right.image_index)
                return left.image_index < right.image_index;
            return left.symbol < right.symbol;
        });
    for (std::size_t index = 0; index < plan->patches.size();) {
        const auto file_index = plan->patches[index].file_index;
        const auto begin = index;
        while (index < plan->patches.size() &&
               plan->patches[index].file_index == file_index) {
            ++index;
        }
        plan->file_ranges.emplace(file_index, std::pair { begin, index });
    }
    plan->build_image_patch_index();

    std::shared_ptr<const SharedHlePlan> immutable_plan = std::move(plan);
    prepare(immutable_plan);
    if (complete) {
        publish_shared_plan_artifact(plan_key, *immutable_plan);
        hle_generation_plan_artifact_builds.fetch_add(1, std::memory_order_relaxed);
    }
    hle_generation_plan_builds.fetch_add(1, std::memory_order_relaxed);
}

const UserlandHleRegistry::ParsedImageCacheEntry& UserlandHleRegistry::cached_image(
    std::string_view logical_image_path,
    const std::filesystem::path& source_path,
    std::optional<std::uint64_t> image_header_offset,
    std::optional<ContentIdentity> source_identity,
    ArmArchitectureVersion architecture,
    std::shared_ptr<const MachOImage> parsed_image)
{
    std::string key { logical_image_path };
    key.push_back('\n');
    key += source_path.generic_string();
    if (image_header_offset) {
        key.push_back('@');
        key += std::to_string(*image_header_offset);
    }
    const auto cached = parsed_image_cache_.read().find(key);
    if (cached != parsed_image_cache_.read().end() &&
        cached->second.architecture == architecture &&
        cached->second.registration_generation == registration_generation_) {
        // Shared-cache callers supply the already parsed immutable image.
        // Standalone callers validate the pathname through the generation-aware
        // file identity cache before reusing their local registry entry.
        if (parsed_image && parsed_image->content_identity() ==
                                cached->second.content_identity) {
            if (performance_counters().enabled())
                hle_image_plan_hits.fetch_add(1, std::memory_order_relaxed);
            return cached->second;
        }
        if (!parsed_image) {
            const auto current = shared_file_identity(source_path);
            if (current.content_identity &&
                *current.content_identity == cached->second.content_identity) {
                if (performance_counters().enabled())
                    hle_image_plan_hits.fetch_add(1, std::memory_order_relaxed);
                return cached->second;
            }
        }
    }

    auto image =
        parsed_image
            ? std::move(parsed_image)
            : std::make_shared<MachOImage>(
                  MachOImage::parse(source_path, architecture, source_identity,
                      ImmutableSnapshotKind::RuntimeHot, image_header_offset));
    auto [iterator, inserted] = parsed_image_cache_.write().insert_or_assign(
        key, ParsedImageCacheEntry { architecture, image->content_identity(),
                 image, registration_generation_, { } });
    static_cast<void>(inserted);
    if (performance_counters().enabled())
        hle_image_plan_builds.fetch_add(1, std::memory_order_relaxed);
    auto& entry = iterator->second;
    // Resolve path membership once for the image, before walking its symbols.
    // Bindings only borrow registry strings for this plan construction.
    const ImageSymbolBindings bindings { *this, logical_image_path };
    entry.mapped_symbols.reserve(entry.image->symbol_file_locations().size());
    FrontendPatchExtents extents { *entry.image };
    bool has_instruction_sites = false;
    for (const auto& location : entry.image->symbol_file_locations()) {
        const auto& symbol = entry.image->symbols()[location.symbol_index];
        const auto* registration =
            bindings.select_registration(symbol.name);
        if (symbol.cache_local && registration &&
            registration->lookup != SymbolLookup::ImageAndCacheLocals)
            registration = nullptr;
        auto guest_function = bindings.guest_function(symbol.name);
        const auto guest_data_symbol = bindings.guest_data_symbol(symbol.name);
        if (registration && !installs_registration(*registration)) {
            guest_function |= registration->details().thumb_instructions.empty();
            registration = nullptr;
        }
        if (registration && !registration->details().thumb_instructions.empty()) {
            for (const auto& site : registration->details().thumb_instructions) {
                const auto offset = thumb_instruction_offset(
                    site, *entry.image, symbol, architecture);
                if (offset) {
                    entry.mapped_symbols.push_back(CachedMappedSymbol {
                        location.symbol_index, location.file_offset + *offset,
                        registration->id,
                        static_cast<std::uint8_t>(thumb_patch_size(*entry.image,
                            symbol.value + *offset, architecture)) });
                    has_instruction_sites = true;
                }
            }
            registration = nullptr;
        }
        const auto registration_id =
            registration != nullptr ? registration->id : std::uint16_t { 0 };
        const auto patch_size = registration != nullptr
                                    ? static_cast<std::uint8_t>(
                                          symbol.thumb_definition()
                                              ? thumb_patch_size(*entry.image,
                                                    symbol.value, architecture)
                                              : sizeof(std::uint32_t))
                                    : std::uint8_t { 0 };
        entry.mapped_symbols.push_back(CachedMappedSymbol {
            location.symbol_index, location.file_offset, registration_id,
            patch_size, guest_function, guest_data_symbol,
            registration &&
                extents.allows_eight_bytes(symbol.value) });
    }
    if (has_instruction_sites) {
        std::stable_sort(entry.mapped_symbols.begin(), entry.mapped_symbols.end(),
            [](const CachedMappedSymbol& left, const CachedMappedSymbol& right) {
                return left.file_offset < right.file_offset;
            });
    }
    return entry;
}

std::size_t UserlandHleRegistry::install_mapped_image_impl(Cpu& cpu,
    std::uint32_t process_id, std::string_view logical_image_path,
    const std::filesystem::path& source_path,
    std::optional<std::uint64_t> image_header_offset,
    std::optional<ContentIdentity> source_identity,
    std::uint32_t mapping_address, std::uint32_t mapping_size,
    std::uint64_t file_offset, ArmArchitectureVersion architecture,
    std::shared_ptr<const MachOImage> parsed_image,
    std::optional<std::uint32_t> cache_file_index,
    std::optional<std::uint32_t> cache_image_index)
{
    const auto path = logical_image_path;
    if (loaded_images_.write().emplace(path).second)
        invalidate_image_queries();
    if (mapping_size == 0 ||
        file_offset >
            std::numeric_limits<std::uint64_t>::max() - mapping_size) {
        return 0;
    }
    // File inspection can map executable image bytes as ordinary data. Keep
    // those views intact; only callable mappings may receive entry patches.
    // Shared-cache data exports have a separate resolver that needs no code.
    const auto executable_mapping = memory_.accessible(
        mapping_address, mapping_size, MemoryPermission::Execute);
    if (!executable_mapping) {
        if (image_header_offset)
            return resolve_mapped_shared_cache_data_symbols(
                source_path, mapping_address, mapping_size, file_offset);
        if (!needs_data_symbol_mapping(path))
            return 0;
    }
    const auto use_shared_plan = cache_file_index && cache_image_index && prepared_cache_ &&
        prepared_cache_->plan->architecture == architecture &&
        shared_hle_plan_registration_generation_ == registration_generation_;
    bool hle_relevant = false;
    const std::vector<std::size_t>* shared_image_patches = nullptr;
    if (use_shared_plan) {
        // Includes callable dependencies. Loaded-image bookkeeping above and
        // the member data resolver are independent of patch eligibility.
        shared_image_patches = prepared_cache_->plan->patches_for_image(
            *cache_file_index, *cache_image_index);
        if (!shared_image_patches)
            return 0;
    } else {
        if (image_header_offset && !parsed_image)
            return 0;
        hle_relevant = std::any_of(registrations_.begin(),
            registrations_.end(), [&](const Registration& registration) {
                return path_has_suffix(path, registration.image_suffix);
            });
        const auto guest_relevant =
            std::any_of(guest_functions_.begin(), guest_functions_.end(),
                [&](const auto& dependency) {
                    return path_has_suffix(path, dependency.first);
                }) ||
            std::any_of(guest_data_symbols_.begin(), guest_data_symbols_.end(),
                [&](const auto& dependency) {
                    return path_has_suffix(path, dependency.first);
                });
        if (!hle_relevant && !guest_relevant)
            return 0;
    }
    if (performance_counters().enabled())
        hle_relevant_images.fetch_add(1, std::memory_order_relaxed);

    struct PendingPatch {
        std::uint32_t address { };
        std::vector<std::byte> instruction;
        std::optional<InstalledCall> installed_call;
        std::optional<std::pair<std::string, std::uint32_t>> installed_symbol;
    };
    struct PendingPlanSymbol {
        std::string symbol;
        std::uint32_t address { };
        bool thumb { };
    };
    // A framework may also be loaded temporarily beside its shared-cache
    // image. Keep a live callable binding instead of replacing it with an
    // alias that dyld can unload as soon as a bundle query finishes.
    SymbolBatch symbols { *this, {} };
    const auto publish_symbol = [&](const std::string& name,
                                    std::uint32_t address, bool thumb) {
        if (!memory_.accessible(address, 1U, MemoryPermission::Execute))
            return;
        const auto* existing = symbols.find(name);
        const SymbolBinding next { address, thumb };
        if (existing && (*existing == next ||
                (existing->address != address &&
                    memory_.accessible(existing->address, 1U, MemoryPermission::Execute))))
            return;
        symbols.changes.insert_or_assign(name, next);
    };
    const auto mapping_offset = file_offset;
    const auto mapping_file_end = file_offset + mapping_size;
    std::size_t patched = 0;
    std::vector<PendingPatch> pending_patches;
    std::vector<PendingPlanSymbol> pending_plan_symbols;
    std::unordered_set<std::uint32_t> pending_addresses;
    const auto queue_patch =
        [&](std::uint32_t address, std::span<const std::byte> instruction,
            std::optional<InstalledCall> installed_call,
            std::optional<std::pair<std::string, std::uint32_t>>
                installed_symbol = std::nullopt) {
            if (instruction.empty() ||
                !memory_.accessible(address, instruction.size(),
                    MemoryPermission::Execute) ||
                !pending_addresses.insert(address).second)
                return false;
            pending_patches.push_back(PendingPatch { address,
                std::vector<std::byte> {
                    instruction.begin(), instruction.end() },
                std::move(installed_call), std::move(installed_symbol) });
            return true;
        };
    const auto queue_entry = [&](std::uint32_t address, const Registration& registration,
                                 std::string_view symbol, bool thumb, std::size_t size,
                                 bool patchable_8, bool publish = false) {
        auto original = memory_.read_bytes(address, size);
        if (!original)
            return;
        std::vector<std::byte> instruction;
        if (thumb) {
            instruction = make_thumb_hle_patch(size);
        } else {
            const auto svc = little_endian_word(
                arm_svc_opcode | userland_hle_svc_namespace | registration.id);
            instruction.assign(svc.begin(), svc.end());
        }
        if (auto previous = installed_call(address)) {
            auto& old = *previous;
            if (old.id == registration.id && old.thumb == thumb &&
                old.symbol == symbol && !old.prefix_arguments) {
                if (old.thumb_patchable_8 != patchable_8) {
                    old.thumb_patchable_8 = patchable_8;
                    mutable_installed_calls().insert_or_assign(address, old);
                }
                // A guard covers more than the entry instruction. Only the
                // original site can reuse it, after validating the whole routine.
                if (const auto& guard = old.argument_guard_patch) {
                    if (old.original_entry == address && guard->routine.matches(memory_, address)) {
                        queue_patch(address, guard->instruction, std::nullopt);
                        return;
                    }
                } else if (!old.original_entry && old.original.size() == size &&
                    (old.original == *original ||
                        (!uses_instruction_overlay(registration.patch) && *original == instruction))) {
                    // A repeated install may read our own in-memory SVC.
                    // Never save that SVC as the fallback instruction.
                    queue_patch(address, instruction, std::nullopt);
                    return;
                }
            }
        }
        queue_patch(address, instruction,
            InstalledCall { registration.id, std::string { symbol }, thumb, std::move(*original), 0, 0, {}, patchable_8 },
            publish ? std::optional { std::pair { std::string { registration.symbol }, address } } : std::nullopt);
    };
    const auto instruction_site_matches = [&](const Registration& registration,
                                              std::uint32_t address,
                                              std::uint64_t offset) {
        if (registration.details().thumb_instructions.empty())
            return true;
        return std::ranges::any_of(
            registration.details().thumb_instructions, [&](const auto& site) {
                return site.size <= mapping_file_end - offset &&
                       memory_.accessible(
                           address, site.size, MemoryPermission::Execute) &&
                       site.matches(memory_, address);
            });
    };
    // Activate metadata only for pages actually accepted by this VM. Keep
    // extents sorted, with no overlap even after a repeated installation.
    const auto install_atlas_page = [&](std::uint64_t offset, std::uint32_t index) {
        constexpr auto page = AddressSpace::page_size;
        if (mapping_address % page || file_offset % page || offset < file_offset ||
            mapping_file_end - offset < page || offset - file_offset > UINT32_MAX - mapping_address)
            return false;
        const auto base = mapping_address + static_cast<std::uint32_t>(offset - file_offset);
        const auto file = *cache_file_index;
        const auto& atlas = prepared_cache_->atlas;
        auto next = std::ranges::upper_bound(shared_calls_, base, {}, &SharedCallExtent::base);
        auto prev = next == shared_calls_.begin() ? shared_calls_.end() : std::prev(next);
        const bool covered = prev != shared_calls_.end() && base - prev->base < prev->size;
        if (covered && (prev->prepared != prepared_cache_ || prev->file != file ||
                prev->offset + (base - prev->base) != offset))
            return false;
        const auto local = installed_calls().lower_bound(base);
        if (local != installed_calls().end() && local->first - base < page)
            return false;
        if (!memory_.install_immutable_patched_pages(base, *atlas.members[file].source,
                offset, atlas.backing, index, 1))
            return false;
        if (!covered) {
            if (prev != shared_calls_.end() && prev->prepared == prepared_cache_ &&
                prev->file == file && prev->base + prev->size == base &&
                prev->offset + prev->size == offset)
                prev->size += page;
            else
                shared_calls_.insert(next, { base, page, file, offset, prepared_cache_ });
        }
        removed_calls_.erase(removed_calls_.lower_bound(base), removed_calls_.lower_bound(base + page));
        dispatch_cache_ = {};
        register_calls_image_.clear();
        cpu.invalidate_cache_range(base, page);
        return true;
    };
    std::uint32_t active_page = UINT32_MAX;
    bool active = false;
    if (use_shared_plan) {
        const auto* image_patches = shared_image_patches;
        if (image_patches != nullptr) {
            const auto lower_bound_patch = [&](std::size_t begin,
                                               std::size_t end,
                                               std::uint64_t offset) {
                while (begin < end) {
                    const auto middle = begin + (end - begin) / 2U;
                    const auto patch_index = (*image_patches)[middle];
                    if (prepared_cache_->plan->patch_view(patch_index).file_offset <
                        offset)
                        begin = middle + 1U;
                    else
                        end = middle;
                }
                return begin;
            };
            const auto first_patch =
                lower_bound_patch(0U, image_patches->size(), mapping_offset);
            const auto end_patch = image_patches->size();
            const auto after_patch =
                lower_bound_patch(first_patch, end_patch, mapping_file_end);
            for (auto patch_position = first_patch;
                patch_position < after_patch; ++patch_position) {
                const auto patch_index = (*image_patches)[patch_position];
                const auto patch = prepared_cache_->plan->patch_view(patch_index);
                if (patch.file_offset >
                    std::numeric_limits<std::uint64_t>::max() -
                        patch.patch_size) {
                    continue;
                }
                const auto patch_end =
                    patch.file_offset +
                    static_cast<std::uint64_t>(patch.patch_size);
                if (patch_end > mapping_file_end)
                    continue;
                const auto mapping_delta = patch.file_offset - mapping_offset;
                if (mapping_delta > std::numeric_limits<std::uint32_t>::max() -
                                        mapping_address) {
                    continue;
                }
                const auto runtime_address =
                    mapping_address + static_cast<std::uint32_t>(mapping_delta);
                const auto* registration =
                    find_registration(prepared_cache_->registration_ids[patch_index]);
                if (patch.guest_function ||
                    (patch.rule &&
                        (!registration ||
                            registration->details().thumb_instructions.empty()))) {
                    pending_plan_symbols.push_back(
                        PendingPlanSymbol { std::string { patch.symbol },
                            runtime_address, patch.thumb });
                }
                if (registration == nullptr || patch.patch_size == 0U ||
                    !instruction_site_matches(*registration, runtime_address,
                        patch.file_offset))
                    continue;
                const auto& atlas = prepared_cache_->atlas;
                if (atlas.backing && atlas.page_by_patch[patch_index] != UINT32_MAX) {
                    const auto index = atlas.page_by_patch[patch_index];
                    if (index != active_page) {
                        active_page = index;
                        active = install_atlas_page(patch.file_offset -
                            patch.file_offset % AddressSpace::page_size, index);
                    }
                    if (active) {
                        ++patched;
                        continue;
                    }
                }
                queue_entry(runtime_address, *registration, patch.symbol,
                    patch.thumb, patch.patch_size, patch.patchable_8);
            }
        }
    } else {
        auto& cached = cached_image(logical_image_path, source_path,
            image_header_offset, std::move(source_identity), architecture,
            std::move(parsed_image));
        const auto& image = *cached.image;
        FrontendPatchExtents extents { image };
        const auto first_symbol =
            std::lower_bound(cached.mapped_symbols.begin(),
                cached.mapped_symbols.end(), mapping_offset,
                [](const CachedMappedSymbol& symbol, std::uint64_t offset) {
                    return symbol.file_offset < offset;
                });
        const auto after_symbol = std::lower_bound(first_symbol,
            cached.mapped_symbols.end(), mapping_file_end,
            [](const CachedMappedSymbol& symbol, std::uint64_t offset) {
                return symbol.file_offset < offset;
            });
        for (auto symbol_iterator = first_symbol;
            symbol_iterator != after_symbol; ++symbol_iterator) {
            const auto& cached_symbol = *symbol_iterator;
            const auto& symbol = image.symbols()[cached_symbol.symbol_index];
            const auto symbol_file_offset = cached_symbol.file_offset;
            const auto mapping_delta = symbol_file_offset - mapping_offset;
            if (mapping_delta >
                std::numeric_limits<std::uint32_t>::max() - mapping_address) {
                continue;
            }
            const auto runtime_address =
                mapping_address + static_cast<std::uint32_t>(mapping_delta);
            const auto* registration =
                cached_symbol.registration_id == 0U
                    ? nullptr
                    : find_registration(cached_symbol.registration_id);
            const bool instruction_site =
                registration && !registration->details().thumb_instructions.empty();
            if (!instruction_site &&
                ((hle_relevant &&
                     (!symbol.cache_local || cached_symbol.registration_id != 0U)) ||
                    cached_symbol.guest_function ||
                    cached_symbol.guest_data_symbol)) {
                if (cached_symbol.guest_data_symbol) {
                    symbols.data(symbol.name, runtime_address);
                } else {
                    publish_symbol(symbol.name, runtime_address, symbol.thumb_definition());
                }
            }

            if (registration == nullptr ||
                !instruction_site_matches(*registration, runtime_address,
                    symbol_file_offset))
                continue;
            const auto patch_size = cached_symbol.patch_size;
            if (symbol_file_offset + patch_size > mapping_file_end)
                continue;
            queue_entry(runtime_address, *registration, symbol.name,
                symbol.thumb_definition(), patch_size, cached_symbol.patchable_8);
        }
        for (const auto& registration : registrations_) {
            if (!registration.virtual_address ||
                !path_has_suffix(path, registration.image_suffix) ||
                (registration.details().matches_image &&
                    (image_header_offset ||
                        !registration.details().matches_image(image)))) {
                continue;
            }
            const bool thumb = (*registration.virtual_address & 1U) != 0;
            const auto preferred_address = *registration.virtual_address & ~1U;
            const auto segment = std::find_if(image.segments().begin(),
                image.segments().end(), [&](const MachSegment& candidate) {
                    return preferred_address >= candidate.vm_address &&
                           preferred_address - candidate.vm_address <
                               candidate.file_size;
                });
            if (segment == image.segments().end())
                continue;
            const auto address_file_offset =
                static_cast<std::uint64_t>(segment->file_offset) +
                (preferred_address - segment->vm_address);
            const auto patch_size =
                thumb ? thumb_patch_size(image, preferred_address, architecture)
                      : sizeof(std::uint32_t);
            if (address_file_offset < mapping_offset ||
                address_file_offset + patch_size > mapping_file_end) {
                continue;
            }
            const auto mapping_delta = address_file_offset - mapping_offset;
            if (mapping_delta >
                std::numeric_limits<std::uint32_t>::max() - mapping_address) {
                continue;
            }
            const auto runtime_address =
                mapping_address + static_cast<std::uint32_t>(mapping_delta);
            queue_entry(runtime_address, registration, registration.symbol, thumb, patch_size,
                extents.allows_eight_bytes(preferred_address));
        }
        for (const auto& registration : registrations_) {
            if (!registration.details().objc_instance_method ||
                !path_has_suffix(path, registration.image_suffix)) {
                continue;
            }
            const auto& [class_name, selector] =
                *registration.details().objc_instance_method;
            const auto method =
                registration.objc_class_method
                    ? image.find_objc_class_method(class_name, selector)
                    : image.find_objc_instance_method(class_name, selector);
            if (!method)
                continue;
            const bool thumb = (*method & 1U) != 0;
            const auto preferred_address = *method & ~1U;
            const auto segment = std::find_if(image.segments().begin(),
                image.segments().end(), [&](const MachSegment& candidate) {
                    return preferred_address >= candidate.vm_address &&
                           preferred_address - candidate.vm_address <
                               candidate.file_size;
                });
            if (segment == image.segments().end())
                continue;
            const auto address_file_offset =
                static_cast<std::uint64_t>(segment->file_offset) +
                (preferred_address - segment->vm_address);
            const auto patch_size =
                thumb ? thumb_patch_size(image, preferred_address, architecture)
                      : sizeof(std::uint32_t);
            if (address_file_offset < mapping_offset ||
                address_file_offset + patch_size > mapping_file_end) {
                continue;
            }
            const auto mapping_delta = address_file_offset - mapping_offset;
            if (mapping_delta >
                std::numeric_limits<std::uint32_t>::max() - mapping_address) {
                continue;
            }
            const auto runtime_address =
                mapping_address + static_cast<std::uint32_t>(mapping_delta);
            queue_entry(runtime_address, registration, registration.symbol, thumb, patch_size,
                extents.allows_eight_bytes(preferred_address), true);
        }
    }
    if (!pending_patches.empty()) {
        const bool collect_stats = performance_counters().enabled();
        if (collect_stats)
            hle_expected_patches.fetch_add(
                pending_patches.size(), std::memory_order_relaxed);
        std::vector<AddressSpace::CopyInOperation> writes;
        std::vector<AddressSpace::CopyInOperation> instruction_writes;
        writes.reserve(pending_patches.size());
        std::vector<Cpu::CacheInvalidationRange> invalidations;
        invalidations.reserve(pending_patches.size());
        for (const auto& pending : pending_patches) {
            const auto existing = pending.installed_call ? std::nullopt : installed_call(pending.address);
            const auto* installed = pending.installed_call ? &*pending.installed_call
                                                         : existing ? &*existing : nullptr;
            const auto* registration =
                installed ? find_registration(installed->id) : nullptr;
            auto& target = registration && uses_instruction_overlay(registration->patch)
                               ? instruction_writes
                               : writes;
            target.push_back(AddressSpace::CopyInOperation { pending.address,
                std::span<const std::byte> { pending.instruction } });
            invalidations.push_back(Cpu::CacheInvalidationRange {
                pending.address, pending.instruction.size() });
        }
        std::sort(invalidations.begin(), invalidations.end(),
            [](const auto& left, const auto& right) {
                return left.address < right.address;
            });
        std::vector<Cpu::CacheInvalidationRange> coalesced_invalidations;
        coalesced_invalidations.reserve(invalidations.size());
        for (const auto& range : invalidations) {
            if (range.length == 0U)
                continue;
            if (coalesced_invalidations.empty()) {
                coalesced_invalidations.push_back(range);
                continue;
            }
            auto& last = coalesced_invalidations.back();
            const auto last_end =
                static_cast<std::uint64_t>(last.address) + last.length;
            const auto range_end =
                static_cast<std::uint64_t>(range.address) + range.length;
            // The CPU publishes the batch together. Preserve compiled code
            // in the gaps between patch sites, including shared images.
            if (static_cast<std::uint64_t>(range.address) <= last_end) {
                const auto merged_end = std::max(last_end, range_end);
                last.length =
                    static_cast<std::size_t>(merged_end - last.address);
            } else {
                coalesced_invalidations.push_back(range);
            }
        }
        if (!memory_.copy_in_batch(writes) ||
            !memory_.overlay_instructions(instruction_writes)) {
            if (collect_stats)
                hle_batch_failures.fetch_add(1, std::memory_order_relaxed);
            // The batch preflight is the atomic boundary for MAP_PRIVATE/COW
            // HLE installation. A partial per-patch fallback could expose a
            // mixed image to guest execution and would make invalidation
            // accounting depend on the failure order, so fail the mapping
            // transaction instead.
            throw std::runtime_error {
                "shared-cache HLE patch batch preflight failed"
            };
        }
        if (collect_stats) {
            hle_batch_applies.fetch_add(1, std::memory_order_relaxed);
            hle_installed_patches.fetch_add(
                pending_patches.size(), std::memory_order_relaxed);
            hle_invalidation_ranges.fetch_add(
                coalesced_invalidations.size(), std::memory_order_relaxed);
        }
        // Reinstalling a site can replace its ID and erase guard aliases.
        dispatch_cache_ = {};
        for (auto& pending : pending_patches) {
            if (pending.installed_symbol) {
                publish_symbol(pending.installed_symbol->first,
                    pending.installed_symbol->second,
                    pending.installed_call && pending.installed_call->thumb);
            }
            if (!pending.installed_call)
                continue;
            auto& calls = mutable_installed_calls();
            if (const auto old = installed_call(pending.address)) {
                // A remapped instruction site may have a different first
                // instruction. Its fallback must not reuse the old trampoline.
                const auto& previous = *old;
                persistent_trampolines_.erase(previous.original_entry
                                                  ? previous.original_entry
                                                  : pending.address);
                if (previous.symbol != pending.installed_call->symbol) {
                    const auto* binding = symbols.find(previous.symbol);
                    if (binding && binding->address == pending.address) {
                        symbols.changes.erase(previous.symbol);
                        if (installed_symbols_) {
                            auto& index = mutable_installed_symbols();
                            std::erase_if(index, [&](const auto& row) {
                                return row->name == previous.symbol && row->binding.address == pending.address;
                            });
                            index.rebuild();
                            ++symbol_generation_;
                        }
                    }
                }
                if (previous.argument_guard_patch) {
                    // The guard's out-of-line SVC also carries the old ID.
                    std::erase_if(calls, [&](const auto& item) {
                        return item.first != pending.address &&
                            item.second.original_entry == pending.address;
                    });
                }
                if (previous.original.empty()) {
                    const auto alias = callable_aliases_.find(
                        { previous.id, previous.symbol, previous.prefix_arguments });
                    if (alias != callable_aliases_.end() && alias->second == pending.address)
                        callable_aliases_.erase(alias);
                }
            }
            if (!register_calls_image_.empty() &&
                std::ranges::any_of(register_calls_.entries, [&](const auto& site) {
                    return site.address == pending.address;
                }))
                register_calls_image_.clear();
            calls.insert_or_assign(
                pending.address, std::move(*pending.installed_call));
            ++patched;
        }
        cpu.invalidate_cache_ranges(coalesced_invalidations);
    }
    for (const auto& symbol : pending_plan_symbols) {
        publish_symbol(symbol.symbol, symbol.address, symbol.thumb);
    }
    symbols.commit();
    if (patched != 0) {
        output_.write(
            "[hle] installed pid=" + std::to_string(process_id) +
            " image=" + std::filesystem::path { path }.filename().string() +
            " functions=" + std::to_string(patched) + "\n");
    }
    return patched;
}

UserlandHleStats userland_hle_stats() noexcept
{
    return UserlandHleStats { hle_generation_plan_builds.load(
                                  std::memory_order_relaxed),
        hle_generation_plan_hits.load(std::memory_order_relaxed),
        hle_generation_plan_artifact_builds.load(std::memory_order_relaxed),
        hle_generation_plan_artifact_hits.load(std::memory_order_relaxed),
        hle_image_plan_builds.load(std::memory_order_relaxed),
        hle_image_plan_hits.load(std::memory_order_relaxed),
        hle_relevant_images.load(std::memory_order_relaxed),
        hle_expected_patches.load(std::memory_order_relaxed),
        hle_installed_patches.load(std::memory_order_relaxed),
        hle_batch_applies.load(std::memory_order_relaxed),
        hle_invalidation_ranges.load(std::memory_order_relaxed),
        hle_batch_failures.load(std::memory_order_relaxed) };
}

std::size_t UserlandHleRegistry::install_mapped_image(Cpu& cpu,
    std::uint32_t process_id, const std::filesystem::path& image_path,
    std::uint32_t mapping_address, std::uint32_t mapping_size,
    std::uint64_t file_offset, ArmArchitectureVersion architecture,
    std::shared_ptr<const MachOImage> parsed_image)
{
    return install_mapped_image_impl(cpu, process_id,
        image_path.generic_string(), image_path, std::nullopt, std::nullopt,
        mapping_address, mapping_size, file_offset, architecture,
        std::move(parsed_image));
}

std::size_t UserlandHleRegistry::install_mapped_shared_cache_image(Cpu& cpu,
    std::uint32_t process_id, std::string_view image_path,
    const std::filesystem::path& cache_path, std::uint64_t image_header_offset,
    std::uint32_t mapping_address, std::uint32_t mapping_size,
    std::uint64_t file_offset, const ContentIdentity& cache_identity,
    ArmArchitectureVersion architecture,
    std::shared_ptr<const MachOImage> parsed_image,
    std::optional<std::uint32_t> cache_file_index,
    std::optional<std::uint32_t> cache_image_index)
{
    return install_mapped_image_impl(cpu, process_id, image_path, cache_path,
        image_header_offset, cache_identity, mapping_address, mapping_size,
        file_offset, architecture, std::move(parsed_image), cache_file_index,
        cache_image_index);
}

std::size_t UserlandHleRegistry::resolve_mapped_shared_cache_data_symbols(
    const std::filesystem::path& cache_path, std::uint32_t mapping_address,
    std::uint32_t mapping_size, std::uint64_t file_offset)
{
    if (mapping_size == 0U ||
        file_offset >
            std::numeric_limits<std::uint64_t>::max() - mapping_size) {
        return 0U;
    }
    if (!prepared_cache_)
        return 0U;
    const auto& symbols = prepared_cache_->symbols;
    const auto path = cache_path.generic_string();
    const auto file_end = file_offset + mapping_size;
    std::size_t resolved = 0U;
    // Data symbols are sorted by cache member and file offset when the shared
    // cache plan is prepared. Mapping callbacks visit every cache data range,
    // while only a handful of ranges carry registered exports. Narrow the
    // walk to this member and range before touching the installed-symbol map;
    // the old full-vector scan made each startup mapping pay for every export
    // in every cache member.
    const auto member_begin = std::lower_bound(
        symbols.begin(), symbols.end(),
        std::string_view { path },
        [](const SharedCacheDataSymbol& symbol, std::string_view member) {
            return std::string_view { symbol.cache_path } < member;
        });
    const auto member_end = std::upper_bound(
        member_begin, symbols.end(), std::string_view { path },
        [](std::string_view member, const SharedCacheDataSymbol& symbol) {
            return member < std::string_view { symbol.cache_path };
        });
    const auto first = std::lower_bound(member_begin, member_end, file_offset,
        [](const SharedCacheDataSymbol& symbol, std::uint64_t offset) {
            return symbol.file_offset < offset;
        });
    SymbolBatch batch { *this, {} };
    for (auto symbol = first; symbol != member_end; ++symbol) {
        if (symbol->file_offset >= file_end)
            break;
        const auto delta = symbol->file_offset - file_offset;
        if (delta > std::numeric_limits<std::uint32_t>::max() - mapping_address)
            continue;
        const auto address =
            mapping_address + static_cast<std::uint32_t>(delta);
        if (batch.data(symbol->symbol, address))
            ++resolved;
    }
    batch.commit();
    return resolved;
}

bool UserlandHleRegistry::try_dispatch_parallel(Cpu& cpu, std::uint32_t process_id,
    std::uint32_t svc_immediate)
{
    const bool thumb = svc_immediate == userland_hle_thumb_svc;
    if (!deferred_guest_calls_.empty() ||
        (!thumb && (svc_immediate & userland_hle_svc_namespace_mask) != userland_hle_svc_namespace))
        return false;

    const auto entry = cpu.registers()[15] - (thumb ? 2U : 4U);
    const auto installed = installed_calls().find(entry);
    const auto* local = installed == installed_calls().end() ? nullptr : &installed->second;
    const auto* shared = local ? nullptr : shared_call(entry);
    const auto mapped_id = local ? local->id : shared ? shared->id : std::uint16_t {};
    const bool mapped_thumb = local ? local->thumb : shared && shared->thumb;
    if (thumb && !mapped_thumb)
        return false;
    const auto id = thumb ? mapped_id
                          : static_cast<std::uint16_t>(svc_immediate & userland_hle_call_mask);
    if (id == thread_callback_return_hle_call || id == continuation_hle_call ||
        ((local || shared) && (mapped_id != id || mapped_thumb != thumb)))
        return false;
    const auto* registration = find_registration(id);
    if (!registration || !registration->parallel_safe || registration->gate)
        return false;
    const auto symbol = local ? std::string_view { local->symbol }
                              : shared ? shared->symbol : registration->symbol;
    if (traced_symbols_.size() < maximum_traced_hle_symbols &&
        (!registration->traced || symbol != registration->symbol) &&
        !traced_symbols_.contains(symbol))
        return false;

    UserlandHleCall call { *this, cpu, memory_, output_, process_id, symbol,
        local ? local->prefix_arguments : std::uint8_t {} };
    call.entry_address_ = entry;
    call.registration_id_ = id;
    call.parallel_fast_ = true;
    // Keep mappings stable from preflight through the final guest store.
    const AddressSpace::ExclusiveAccess access { memory_ };
    // The checks above exclude both the trace publisher and image gates.
    // Reuse ordinary measurement and BX lr handling without populating the cache.
    invoke(call, *registration);
    if (call.deferred_to_serial_ || call.pending_ready_ || call.tail_call_address_ ||
        call.resume_original_ || call.resume_original_persistently_)
        return false;
    return finish_call(call);
}

bool UserlandHleRegistry::dispatch(Cpu& cpu, std::uint32_t process_id,
    std::uint32_t svc_immediate, execution::RegisterCallBatch** calls)
{
    if (calls)
        *calls = nullptr;
    if (!deferred_guest_calls_.empty() && svc_immediate == 0x80U &&
        deliver_deferred_guest_function(cpu, process_id, svc_immediate)) {
        return true;
    }
    const bool thumb = svc_immediate == userland_hle_thumb_svc;
    if (!thumb && (svc_immediate & userland_hle_svc_namespace_mask) !=
                      userland_hle_svc_namespace) {
        return false;
    }

    // Dynarmic exposes the architectural PC after SVC. Thumb HLEs share one
    // immediate and are selected by their two-byte entry address; ARM HLEs
    // retain the encoded registration id used by the original implementation.
    const auto entry = cpu.registers()[15] - (thumb ? 2U : 4U);
    if (!thumb &&
        (svc_immediate & userland_hle_call_mask) ==
            thread_callback_return_hle_call &&
        entry == thread_callback_return_address_) {
        const auto pending = pending_thread_callbacks_.find(cpu.processor_id());
        if (pending == pending_thread_callbacks_.end())
            return false;
        UserlandHleCall call { *this, cpu, memory_, output_, process_id,
            thread_callback_symbol };
        pending->second(call);
        // A host-backed driver owns one persistent guest callback thread. Park
        // it between device periods; the scheduler restores its registers and
        // wakes the same slot when the next buffer is due.
        cpu.halt(Dynarmic::HaltReason::UserDefined5);
        return true;
    }
    if (!thumb &&
        (svc_immediate & userland_hle_call_mask) == continuation_hle_call) {
        const auto pending = pending_continuations_.find(entry);
        if (pending == pending_continuations_.end())
            return false;
        auto continuation = std::move(pending->second);
        pending_continuations_.erase(pending);
        available_continuation_trampolines_.push_back(entry);

        auto& registers = cpu.registers();
        registers[14] = continuation.return_address;
        UserlandHleCall call { *this, cpu, memory_, output_, process_id,
            continuation_symbol };
        continuation.handler(call);
        if (call.pending_ready_) {
            call.entry_address_ = entry;
            park_call(call);
            return true;
        }
        if (call.tail_call_address_) {
            const auto target = *call.tail_call_address_;
            registers[15] = target & ~1U;
            auto cpsr = cpu.cpsr();
            if ((target & 1U) != 0) {
                cpsr |= arm_thumb_state_bit;
            } else {
                cpsr &= ~arm_thumb_state_bit;
            }
            cpu.set_cpsr(cpsr);
            return true;
        }
        registers[15] = continuation.return_address & ~1U;
        auto cpsr = cpu.cpsr();
        if ((continuation.return_address & 1U) != 0) {
            cpsr |= arm_thumb_state_bit;
        } else {
            cpsr &= ~arm_thumb_state_bit;
        }
        cpu.set_cpsr(cpsr);
        return true;
    }
    const auto encoded = static_cast<std::uint16_t>(svc_immediate & userland_hle_call_mask);
    auto& slot = dispatch_cache_[((entry >> 2U) ^ (entry >> 10U)) % dispatch_cache_.size()];
    const bool hit = slot.id && slot.address == entry && slot.thumb == thumb &&
        (thumb || slot.id == encoded);
    const auto installed = hit ? installed_calls().end() : installed_calls().find(entry);
    const auto* local = installed == installed_calls().end() ? nullptr : &installed->second;
    const auto* shared = hit || local ? nullptr : shared_call(entry);
    const bool mapped = local || shared;
    const auto mapped_id = local ? local->id : shared ? shared->id : std::uint16_t {};
    const bool mapped_thumb = local ? local->thumb : shared && shared->thumb;
    if (!hit && thumb && !mapped_thumb)
        return false;
    const auto id = hit ? slot.id : thumb ? mapped_id : encoded;
    const auto* registration = find_registration(id);
    if (!registration)
        return false;

    // A guard or alias can detach the snapshot owning the active symbol.
    const auto snapshot = local ? installed_calls_.pin_shared() : nullptr;
    // Prefix registrations still need the concrete symbol. Borrow it directly
    // from the immutable plan on dispatch, without materializing a local call.
    const auto symbol = local ? std::string_view { local->symbol }
                              : shared ? shared->symbol : registration->symbol;
    const auto prefix = hit ? slot.prefix_arguments
                            : local ? local->prefix_arguments : std::uint8_t {};
    const bool exact_id = hit || (mapped && mapped_id == id);
    if (mapped && exact_id && mapped_thumb == thumb && symbol == registration->symbol)
        slot = { entry, id, prefix, thumb };
    UserlandHleCall call { *this, cpu, memory_, output_, process_id, symbol, prefix };
    call.entry_address_ = entry;
    call.registration_id_ = id;
    const bool eligible = calls && routine_policy_ == RoutinePolicy::PreferFirmware &&
        call.prefix_argument_count_ <= 1 && exact_id;
    invoke(call, *registration);
    if (eligible && (call.allow_register_calls_ || call.resume_register_calls_) && !call.pending_ready_ &&
        !call.tail_call_address_ && !call.resume_original_ &&
        !call.resume_original_persistently_ && deferred_guest_calls_.empty())
        *calls = call.resume_register_calls_ ? &register_calls_
            : register_calls(*registration, entry, call.prefix_argument(0));
    return finish_call(call);
}

void UserlandHleCall::resume_register_calls(std::string_view image,
    const std::function<bool(std::uint32_t)>& eligible)
{
    const auto& table = registry_.register_calls_;
    resume_register_calls_ = registry_.register_calls_image_ == image &&
        table.entries.front().address && table.required_r0 && eligible(*table.required_r0);
}

void UserlandHleRegistry::invoke(UserlandHleCall& call,
    const Registration& registration)
{
    const auto symbol = call.symbol();
    if (traced_symbols_.size() < maximum_traced_hle_symbols &&
        (!registration.traced || symbol != registration.symbol) &&
        !traced_symbols_.contains(symbol)) {
        // Only the serial path publishes new traces. Aliases and prefix
        // matches still need a separate check for each distinct symbol.
        traced_symbols_.emplace(symbol);
        if (symbol == registration.symbol)
            registration.traced = true;
        if (output_.enabled("[hle] call "))
            output_.write("[hle] call pid=" + std::to_string(call.process_id_) +
                          " cpu=" + std::to_string(call.cpu_.processor_id()) +
                          " symbol=" + std::string { symbol } + "\n");
    }
    const HleMeasurement measurement;
    if (registration.gate)
        (*registration.gate)(call, registration.handler);
    else
        registration.handler(call);
    if (!call.pending_ready_ && !call.deferred_to_serial_)
        measurement.record(registration.image_suffix, symbol, !call.saved_arguments_);
}

execution::RegisterCallBatch* UserlandHleRegistry::register_calls(
    const Registration& registration, std::uint32_t entry,
    std::optional<std::uint32_t> required_r0)
{
    auto& batch = register_calls_;
    // A dispatch table is common to all its contexts. Keep its learned
    // entries on a switch, but never mix ordinary and prefixed ABIs.
    if (register_calls_image_ != registration.image_suffix ||
        batch.required_r0.has_value() != required_r0.has_value()) {
        register_calls_image_ = registration.image_suffix;
        batch.entries = {};
        batch.stack_words = {};
    }
    batch.required_r0 = required_r0;
    auto entries = std::span { batch.entries }.first(
        batch.entries.size() - (required_r0 ? 1U : 0U));
    // Learn exact ARM entries from ordinary calls. The bounded wire table
    // should reflect the hot setters, not the order of the installed exports.
    const auto abi = registration.state_abi;
    const bool allowed = abi != StateAbi::None && (!required_r0 || abi != StateAbi::Direct);
    if (entry && allowed && !registration.prefix &&
        registration.kind == RoutineKind::Bridge && registration.patch == EntryPatch::Memory &&
        std::none_of(entries.begin(), entries.end(),
            [entry](const auto& item) { return item.address == entry; })) {
        if (const auto found = installed_call(entry)) {
            const auto& installed = *found;
            const bool exact = required_r0
                ? installed.prefix_arguments == 1 && installed.original.empty()
                : !installed.prefix_arguments && installed.original.size() == sizeof(std::uint32_t);
            if (exact && installed.id == registration.id && installed.symbol == registration.symbol &&
                !installed.thumb && !installed.original_entry && !installed.argument_guard_patch) {
                std::move_backward(entries.begin(), entries.end() - 1, entries.end());
                auto stack = std::span { batch.stack_words }.first(entries.size());
                std::move_backward(stack.begin(), stack.end() - 1, stack.end());
                const unsigned arity = abi == StateAbi::Words6 ? 6U :
                    abi == StateAbi::Words5 ? 5U : abi == StateAbi::Words4 ? 4U : 0U;
                stack.front() = static_cast<unsigned char>(arity ? arity - 4U + required_r0.has_value() : 0U);
                if (abi >= StateAbi::Vector1)
                    stack.front() = static_cast<unsigned char>(abi == StateAbi::MatrixPointer ? 15U :
                        abi == StateAbi::Matrix4 ? 8U :
                        abi == StateAbi::Matrix2 ? 13U : abi == StateAbi::Matrix3 ? 14U :
                        9U + static_cast<unsigned>(abi) - static_cast<unsigned>(StateAbi::Vector1));
                entries.front() = { entry,
                    arm_svc_opcode | userland_hle_svc_namespace | registration.id };
            }
        }
    }
    return entries.front().address ? &batch : nullptr;
}

void UserlandHleRegistry::replay_register_calls(Cpu& cpu,
    std::uint32_t process_id, unsigned count)
{
    // The runner already returned through lr. Invoke the same gates and
    // handlers without modifying the CPU state at the subsequent stop.
    if (count > register_calls_.calls.size())
        throw std::logic_error { "invalid register-only call count" };
    const auto prefix = register_calls_.required_r0;
    for (const auto& logged : std::span { register_calls_.calls }.first(count)) {
        const auto& entry = register_calls_.entries.at(logged.index);
        const auto* target = find_registration(
            static_cast<std::uint16_t>(entry.instruction & userland_hle_call_mask));
        if (!entry.address || !target || target->state_abi == StateAbi::None ||
            (prefix && (target->state_abi == StateAbi::Direct ||
                           logged.arguments[0] != *prefix)) ||
            target->image_suffix != register_calls_image_)
            throw std::logic_error { "invalid register-only HLE" };
        UserlandHleCall call { *this, cpu, memory_, output_, process_id, target->symbol };
        call.entry_address_ = entry.address;
        call.registration_id_ = target->id;
        if (prefix) {
            call.prefix_argument_count_ = 1;
            call.prefix_arguments_[0] = logged.arguments[0];
        }
        const auto capture = register_calls_.stack_words[logged.index];
        if (capture == 15) {
            call.uniform_payload_ = { logged.arguments + 4, 16 };
        } else if (capture >= 4) {
            const auto vectors = logged.arguments[prefix ? 2 : 1];
            const bool matrix = capture == 8 || capture == 13 || capture == 14;
            if (capture > 14 || (matrix && (vectors != 1 || logged.arguments[prefix ? 3 : 2])) ||
                (!matrix && capture >= 9 && vectors - 1U >= 16U / (capture - 8U)))
                throw std::logic_error { "invalid register-only vector count" };
            const auto words = capture == 13 ? 4U : capture == 14 ? 9U : capture >= 9 ? (capture - 8U) * vectors
                : capture == 8 ? 16U : capture - 3U;
            call.uniform_payload_ = { logged.arguments + 4, words };
        }
        std::copy_n(logged.arguments + call.prefix_argument_count_,
            4U + (capture < 4 ? capture : 0U) - call.prefix_argument_count_,
            call.saved_arguments_.emplace().begin());
        invoke(call, *target);
        if (call.pending_ready_ || call.tail_call_address_ || call.resume_original_ ||
            call.resume_original_persistently_)
            throw std::logic_error { "register-only HLE changed control flow" };
    }
    // Hits in the runner bypass learning at the ordinary trap. Keep them
    // ahead of cold setters, but only after all recorded indices have been
    // consumed. Move the ABI code with its exact ARM entry.
    unsigned used = 0;
    for (const auto& call : std::span { register_calls_.calls }.first(count))
        used |= 1U << call.index;
    for (unsigned i = 1; i < register_calls_.capacity && (used >> i) != 0; ++i) {
        if (!(used & (1U << i)))
            continue;
        auto& batch = register_calls_;
        std::rotate(batch.entries.begin(), batch.entries.begin() + i, batch.entries.begin() + i + 1);
        std::rotate(batch.stack_words.begin(), batch.stack_words.begin() + i, batch.stack_words.begin() + i + 1);
    }
}

bool UserlandHleRegistry::finish_call(UserlandHleCall& call)
{
    auto& cpu = call.cpu_;
    if (call.pending_ready_) {
        if (call.tail_call_address_ || call.resume_original_ ||
            call.resume_original_persistently_)
            throw std::logic_error { "pending HLE cannot also redirect guest execution" };
        park_call(call);
        return true;
    }
    if (call.return_boundary_ ==
        UserlandHleCall::ReturnBoundary::SavedProgramCounter) {
        if (call.tail_call_address_ || call.resume_original_ ||
            call.resume_original_persistently_)
            throw std::logic_error { "kernel operation cannot redirect a function return" };
        return true;
    }
    auto& registers = cpu.registers();
    if (!call.resume_original_ &&
        (call.tail_call_address_ || !call.resume_original_persistently_)) {
        // ARM interworking is identical for a direct return and a tail
        // call. Neither needs the saved instructions at the SVC entry.
        const auto target = call.tail_call_address_.value_or(registers[14]);
        registers[15] = target & ~1U;
        const auto cpsr = cpu.cpsr();
        const auto next = (target & 1U) ? cpsr | arm_thumb_state_bit
                                        : cpsr & ~arm_thumb_state_bit;
        if (next != cpsr)
            cpu.set_cpsr(next);
        return true;
    }
    const auto entry = call.entry_address_;
    const auto installed = installed_call(entry);
    const auto original_entry =
        installed && installed->original_entry
            ? installed->original_entry
            : entry;
    if (call.resume_original_persistently_) {
        if (!installed) {
            return false;
        }
        auto trampoline = persistent_trampolines_.find(original_entry);
        if (trampoline == persistent_trampolines_.end() ||
            !owns_trampoline(trampoline->second)) {
            const auto original_size = installed->original.size();
            if (original_size != sizeof(std::uint32_t) &&
                !(installed->thumb &&
                    original_size == sizeof(std::uint16_t))) {
                return false;
            }
            const auto code =
                installed->thumb
                    ? make_persistent_thumb_trampoline(
                          std::span<const std::byte> {
                              installed->original.data(),
                              installed->original.size() },
                          original_entry)
                    : make_persistent_arm_trampoline(
                          installed->original, original_entry);
            const auto address = allocate_trampoline(
                cpu, persistent_trampoline_cursor_, 0x61000000U, code);
            if (!address)
                return false;
            trampoline = persistent_trampolines_.insert_or_assign(
                original_entry, *address).first;
        }
        registers[15] = trampoline->second;
        if (call.original_continuation_) {
            const auto continuation = install_continuation(
                cpu, registers[14], std::move(call.original_continuation_));
            if (!continuation)
                return false;
            registers[14] = *continuation;
        }
        auto cpsr = cpu.cpsr();
        if (installed->thumb) {
            cpsr |= arm_thumb_state_bit;
        } else {
            cpsr &= ~arm_thumb_state_bit;
        }
        cpu.set_cpsr(cpsr);
        return true;
    }
    if (!installed)
        return false;
    const auto* registration = find_registration(call.registration_id_);
    if (registration && uses_instruction_overlay(registration->patch)) {
        // A new mapping can occupy this address. Instruction overlays
        // always expose its current data-visible bytes when removed.
        const auto bytes =
            memory_.read_bytes(original_entry, installed->original.size());
        if (!bytes)
            return false;
        const AddressSpace::CopyInOperation original { original_entry, *bytes };
        if (!memory_.overlay_instructions({ &original, 1U }))
            return false;
    } else if (!memory_.copy_in(original_entry, installed->original)) {
        return false;
    }
    const bool original_thumb = installed->thumb;
    cpu.invalidate_cache_range(
        original_entry, installed->original.size());
    register_calls_image_.clear();
    dispatch_cache_ = {};
    remove_call(entry);
    persistent_trampolines_.erase(original_entry);
    if (original_entry != entry)
        remove_call(original_entry);
    const auto target = call.tail_call_address_.value_or(
        original_entry | static_cast<std::uint32_t>(original_thumb));
    registers[15] = target & ~1U;
    auto cpsr = cpu.cpsr();
    if ((target & 1U) != 0) {
        cpsr |= arm_thumb_state_bit;
    } else {
        cpsr &= ~arm_thumb_state_bit;
    }
    cpu.set_cpsr(cpsr);
    return true;
}

std::optional<std::uint32_t> UserlandHleRegistry::install_continuation(Cpu& cpu,
    std::uint32_t return_address, UserlandHleCall::Continuation continuation)
{
    if (!continuation)
        return std::nullopt;
    std::uint32_t address { };
    while (!available_continuation_trampolines_.empty()) {
        const auto candidate = available_continuation_trampolines_.back();
        available_continuation_trampolines_.pop_back();
        if (owns_trampoline(candidate)) {
            address = candidate;
            break;
        }
    }
    if (!address) {
        const auto instruction = little_endian_word(
            arm_svc_opcode | userland_hle_svc_namespace | continuation_hle_call);
        const auto entry = allocate_trampoline(
            cpu, continuation_trampoline_cursor_, 0x62000000U, instruction);
        if (!entry)
            return std::nullopt;
        address = *entry;
    }
    pending_continuations_.emplace(address,
        PendingContinuation { return_address, std::move(continuation) });
    return address;
}

bool UserlandHleRegistry::queue_guest_function(std::string_view symbol,
    std::size_t processor, Handler setup, Handler completion)
{
    return defer_guest_function(symbol, processor, true, std::move(setup),
        std::move(completion));
}

bool UserlandHleRegistry::defer_guest_function(std::string_view symbol,
    std::size_t processor_id, bool wait_for_receive_boundary, Handler setup,
    Handler completion)
{
    if (!setup)
        return false;
    const auto* target = binding(symbol);
    if (!target || !target->thumb)
        return false;
    return defer_guest_callback(target->address | (*target->thumb ? 1U : 0U),
        processor_id, wait_for_receive_boundary, std::move(setup),
        std::move(completion));
}

bool UserlandHleRegistry::defer_guest_callback(std::uint32_t address,
    std::size_t processor_id, bool wait_for_receive_boundary, Handler setup,
    Handler completion)
{
    const auto thumb = (address & 1U) != 0U;
    address &= ~1U;
    if (!setup || address == 0U || !memory_.mapped(address, thumb ? 2U : 4U)) {
        return false;
    }
    deferred_guest_calls_.push_back(
        DeferredGuestCall { address, processor_id, wait_for_receive_boundary,
            thumb, std::move(setup), std::move(completion) });
    return true;
}

bool UserlandHleRegistry::deliver_deferred_guest_function(
    Cpu& cpu, std::uint32_t process_id, std::uint32_t svc_immediate)
{
    if (svc_immediate != 0x80U || deferred_guest_calls_.empty()) {
        return false;
    }

    // A service callback belongs at the consumer thread's event-loop boundary,
    // not at an arbitrary syscall made while the initiating UI action is still
    // unwinding. A receive-only mach_msg trap is the stable Darwin boundary at
    // which CFRunLoop is about to wait for its next source. Run the pending
    // callback there, then restore and retry the original receive.
    constexpr std::int32_t mach_message_trap = -31;
    constexpr std::uint32_t mach_receive_message = 0x2U;
    const auto& boundary_registers = cpu.registers();
    const auto at_receive_boundary =
        static_cast<std::int32_t>(boundary_registers[12]) ==
            mach_message_trap &&
        boundary_registers[2] == 0 &&
        (boundary_registers[1] & mach_receive_message) != 0;

    const auto pending = std::find_if(deferred_guest_calls_.begin(),
        deferred_guest_calls_.end(), [&](const DeferredGuestCall& candidate) {
            return candidate.processor_id == cpu.processor_id() &&
                   (!candidate.wait_for_receive_boundary ||
                       at_receive_boundary);
        });
    if (pending == deferred_guest_calls_.end())
        return false;
    auto deferred = std::move(*pending);
    deferred_guest_calls_.erase(pending);
    const auto saved_registers = boundary_registers;
    const auto saved_cpsr = cpu.cpsr();
    const auto saved_extension_registers = cpu.extension_registers();
    const auto saved_fpscr = cpu.fpscr();
    const auto interrupted_thumb = (saved_cpsr & arm_thumb_state_bit) != 0;
    const auto svc_size = interrupted_thumb ? 2U : 4U;
    const auto svc_entry = saved_registers[15] - svc_size;
    const auto return_gate =
        install_continuation(cpu, svc_entry | (interrupted_thumb ? 1U : 0U),
            [this, saved_registers, saved_cpsr, saved_extension_registers, saved_fpscr,
                completion = std::move(deferred.completion)](
                UserlandHleCall& completed) mutable {
                const bool idle = deferred_guest_calls_.empty();
                if (completion)
                    completion(completed);
                completed.cpu().registers() = saved_registers;
                completed.cpu().set_cpsr(saved_cpsr);
                completed.cpu().extension_registers() =
                    saved_extension_registers;
                completed.cpu().set_fpscr(saved_fpscr);

                // A continuation belongs to this same interrupted receive.
                // When there is exactly one new step, enter it with the saved
                // state directly. Replaying the SVC between every pair of HID
                // helpers would immediately trap back into this dispatcher.
                if (idle && deferred_guest_calls_.size() == 1 &&
                    !deferred_guest_calls_.front().wait_for_receive_boundary &&
                    !completed.pending_ready_ && !completed.tail_call_address_ &&
                    memory_.supports_native_anywhere_search() &&
                    deliver_deferred_guest_function(completed.cpu(), completed.process_id(), 0x80U)) {
                    const auto thumb = (completed.cpu().cpsr() & arm_thumb_state_bit) != 0;
                    completed.tail_call_address_ = completed.cpu().registers()[15] |
                        static_cast<std::uint32_t>(thumb);
                }
            });
    if (!return_gate) {
        deferred_guest_calls_.push_front(std::move(deferred));
        return false;
    }

    UserlandHleCall setup { *this, cpu, memory_, output_, process_id,
        "__deferred_guest_setup" };
    deferred.setup(setup);
    if (setup.deferred_arm_entry_) {
        deferred.address = setup.deferred_arm_entry_;
        deferred.thumb = false;
    }
    auto& registers = cpu.registers();
    registers[14] = *return_gate;
    registers[15] = deferred.address;
    auto cpsr = cpu.cpsr();
    if (deferred.thumb) {
        cpsr |= arm_thumb_state_bit;
    } else {
        cpsr &= ~arm_thumb_state_bit;
    }
    cpu.set_cpsr(cpsr);
    return true;
}

std::optional<std::uint32_t>
UserlandHleRegistry::prepare_thread_callback_return(Cpu& cpu)
{
    if (owns_trampoline(thread_callback_return_address_))
        return thread_callback_return_address_;
    std::uint32_t cursor = 0x62000000U;
    const auto instruction =
        little_endian_word(arm_svc_opcode | userland_hle_svc_namespace |
                           thread_callback_return_hle_call);
    const auto address = allocate_trampoline(cpu, cursor, 0x63000000U, instruction);
    thread_callback_return_address_ = address.value_or(0U);
    return address;
}

std::optional<std::uint32_t> UserlandHleRegistry::prepare_one_shot_return(
    Cpu& cpu, std::uint32_t return_address, Handler completion)
{
    return install_continuation(cpu, return_address, std::move(completion));
}

bool UserlandHleRegistry::bind_thread_callback(
    std::size_t processor, Handler completion)
{
    return completion && thread_callback_return_address_ != 0 &&
           pending_thread_callbacks_.emplace(processor, std::move(completion))
               .second;
}

void UserlandHleRegistry::unbind_thread_callback(std::size_t processor)
{
    pending_thread_callbacks_.erase(processor);
}

std::uint32_t UserlandHleRegistry::ensure_string_page()
{
    if (string_page_ != 0 &&
        memory_.mapped(string_page_, AddressSpace::page_size)) {
        return string_page_;
    }
    for (std::uint32_t candidate = first_string_page_candidate;
        candidate >= lowest_string_page_candidate;
        candidate -= AddressSpace::page_size) {
        if (memory_.mapped(candidate, AddressSpace::page_size))
            continue;
        if (memory_.map(
                candidate, AddressSpace::page_size, MemoryPermission::Read)) {
            string_page_ = candidate;
            string_cursor_ = candidate;
            return candidate;
        }
    }
    return 0;
}

std::uint32_t UserlandHleRegistry::intern_string(std::string_view value)
{
    if (const auto existing = interned_strings_.find(value);
        existing != interned_strings_.end()) {
        return existing->second;
    }
    if (ensure_string_page() == 0 ||
        value.size() + 1U > AddressSpace::page_size ||
        string_cursor_ - string_page_ >
            AddressSpace::page_size - (value.size() + 1U)) {
        return 0;
    }
    std::vector<std::byte> bytes;
    bytes.reserve(value.size() + 1U);
    for (const auto character : value) {
        bytes.push_back(static_cast<std::byte>(character));
    }
    bytes.push_back(std::byte { });
    const auto address = string_cursor_;
    if (!memory_.copy_in(address, bytes))
        return 0;
    string_cursor_ += static_cast<std::uint32_t>(bytes.size());
    interned_strings_.emplace(value, address);
    return address;
}

std::uint32_t UserlandHleRegistry::allocate_data(
    std::size_t size, std::size_t alignment)
{
    if (size == 0 || size > std::numeric_limits<std::uint32_t>::max() ||
        alignment == 0 || (alignment & (alignment - 1U)) != 0 ||
        alignment > AddressSpace::page_size) {
        return 0;
    }

    const auto size32 = static_cast<std::uint32_t>(size);
    const auto alignment32 = static_cast<std::uint32_t>(alignment);
    auto candidate =
        data_cursor_ == 0 ? first_data_page_candidate : data_cursor_;
    while (candidate < data_region_end) {
        const auto aligned64 =
            (static_cast<std::uint64_t>(candidate) + alignment32 - 1U) &
            ~static_cast<std::uint64_t>(alignment32 - 1U);
        if (aligned64 > std::numeric_limits<std::uint32_t>::max())
            return 0;
        const auto aligned = static_cast<std::uint32_t>(aligned64);
        if (size32 > data_region_end - aligned)
            return 0;
        const auto last = aligned + size32 - 1U;
        const auto first_page = aligned & ~(AddressSpace::page_size - 1U);
        const auto last_page = last & ~(AddressSpace::page_size - 1U);

        bool collision = false;
        std::uint32_t collision_page = 0;
        for (std::uint64_t page = first_page; page <= last_page;
            page += AddressSpace::page_size) {
            const auto page32 = static_cast<std::uint32_t>(page);
            if (!data_pages_.contains(page32) && memory_.mapped(page32)) {
                collision = true;
                collision_page = page32;
                break;
            }
        }
        if (collision) {
            candidate = collision_page + AddressSpace::page_size;
            continue;
        }

        for (std::uint64_t page = first_page; page <= last_page;
            page += AddressSpace::page_size) {
            const auto page32 = static_cast<std::uint32_t>(page);
            if (data_pages_.contains(page32))
                continue;
            if (!memory_.map(page32, AddressSpace::page_size,
                    MemoryPermission::Read | MemoryPermission::Write)) {
                return 0;
            }
            data_pages_.insert(page32);
        }
        data_cursor_ = aligned + size32;
        return aligned;
    }
    return 0;
}

UserlandHleRegistry::SymbolIndex& UserlandHleRegistry::mutable_installed_symbols()
{
    if (!installed_symbols_)
        installed_symbols_ = std::make_shared<SymbolIndex>();
    else if (installed_symbols_->shared_on_fork.load(std::memory_order_acquire))
        installed_symbols_ = std::make_shared<SymbolIndex>(*installed_symbols_);
    return *installed_symbols_;
}

std::size_t UserlandHleRegistry::SymbolIndex::slot_count(std::size_t rows)
{
    return std::bit_ceil(std::max<std::size_t>(rows * 2 + 1, 8));
}

void UserlandHleRegistry::SymbolIndex::rebuild(std::size_t capacity)
{
    slots.assign(slot_count(std::max(size(), capacity)), 0);
    mask = slots.size() - 1;
    for (std::size_t i = 0; i < size(); ++i) {
        auto pos = (*this)[i]->name_hash & mask;
        while (slots[pos])
            pos = (pos + 1) & mask;
        slots[pos] = static_cast<std::uint32_t>(i + 1);
    }
}

std::size_t UserlandHleRegistry::SymbolIndex::slot_for(
    std::string_view name, std::size_t hash) const
{
    auto pos = hash & mask;
    while (const auto row = slots[pos]) {
        const auto& item = *(*this)[row - 1];
        if (item.name_hash == hash && item.name == name)
            break;
        pos = (pos + 1) & mask;
    }
    return pos;
}

const UserlandHleRegistry::SymbolBinding* UserlandHleRegistry::binding(
    std::string_view name) const
{
    if (!installed_symbols_ || installed_symbols_->slots.empty())
        return nullptr;
    const auto& index = *installed_symbols_;
    const auto row = index.slots[index.slot_for(name, std::hash<std::string_view>{}(name))];
    return row ? &index[row - 1]->binding : nullptr;
}

const UserlandHleRegistry::SymbolBinding*
UserlandHleRegistry::SymbolBatch::find(std::string_view name) const
{
    const auto it = changes.find(name);
    return it == changes.end() ? registry.binding(name) : &it->second;
}

bool UserlandHleRegistry::SymbolBatch::data(
    std::string_view name, std::uint32_t address)
{
    // Data publication historically changed only the address of an alias.
    const auto* old = find(name);
    if (!old || old->address != address)
        changes.insert_or_assign(name,
            SymbolBinding { address, old ? old->thumb : std::nullopt });
    return !old;
}

void UserlandHleRegistry::SymbolBatch::commit()
{
    // Publication within a registry is externally serialized. Forked
    // children share immutable rows and publish their own changes.
    if (changes.empty())
        return;
    using Table = std::vector<InstalledSymbol>;
    struct Row {
        std::string_view name;
        SymbolBinding binding;
        std::size_t name_hash;
    };
    std::vector<Row> rows;
    rows.reserve(changes.size());
    for (const auto& [name, value] : changes)
        rows.push_back({ name, value, std::hash<std::string_view>{}(name) });
    // Canonicalize for interning using the hashes we already computed.
    std::ranges::sort(rows, [](const Row& a, const Row& b) {
        return a.name_hash != b.name_hash ? a.name_hash < b.name_hash : a.name < b.name;
    });

    // Share only identical resolved bindings, including slide, mode and any
    // process-specific alias decisions. The weak cache never pins an image.
    static std::mutex mutex;
    static std::unordered_map<std::size_t, std::weak_ptr<const Table>> cache;
    std::size_t key = rows.size();
    for (const auto& row : rows)
        key = key * 33U + row.name_hash + row.binding.address;
    std::shared_ptr<const Table> table;
    {
        const std::scoped_lock lock { mutex };
        if (cache.size() >= 4096) {
            std::erase_if(cache, [](const auto& item) { return item.second.expired(); });
            if (cache.size() >= 4096)
                cache.clear();
        }
        auto& slot = cache[key];
        table = slot.lock();
        if (!table || !std::ranges::equal(*table, rows,
                [](const InstalledSymbol& item, const Row& row) {
                    return item.name == row.name && item.binding == row.binding;
                })) {
            auto fresh = std::make_shared<Table>();
            fresh->reserve(rows.size());
            for (const auto& row : rows)
                fresh->push_back({ std::string { row.name }, row.binding, row.name_hash });
            slot = table = std::move(fresh);
        }
    }

    auto& index = registry.mutable_installed_symbols();

    // Reserve before publishing any row. A batch can only append or replace,
    // so existing slot numbers survive vector growth and most commits only
    // probe the changed names. Removal still rebuilds after compacting rows.
    const auto capacity = index.size() + table->size();
    const auto slots = SymbolIndex::slot_count(capacity);
    if (capacity > index.capacity())
        index.reserve(slots / 2);
    if (slots > index.slots.size())
        index.rebuild(capacity);
    for (const auto& row : *table) {
        auto& number = index.slots[index.slot_for(row.name, row.name_hash)];
        if (number) {
            index[number - 1] = std::shared_ptr<const InstalledSymbol> { table, &row };
        } else {
            index.emplace_back(table, &row);
            number = static_cast<std::uint32_t>(index.size());
        }
    }
    ++registry.symbol_generation_;
}

std::optional<std::uint32_t> UserlandHleRegistry::symbol_address(
    std::string_view symbol) const
{
    if (const auto* found = binding(symbol))
        return found->address;
    return std::nullopt;
}

std::uint64_t UserlandHleCall::loaded_image_generation() const
{
    return registry_.loaded_image_generation_;
}

void UserlandHleRegistry::invalidate_image_queries()
{
    ++loaded_image_generation_;
    image_loaded_cache_.clear();
}

bool UserlandHleRegistry::image_loaded(std::string_view image_suffix) const
{
    if (const auto cached = image_loaded_cache_.find(image_suffix);
        cached != image_loaded_cache_.end())
        return cached->second;
    const auto matches =
        [image_suffix](const std::string& image) {
            return path_has_suffix(image, image_suffix);
        };
    const bool loaded = std::ranges::any_of(loaded_images_.read(), matches) ||
        std::ranges::any_of(installations_, [&](const auto& plan) {
            return std::ranges::any_of(plan->paths, matches);
        });
    image_loaded_cache_.emplace(image_suffix, loaded);
    return loaded;
}

bool UserlandHleRegistry::image_loaded_beneath(std::string_view directory) const
{
    if (directory.empty())
        return false;
    const auto matches =
        [directory](const std::string& image) {
            const auto position = image.find(directory);
            return position != std::string::npos &&
                   (position == 0 || image[position - 1U] == '/');
        };
    return std::ranges::any_of(loaded_images_.read(), matches) ||
        std::ranges::any_of(installations_, [&](const auto& plan) {
            return std::ranges::any_of(plan->paths, matches);
        });
}

void UserlandHleRegistry::record_loaded_image(std::string image_path)
{
    if (loaded_images_.write().insert(std::move(image_path)).second)
        invalidate_image_queries();
}

void UserlandHleRegistry::reset_mappings()
{
    cancel_pending_calls();
    register_calls_image_.clear();
    dispatch_cache_ = {};
    installed_calls_.reset();
    shared_calls_.clear();
    removed_calls_.clear();
    callable_aliases_.clear();
    installed_symbols_.reset();
    ++symbol_generation_;
    arm_call_images_.clear();
    invalidate_image_queries();
    loaded_images_.reset();
    installations_.clear();
    parsed_image_cache_.reset();
    interned_strings_.clear();
    string_page_ = 0;
    string_cursor_ = 0;
    data_pages_.clear();
    data_cursor_ = 0;
    trampoline_pages_.clear();
    persistent_trampolines_.clear();
    persistent_trampoline_cursor_ = 0x60000000U;
    pending_continuations_.clear();
    deferred_guest_calls_.clear();
    available_continuation_trampolines_.clear();
    continuation_trampoline_cursor_ = 0x61000000U;
    thread_callback_return_address_ = 0;
    pending_thread_callbacks_.clear();
    traced_symbols_.clear();
    for (auto& registration : registrations_)
        registration.traced = false;
}

void UserlandHleRegistry::inherit_mappings(const UserlandHleRegistry& parent)
{
    if (routine_policy_ != parent.routine_policy_)
        throw std::logic_error { "cannot inherit mappings across HLE routine policies" };
    // ARM SVCs already encode the parent's ordinal. Validate the live tables
    // before changing any child state, including when no plan was prepared.
    const auto& prepared = parent.prepared_cache_;
    const bool share_plan = prepared && prepared->complete &&
        parent.shared_hle_plan_registration_generation_ == parent.registration_generation_ &&
        prepared->matches_configuration(*this);
    // An empty registry inspecting the same address space has no handlers
    // to dispatch. A fork into a different address space always checks IDs.
    const bool metadata_only = &memory_ == &parent.memory_ && registrations_.empty();
    if (!metadata_only && !share_plan && !std::ranges::equal(parent.registrations_, registrations_,
            [&](const Registration& source, const Registration& target) {
                return PreparedSharedCache::Rule::from(source).matches(target);
            }))
        throw std::logic_error { "cannot inherit mappings across incompatible HLE registrations" };
    // A fork inherits mapped HLE code, never another thread's in-flight call.
    cancel_pending_calls();
    register_calls_image_.clear();
    dispatch_cache_ = {};
    installed_calls_.inherit(parent.installed_calls_);
    shared_calls_ = parent.shared_calls_;
    removed_calls_ = parent.removed_calls_;
    callable_aliases_ = parent.callable_aliases_;
    if (parent.installed_symbols_)
        parent.installed_symbols_->shared_on_fork.store(true, std::memory_order_release);
    installed_symbols_ = parent.installed_symbols_;
    ++symbol_generation_;
    arm_call_images_ = parent.arm_call_images_;
    invalidate_image_queries();
    loaded_images_.inherit(parent.loaded_images_);
    installations_ = parent.installations_;
    // Standalone symbol classification also depends on guest dependencies.
    if (!metadata_only && (share_plan || (guest_functions_ == parent.guest_functions_ &&
        guest_data_symbols_ == parent.guest_data_symbols_)))
        parsed_image_cache_.inherit(parent.parsed_image_cache_);
    else
        parsed_image_cache_.reset();
    prepared_cache_ = share_plan ? prepared : nullptr;
    shared_hle_plan_registration_generation_ = registration_generation_;
    interned_strings_ = parent.interned_strings_;
    string_page_ = parent.string_page_;
    string_cursor_ = parent.string_cursor_;
    data_pages_ = parent.data_pages_;
    data_cursor_ = parent.data_cursor_;
    // Inherited entries remain callable. Allocate new code on private pages
    // instead of extending an inherited (possibly shared) mapping.
    trampoline_pages_.clear();
    for (const auto& [page, owner] : parent.trampoline_pages_)
        if (owner.valid())
            trampoline_pages_.emplace(page,
                memory_.observe_mapping(page, AddressSpace::page_size));
    const auto next_page = [](std::uint32_t cursor) {
        constexpr auto mask = AddressSpace::page_size - 1U;
        return (cursor + mask) & ~mask;
    };
    persistent_trampolines_ = parent.persistent_trampolines_;
    persistent_trampoline_cursor_ = next_page(parent.persistent_trampoline_cursor_);
    pending_continuations_.clear();
    deferred_guest_calls_.clear();
    available_continuation_trampolines_ =
        parent.available_continuation_trampolines_;
    continuation_trampoline_cursor_ = next_page(parent.continuation_trampoline_cursor_);
    thread_callback_return_address_ = parent.thread_callback_return_address_;
    pending_thread_callbacks_.clear();
}

} // namespace ilemu
