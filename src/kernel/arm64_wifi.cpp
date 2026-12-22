// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/wifi_state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <span>

namespace ilemu {

// One event-backed result iterator per radio. A query does not consume an
// entry until both the record and any caller-provided IE bytes are written.
struct Arm64WifiScanResults {
    std::uint32_t owner;
    std::vector<VirtualAccessPoint> access_points;
    std::size_t next { };
};

std::shared_ptr<WifiState> kernel_network::create_arm64_wifi_radio(HostNetworkPolicy policy)
{
    if (policy == HostNetworkPolicy::Disabled)
        return nullptr;
    auto radio = !uses_host_sockets(policy)
        ? std::make_shared<WifiState>(std::vector<VirtualAccessPoint> { })
        : std::make_shared<WifiState>();
    // New Wi-Fi hardware starts ready to discover networks. The guest owns
    // subsequent power changes for the lifetime of this shared radio.
    static_cast<void>(radio->set_power(true));
    return radio;
}

namespace {
    namespace error = darwin::error;
    namespace wifi = darwin::network::apple80211_driver;
    constexpr std::uint32_t interface_version = 1;
    constexpr std::uint32_t scan_request_size = 2452;
    constexpr std::uint32_t scan_result_size = 152;
    constexpr std::uint32_t association_request_size = 464;
    constexpr std::uint32_t command_current_bss_info = 103;
    constexpr std::uint32_t command_rssi_bounds = 106;
    // N51 AppleBCMWLAN provides these radio limits and scan threshold in dBm.
    constexpr std::array<std::int32_t, 4> n51_rssi_bounds {
        interface_version, -99, -1, -80
    };
    constexpr std::uint32_t scan_result_ie_length = 138;
    constexpr std::uint32_t scan_result_ie_address = 144;
    constexpr std::uint32_t ssid_capacity = 32;
    constexpr std::uint32_t ethernet_address_size = 6;
    constexpr std::uint32_t event_ssid_changed = 2;
    constexpr std::uint32_t event_bssid_changed = 3;
    constexpr std::uint32_t event_link_changed = 4;
    constexpr std::uint32_t ieee80211_event_class = 6;
    constexpr std::uint32_t apple80211_event_subclass = 1;
    constexpr std::uint32_t network_down = 50;
    constexpr std::uint32_t association_pending = 0xffff;
    constexpr std::uint32_t association_unsuccessful = 2;
    constexpr std::uint64_t wifi_event_delay_ns = 10'000'000;

    void store_word(std::span<std::byte> storage, std::size_t offset,
        std::uint64_t value, std::size_t width)
    {
        for (std::size_t i = 0; i < width; ++i)
            storage[offset + i] =
                static_cast<std::byte>((value >> (8U * i)) & 0xffU);
    }

    std::uint32_t load_word(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < sizeof(value); ++i)
            value |= std::to_integer<std::uint32_t>(bytes[offset + i])
                     << (8U * i);
        return value;
    }

    auto bytes_of(std::string_view text)
    {
        return std::as_bytes(std::span { text.data(), text.size() });
    }

    bool wildcard_bssid(std::span<const std::byte> bssid)
    {
        return std::ranges::all_of(bssid,
                   [](std::byte value) { return value == std::byte { }; }) ||
               std::ranges::all_of(bssid,
                   [](std::byte value) { return value == std::byte { 0xff }; });
    }

    void post_event_locked(KernelSharedState& state, std::uint32_t event,
        std::span<const std::byte> tail = { })
    {
        constexpr auto name_size = darwin::network::interface_name_size;
        std::array<std::byte, name_size + 32> payload { std::byte { 'e' },
            std::byte { 'n' }, std::byte { '0' } };
        std::ranges::copy(tail, payload.begin() + name_size);
        kernel_network::post_kernel_event_locked(state, ieee80211_event_class,
            apple80211_event_subclass, event,
            std::span { payload }.first(name_size + tail.size()));
    }

