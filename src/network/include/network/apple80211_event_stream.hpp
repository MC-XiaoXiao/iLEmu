// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Encode virtual wireless-device events using the selected guest
// stream format.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string_view>
#include <vector>

namespace ilemu {
struct WifiSnapshot;
}

namespace ilemu::darwin::network::apple80211_driver {

struct Event {
    std::uint32_t code;
    std::vector<std::byte> data;

    // PF_SYSTEM prefixes the same device payload with an IFNAMSIZ name.
    [[nodiscard]] std::vector<std::byte> kernel_data(
        std::string_view name) const;
};

[[nodiscard]] Event link_event(const WifiSnapshot& radio);

enum class EventStreamFormat : std::uint8_t {
    Undetected,
    LegacyBitmask16,
    FramedRecords,
};

// /dev/airport changed from a 16-bit event mask to framed records while
// retaining the same device path.  The fixed buffer size used by the native
// reader is the protocol negotiation boundary, so each open description
// selects its format on the first read and keeps it thereafter.
class EventStream {
public:
    void enqueue(const Event& event);
    [[nodiscard]] std::uint64_t read_generation() const
    {
        return read_generation_;
    }

    [[nodiscard]] bool readable() const;
    [[nodiscard]] std::uint32_t pending_byte_count() const;
    [[nodiscard]] EventStreamFormat format() const { return format_; }
    [[nodiscard]] std::string_view format_name() const;

    [[nodiscard]] std::span<const std::byte> prepare_read(std::size_t capacity);
    void consume(std::size_t bytes);

private:
    void prepare_record();

    EventStreamFormat format_ { EventStreamFormat::Undetected };
    std::deque<Event> events_;
    std::uint64_t read_generation_ { };
    std::vector<std::byte> record_;
    std::size_t record_offset_ { };
};

} // namespace ilemu::darwin::network::apple80211_driver
