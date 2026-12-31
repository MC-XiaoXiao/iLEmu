// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_process_request.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <utility>

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/darwin_sysctl.hpp"

namespace ilemu {
namespace {

    namespace error = darwin::error;
    constexpr std::size_t darwin_path_max = 1024U;
    constexpr std::size_t darwin_page_size = 16U * 1024U;
    constexpr std::size_t maximum_file_actions = 1024U;
    constexpr std::uint16_t set_process_group = 0x0002U;
    constexpr std::uint16_t set_signal_defaults = 0x0004U;
    constexpr std::uint16_t set_signal_mask = 0x0008U;
    constexpr std::uint16_t set_exec = 0x0040U;
    constexpr std::uint16_t start_suspended = 0x0080U;

    template <typename Word>
    Word read_word(std::span<const std::byte> bytes, std::size_t offset)
    {
        std::uint64_t result = 0;
        for (std::size_t index = 0; index < sizeof(Word); ++index)
            result |= std::to_integer<std::uint64_t>(bytes[offset + index])
                      << (index * 8U);
        return static_cast<Word>(result);
    }

    std::int32_t read_int(std::span<const std::byte> bytes, std::size_t offset)
    {
        return std::bit_cast<std::int32_t>(
            read_word<std::uint32_t>(bytes, offset));
    }

    std::optional<std::string> read_fixed_string(
        std::span<const std::byte> bytes)
    {
        const auto end = std::find(bytes.begin(), bytes.end(), std::byte { 0 });
        if (end == bytes.end())
            return std::nullopt;
        return std::string { reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::size_t>(end - bytes.begin()) };
    }

    std::uint32_t read_string(const AddressSpace64& memory,
        std::uint64_t address, std::size_t limit, std::uint32_t too_long,
        std::string& value)
    {
        if (address == 0)
            return error::bad_address;
        std::array<std::byte, 256> buffer;
        while (limit != 0) {
            constexpr auto page_mask = AddressSpace64::page_size - 1U;
            const auto page_remaining = static_cast<std::size_t>(
                AddressSpace64::page_size - (address & page_mask));
            const auto length =
                std::min({ buffer.size(), limit, page_remaining });
            const auto bytes = std::span { buffer }.first(length);
            if (!memory.copy_out(address, bytes))
                return error::bad_address;
            const auto end =
                std::find(bytes.begin(), bytes.end(), std::byte { 0 });
            value.append(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::size_t>(end - bytes.begin()));
            if (end != bytes.end())
                return 0;
            address += length;
            limit -= length;
        }
        return too_long;
    }

    std::uint32_t read_string_vector(const AddressSpace64& memory,
        std::uint64_t address, std::size_t& capacity,
        std::vector<std::string>& values)
    {
        // The argument limit includes each string and its 64-bit pointer,
        // and both null terminators even when a caller supplies a null vector.
        while (capacity >= sizeof(std::uint64_t)) {
            capacity -= sizeof(std::uint64_t);
            if (address == 0)
                return 0;
            const auto pointer = memory.read64(address);
            if (!pointer)
                return error::bad_address;
            if (*pointer == 0)
                return 0;
            std::string value;
            if (const auto result = read_string(memory, *pointer, capacity,
                    error::argument_list_too_long, value))
                return result;
            capacity -= value.size() + 1U;
            values.push_back(std::move(value));
            address += sizeof(std::uint64_t);
        }
        return error::argument_list_too_long;
    }

    struct UserBlock {
        std::uint64_t size { };
        std::uint64_t address { };
    };

    std::uint32_t copy_block(const AddressSpace64& memory, UserBlock block,
        std::size_t minimum, std::size_t maximum, std::vector<std::byte>& bytes)
    {
        if (block.size < minimum || block.size > maximum)
            return error::invalid_argument;
        if (block.address == 0)
            return error::bad_address;
        bytes.resize(static_cast<std::size_t>(block.size));
        return memory.copy_out(block.address, bytes) ? 0 : error::bad_address;
    }