    void post_status_locked(
        KernelSharedState& state, std::uint32_t event, std::uint32_t value)
    {
        std::array<std::byte, 4> tail;
        store_word(tail, 0, value, tail.size());
        post_event_locked(state, event, tail);
    }

    void post_link_changed_locked(
        KernelSharedState& state, const WifiSnapshot& radio)
    {
        post_event_locked(state, event_ssid_changed);
        post_event_locked(state, event_bssid_changed);
        std::array<std::byte, 32> tail { };
        store_word(tail, 0, radio.associated_access_point ? 0U : 1U, 4);
        if (radio.associated_access_point)
            store_word(tail, 4,
                std::bit_cast<std::uint32_t>(
                    radio.associated_access_point->rssi),
                4);
        post_event_locked(state, event_link_changed, tail);
    }

    std::uint64_t event_deadline(const KernelSharedState& state)
    {
        const auto now = state.clock.now();
        return now + std::min(wifi_event_delay_ns,
                         std::numeric_limits<std::uint64_t>::max() - now);
    }

    // wifid builds named SSID filters and scan channel records in its version
    // 1 request. A wildcard scan can use either zero or the all-BSS value.
    bool matches_scan(
        const VirtualAccessPoint& ap, std::span<const std::byte> request)
    {
        const auto bssid = request.subspan(8, ethernet_address_size);
        if (!wildcard_bssid(bssid) && !std::ranges::equal(ap.bssid, bssid))
            return false;
        const auto ssid_length = load_word(request, 16);
        if (ssid_length != 0 && !std::ranges::equal(bytes_of(ap.ssid),
                                    request.subspan(20, ssid_length)))
            return false;
        const auto ssid_count = load_word(request, 0x650);
        if (ssid_count) {
            bool found = false;
            for (std::size_t i = 0; i < ssid_count; ++i) {
                const auto entry = 0x654U + 0x34U * i;
                const auto filter =
                    request.subspan(entry + 8, load_word(request, entry + 4));
                found |= filter.empty() ||
                         std::ranges::equal(bytes_of(ap.ssid), filter);
            }
            if (!found)
                return false;
        }
        const auto channel_count = load_word(request, 0x44);
        if (channel_count) {
            bool found = false;
            for (std::size_t i = 0; i < channel_count; ++i)
                found |= load_word(request, 0x4cU + 12U * i) == ap.channel;
            if (!found)
                return false;
        }
        const auto bss_type = load_word(request, 4);
        const auto rssi =
            std::bit_cast<std::int32_t>(load_word(request, 0x64c));
        return bss_type != 1 && (rssi == 0 || ap.rssi >= rssi);
    }

    bool valid_scan(std::span<const std::byte> request)
    {
        const auto ssid_count = load_word(request, 0x650);
        if (load_word(request, 0) != interface_version ||
            load_word(request, 4) > 3 ||
            load_word(request, 16) > ssid_capacity ||
            load_word(request, 0x44) > 128 || ssid_count > 16)
            return false;
        for (std::size_t i = 0; i < ssid_count; ++i)
            if (load_word(request, 0x658U + 0x34U * i) > ssid_capacity)
                return false;
        return true;
    }

    std::array<std::byte, scan_result_size> scan_record(
        const VirtualAccessPoint& ap, std::uint64_t ie_address,
        std::uint16_t ie_length)
    {
        std::array<std::byte, scan_result_size> result { };
        store_word(result, 0, interface_version, 4);
        store_word(result, 4, interface_version, 4); // embedded channel record
        store_word(result, 8, ap.channel, 4);
        constexpr std::int16_t noise_floor = -90;
        store_word(result, 16, 1, 2); // signal measurements in dBm
        store_word(result, 18, std::bit_cast<std::uint16_t>(noise_floor), 2);
        store_word(
            result, 20, static_cast<std::uint16_t>(ap.rssi - noise_floor), 2);
        store_word(result, 22, static_cast<std::uint16_t>(ap.rssi), 2);
        store_word(
            result, 24, 100, 2); // virtual BSS beacon interval in time units
        store_word(result, 26, 1, 2); // ESS, open BSS
        std::ranges::copy(ap.bssid, result.begin() + 0x1c);
        result[0x22] = std::byte { 1 };
        store_word(
            result, 0x24, ap.link_rate_mbps * 2U, 4); // units of 500 kbit/s
        result[0x60] = static_cast<std::byte>(ap.ssid.size());
        std::ranges::copy(bytes_of(ap.ssid), result.begin() + 0x61);
        store_word(result, scan_result_ie_length, ie_length, 2);
        store_word(result, scan_result_ie_address, ie_address, 8);
        return result;
    }

