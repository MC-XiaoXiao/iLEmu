// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "kernel/kernel_iokit_hid.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/mig_wire_abi.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace ilemu::kernel_iokit::hid {
namespace {
    void write_little_word(std::span<std::byte> bytes, std::size_t offset,
        std::uint32_t value)
    {
        for (std::size_t i = 0; i < sizeof(value); ++i)
            bytes[offset + i] = static_cast<std::byte>(value >> (i * 8U));
    }

    // IODataQueue's public shared-memory ABI: size, head, tail, then entries
    // containing a byte count and the firmware-serialized event data.
    struct Enqueue {
        bool written;
        bool notify;
    };

    template <typename Memory, typename Address>
    Enqueue enqueue(Memory& memory, Address queue, std::uint32_t size,
        std::span<const std::byte> data)
    {
        constexpr std::uint32_t header_size = 12;
        if (size < header_size || data.size() > size - header_size)
            return { };
        const auto capacity = memory.read32(queue).value_or(0);
        const auto head = memory.read32(queue + 4U).value_or(size);
        const auto tail = memory.read32(queue + 8U).value_or(size);
        const auto length = static_cast<std::uint32_t>(data.size());
        const auto entry_size = length + 4U;
        if (capacity > size - header_size || entry_size > capacity ||
            head > capacity || tail > capacity)
            return { };
        auto offset = tail;
        if (tail >= head) {
            if (entry_size > capacity - tail) {
                if (head <= entry_size)
                    return { };
                if (capacity - tail >= 4U &&
                    !memory.write32(queue + header_size + tail, length))
                    return { };
                offset = 0U;
            }
        } else if (head - tail <= entry_size) {
            return { };
        }
        if (!memory.write32(queue + header_size + offset, length) ||
            !memory.copy_in(queue + header_size + 4U + offset, data) ||
            !memory.write32(queue + 8U, offset + entry_size))
            return { };
        return { true,
            head == tail || memory.read32(queue + 4U).value_or(size) == tail };
    }

    KernelSharedState::MachMessage notification(std::uint32_t port)
    {
        using namespace darwin::mig_wire;
        KernelSharedState::MachMessage message;
        message.bytes.resize(message_header_size);
        write_little_word(message.bytes, header_bits_offset,
            message_bits(disposition_copy_send));
        write_little_word(message.bytes, header_size_offset,
            message_header_size);
        write_little_word(message.bytes, header_remote_port_offset, port);
        message.destination = port;
        return message;
    }
}

void enqueue_event_report(AddressSpace& memory, KernelSharedState& state,
    std::uint32_t process, std::uint32_t service,
    std::span<const std::byte> data)
{
    std::lock_guard lock { state.mach_mutex };
    for (const auto& [object, connection] : state.iokit_connections) {
        if (connection.service_port != service ||
            connection.owner_pid != process)
            continue;
        const auto client = state.iokit_hid_connections.find(object);
        if (client == state.iokit_hid_connections.end() ||
            !client->second.started)
            continue;
        const auto mapping = client->second.memory_mappings.find(0U);
        if (mapping == client->second.memory_mappings.end())
            continue;
        if (enqueue(memory, mapping->second.address,
                mapping->second.mapped_size, data)
                .notify)
            state.enqueue_mach_message_locked(client->second.notification_port,
                notification(client->second.notification_port));
    }
}

bool enqueue_native_report_locked(AddressSpace64& memory,
    KernelSharedState& state, std::uint64_t queue, std::uint32_t size,
    std::uint32_t notification_port, std::span<const std::byte> data)
{
    if (!state.mach_port_objects.contains(notification_port))
        return false;
    const auto result = enqueue(memory, queue, size, data);
    if (result.notify) {
        state.enqueue_mach_message_locked(
            notification_port, notification(notification_port));
    }
    return result.written;
}

LegacyAmbientReport legacy_ambient_light_report(
    std::uint64_t timestamp, std::uint32_t lux)
{
    constexpr std::size_t header_size = 24U;
    constexpr std::uint32_t event_size = 36U;
    constexpr std::uint32_t ambient_light_type = 11U;
    LegacyAmbientReport report { };
    static_assert(report.size() == header_size + event_size);
    // The legacy IOHIDEventServiceQueue writes one timestamped IOHIDEvent
    // record. Keep the fields that the old guest allocator initialized to
    // zero, and preserve its conversion from float illuminance to uint32.
    const auto illuminance = static_cast<std::uint32_t>(
        std::min(static_cast<double>(static_cast<float>(lux)),
            static_cast<double>(std::numeric_limits<std::uint32_t>::max())));
    write_little_word(report, 0U, static_cast<std::uint32_t>(timestamp));
    write_little_word(report, 4U, static_cast<std::uint32_t>(timestamp >> 32U));
    write_little_word(report, 20U, 1U);
    write_little_word(report, header_size, event_size);
    write_little_word(report, header_size + 4U, ambient_light_type);
    write_little_word(report, header_size + 20U, illuminance);
    return report;
}

} // namespace ilemu::kernel_iokit::hid
