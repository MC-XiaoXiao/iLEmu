// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/darwin_errno.hpp"
#include "kernel/kernel.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "network/darwin_network_abi.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <limits>
#include <span>

namespace ilemu {
namespace {
    namespace driver = darwin::network::apple80211_driver;
    namespace error = darwin::error;

    // Both AirPortFamily operations use the same 32-bit ifreq envelope.
    // Scalar responses are inline. Only selectors with an out-of-line
    // record may interpret the final two words as a length and pointer.
    struct Request {
        std::uint32_t address;
        std::uint32_t command;
        std::uint32_t length;
        std::uint32_t data;

        [[nodiscard]] std::uint32_t check(const AddressSpace& memory,
            std::uint32_t required, MemoryPermission access) const
        {
            if (!data)
                return error::bad_address;
            if (length < required)
                return error::invalid_argument;
            if (!memory.accessible(data, required, access))
                return error::bad_address;
            return 0;
        }

        // The caller owns the version word. The rest of these fixed-size
        // records consists of little-endian, 32-bit values.
        [[nodiscard]] std::uint32_t write_fields(AddressSpace& memory,
            std::initializer_list<std::uint32_t> fields) const
        {
            const auto bytes =
                static_cast<std::uint32_t>(fields.size() + 1) * 4;
            if (const auto failure =
                    check(memory, bytes, MemoryPermission::Write))
                return failure;
            auto offset = data;
            for (const auto value : fields) {
                offset += 4;
                if (!memory.write32(offset, value))
                    return error::bad_address;
            }
            return 0;
        }
    };

    std::optional<Request> read_request(
        AddressSpace& memory, std::uint32_t address)
    {
        if (!address || !memory.accessible(address, driver::request_size,
                            MemoryPermission::Read))
            return std::nullopt;
        const auto command = memory.read32(address + driver::command_offset);
        const auto length = memory.read32(address + driver::data_length_offset);
        const auto data = memory.read32(address + driver::data_address_offset);
        if (!command || !length || !data)
            return std::nullopt;
        return Request { address, *command, *length, *data };
    }

    std::uint32_t associate(
        AddressSpace& memory, const Request& request, WifiState& radio)
    {
        if (const auto failure = request.check(memory,
                driver::association_header_size, MemoryPermission::Read))
            return failure;
        const auto length = memory.read32(
            request.data + driver::association_ssid_length_offset);
        const auto authentication = memory.read16(
            request.data + driver::association_authentication_offset);
        const auto security =
            memory.read16(request.data + driver::association_security_offset);
        const auto bssid =
            memory.read_bytes(request.data + driver::association_bssid_offset,
                driver::current_bssid_size);
        if (!length || !authentication || !security || !bssid)
            return error::bad_address;
        // The virtual AP advertises open-system authentication only.
        if (!*length || *length > driver::current_ssid_size ||
            *authentication != driver::auth_open ||
            *security != driver::auth_none)
            return error::invalid_argument;
        const auto ssid = memory.read_bytes(
            request.data + driver::association_ssid_offset, *length);
        if (!ssid)
            return error::bad_address;
        std::optional<virtual_network::MacAddress> target;
        if (!std::ranges::all_of(
                *bssid, [](std::byte b) { return b == std::byte { 0 }; }))
            std::ranges::copy(*bssid, target.emplace().begin());
        const std::string_view name {
            reinterpret_cast<const char*>(ssid->data()), ssid->size()
        };
        return radio.associate(name, target) ? 0 : error::invalid_argument;
    }

    std::uint32_t write_channels(AddressSpace& memory, const Request& request)
    {
        constexpr std::uint32_t count = 11;
        constexpr auto size = driver::channel_list_header_size +
                              count * driver::channel_record_size;
        if (const auto failure =
                request.check(memory, size, MemoryPermission::Write))
            return failure;
        // All channels supported by the virtual radio, independent of the
        // channel currently used by the associated AP.
        if (!memory.write32(request.data, 1) ||
            !memory.write32(request.data + 4, count))
            return error::bad_address;
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto record = request.data +
                                driver::channel_list_header_size +
                                index * driver::channel_record_size;
            if (!memory.write32(record, 1) ||
                !memory.write32(record + 4, index + 1) ||
                !memory.write32(record + 8, driver::channel_2ghz_flag))
                return error::bad_address;
        }
        return 0;
    }

