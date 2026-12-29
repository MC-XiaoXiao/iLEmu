// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Normalize Mach headers and apply receive-side pointer fixups.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/message.h

#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_mach_ipc.hpp"
#include "mach/mig_wire_abi.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace ilemu::mach_ipc {
namespace {

    std::uint32_t read_word(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        std::uint32_t value = 0;
        for (std::size_t byte = 0; byte < 4; ++byte) {
            value |= std::to_integer<std::uint32_t>(bytes[offset + byte])
                     << (byte * 8U);
        }
        return value;
    }

    void write_word(
        std::span<std::byte> bytes, std::size_t offset, std::uint32_t value)
    {
        for (std::size_t byte = 0; byte < 4; ++byte) {
            bytes[offset + byte] = static_cast<std::byte>(value >> (byte * 8U));
        }
    }

    std::size_t requested_trailer_size(
        std::uint32_t options, DarwinVersion version)
    {
        using namespace darwin::mig_wire;
        const auto elements =
            (options >> trailer_elements_shift) & trailer_elements_mask;
        if (elements == trailer_null)
            return trailer_minimum_size;
        if (elements == trailer_sequence)
            return trailer_sequence_size;
        if (elements == trailer_sender)
            return trailer_sender_size;
        if (elements == 4U) { // MACH_RCV_TRAILER_CTX
            return trailer_audit_size +
                   (version >= DarwinGeneration::Ios6 ? 8U : 4U);
        }
        return trailer_audit_size;
    }

} // namespace

bool normalize_send_header(std::vector<std::byte>& bytes, std::size_t send_size,
    std::uint32_t copied_header_bits)
{
    if (bytes.size() < darwin::mig_wire::message_header_size ||
        send_size < darwin::mig_wire::message_header_size ||
        send_size != bytes.size() ||
        send_size > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    write_word(bytes, darwin::mig_wire::header_bits_offset, copied_header_bits);
    write_word(bytes, darwin::mig_wire::header_size_offset,
        static_cast<std::uint32_t>(send_size));
    return true;
}

bool apply_receive_pointer_fixups(const KernelSharedState::MachMessage& message,
    std::uint32_t receive_address, std::span<std::byte> received_bytes)
{
    for (const auto& fixup : message.receive_pointer_fixups) {
        const auto value_end = static_cast<std::uint64_t>(fixup.value_offset) +
                               sizeof(std::uint32_t);
        const auto target_address =
            static_cast<std::uint64_t>(receive_address) + fixup.target_offset;
        if (value_end > message.bytes.size() ||
            value_end > received_bytes.size() ||
            fixup.target_offset >= message.bytes.size() ||
            target_address > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        write_word(received_bytes, fixup.value_offset,
            static_cast<std::uint32_t>(target_address));
    }
    return true;
}

std::size_t receive_buffer_size(std::size_t message_size,
    std::uint32_t receive_options, DarwinVersion version)
{
    return ((message_size + 3U) & ~std::size_t { 3U }) +
           requested_trailer_size(receive_options, version);
}

std::size_t lp64_message_size(std::span<const std::byte> message)
{
    using namespace darwin::mig_wire;
    auto size = message.size();
    if (size < complex_descriptor_base ||
        (read_word(message, header_bits_offset) & message_complex_bit) == 0)
        return size;
    const auto count = std::min<std::size_t>(
        read_word(message, complex_descriptor_count_offset),
        (size - complex_descriptor_base) / descriptor_size);
    for (std::size_t index = 0; index < count; ++index) {
        const auto type = read_word(message, descriptor_metadata_offset(index)) >>
            descriptor_type_shift;
        if (type >= ool_descriptor_type && type <= ool_volatile_descriptor_type)
            size += sizeof(std::uint32_t);
    }
    return size;
}

std::optional<ReceivedMessage> prepare_received_message(
    const KernelSharedState::MachMessage& message,
    std::span<std::byte> storage, std::uint32_t destination_name,
    std::uint32_t receive_options,
    std::uint32_t sequence_number, std::uint64_t context, DarwinVersion version)
{
    if (message.bytes.size() < darwin::mig_wire::message_header_size) {
        return std::nullopt;
    }

    ReceivedMessage result;
    result.message_size = message.bytes.size();
    result.trailer_size = requested_trailer_size(receive_options, version);
    const auto aligned_size = (result.message_size + 3U) & ~std::size_t { 3U };
    const auto size = aligned_size + result.trailer_size;
    if (storage.size() < size)
        return std::nullopt;
    result.bytes = storage.first(size);
    std::ranges::copy(message.bytes, result.bytes.begin());
    std::ranges::fill(result.bytes.subspan(result.message_size), std::byte { });

    const auto send_bits =
        read_word(result.bytes, darwin::mig_wire::header_bits_offset);
    const auto remote_disposition = send_bits & 0xffU;
    const auto local_disposition = (send_bits >> 8U) & 0xffU;
    auto voucher_disposition = (send_bits >> 16U) & 0xffU;
    if (voucher_disposition != 0U &&
        (receive_options & darwin::mach_message::option_receive_voucher) == 0U) {
        voucher_disposition = 0U;
        write_word(result.bytes, darwin::mig_wire::header_voucher_offset, 0U);
    }
    result.caller_header_size =
        read_word(result.bytes, darwin::mig_wire::header_size_offset);
    const auto reply_port =
        read_word(result.bytes, darwin::mig_wire::header_local_port_offset);
    result.message_id =
        read_word(result.bytes, darwin::mig_wire::header_identifier_offset);
    write_word(result.bytes, darwin::mig_wire::header_bits_offset,
        (send_bits & 0xff000000U) |
            darwin::mig_wire::received_port_disposition(local_disposition) |
            (darwin::mig_wire::received_port_disposition(remote_disposition)
                << 8U) |
            (darwin::mig_wire::received_port_disposition(voucher_disposition)
                << 16U));
    write_word(
        result.bytes, darwin::mig_wire::header_remote_port_offset, reply_port);
    write_word(result.bytes, darwin::mig_wire::header_local_port_offset,
        destination_name);

    const auto trailer = format_zero_trailer(message, sequence_number,
        static_cast<std::uint32_t>(result.trailer_size), context);
    for (std::size_t index = 0; index < result.trailer_size / 4U; ++index)
        write_word(result.bytes, aligned_size + index * 4U, trailer[index]);
    return result;
}

std::array<std::uint32_t, 15> format_zero_trailer(
    const KernelSharedState::MachMessage& message, std::uint32_t sequence,
    std::uint32_t advertised_size, std::uint64_t context)
{
    std::array<std::uint32_t, 15> trailer { 0U, advertised_size, sequence,
        message.sender_uid, message.sender_pid == 0U ? 1U : message.sender_gid };
    std::copy(message.sender_audit_token.begin(), message.sender_audit_token.end(),
        trailer.begin() + 5);
    trailer[13] = static_cast<std::uint32_t>(context);
    trailer[14] = static_cast<std::uint32_t>(context >> 32U);
    return trailer;
}

} // namespace ilemu::mach_ipc