    std::uint32_t read_attributes(const AddressSpace64& memory, UserBlock block,
        Arm64SpawnAttributes& attributes, DarwinVersion version)
    {
        // XNU 2422 copies _posix_spawnattr through the fields preceding
        // psa_ports. The port and MAC blocks have their own descriptors.
        std::array<std::byte, 72> bytes;
        if (block.size < bytes.size())
            return error::invalid_argument;
        if (block.address == 0 || !memory.copy_out(block.address, bytes))
            return error::bad_address;
        attributes.flags = read_word<std::uint16_t>(bytes, 0U);
        if ((attributes.flags & set_signal_defaults) != 0)
            attributes.signal_defaults = read_word<std::uint32_t>(bytes, 4U);
        if ((attributes.flags & set_signal_mask) != 0)
            attributes.signal_mask = read_word<std::uint32_t>(bytes, 8U);
        if ((attributes.flags & set_process_group) != 0)
            attributes.process_group = read_int(bytes, 12U);
        for (std::size_t index = 0;
            index < attributes.binary_preferences.size(); ++index) {
            attributes.binary_preferences[index] =
                read_word<std::uint32_t>(bytes, 16U + index * 4U);
        }
        if (version == DarwinGeneration::Ios8)
            attributes.resource_coalition = read_word<std::uint64_t>(bytes, 56U);
        if (version >= DarwinGeneration::Ios8 && block.size >= 88U) {
            const auto clamp = memory.read64(block.address + 80U);
            if (!clamp)
                return error::bad_address;
            switch (*clamp) {
            case 1: attributes.qos_clamp = XnuQosTier::Utility; break;
            case 2: attributes.qos_clamp = XnuQosTier::Background; break;
            case 3: attributes.qos_clamp = XnuQosTier::Maintenance; break;
            }
        }
        const auto type = (read_word<std::uint32_t>(bytes, 36U) >> 8U) & 0xfU;
        if (type <=
            static_cast<std::uint32_t>(DarwinProcessType::AdaptiveDaemon))
            attributes.process_type = static_cast<DarwinProcessType>(type);
        return 0;
    }

    std::uint32_t read_file_actions(const AddressSpace64& memory,
        UserBlock block, std::vector<Arm64SpawnFileAction>& actions)
    {
        constexpr std::size_t header_size = 8U;
        constexpr std::size_t record_size = 1040U;
        std::vector<std::byte> bytes;
        if (const auto result =
                copy_block(memory, block, header_size + record_size,
                    header_size + maximum_file_actions * record_size, bytes))
            return result;
        const auto count = read_word<std::uint32_t>(bytes, 4U);
        if (count > maximum_file_actions ||
            header_size + count * record_size != bytes.size())
            return error::invalid_argument;
        actions.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const auto record = std::span { bytes }.subspan(
                header_size + index * record_size, record_size);
            const auto kind = read_word<std::uint32_t>(record, 0U);
            using Kind = Arm64SpawnFileAction::Kind;
            if (kind > static_cast<std::uint32_t>(Kind::Inherit))
                return error::invalid_argument;
            Arm64SpawnFileAction action {
                .kind = static_cast<Kind>(kind),
                .descriptor = read_int(record, 4U),
                .open_flags_or_destination =
                    read_word<std::uint32_t>(record, 8U),
                .mode = read_word<std::uint16_t>(record, 12U),
                .path = { },
            };
            if (action.kind == Kind::Open) {
                auto path =
                    read_fixed_string(record.subspan(14U, darwin_path_max));
                if (!path)
                    return error::name_too_long;
                action.path = std::move(*path);
            }
            actions.push_back(std::move(action));
        }
        return 0;
    }