    std::uint32_t write_network(Apple80211LayoutResolver& layouts,
        AddressSpace& memory, Cpu& cpu, Output& output, const Request& request,
        const VirtualAccessPoint* ap)
    {
        if (request.length < 32 || request.length > 4096)
            return error::invalid_argument;
        if (const auto failure = request.check(memory, request.length,
                MemoryPermission::Read | MemoryPermission::Write))
            return failure;
        const auto layout = layouts.network_record(
            memory, cpu, output, request.data, request.length);
        if (!layout)
            return error::invalid_argument;
        // Only the IE scratch pointer belongs to the caller. Reusing input
        // flags can turn a scan result into a spurious current association.
        const auto capacity =
            memory.read16(request.data + layout->ie_length_offset);
        const auto pointer =
            memory.read32(request.data + layout->ie_pointer_offset);
        if (!capacity || !pointer ||
            (*capacity && (!*pointer || !memory.accessible(*pointer, *capacity,
                                            MemoryPermission::Write))))
            return error::bad_address;
        const auto record =
            driver::make_network_record(ap, *layout, 0, *pointer);
        if (!record)
            return error::invalid_argument;
        return memory.copy_to_user(request.data, *record) ? 0
                                                          : error::bad_address;
    }
} // namespace

void CompatibilityKernel::dispatch_apple80211_ioctl(
    Cpu& cpu, std::uint32_t fd, std::string_view name)
{
    const auto& registers = cpu.registers();
    const auto request = read_request(memory_, registers[2]);
    if (!request)
        return bsd_error(cpu, error::bad_address);
    bool available;
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        available = shared_state_->wifi_service_available;
    }
    if (!available || name != "en0")
        return bsd_error(cpu, error::no_such_device_or_address);
    const auto socket = socket_options_.find(fd);
    if (socket == socket_options_.end())
        return bsd_error(cpu, error::bad_file_descriptor);

    const auto finish = [&](std::uint32_t failure) {
        if (failure)
            bsd_error(cpu, failure);
        else
            bsd_success(cpu, 0);
    };
    const auto complete_later = [&](std::uint32_t event) {
        constexpr auto delay =
            10U * darwin::mach::scheduler::nanoseconds_per_millisecond;
        const auto now = shared_state_->clock.now();
        constexpr auto latest = std::numeric_limits<std::uint64_t>::max();
        scheduled_wifi_driver_events_.emplace(
            now > latest - delay ? latest : now + delay, event);
        note_timer_deadline_transition();
    };
    const auto unsupported = [&] {
        output_.write(
            "[wifi-driver] unsupported pid=" + std::to_string(process_.pid) +
            " fd=" + std::to_string(fd) + " operation=" +
            (registers[1] == driver::get_request ? "get" : "set") +
            " command=" + std::to_string(request->command) +
            " length=" + std::to_string(request->length) + "\n");
        bsd_error(cpu, error::invalid_argument);
    };
    const auto data = request->data;
    auto& radio = *wifi_state_;
    const auto snapshot = radio.snapshot();
    if (registers[1] == driver::set_request) {
        switch (request->command) {
        case driver::command_disassociate:
            if (radio.disassociate())
                apply_wifi_transition(snapshot, radio.snapshot());
            break;
        case driver::command_associate:
            if (const auto failure = associate(memory_, *request, radio))
                return bsd_error(cpu, failure);
            apply_wifi_transition(snapshot, radio.snapshot());
            complete_later(driver::event_association_completed);
            break;
        case driver::command_scan:
            if (!snapshot.powered)
                return bsd_error(cpu, error::io);
            if (const auto failure = request->check(
                    memory_, sizeof(std::uint32_t), MemoryPermission::Read))
                return bsd_error(cpu, failure);
            socket->second->reset_wifi_scan();
            complete_later(driver::event_scan_completed);
            break;
        case driver::command_power: {
            if (const auto failure = request->check(
                    memory_, driver::power_state_size, MemoryPermission::Read))
                return bsd_error(cpu, failure);
            const auto count =
                memory_.read32(data + driver::power_state_count_offset);
            const auto power =
                memory_.read32(data + driver::power_state_first_value_offset);
            if (!count || !power)
                return bsd_error(cpu, error::bad_address);
            if (!*count ||
                *count > (driver::power_state_size -
                             driver::power_state_first_value_offset) /
                             sizeof(std::uint32_t))
                return bsd_error(cpu, error::invalid_argument);
            if (*power > 3)
                return bsd_error(cpu, error::invalid_argument);
            // The boot preferences may be stale after a user forgets a
            // network. Once the guest controls the radio it selects an AP
            // through the normal scan and association requests.
            if (radio.set_power(*power != 0, WifiState::PowerOn::Idle))
                apply_wifi_transition(snapshot, radio.snapshot());
            break;
        }
        default:
            return unsupported();
        }
        return bsd_success(cpu, 0);
    }

    const auto& ap = snapshot.associated_access_point;
    const auto write_scalar = [&](std::uint32_t value) {
        finish(memory_.write32(
                   request->address + driver::inline_scalar_value_offset, value)
                   ? 0
                   : error::bad_address);
    };
    switch (request->command) {
    case driver::command_card_capabilities: {
        // Older clients query just the capability bitmap. Newer clients
        // also pass a versioned buffer. Advertise no optional offloads.
        if (request->length > 4096 || request->length < 3)
            return bsd_error(cpu, error::invalid_argument);
        if (const auto failure = request->check(
                memory_, request->length, MemoryPermission::Write))
            return bsd_error(cpu, failure);
        const auto header = request->length > 4 ? 4U : 0U;
        const std::vector<std::byte> capabilities(request->length - header);
        return finish(memory_.copy_to_user(data + header, capabilities)
                          ? 0
                          : error::bad_address);
    }
    case driver::command_op_mode:
        return write_scalar(driver::op_mode_station);
    case driver::command_power_save:
        return write_scalar(0); // The virtual station is always awake.
    case driver::command_interrupt_mitigation:
        return write_scalar(1); // APPLE80211_IOC_INT_MIT_OFF
    case driver::command_tx_power:
        return write_scalar(snapshot.powered ? 15U : 0U);
    case driver::command_auth_type:
        return finish(request->write_fields(
            memory_, { driver::auth_open, driver::auth_none }));
    case driver::command_protection_mode:
        return finish(request->write_fields(memory_, { 0, 0 }));
    case driver::command_phy_mode:
        return finish(request->write_fields(
            memory_, { driver::phy_mode_11b | driver::phy_mode_11g,
                         ap ? driver::phy_mode_11g : 0U }));
    case driver::command_power:
        if (const auto failure = request->check(
                memory_, driver::power_state_size, MemoryPermission::Write))
            return bsd_error(cpu, failure);
        return finish(
            memory_.write32(data + driver::power_state_count_offset, 1) &&
                    memory_.write32(
                        data + driver::power_state_first_value_offset,
                        snapshot.powered ? 1U : 0U)
                ? 0
                : error::bad_address);
    case driver::command_state:
        return write_scalar(ap ? driver::state_run : driver::state_init);
    case driver::command_supported_channels:
        return finish(write_channels(memory_, *request));
    case driver::command_driver_name: {
        if (const auto failure =
                request->check(memory_, 1, MemoryPermission::Write))
            return bsd_error(cpu, failure);
        constexpr auto device = driver::event_device_name;
        std::array<std::byte, device.size() + 1> buffer { };
        const auto size = std::min<std::size_t>(request->length, buffer.size());
        std::copy_n(std::as_bytes(std::span { device }).begin(), size - 1,
            buffer.begin());
        return finish(
            memory_.copy_to_user(data, std::span { buffer }.first(size))
                ? 0
                : error::bad_address);
    }
    case driver::command_legacy_rssi_bounds:
    case driver::command_rssi_bounds: {
        // Both selectors return a version word followed by RSSI_MIN,
        // RSSI_MAX and RSSI_THRESHOLD (signed 32-bit values).
        constexpr auto minimum = driver::scan_signal_floor_dbm;
        constexpr std::int32_t maximum = -40;
        constexpr std::int32_t threshold = -82;
        return finish(request->write_fields(
            memory_, { static_cast<std::uint32_t>(minimum),
                         static_cast<std::uint32_t>(maximum),
                         static_cast<std::uint32_t>(threshold) }));
    }
    case driver::command_scan_result:
        return finish(socket->second->next_wifi_result([&](std::size_t index) {
            const auto result = radio.scan_result(index);
            if (!result)
                return error::io; // End of the native scan iterator.
            return write_network(
                apple80211_layouts_, memory_, cpu, output_, *request, &*result);
        }));
    case driver::command_current_network:
    case driver::command_current_bss:
        // The embedded selector reports absence as ENOTCONN. The older
        // selector serializes an empty network when powered but unassociated.
        if (!ap && request->command == driver::command_current_bss)
            return bsd_error(cpu, error::not_connected);
        return finish(write_network(apple80211_layouts_, memory_, cpu, output_,
            *request, ap ? &*ap : nullptr));
    // A successful response to any of these selectors implies a real link.
    // An empty successful SSID would turn an arbitrary scan into a join.
    case driver::command_association_result:
        return ap ? write_scalar(driver::association_result_success)
                  : bsd_error(cpu, error::not_connected);
    case driver::command_rate:
        return ap ? write_scalar(ap->link_rate_mbps)
                  : bsd_error(cpu, error::not_connected);
    case driver::command_current_ssid: {
        if (!ap)
            return bsd_error(cpu, error::not_connected);
        if (const auto failure = request->check(
                memory_, driver::current_ssid_size, MemoryPermission::Write))
            return bsd_error(cpu, failure);
        const auto length = request->address + driver::data_length_offset;
        if (!memory_.accessible(
                length, sizeof(std::uint32_t), MemoryPermission::Write))
            return bsd_error(cpu, error::bad_address);
        const auto ssid = std::as_bytes(std::span { ap->ssid });
        if (ssid.size() > driver::current_ssid_size)
            return bsd_error(cpu, error::invalid_argument);
        return finish(memory_.copy_to_user(data, ssid) &&
                              memory_.write32(length,
                                  static_cast<std::uint32_t>(ssid.size()))
                          ? 0
                          : error::bad_address);
    }
    case driver::command_current_bssid:
        if (!ap)
            return bsd_error(cpu, error::not_connected);
        if (const auto failure = request->check(
                memory_, driver::current_bssid_size, MemoryPermission::Write))
            return bsd_error(cpu, failure);
        return finish(
            memory_.copy_to_user(data, ap->bssid) ? 0 : error::bad_address);
    case driver::command_channel:
        if (!ap)
            return bsd_error(cpu, error::not_connected);
        if (const auto failure = request->check(
                memory_, driver::channel_state_size, MemoryPermission::Write))
            return bsd_error(cpu, failure);
        return finish(
            memory_.write32(
                data + driver::channel_state_channel_offset, ap->channel) &&
                    memory_.write32(data + driver::channel_state_flags_offset,
                        driver::channel_2ghz_flag)
                ? 0
                : error::bad_address);
    case driver::command_rssi:
    case driver::command_noise: {
        if (!ap)
            return bsd_error(cpu, error::not_connected);
        if (request->length < 16 || request->length > 4096)
            return bsd_error(cpu, error::invalid_argument);
        if (const auto failure = request->check(
                memory_, request->length, MemoryPermission::Write))
            return bsd_error(cpu, failure);
        const auto signal = request->command == driver::command_rssi
                                ? ap->rssi
                                : driver::noise_dbm;
        return finish(apple80211_layouts_.write_signal(
                          memory_, cpu, output_, data, request->length, signal)
                          ? 0
                          : error::invalid_argument);
    }
    default:
        return unsupported();
    }
}

} // namespace ilemu