    std::vector<std::byte> scan_ies(const VirtualAccessPoint& ap)
    {
        const auto ssid = bytes_of(ap.ssid);
        std::vector<std::byte> result { std::byte { 0 },
            static_cast<std::byte>(ssid.size()) };
        result.insert(result.end(), ssid.begin(), ssid.end());
        const std::array channel { std::byte { 3 }, std::byte { 1 },
            static_cast<std::byte>(ap.channel) };
        result.insert(result.end(), channel.begin(), channel.end());
        return result;
    }
} // namespace

std::optional<std::uint64_t> kernel_network::next_arm64_wifi_scan_deadline(
    const KernelSharedState& state)
{
    const std::lock_guard lock { state.socket_mutex };
    if (state.arm64_wifi_scan_deadline && state.arm64_wifi_association_deadline)
        return std::min(*state.arm64_wifi_scan_deadline,
            *state.arm64_wifi_association_deadline);
    return state.arm64_wifi_scan_deadline
               ? state.arm64_wifi_scan_deadline
               : state.arm64_wifi_association_deadline;
}

void kernel_network::deliver_due_arm64_wifi_scan(
    KernelSharedState& state, std::uint64_t now)
{
    const std::lock_guard lock { state.socket_mutex };
    auto& scan = state.arm64_wifi_scan_deadline;
    if (scan && *scan <= now) {
        post_event_locked(state, wifi::event_scan_completed);
        scan.reset();
    }
    auto& association = state.arm64_wifi_association_deadline;
    if (association && *association <= now) {
        association.reset();
        if (state.arm64_wifi_state &&
            state.arm64_wifi_state->snapshot().associated_access_point)
            post_status_locked(state, wifi::event_association_completed, 0);
    }
}