    std::uint32_t read_port_actions(const AddressSpace64& memory,
        UserBlock block, std::vector<Arm64SpawnPortAction>& actions)
    {
        constexpr std::size_t header_size = 8U;
        constexpr std::size_t record_size = 24U;
        std::vector<std::byte> bytes;
        if (const auto result = copy_block(memory, block,
                header_size + record_size, darwin_page_size, bytes))
            return result;
        const auto count = read_word<std::uint32_t>(bytes, 4U);
        const auto records_size = bytes.size() - header_size;
        if (records_size % record_size != 0 ||
            count != records_size / record_size)
            return error::invalid_argument;
        actions.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const auto record = std::span { bytes }.subspan(
                header_size + index * record_size, record_size);
            const auto kind = read_word<std::uint32_t>(record, 0U);
            using Kind = Arm64SpawnPortAction::Kind;
            if (kind > static_cast<std::uint32_t>(Kind::Watch))
                return error::invalid_argument;
            actions.push_back(
                { static_cast<Kind>(kind), read_word<std::uint32_t>(record, 4U),
                    read_word<std::uint32_t>(record, 8U), read_int(record, 12U),
                    read_int(record, 16U), read_int(record, 20U) });
        }
        return 0;
    }

    std::uint32_t read_policy_extensions(const AddressSpace64& memory,
        UserBlock block, std::vector<Arm64SpawnPolicyExtension>& extensions)
    {
        constexpr std::size_t header_size = 8U;
        constexpr std::size_t record_size = 144U;
        constexpr std::size_t name_size = 128U;
        std::vector<std::byte> bytes;
        if (const auto result = copy_block(memory, block,
                header_size + record_size, darwin_page_size, bytes))
            return result;
        const auto count = read_word<std::uint32_t>(bytes, 4U);
        if (count > (bytes.size() - header_size) / record_size)
            return error::invalid_argument;
        extensions.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const auto record = std::span { bytes }.subspan(
                header_size + index * record_size, record_size);
            auto name = read_fixed_string(record.first(name_size));
            if (!name)
                return error::invalid_argument;
            Arm64SpawnPolicyExtension extension { std::move(*name), { } };
            const UserBlock payload { read_word<std::uint64_t>(record, 136U),
                read_word<std::uint64_t>(record, 128U) };
            if (const auto result = copy_block(
                    memory, payload, 1U, darwin_page_size, extension.data))
                return result;
            extensions.push_back(std::move(extension));
        }
        return 0;
    }

    std::uint32_t read_spawn_descriptor(const AddressSpace64& memory,
        std::uint64_t address, Arm64SpawnAttributes& attributes, DarwinVersion version)
    {
        if (address == 0)
            return 0;
        std::array<std::byte, 80> bytes {};
        // Darwin 15 moved the inline coalition ID into a distinct block.
        const auto size = version >= DarwinGeneration::Ios9 ? 80U : 64U;
        if (!memory.copy_out(address, std::span { bytes }.first(size)))
            return error::bad_address;
        const auto field = [&](std::size_t offset) {
            return UserBlock { read_word<std::uint64_t>(bytes, offset),
                read_word<std::uint64_t>(bytes, offset + 8U) };
        };
        const auto attr = field(0);
        const auto files = field(16);
        const auto ports = field(32);
        const auto extensions = field(48);
        if (attr.size != 0) {
            if (const auto result = read_attributes(memory, attr, attributes, version))
                return result;
        }
        if (version >= DarwinGeneration::Ios9) {
            const auto info = field(64);
            if (info.size) {
                if (info.size != 48U)
                    return error::invalid_argument;
                const auto resource_id = memory.read64(info.address);
                if (!resource_id)
                    return error::bad_address;
                attributes.resource_coalition = *resource_id;
            }
        }
        if (files.size != 0) {
            if (const auto result =
                    read_file_actions(memory, files, attributes.file_actions))
                return result;
        }
        if (ports.size != 0) {
            if (const auto result =
                    read_port_actions(memory, ports, attributes.port_actions))
                return result;
        }
        if (extensions.size != 0)
            return read_policy_extensions(
                memory, extensions, attributes.mac_extensions);
        return 0;
    }

} // namespace

Arm64ProcessRequestResult decode_arm64_process_request(
    const AddressSpace64& memory, Arm64ProcessOperation operation,
    std::span<const std::uint64_t, 8> arguments,
    const std::filesystem::path& working_directory, DarwinVersion version)
{
    const bool spawning = operation == Arm64ProcessOperation::Spawn;
    Arm64ProcessRequest request;
    request.image.working_directory = working_directory;
    request.replace = !spawning;
    if (spawning) {
        if (const auto result =
                read_spawn_descriptor(memory, arguments[2], request.attributes, version))
            return { std::nullopt, result };
        request.replace = (request.attributes.flags & set_exec) != 0;
        request.start_suspended =
            (request.attributes.flags & start_suspended) != 0;
        if (!request.replace)
            request.pid_address = arguments[0];
    }
    if (const auto result = read_string(memory, arguments[spawning ? 1U : 0U],
            darwin_path_max, error::name_too_long, request.image.path))
        return { std::nullopt, result };
    if (request.image.path.empty())
        return { std::nullopt, error::no_entry };

    std::size_t capacity = darwin::sysctl::maximum_exec_argument_bytes;
    if (const auto result = read_string_vector(memory,
            arguments[spawning ? 3U : 1U], capacity, request.image.arguments))
        return { std::nullopt, result };
    if (const auto result = read_string_vector(memory,
            arguments[spawning ? 4U : 2U], capacity, request.image.environment))
        return { std::nullopt, result };
    return { std::move(request), 0 };
}

} // namespace ilemu
