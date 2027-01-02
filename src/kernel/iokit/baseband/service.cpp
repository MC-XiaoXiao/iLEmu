// SPDX-License-Identifier: GPL-3.0-or-later
//
// Dispatch virtual IOKit baseband requests and offline transport
// operations.

#include "kernel/kernel_iokit_baseband.hpp"

#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <limits>
#include <mutex>
#include <string>

namespace ilemu::kernel_iokit::baseband {

namespace {

    bool contains(std::span<const std::byte> matching, std::string_view value)
    {
        return std::search(matching.begin(), matching.end(), value.begin(),
                   value.end(), [](std::byte byte, char character) {
                       return std::to_integer<unsigned char>(byte) ==
                              static_cast<unsigned char>(character);
                   }) != matching.end();
    }

    MethodResult dispatch_power_method(std::uint32_t selector,
        std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity)
    {
        const auto operation = static_cast<BasebandSelector>(selector);
        if (operation != BasebandSelector::SetPower &&
            operation != BasebandSelector::PowerCycle)
            return { iokit_abi::unsupported, { } };
        if (!inband_input.empty() || scalar_output_capacity != 0U)
            return { iokit_abi::bad_argument, { } };
        if (operation == BasebandSelector::SetPower
                ? scalar_input.size() != 1U || scalar_input.front() > 1U
                : !scalar_input.empty())
            return { iokit_abi::bad_argument, { } };
        // These compatibility commands complete without changing the
        // disconnected transport or manufacturing queued modem data.
        return { iokit_abi::success, { } };
    }

    MethodResult dispatch_control_method(KernelSharedState::IOKitConnection& connection,
        std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input, std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity, bool logical_reset)
    {
        if (inband_output_capacity != 0)
            return { iokit_abi::bad_argument, { } };

        if (selector == static_cast<std::uint32_t>(BasebandSelector::IdentifyClient)) {
            // AppleBasebandN51 copies a 64-byte label into this user client and
            // forces the last byte to NUL. The label carries no authority.
            if (!scalar_input.empty() ||
                inband_input.size() != client_label_size ||
                scalar_output_capacity != 0) {
                return { iokit_abi::bad_argument, { } };
            }
            const auto label =
                inband_input.first(client_label_size - 1);
            const auto end = std::ranges::find(label, std::byte { });
            connection.baseband_client_label.assign(
                reinterpret_cast<const char*>(label.data()),
                static_cast<std::size_t>(end - label.begin()));
            return { iokit_abi::success, { } };
        }
        if (selector == static_cast<std::uint32_t>(BasebandSelector::GetReset)) {
            if (!scalar_input.empty() || !inband_input.empty() ||
                scalar_output_capacity != 1) {
                return { iokit_abi::bad_argument, { } };
            }
            // The 32-bit controller has a logical reset line. Power commands
            // complete synchronously, so no reset remains asserted when queried.
            if (logical_reset)
                return { iokit_abi::success, { 0U } };
            // The arm64 controller instead requests a physical GPIO reading.
            return { iokit_abi::offline, { } };
        }
        return dispatch_power_method(
            selector, scalar_input, inband_input, scalar_output_capacity);
    }

} // namespace

std::optional<ServiceKind> matching_service(
    std::span<const std::byte> matching)
{
    if (contains(matching, serial_multiplexer_class))
        return ServiceKind::SerialMultiplexer;
    if (contains(matching, ip_appender_class))
        return ServiceKind::IpAppender;
    if (contains(matching, service_class) || contains(matching, registry_name))
        return ServiceKind::Baseband;
    return std::nullopt;
}

std::uint32_t ensure_service_locked(
    KernelSharedState& state, ServiceKind profile)
{
    const auto class_name = profile == ServiceKind::SerialMultiplexer
                                ? serial_multiplexer_class
                            : profile == ServiceKind::IpAppender
                                ? ip_appender_class
                                : service_class;
    const auto existing = std::find_if(state.iokit_services.begin(),
        state.iokit_services.end(), [class_name](const auto& entry) {
            return entry.second.class_name == class_name;
        });
    if (existing != state.iokit_services.end())
        return existing->first;

    const auto object = state.allocate_mach_object();
    if (profile == ServiceKind::Baseband)
        state.baseband_service = object;
    else if (profile == ServiceKind::SerialMultiplexer)
        state.serial_multiplexer_service = object;
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);
    using Client = KernelSharedState::IOKitUserClientKind;
    const auto client = profile == ServiceKind::Baseband
                            ? Client::Baseband
                        : profile == ServiceKind::SerialMultiplexer
                            ? Client::SerialMultiplexer
                            : Client::IpAppender;
    state.iokit_services.emplace(object,
        KernelSharedState::IOKitService {
            std::string { class_name },
            { "IOService" }, { }, { }, 0, client });
    return object;
}

