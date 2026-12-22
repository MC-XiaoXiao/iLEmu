// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Encode virtual wireless-device events using the selected guest
// stream format.

#include "network/apple80211_event_stream.hpp"

#include <algorithm>
#include <limits>

#include "network/darwin_network_abi.hpp"
#include "network/wifi_state.hpp"

namespace ilemu::darwin::network::apple80211_driver {
namespace {

    constexpr std::size_t legacy_bitmask_size = sizeof(std::uint16_t);

    void write32(
        std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value)
    {
        for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
            bytes[offset + byte] =
                static_cast<std::byte>((value >> (byte * 8U)) & 0xffU);
        }
    }

} // namespace

Event link_event(const WifiSnapshot& radio)
{
    // Newer readers check the entire eight-word record. The common
    // prefix carries the link status and signal, the rest is optional.
    Event event { event_link_changed,
        std::vector<std::byte>(8 * sizeof(std::uint32_t)) };
    if (const auto& ap = radio.associated_access_point) {
        write32(event.data, 4, signal_strength(ap->rssi));
    } else {
        write32(event.data, 0, 1);
    }
    return event;
}

std::vector<std::byte> Event::kernel_data(std::string_view name) const
{
    std::vector<std::byte> bytes(interface_name_size + data.size());
    const auto prefix = name.substr(0, interface_name_size - 1);
    std::transform(prefix.begin(), prefix.end(), bytes.begin(),
        [](char value) { return static_cast<std::byte>(value); });
    std::copy(data.begin(), data.end(), bytes.begin() + interface_name_size);
    return bytes;
}

void EventStream::enqueue(const Event& event)
{
    if (event.code == 0)
        return;
    if (!readable())
        ++read_generation_;
    // A stalled reader must not retain an unlimited history. The in-flight
    // record is separate so a short read can always be completed.
    if (events_.size() == maximum_retained_kernel_events)
        events_.pop_front();
    events_.push_back(event);
}

bool EventStream::readable() const
{
    return record_offset_ < record_.size() || !events_.empty();
}

std::uint32_t EventStream::pending_byte_count() const
{
    if (record_offset_ < record_.size()) {
        return static_cast<std::uint32_t>(record_.size() - record_offset_);
    }
    if (events_.empty())
        return 0;
    return format_ == EventStreamFormat::LegacyBitmask16
               ? static_cast<std::uint32_t>(legacy_bitmask_size)
               : event_header_size +
                     static_cast<std::uint32_t>(events_.front().data.size());
}

std::string_view EventStream::format_name() const
{
    switch (format_) {
    case EventStreamFormat::LegacyBitmask16:
        return "legacy-bitmask16";
    case EventStreamFormat::FramedRecords:
        return "framed-records";
    case EventStreamFormat::Undetected:
        return "undetected";
    }
    return "undetected";
}

std::span<const std::byte> EventStream::prepare_read(std::size_t capacity)
{
    if (capacity == 0 || !readable())
        return { };
    if (format_ == EventStreamFormat::Undetected) {
        format_ = capacity <= legacy_bitmask_size
                      ? EventStreamFormat::LegacyBitmask16
                      : EventStreamFormat::FramedRecords;
    }
    if (record_offset_ >= record_.size())
        prepare_record();
    const auto pending =
        std::span<const std::byte> { record_ }.subspan(record_offset_);
    return pending.first(std::min(capacity, pending.size()));
}

void EventStream::consume(std::size_t bytes)
{
    const auto remaining = record_.size() - record_offset_;
    record_offset_ += std::min(bytes, remaining);
    if (record_offset_ < record_.size())
        return;
    record_.clear();
    record_offset_ = 0;
}

void EventStream::prepare_record()
{
    record_.clear();
    record_offset_ = 0;
    if (events_.empty())
        return;

    if (format_ == EventStreamFormat::LegacyBitmask16) {
        std::uint16_t mask { };
        for (const auto& event : events_) {
            if (event.code <= std::numeric_limits<std::uint16_t>::digits) {
                mask |= static_cast<std::uint16_t>(1U << (event.code - 1U));
            }
        }
        events_.clear();
        record_ = {
            static_cast<std::byte>(mask & 0xffU),
            static_cast<std::byte>((mask >> 8U) & 0xffU),
        };
        return;
    }

    const auto& event = events_.front();
    record_.resize(event_header_size + event.data.size());
    write32(record_, event_identifier_offset, event.code);
    write32(record_, event_payload_length_offset,
        static_cast<std::uint32_t>(event.data.size()));
    std::copy(event.data.begin(), event.data.end(),
        record_.begin() + event_header_size);
    events_.pop_front();
}

} // namespace ilemu::darwin::network::apple80211_driver