void kernel_network::cancel_arm64_wifi_requests_locked(KernelSharedState& state)
{
    state.arm64_wifi_scan_results.reset();
    if (state.arm64_wifi_scan_deadline) {
        post_status_locked(
            state, wifi::event_scan_completed, error::operation_canceled);
        state.arm64_wifi_scan_deadline.reset();
    }
    if (state.arm64_wifi_association_deadline) {
        post_status_locked(state, wifi::event_association_completed,
            error::operation_canceled);
        state.arm64_wifi_association_deadline.reset();
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::apple80211_link_ioctl(
    std::uint32_t selector, bool setting, std::uint64_t request,
    std::uint32_t length, std::uint64_t data)
{
    std::uint32_t size;
    switch (selector) {
    case wifi::command_scan:
        size = scan_request_size;
        break;
    case wifi::command_scan_result:
    case command_current_bss_info:
        size = scan_result_size;
        break;
    case wifi::command_associate:
        size = association_request_size;
        break;
    case wifi::command_current_ssid:
        size = ssid_capacity;
        break;
    case wifi::command_current_bssid:
        size = ethernet_address_size;
        break;
    case wifi::command_channel:
        size = wifi::channel_state_size;
        break;
    case command_rssi_bounds:
        size = sizeof(n51_rssi_bounds);
        break;
    case wifi::command_disassociate:
    case wifi::command_association_result:
        size = 0;
        break;
    default:
        return ReturnValue::failure(error::not_supported);
    }
    const bool writable = selector == wifi::command_scan ||
                          selector == wifi::command_associate ||
                          selector == wifi::command_disassociate;
    if (setting != writable)
        return ReturnValue::failure(error::not_supported);
    if (setting && current_posix_identity().effective_uid != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    if (length < size || (size == 0 && (length != 0 || data != 0)))
        return ReturnValue::failure(error::invalid_argument);
    auto required = setting ? MemoryPermission::Read : MemoryPermission::Write;
    if (selector == wifi::command_scan_result || selector == command_current_bss_info)
        required |= MemoryPermission::Read;
    if (size && (!data || !memory_.accessible(data, size, required)))
        return ReturnValue::failure(error::bad_address);
    const auto write_data =
        [&](std::span<const std::byte> bytes) -> ReturnValue {
        if (!memory_.copy_to_user(data, bytes) ||
            !memory_.write32(request + wifi::data_length_offset,
                static_cast<std::uint32_t>(bytes.size())))
            return ReturnValue::failure(error::bad_address);
        return { };
    };
    const auto write_bss_record = [&](const VirtualAccessPoint& ap) -> ReturnValue {
        const auto capacity = memory_.read16(data + scan_result_ie_length);
        const auto ie_address = memory_.read64(data + scan_result_ie_address);
        if (!capacity || !ie_address)
            return ReturnValue::failure(error::bad_address);
        const auto ies = scan_ies(ap);
        const bool write_ies = *capacity >= ies.size();
        if (write_ies &&
            (!*ie_address || !memory_.copy_to_user(*ie_address, ies)))
            return ReturnValue::failure(error::bad_address);
        return write_data(scan_record(ap, *ie_address,
            write_ies ? static_cast<std::uint16_t>(ies.size()) : 0));
    };
    const std::lock_guard lock { shared_state_->socket_mutex };
    auto& state = *shared_state_;
    if (!state.arm64_wifi_state)
        return ReturnValue::failure(error::no_such_device_or_address);
    if (selector == command_rssi_bounds) {
        std::array<std::byte, sizeof(n51_rssi_bounds)> bounds;
        for (std::size_t i = 0; i < n51_rssi_bounds.size(); ++i)
            store_word(bounds, i * sizeof(n51_rssi_bounds[i]),
                std::bit_cast<std::uint32_t>(n51_rssi_bounds[i]),
                sizeof(n51_rssi_bounds[i]));
        return write_data(bounds);
    }
    auto& radio = *state.arm64_wifi_state;
    const auto before = radio.snapshot();
    // N51 maps Driver Not Associated to EOPNOTSUPP for this query.
    if (selector == command_current_bss_info) {
        if (!before.associated_access_point)
            return ReturnValue::failure(error::operation_not_supported);
        return write_bss_record(*before.associated_access_point);
    }
    if (!before.powered)
        return ReturnValue::failure(network_down);
    switch (selector) {
    case wifi::command_scan: {
        if (state.arm64_wifi_scan_deadline)
            return ReturnValue::failure(error::device_busy);
        std::array<std::byte, scan_request_size> filter;
        if (!memory_.copy_out(data, filter))
            return ReturnValue::failure(error::bad_address);
        if (!valid_scan(filter))
            return ReturnValue::failure(error::invalid_argument);
        std::vector<VirtualAccessPoint> access_points;
        if (uses_host_sockets(network_policy_)) {
            for (std::size_t i = 0; auto ap = radio.scan_result(i); ++i) {
                if (!ap->ssid.empty() && ap->ssid.size() <= ssid_capacity &&
                    ap->security == WifiSecurity::Open && matches_scan(*ap, filter))
                    access_points.push_back(std::move(*ap));
            }
        }
        state.arm64_wifi_scan_results = std::make_shared<Arm64WifiScanResults>(
            Arm64WifiScanResults { pid(), std::move(access_points) });
        state.arm64_wifi_scan_deadline = event_deadline(state);
        return { };
    }
    case wifi::command_scan_result: {
        if (state.arm64_wifi_scan_deadline)
            return ReturnValue::failure(error::device_busy);
        const auto& results = state.arm64_wifi_scan_results;
        if (!results || results->owner != pid() ||
            results->next == results->access_points.size() ||
            !uses_host_sockets(network_policy_))
            return ReturnValue::failure(error::io);
        const auto& ap = results->access_points[results->next];
        const auto result = write_bss_record(ap);
        if (result.error == 0)
            ++results->next;
        return result;
    }
    case wifi::command_associate: {
        if (!uses_host_sockets(network_policy_))
            return ReturnValue::failure(error::no_such_device_or_address);
        if (state.arm64_wifi_association_deadline)
            return ReturnValue::failure(error::device_busy);
        const auto version = memory_.read32(data);
        const auto mode = memory_.read16(data + 4);
        const auto auth = memory_.read16(data + 6);
        const auto upper_auth = memory_.read16(data + 8);
        const auto ssid_length =
            memory_.read32(data + wifi::association_ssid_length_offset);
        // The stock no-key path clears this scalar in the embedded key
        // record. Only validate metadata and never copy key storage.
        const auto key_length = memory_.read16(data + 0x3c);
        if (!version || !mode || !auth || !upper_auth || !ssid_length ||
            !key_length)
            return ReturnValue::failure(error::bad_address);
        if (*version != interface_version || *ssid_length == 0 ||
            *ssid_length > ssid_capacity)
            return ReturnValue::failure(error::invalid_argument);
        if (*mode != 2 || *auth != 1 || *upper_auth != 0 || *key_length != 0)
            return ReturnValue::failure(error::not_supported);
        std::array<char, ssid_capacity> ssid { };
        std::array<std::byte, ethernet_address_size> bssid;
        if (!memory_.copy_out(data + wifi::association_ssid_offset,
                std::as_writable_bytes(
                    std::span { ssid }.first(*ssid_length))) ||
            !memory_.copy_out(data + wifi::association_bssid_offset, bssid))
            return ReturnValue::failure(error::bad_address);
        const std::string_view name { ssid.data(), *ssid_length };
        const bool wildcard = wildcard_bssid(bssid);
        std::optional<VirtualAccessPoint> selected;
        for (std::size_t i = 0; auto ap = radio.scan_result(i); ++i) {
            if (ap->ssid == name && (wildcard || ap->bssid == bssid)) {
                selected = std::move(ap);
                break;
            }
        }
        if (!selected)
            return ReturnValue::failure(error::no_such_device_or_address);
        if (selected->security != WifiSecurity::Open)
            return ReturnValue::failure(error::not_supported);
        if (!radio.associate(name, selected->bssid))
            return ReturnValue::failure(network_down);
        kernel_network::sync_arm64_wifi_link_locked(state, network_policy_);
        state.arm64_wifi_association_deadline = event_deadline(state);
        if (!before.associated_access_point ||
            before.associated_access_point->bssid != selected->bssid)
            post_link_changed_locked(state, radio.snapshot());
        return { };
    }
    case wifi::command_disassociate:
        if (radio.disassociate()) {
            if (state.arm64_wifi_association_deadline) {
                post_status_locked(state, wifi::event_association_completed,
                    error::operation_canceled);
                state.arm64_wifi_association_deadline.reset();
            }
            kernel_network::sync_arm64_wifi_link_locked(state, network_policy_);
            post_link_changed_locked(state, radio.snapshot());
        }
        return { };
    case wifi::command_association_result: {
        const auto status =
            state.arm64_wifi_association_deadline ? association_pending
            : before.associated_access_point ? wifi::association_result_success
                                             : association_unsuccessful;
        return memory_.write32(
                   request + wifi::inline_scalar_value_offset, status)
                   ? ReturnValue { }
                   : ReturnValue::failure(error::bad_address);
    }
    default:
        break;
    }
    const auto& ap = before.associated_access_point;
    if (!ap)
        return ReturnValue::failure(error::not_connected);
    if (selector == wifi::command_current_ssid)
        return write_data(bytes_of(ap->ssid));
    if (selector == wifi::command_current_bssid)
        return write_data(ap->bssid);
    std::array<std::byte, wifi::channel_state_size> channel { };
    store_word(channel, 0, interface_version, 4);
    store_word(channel, wifi::channel_state_channel_offset, ap->channel, 4);
    return write_data(channel);
}

} // namespace ilemu