std::optional<MethodResult> dispatch_connect_method(KernelSharedState& state,
    const ProcessContext& process, std::uint32_t connection_object,
    std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity,
    std::uint32_t inband_output_capacity)
{
    constexpr std::uint64_t nanoseconds_per_second = 1'000'000'000ULL;
    constexpr std::uint64_t nanoseconds_per_microsecond = 1'000ULL;

    std::lock_guard lock { state.mach_mutex };
    const auto connection = state.iokit_connections.find(connection_object);
    if (connection == state.iokit_connections.end() ||
        connection->second.owner_pid != process.pid) {
        return std::nullopt;
    }
    const auto service =
        state.iokit_services.find(connection->second.service_port);
    if (service == state.iokit_services.end()) {
        return std::nullopt;
    }

    if (service->second.class_name == ip_appender_class) {
        return dispatch_ip_appender_method(selector, scalar_input,
            inband_input, scalar_output_capacity, inband_output_capacity);
    }

    if (service->second.class_name == service_class) {
        if (!state.baseband_device_state.available())
            return MethodResult { iokit_abi::no_device, { } };
        return dispatch_control_method(connection->second, selector, scalar_input,
            inband_input, scalar_output_capacity, inband_output_capacity, true);
    }

    if (service->second.user_client_kind !=
        KernelSharedState::IOKitUserClientKind::SerialMultiplexer) {
        return std::nullopt;
    }

    if (selector ==
        static_cast<std::uint32_t>(SerialMultiplexerSelector::Configure)) {
        // The native driver uses these two scalars to tune its physical mux.
        // The virtual baseband transport already owns queueing and framing, but
        // retain the user-client ABI's strict shape instead of treating
        // arbitrary selectors as successful.
        if (scalar_input.size() != 2U || !inband_input.empty() ||
            scalar_output_capacity != 0U || scalar_input[0] == 0U ||
            scalar_input[1] == 0U ||
            scalar_input[0] > std::numeric_limits<std::uint32_t>::max() ||
            scalar_input[1] > std::numeric_limits<std::uint32_t>::max()) {
            return MethodResult { iokit_abi::bad_argument, { } };
        }
        return MethodResult { iokit_abi::success, { } };
    }

    if (selector == static_cast<std::uint32_t>(
                        SerialMultiplexerSelector::SetLinkQualityMetric)) {
        if (scalar_input.size() != 1U || !inband_input.empty() ||
            scalar_output_capacity != 0U) {
            return MethodResult { iokit_abi::bad_argument, { } };
        }
        // The native driver forwards this advisory metric to its physical
        // serial link. The offline transport has no link-quality state to
        // update, but the ABI operation itself still completes successfully.
        return MethodResult { iokit_abi::success, { } };
    }

    if (selector == static_cast<std::uint32_t>(
                        SerialMultiplexerSelector::RestartDormancyCheck)) {
        if (!scalar_input.empty() || !inband_input.empty() ||
            scalar_output_capacity != 0U || inband_output_capacity != 0U) {
            return MethodResult { iokit_abi::bad_argument, { } };
        }
        // The offline transport has no active modem data link whose dormancy
        // timer needs restarting. Complete the native advisory operation.
        return MethodResult { iokit_abi::success, { } };
    }

    if (selector !=
        static_cast<std::uint32_t>(SerialMultiplexerSelector::GetTime))
        return MethodResult { iokit_abi::unsupported, { } };
    if (!scalar_input.empty() || !inband_input.empty())
        return MethodResult { iokit_abi::bad_argument, { } };

    // The selector is shape-overloaded across AppleSerialMultiplexer clients.
    // A command form has no output, while the query form requests a timeval
    // pair. Preserve both firmware-owned contracts without inventing a modem
    // response for the command form.
    if (scalar_output_capacity == 0U)
        return MethodResult { iokit_abi::success, { } };
    if (scalar_output_capacity < 2U)
        return MethodResult { iokit_abi::bad_argument, { } };

    // AppleSerialMultiplexer reports the kernel calendar as a timeval pair.
    // CommCenter converts seconds + microseconds/1000 into its millisecond
    // timeline, so source both fields from the same virtual calendar used by
    // gettimeofday instead of consulting the host clock independently.
    const auto wall_time = state.clock.wall_time();
    const auto seconds = wall_time / nanoseconds_per_second;
    const auto microseconds =
        (wall_time / nanoseconds_per_microsecond) % 1'000'000ULL;
    if (seconds > std::numeric_limits<std::uint32_t>::max())
        return MethodResult { iokit_abi::unsupported, { } };
    return MethodResult { iokit_abi::success, { seconds, microseconds } };
}

MethodResult dispatch_arm64_connect_method_locked(KernelSharedState& state,
    const ProcessContext& process, std::uint32_t connection_object,
    std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity,
    std::uint32_t inband_output_capacity)
{
    const auto connection = state.iokit_connections.find(connection_object);
    if (connection == state.iokit_connections.end() ||
        connection->second.owner_pid != process.pid ||
        connection->second.type != arm64_connection_type) {
        return { iokit_abi::bad_argument, { } };
    }
    if (!state.baseband_device_state.available())
        return { iokit_abi::no_device, { } };
    if (connection->second.service_port != state.baseband_service) {
        const auto service =
            state.iokit_services.find(connection->second.service_port);
        if (service == state.iokit_services.end() ||
            service->second.user_client_kind !=
                KernelSharedState::IOKitUserClientKind::IpAppender)
            return { iokit_abi::bad_argument, { } };
        return dispatch_ip_appender_method(selector, scalar_input, inband_input,
            scalar_output_capacity, inband_output_capacity);
    }
    return dispatch_control_method(connection->second, selector, scalar_input,
        inband_input, scalar_output_capacity, inband_output_capacity, false);
}

} // namespace ilemu::kernel_iokit::baseband
