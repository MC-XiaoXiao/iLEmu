// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_display.hpp"
#include "../mach/transport/kernel_reply.hpp"
#include "arm64_memory_map.hpp"
#include "connect_method.hpp"
#include "device_tree.hpp"
#include "display/arm64_swap_packet.hpp"
#include "display/arm64_swap_wait.hpp"
#include "display/backlight.hpp"
#include "environment.hpp"
#include "graphics/device_client.hpp"
#include "hid/arm64.hpp"
#include "power.hpp"
#include "seatbelt.hpp"

#include "foundation/address_space64.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/kernel_iokit_baseband.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "mach/device_mig_ids.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <utility>

namespace ilemu::kernel_iokit {
namespace {

    using Message = KernelSharedState::MachMessage;
    using Routine = iokit_abi::Message;
    using UserClient = KernelSharedState::IOKitUserClientKind;
    using Iterator = KernelSharedState::IOKitIterator;
    using mach_support::read_little_word;
    using namespace darwin::mig_wire;

    // LP64 extensions from device.defs (XNU 2782 and later).
    constexpr std::uint32_t properties_bin = 2878;
    constexpr std::uint32_t property_bin = 2879;
    constexpr std::uint32_t matching_service_bin = 2880;
    constexpr std::uint32_t matching_services_bin = 2881;
    constexpr std::uint32_t notification_bin = 2884;
    constexpr std::uint32_t inband_limit = 4096;

    void status_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::uint32_t error)
    {
        const std::array payload { 0U, 1U, error };
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload));
    }

    bool is_complex(const Message& request)
    {
        return (read_little_word(request.bytes, header_bits_offset) &
                   message_complex_bit) != 0;
    }

    bool port_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::uint32_t object,
        std::optional<std::uint32_t> result = { })
    {
        std::array payload { 1U, object, 0U, 0x00110000U, 0U, 1U,
            result.value_or(0) };
        const Message::PortTransfer port { complex_descriptor_base, object,
            std::nullopt, object, xnu::ipc::Right::Send,
            disposition_move_send };
        return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
            std::span { payload }.first(result ? payload.size() : 4U),
            object != 0 ? std::span<const Message::PortTransfer> { &port, 1 }
                        : std::span<const Message::PortTransfer> { },
            { }, true)
            .has_value();
    }

    std::span<const std::byte> inline_argument(
        const Message& message, std::uint32_t maximum)
    {
        using namespace iokit_abi::service_get_matching_service_v1;
        if (message.bytes.size() < matching_offset)
            return { };
        const auto size =
            read_little_word(message.bytes, matching_count_offset);
        if (size == 0 || size > maximum ||
            matching_offset + ((size + 3U) & ~3U) != message.bytes.size())
            return { };
        return std::span { message.bytes }.subspan(matching_offset, size);
    }

    // io_struct_inband_t has a count and data, without the offset
    // or terminating NUL of the legacy MIG c_string argument.
    std::vector<std::byte> binary_matching(std::span<const std::byte> bytes,
        std::size_t offset, std::size_t& next)
    {
        if (offset + word_size > bytes.size())
            return {};
        const auto size = read_little_word(bytes, offset);
        next = offset + word_size + size;
        if (!size || size > inband_limit || size % word_size || next > bytes.size())
            return {};
        return matching_xml(bytes.subspan(offset + word_size, size));
    }

    // The common transport has copied the LP64 descriptor and compacted its
    // 16-byte wire layout to the 12-byte internal layout.
    std::span<const std::byte> matching_dictionary(
        const Message& request, bool out_of_line)
    {
        if (out_of_line) {
            constexpr std::uint32_t size_offset = 48;
            if (request.ool_payloads.size() != 1 ||
                request.bytes.size() != size_offset + word_size)
                return { };
            const auto& payload = request.ool_payloads.front();
            if (payload.descriptor_offset != complex_descriptor_base ||
                payload.bytes.size() !=
                    read_little_word(request.bytes, size_offset))
                return { };
            return payload.bytes;
        }
        return inline_argument(request,
            iokit_abi::service_get_matching_service_v1::maximum_matching_size);
    }

    bool reply_matching_iterator(KernelSharedState& state, Message& request,
        std::uint32_t id, std::deque<std::uint32_t> matches,
        std::optional<std::uint32_t> result, Iterator::Kind kind)
    {
        const auto object = state.allocate_mach_object();
        if (!state.mach_port_objects.create(object)) {
            status_reply(state, request, id, iokit_abi::no_memory);
            return false;
        }
        state.mach_queues.try_emplace(object);
        state.iokit_iterators.emplace(object, Iterator { std::move(matches), kind });
        if (port_reply(state, request, id, object, result))
            return true;
        mach_support::terminate_receive_object_locked(state, object);
        return false;
    }

    void match_services(KernelSharedState& state, Message& request,
        std::uint32_t id, bool out_of_line, bool iterator)
    {
        std::vector<std::byte> converted;
        auto dictionary = matching_dictionary(request, out_of_line);
        if (id == matching_service_bin || id == matching_services_bin) {
            std::size_t next {};
            converted = binary_matching(request.bytes, message_header_size + ndr_record_size, next);
            if (is_complex(request) || next != request.bytes.size())
                return status_reply(state, request, id, darwin::mig::bad_arguments);
            dictionary = converted;
        }
        if (dictionary.empty()) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        auto matching =
            matching_services_locked(state, dictionary, request.sender_pid);
        const auto result =
            out_of_line ? std::optional<std::uint32_t> { iokit_abi::success }
                        : std::nullopt;
        if (!iterator) {
            port_reply(state, request, id,
                matching.empty() ? 0 : matching.front(), result);
            return;
        }
        static_cast<void>(reply_matching_iterator(
            state, request, id, std::move(matching), result,
            Iterator::Kind::Collection));
    }

    std::span<const std::byte> notification_argument(
        std::span<const std::byte> bytes, std::size_t count_offset,
        std::uint32_t limit)
    {
        constexpr std::size_t count_size = 4;
        const auto data_offset = count_offset + count_size;
        if (bytes.size() < data_offset)
            return { };
        const auto count = read_little_word(bytes, count_offset);
        if (count == 0 || count > limit ||
            ((count + 3U) & ~3U) > bytes.size() - data_offset)
            return { };
        const auto result = bytes.subspan(data_offset, count);
        return result.back() == std::byte { } ? result
                                              : std::span<const std::byte> { };
    }

    std::string_view argument_string(std::span<const std::byte> bytes)
    {
        return { reinterpret_cast<const char*>(bytes.data()),
            bytes.size() - 1 };
    }

    template<std::uint32_t reply_offset, std::uint32_t capacity>
    void string_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::string_view value)
    {
        constexpr auto prefix_words =
            (reply_offset - message_header_size) / word_size;
        const auto count = static_cast<std::uint32_t>(value.size() + 1U);
        std::array<std::uint32_t, prefix_words + capacity / word_size> payload {
            0U, 1U, iokit_abi::success, 0U, count
        };
        std::memcpy(payload.data() + prefix_words, value.data(), value.size());
        const auto used_words = prefix_words + ((count + word_size - 1U) / word_size);
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
            state, request, id, std::span { payload }.first(used_words)));
    }

    void object_name(KernelSharedState& state, Message& request,
        std::uint32_t id)
    {
        if (request.bytes.size() != message_header_size || is_complex(request))
            return status_reply(state, request, id, darwin::mig::bad_arguments);

        const auto object = request.destination;
        constexpr auto get_name = xnu::mig::device::id(
            xnu::mig::device::Routine::io_registry_entry_get_name);
        std::string_view name;
        if (object == state.iokit_registry_root_object) {
            name = id == get_name ? "Root" : "IORegistryEntry";
        } else if (const auto service = state.iokit_services.find(object);
            service != state.iokit_services.end()) {
            name = service->second.class_name;
            if (id == get_name) {
                // Registry paths encode the entry as name@location. Nodes
                // without a published name inherit their metaclass name.
                const std::string_view path = service->second.registry_path;
                const auto slash = path.rfind('/');
                if (slash != path.npos) {
                    const auto leaf = path.substr(slash + 1);
                    const auto entry = leaf.substr(0, leaf.find('@'));
                    if (!entry.empty())
                        name = entry;
                }
            }
        } else if (id == get_name) {
            return status_reply(state, request, id, iokit_abi::bad_argument);
        } else if (state.iokit_interest_notifications.contains(object)) {
            name = "IOServiceMessageUserNotification";
        } else if (const auto iterator = state.iokit_iterators.find(object);
            iterator != state.iokit_iterators.end()) {
            name = iterator->second.class_name();
        } else {
            return status_reply(state, request, id, iokit_abi::bad_argument);
        }
        if (name.empty())
            return status_reply(state, request, id, iokit_abi::not_found);
        constexpr auto argument =
            xnu::mig::device::io_object_get_class_arguments[1];
        constexpr auto entry_name =
            xnu::mig::device::io_registry_entry_get_name_arguments[1];
        static_assert(argument.reply_offset == entry_name.reply_offset &&
                      argument.wire_size == entry_name.wire_size);
        string_reply<argument.reply_offset, argument.wire_size>(
            state, request, id, name.substr(0, argument.wire_size - 1U));
    }

    void registry_create_iterator(KernelSharedState& state, Message& request,
        std::uint32_t id)
    {
        constexpr auto plane_arg =
            xnu::mig::device::io_registry_create_iterator_arguments[1];
        const auto bytes = std::span<const std::byte> { request.bytes };
        const auto plane = notification_argument(
            bytes, plane_arg.request_count_offset, plane_arg.wire_size);
        const auto offset = plane_arg.request_offset +
            ((plane.size() + 3U) & ~std::size_t { 3 });
        if (is_complex(request) || plane.empty() || bytes.size() != offset + word_size)
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        const auto name = argument_string(plane);
        const auto options = read_little_word(bytes, offset);
        constexpr std::uint32_t recursive = 1, parents = 2;
        if ((name != "IOService" && name != "IODeviceTree") ||
            (options & ~(recursive | parents)))
            return status_reply(state, request, id, iokit_abi::bad_argument);

        // Snapshot the published tree in depth-first order. The registry
        // root itself has no parents. Issuing entry ports grants neither
        // property access nor permission to open the corresponding clients.
        std::deque<std::uint32_t> entries;
        if (!(options & parents)) {
            std::map<std::uint32_t, std::vector<std::uint32_t>> children;
            const auto root = state.iokit_registry_root_object;
            for (const auto& [object, service] : state.iokit_services) {
                const auto path = std::string_view { service.registry_path };
                const auto separator = path.find(':');
                const auto entry_plane = separator == path.npos
                    ? std::string_view { "IOService" } : path.substr(0, separator);
                if (entry_plane == name && object != root)
                    children[service.parent_object ? service.parent_object : root].push_back(object);
            }
            std::vector<std::uint32_t> pending { root };
            while (!pending.empty()) {
                const auto next = pending.back();
                pending.pop_back();
                if (next != root) {
                    entries.push_back(next);
                    if (!(options & recursive))
                        continue;
                }
                if (const auto it = children.find(next); it != children.end())
                    pending.insert(pending.end(), it->second.rbegin(), it->second.rend());
            }
        }
        reply_matching_iterator(state, request, id, std::move(entries),
            std::nullopt, Iterator::Kind::Collection);
    }

    void registry_parent_iterator(
        KernelSharedState& state, Message& request, std::uint32_t id,
        const KernelSharedState::IOKitService* service)
    {
        constexpr auto plane_argument =
            xnu::mig::device::io_registry_entry_get_parent_iterator_arguments[1];
        const std::span<const std::byte> bytes { request.bytes };
        const auto plane = notification_argument(
            bytes, plane_argument.request_count_offset, plane_argument.wire_size);
        if (is_complex(request) || plane.empty() ||
            bytes.size() != plane_argument.request_offset +
                    ((plane.size() + 3U) & ~std::size_t { 3 })) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const auto name = argument_string(plane);
        if (name != "IOService" && name != "IODeviceTree") {
            port_reply(state, request, id, 0);
            return;
        }
        std::deque<std::uint32_t> parents;
        if (service && service->parent_object != 0 &&
            service->registry_path.starts_with(
                name == "IOService" ? "IOService:" : "IODeviceTree:"))
            parents.push_back(service->parent_object);
        // XNU's IOLinkIterator is an alias for OSCollectionIterator.
        reply_matching_iterator(state, request, id, std::move(parents),
            std::nullopt, Iterator::Kind::Collection);
    }

    void registry_entry_path(KernelSharedState& state, Message& request,
        std::uint32_t id)
    {
        constexpr auto arguments = xnu::mig::device::io_registry_entry_get_path_arguments;
        constexpr auto plane_argument = arguments[1];
        constexpr auto path_argument = arguments[2];
        const auto plane = inline_argument(request, plane_argument.wire_size);
        if (is_complex(request) || plane.empty() || plane.back() != std::byte { }) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }

        std::string_view path;
        if (request.destination == state.iokit_registry_root_object) {
            path = "IOService:/";
        } else if (const auto service = state.iokit_services.find(request.destination);
            service != state.iokit_services.end()) {
            path = service->second.registry_path;
        }
        const auto separator = path.find(':');
        // IORegistryEntry::getPath reserves two bytes from io_string_t.
        if (separator == std::string_view::npos ||
            path.substr(0, separator) != argument_string(plane) ||
            path.size() >= path_argument.wire_size - 2U) {
            status_reply(state, request, id, iokit_abi::bad_argument);
            return;
        }

        string_reply<path_argument.reply_offset, path_argument.wire_size>(
            state, request, id, path);
    }

    void register_interest(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id,
        bool service_plane)
    {
        // Stock 11A470a's io_service_add_interest_notification_64 has one
        // wake port, an inline interest string and packed 64-bit references.
        using namespace iokit_abi::service_interest_notification;
        constexpr auto type_count_offset = 52U;
        const auto wake = request.port_transfers.size() == 1
                              ? &request.port_transfers.front()
                              : nullptr;
        if (!is_complex(request) ||
            read_little_word(request.bytes, complex_descriptor_count_offset) !=
                request_descriptor_count ||
            !wake || wake->descriptor_offset != complex_descriptor_base ||
            wake->right != xnu::ipc::Right::Send ||
            !state.mach_port_objects.contains(wake->object)) {
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        }
        const auto type = notification_argument(
            request.bytes, type_count_offset, maximum_interest_name_size);
        if (type.empty())
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        const auto count_offset =
            type_count_offset + 4U + ((type.size() + 3U) & ~3U);
        const auto count = read_little_word(request.bytes, count_offset);
        if (count > maximum_reference_count ||
            count_offset + 4U + count * sizeof(std::uint64_t) !=
                request.bytes.size())
            return status_reply(state, request, id, darwin::mig::bad_arguments);

        const auto interest = argument_string(type);
        constexpr std::array<std::string_view, 5> supported_interests {
            "IOGeneralInterest", "IOBusyInterest", "IOAppPowerStateInterest",
            "IOConsoleSecurityInterest", "IOPriorityPowerStateInterest"
        };
        if (!service_plane ||
            std::ranges::find(supported_interests, interest) ==
                supported_interests.end())
            return status_reply(state, request, id, iokit_abi::unsupported);

        std::vector<std::uint64_t> references;
        references.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto offset =
                count_offset + 4U + index * sizeof(std::uint64_t);
            const auto low = read_little_word(request.bytes, offset);
            const auto high = read_little_word(request.bytes, offset + 4U);
            references.emplace_back(low | (std::uint64_t { high } << 32U));
        }
        const auto notifier = state.allocate_mach_object();
        if (!state.mach_port_objects.create(notifier))
            return status_reply(state, request, id, iokit_abi::no_memory);
        const auto wake_object = wake->object;
        mach_support::retain_kernel_send_right_locked(state, wake_object);
        state.iokit_interest_notifications.emplace(notifier,
            KernelSharedState::IOKitInterestNotification { process.pid,
                wake_object, std::string { interest }, std::move(references),
                request.destination, true });
        if (!port_reply(state, request, id, notifier))
            mach_support::terminate_receive_object_locked(state, notifier);
    }

    void match_with_notification(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id,
        bool out_of_line)
    {
        // N51 2868/2870 have the same wake capability but 2870 first carries
        // a serialized Mach OOL dictionary descriptor.
        const auto bad_request = [&] {
            status_reply(state, request, id, darwin::mig::bad_arguments);
        };
        const auto port_offset =
            out_of_line ? descriptor_offset(1) : complex_descriptor_base;
        const auto port = std::ranges::find(request.port_transfers, port_offset,
            &Message::PortTransfer::descriptor_offset);
        if (request.port_transfers.size() != 1 ||
            port == request.port_transfers.end() ||
            port->right != xnu::ipc::Right::Send ||
            !state.mach_port_objects.contains(port->object))
            return bad_request();
        const auto wake_object = port->object;
        const std::span<const std::byte> bytes { request.bytes };
        const auto type_offset = out_of_line ? 64U : 52U;
        const auto type = notification_argument(bytes, type_offset, 128);
        if (type.empty())
            return bad_request();
        const auto after_type = type_offset + 4U + ((type.size() + 3U) & ~3U);
        auto refs_offset = after_type + 4U;
        std::span<const std::byte> dictionary;
        std::vector<std::byte> converted;
        if (id == notification_bin) {
            converted = binary_matching(bytes, after_type, refs_offset);
            dictionary = converted;
        } else if (out_of_line) {
            if (request.ool_payloads.size() != 1 ||
                bytes.size() < refs_offset ||
                request.ool_payloads.front().descriptor_offset !=
                    complex_descriptor_base)
                return bad_request();
            dictionary = request.ool_payloads.front().bytes;
            if (read_little_word(bytes, after_type) != dictionary.size())
                return bad_request();
        } else {
            dictionary = notification_argument(bytes, after_type + 4U, 512);
            refs_offset += 4U + ((dictionary.size() + 3U) & ~3U);
        }
        if (refs_offset + word_size > bytes.size())
            return bad_request();
        const auto refs = read_little_word(bytes, refs_offset);
        if (dictionary.empty() || refs > 8 ||
            refs_offset + 4U + 8U * refs != bytes.size())
            return bad_request();
        std::string notification { reinterpret_cast<const char*>(type.data()),
            type.size() - 1 };
        const bool initial_matches = notification == "IOServicePublish" ||
                                     notification == "IOServiceFirstPublish" ||
                                     notification == "IOServiceMatched" ||
                                     notification == "IOServiceFirstMatch";
        auto matching = initial_matches ? matching_services_locked(
                                              state, dictionary, process.pid)
                                        : std::deque<std::uint32_t> { };
        std::vector<std::byte> serialized(dictionary.begin(), dictionary.end());
        const auto result =
            out_of_line ? std::optional<std::uint32_t> { iokit_abi::success }
                        : std::nullopt;
        if (reply_matching_iterator(
                state, request, id, std::move(matching), result,
                Iterator::Kind::MatchingNotification)) {
            state.iokit_notifications.push_back({ process.pid, wake_object,
                std::move(notification), std::move(serialized) });
        }
    }

    void registry_entry_from_path(
        KernelSharedState& state, Message& request, std::uint32_t id)
    {
        constexpr auto path_argument =
            xnu::mig::device::io_registry_entry_from_path_arguments[1];
        const std::span<const std::byte> bytes { request.bytes };
        const auto path = notification_argument(
            bytes, path_argument.request_count_offset, path_argument.wire_size);
        if ((read_little_word(bytes, header_bits_offset) &
                message_complex_bit) != 0 ||
            path.empty() ||
            path_argument.request_offset + ((path.size() + 3U) & ~3U) !=
                bytes.size()) {
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        }
        if (request.destination != mach_task_identity::initial_io_master_name)
            return status_reply(state, request, id, iokit_abi::not_privileged);

        const auto name = argument_string(path);
        if (name == "IOService:/") {
            static_cast<void>(
                port_reply(state, request, id, state.iokit_registry_root_object));
            return;
        }
        auto object = find_registry_path_locked(state, name);
        if (object == 0 && name == power_root_path)
            object = ensure_power_root_service_locked(state);
        else if (object == 0) {
            static_cast<void>(
                matching_services_locked(state, path, request.sender_pid));
            object = find_registry_path_locked(state, name);
        }
        static_cast<void>(port_reply(state, request, id, object));
    }

    UserClient connection_kind(KernelSharedState& state,
        const ProcessContext& process, std::uint32_t object)
    {
        const auto connection = state.iokit_connections.find(object);
        if (connection == state.iokit_connections.end() ||
            connection->second.owner_pid != process.pid)
            return UserClient::None;
        const auto service =
            state.iokit_services.find(connection->second.service_port);
        return service == state.iokit_services.end()
                   ? UserClient::None
                   : service->second.user_client_kind;
    }

    bool is_hid_event_client(UserClient kind)
    {
        return kind == UserClient::HidEventService ||
               kind == UserClient::AmbientLightHid;
    }

    bool is_baseband_client(UserClient kind)
    {
        return kind == UserClient::Baseband || kind == UserClient::IpAppender;
    }

    bool handles_client(const KernelSharedState& state, UserClient kind)
    {
        return kind == UserClient::Display ||
               is_baseband_client(kind) ||
               is_hid_event_client(kind) ||
               kind == UserClient::PowerRoot ||
               kind == UserClient::NetworkStack ||
               kind == UserClient::AppleKeyStore ||
               kind == UserClient::AesAccelerator ||
               (kind == UserClient::CoreSurface && state.arm64_display) ||
               (kind == UserClient::GraphicsAccelerator &&
                   state.graphics_accelerator ==
                       GraphicsAcceleratorKind::PowerVrG6430);
    }

    std::uint32_t link_accelerator_client(KernelSharedState& state,
        const ProcessContext& process, const Message& request)
    {
        constexpr auto request_size = complex_descriptor_base + descriptor_size;
        if (request.bytes.size() != request_size ||
            (read_little_word(request.bytes, header_bits_offset) &
                message_complex_bit) == 0 ||
            read_little_word(request.bytes, complex_descriptor_count_offset) !=
                1 ||
            request.port_transfers.size() != 1 ||
            request.port_transfers.front().descriptor_offset !=
                complex_descriptor_base)
            return darwin::mig::bad_arguments;
        const auto client = request.port_transfers.front().object;
        if (!seatbelt::can_use_locked(state, process.pid, client))
            return iokit_abi::not_permitted;
        return graphics::link_arm64_accelerator_client_locked(
            state, request.destination, client);
    }

    void accelerator_memory(AddressSpace64& memory, KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id)
    {
        const auto mapping = decode_arm64_memory_map(request, id);
        if (!mapping)
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        if (mapping->task !=
            mach_task_identity::control_port_locked(state, process))
            return status_reply(state, request, id, iokit_abi::bad_argument);
        if (id == arm64_unmap_memory) {
            return status_reply(state, request, id,
                graphics::unmap_arm64_device_memory_locked(memory, state,
                    request.destination, mapping->type, mapping->address));
        }
        const auto result = graphics::map_arm64_device_memory_locked(memory,
            state, request.destination, mapping->type, mapping->options);
        if (result.status != iokit_abi::success)
            return status_reply(state, request, id, result.status);

        const auto payload = arm64_memory_map_reply(result.address, result.size);
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload));
    }

    void property_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::vector<std::byte> contents)
    {
        const auto size = static_cast<std::uint32_t>(contents.size());
        const std::array payload { 1U, 0U, size,
            ool_descriptor_metadata(false, ool_copy_physical), 0U, 1U, size };
        std::vector<Message::OolPayload> buffers;
        buffers.push_back({ complex_descriptor_base, std::move(contents) });
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
            state, request, id, payload, { }, { }, true, std::move(buffers)));
    }

    void registry_property(KernelSharedState& state, Message& request,
        std::uint32_t id, bool recursively)
    {
        constexpr auto arguments = xnu::mig::device::
            io_registry_entry_get_property_recursively_arguments;
        std::string_view plane;
        std::uint32_t options = 0;
        auto name = inline_argument(request, arguments[2].wire_size);
        if (recursively) {
            const auto plane_bytes = notification_argument(request.bytes,
                arguments[1].request_count_offset, arguments[1].wire_size);
            if (plane_bytes.empty())
                return status_reply(
                    state, request, id, darwin::mig::bad_arguments);
            plane = argument_string(plane_bytes);
            // MIG places a string offset/count pair after each aligned string.
            const auto name_count_offset = arguments[1].request_offset +
                                           ((plane_bytes.size() + 3U) & ~3U) +
                                           4U;
            name = notification_argument(
                request.bytes, name_count_offset, arguments[2].wire_size);
            const auto options_offset =
                name_count_offset + 4U + ((name.size() + 3U) & ~3U);
            if (name.empty() || request.bytes.size() != options_offset + 4U)
                return status_reply(
                    state, request, id, darwin::mig::bad_arguments);
            options = read_little_word(request.bytes, options_offset);
        }
        if (is_complex(request) || name.empty() ||
            name.back() != std::byte { }) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        auto contents = serialize_registry_property_locked(
            state, request.destination, argument_string(name), plane, options, id == property_bin);
        if (contents.empty()) {
            status_reply(state, request, id, iokit_abi::not_found);
            return;
        }

        property_reply(state, request, id, std::move(contents));
    }

    void read_property_bytes(KernelSharedState& state, Message& request,
        std::uint32_t id, bool valid_entry)
    {
        constexpr auto arguments =
            xnu::mig::device::io_registry_entry_get_property_bytes_arguments;
        constexpr auto name_argument = arguments[1];
        constexpr auto data_argument = arguments[2];
        const auto name = notification_argument(request.bytes,
            name_argument.request_count_offset, name_argument.wire_size);
        const auto count_offset = name_argument.request_offset +
                                  ((name.size() + 3U) & ~std::size_t { 3 });
        if (is_complex(request) || name.empty() ||
            request.bytes.size() != count_offset + word_size)
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        if (!valid_entry)
            return status_reply(state, request, id, iokit_abi::bad_argument);

        const auto capacity = std::min(
            read_little_word(request.bytes, count_offset), data_argument.wire_size);
        const auto value = registry_property_bytes_locked(state,
            request.destination, argument_string(name), capacity);
        if (value.status != iokit_abi::success)
            return status_reply(state, request, id, value.status);

        constexpr auto prefix_words =
            (data_argument.reply_offset - message_header_size) / word_size;
        const auto count = static_cast<std::uint32_t>(value.bytes.size());
        std::vector<std::uint32_t> payload(prefix_words + ((count + word_size - 1U) / word_size));
        payload[1] = 1U;
        payload[prefix_words - 1U] = count;
        if (count != 0)
            std::memcpy(payload.data() + prefix_words, value.bytes.data(), count);
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
            state, request, id, payload));
    }

    void property_set_result(KernelSharedState& state, Message& request,
        std::uint32_t id, std::uint32_t result)
    {
        const std::array payload { 0U, 1U, iokit_abi::success, result };
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload));
    }

    void set_registry_properties(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id,
        KernelSharedState::IOKitService& service)
    {
        // 56 bytes on the LP64 wire; the transport compacts its OOL descriptor.
        constexpr auto count_offset = 48U;
        if (!is_complex(request) || request.bytes.size() != count_offset + 4U ||
            read_little_word(request.bytes, complex_descriptor_count_offset) !=
                1 ||
            request.ool_payloads.size() != 1 ||
            request.ool_payloads.front().descriptor_offset !=
                complex_descriptor_base) {
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        }
        const auto& data = request.ool_payloads.front().bytes;
        if (data.size() != read_little_word(request.bytes, count_offset))
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        if (!seatbelt::can_write_locked(state, process.pid)) {
            return property_set_result(
                state, request, id, iokit_abi::not_permitted);
        }
        auto result = iokit_abi::unsupported;
        if (service.properties.contains("backlight-control"))
            result = BacklightControl::set_properties(state, service, data);
        else if (service.user_client_kind == UserClient::AmbientLightHid)
            result =
                environment::set_hid_properties_locked(state, service, data);
        property_set_result(state, request, id, result);
    }

    void conforms_to(KernelSharedState& state, Message& request,
        const KernelSharedState::IOKitService& service, std::uint32_t id)
    {
        const auto bytes = inline_argument(request, 128);
        if (bytes.empty() || bytes.back() != std::byte { }) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const std::string_view name {
            reinterpret_cast<const char*>(bytes.data()), bytes.size() - 1U
        };
        const bool conforms = service.class_name == name ||
                              std::ranges::find(service.conforms_to, name) !=
                                  service.conforms_to.end();
        const std::array payload { 0U, 1U, iokit_abi::success,
            conforms ? 1U : 0U };
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload));
    }

    void register_notification_port(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id)
    {
        constexpr std::size_t native_size = 60;
        constexpr std::size_t type_offset = 48;
        constexpr std::size_t reference_offset = 52;
        if (request.bytes.size() != native_size ||
            request.port_transfers.size() != 1 ||
            request.port_transfers.front().descriptor_offset !=
                complex_descriptor_base ||
            request.port_transfers.front().right != xnu::ipc::Right::Send) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const auto type = read_little_word(request.bytes, type_offset);
        const auto reference = std::uint64_t { read_little_word(
                                   request.bytes, reference_offset) } |
                               (std::uint64_t { read_little_word(
                                    request.bytes, reference_offset + 4U) }
                                   << 32U);
        const auto registered = display::register_notification_port_locked(
            state, process, request.destination,
            request.port_transfers.front().object, type, reference, true);
        status_reply(state, request, id,
            registered ? iokit_abi::success : iokit_abi::bad_argument);
    }

    void open_user_client(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id,
        UserClient kind)
    {
        using namespace iokit_abi::service_open_extended;
        // Stock IOServiceOpen uses a 12-byte task-port and 16-byte OOL
        // descriptor. Copyin compacts the latter before IOKit receives it.
        constexpr auto properties_count_offset = 72U;
        if (request.bytes.size() != properties_count_offset + 4U ||
            !is_complex(request) ||
            read_little_word(request.bytes, complex_descriptor_count_offset) !=
                request_descriptor_count ||
            request.port_transfers.size() != 1 ||
            request.ool_payloads.size() != 1 ||
            request.ool_payloads.front().descriptor_offset !=
                descriptor_offset(1) ||
            request.ool_payloads.front().bytes.size() !=
                read_little_word(request.bytes, properties_count_offset)) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const auto type = read_little_word(request.bytes, connect_type_offset);
        const auto& owner = request.port_transfers.front();
        if (owner.descriptor_offset != complex_descriptor_base ||
            owner.right != xnu::ipc::Right::Send ||
            owner.object !=
                mach_task_identity::control_port_locked(state, process)) {
            port_reply(state, request, id, 0, iokit_abi::bad_argument);
            return;
        }
        if (!handles_client(state, kind) ||
            !request.ool_payloads.front().bytes.empty()) {
            port_reply(state, request, id, 0, iokit_abi::unsupported);
            return;
        }
        // The N51 IONetworkStackUserClient initializer requires the owning
        // task's effective UID to be zero. IOService reports failed
        // initialization as kIOReturnBadArgument.
        if (kind == UserClient::NetworkStack && request.sender_uid != 0) {
            port_reply(state, request, id, 0, iokit_abi::bad_argument);
            return;
        }
        if (!seatbelt::can_open_locked(state, process.pid, kind) ||
            (kind == UserClient::AesAccelerator &&
                !keybag::can_use_backup_key_locked(state, process.pid))) {
            port_reply(state, request, id, 0, iokit_abi::not_permitted);
            return;
        }
        if (is_baseband_client(kind) &&
            !state.baseband_device_state.available()) {
            port_reply(state, request, id, 0, iokit_abi::no_device);
            return;
        }
        // N51 IOSurfaceCreateMachPort opens IOCoreSurfaceRoot with the
        // surface ID as the connection type and transfers the resulting right.
        if (kind == UserClient::CoreSurface && type != 0) {
            auto lease = state.arm64_display->export_surface(process.pid, type);
            if (!lease) {
                port_reply(state, request, id, 0, iokit_abi::not_found);
                return;
            }
            const auto object = mach_support::surface_transport_object_locked(
                state, type, std::move(lease));
            if (object == 0) {
                port_reply(state, request, id, 0, iokit_abi::no_memory);
            } else if (!port_reply(
                           state, request, id, object, iokit_abi::success)) {
                mach_support::release_unreferenced_surface_transport_locked(
                    state, object);
            }
            return;
        }
        if (kind == UserClient::GraphicsAccelerator) {
            if (type != graphics::arm64_gl_context_connection_type &&
                type != graphics::arm64_device_connection_type &&
                type != graphics::arm64_shared_connection_type) {
                port_reply(state, request, id, 0, iokit_abi::unsupported);
                return;
            }
        } else if (is_hid_event_client(kind)) {
            // IOHIDEventServicePlugIn uses either the default connection
            // or the 'HIDD' user client for the native event queue.
            if (type != 0 && type != hid::event_service_client) {
                port_reply(state, request, id, 0, iokit_abi::bad_argument);
                return;
            }
        } else if (type !=
                   (kind == UserClient::Display
                           ? iokit_abi::mobile_framebuffer_service_type
                       : kind == UserClient::PowerRoot
                           ? iokit_abi::power_root_service_type
                       : is_baseband_client(kind)
                           ? baseband::arm64_connection_type
                       : kind == UserClient::NetworkStack
                           ? iokit_abi::network_stack_service_type
                       : kind == UserClient::AppleKeyStore || kind == UserClient::AesAccelerator
                           ? keybag::arm64_connection_type
                           : iokit_abi::core_surface_root_service_type)) {
            port_reply(state, request, id, 0, iokit_abi::bad_argument);
            return;
        }
        const auto object = state.allocate_mach_object();
        if (!state.mach_port_objects.create(object)) {
            port_reply(state, request, id, 0, iokit_abi::no_memory);
            return;
        }
        state.mach_queues.try_emplace(object);
        state.iokit_connections.emplace(
            object, KernelSharedState::IOKitConnection {
                        request.destination, process.pid, type });
        if (kind == UserClient::Display)
            display::open_connection_locked(state, object, type);
        if (!port_reply(state, request, id, object, iokit_abi::success))
            mach_support::terminate_receive_object_locked(state, object);
    }

    std::optional<std::uint32_t> wait_framebuffer_swap(
        const KernelSharedState& state, const ConnectMethodCodec::Request& request)
    {
        if (request.scalar_input_count != 3 || !request.inband_input.empty() ||
            request.scalar_output_capacity != 0)
            return iokit_abi::bad_argument;
        const auto token = static_cast<std::uint32_t>(request.scalar_input[0]);
        const auto flags = static_cast<std::uint32_t>(request.scalar_input[1]);
        constexpr std::uint32_t nonblocking = 0x80000000U;
        const bool poll = (flags & nonblocking) != 0;
        const auto mode = flags & ~nonblocking;
        switch (mode) {
        case 0: // Wait until the specified swap has left scanout.
        case 1: // Wait for the specified submitted swap.
        case 2: { // Drain all submitted swaps.
            using Kind = Arm64DisplayResources::SwapWaitKind;
            if (!display::arm64_swap_wait_pending_locked(
                    state, static_cast<Kind>(mode), token))
                return iokit_abi::success;
            return poll ? std::optional { iokit_abi::busy } : std::nullopt;
        }
        case 3:
        case 4: {
            // The N51 driver checks the panel power state after any active
            // power transition. This device commits power updates inline.
            const auto power = state.requested_display_power_state.value_or(1U);
            const bool available = power != std::numeric_limits<std::uint32_t>::max();
            if (available == (mode == 3))
                return iokit_abi::success;
            return poll ? iokit_abi::busy : iokit_abi::bad_argument;
        }
        default:
            return iokit_abi::unsupported;
        }
    }

    std::optional<display::MethodResult> framebuffer_method(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection, const ConnectMethodCodec::Request& request)
    {
        using Selector = iokit_abi::MobileFramebufferSelector;
        const auto no_inputs =
            request.scalar_input_count == 0 && request.inband_input.empty();
        const auto error = [](std::uint32_t value) {
            return display::MethodResult { value, { }, { } };
        };
        // IOMobileFramebufferGetID reads one scalar from selector 7. The
        // virtual panel's service object is stable across connections.
        constexpr std::uint32_t get_display_id = 7;
        if (request.selector == get_display_id) {
            if (!no_inputs || request.scalar_output_capacity < 1)
                return error(iokit_abi::bad_argument);
            return display::MethodResult { iokit_abi::success,
                { state.iokit_connections.at(connection).service_port }, { } };
        }
        switch (static_cast<Selector>(request.selector)) {
        case Selector::GetLayerDefaultSurface:
            if (!no_inputs || request.scalar_output_capacity < 1)
                return error(iokit_abi::bad_argument);
            if (!state.arm64_display->allocate_default_surface())
                return error(iokit_abi::no_memory);
            return display::MethodResult { iokit_abi::success,
                { iokit_abi::mobile_framebuffer_default_surface_id }, { } };
        case Selector::SwapBegin: {
            if (!no_inputs || request.scalar_output_capacity < 1)
                return error(iokit_abi::bad_argument);
            const auto token = state.arm64_display->next_swap_token();
            auto& swap = state.iokit_display_connections[connection];
            swap.signaled_swap_layers = 0;
            if (std::exchange(swap.pending_swap_token, token) != 0)
                display::complete_arm64_swap_waits_locked(state);
            return display::MethodResult { iokit_abi::success, { token }, { } };
        }
        case Selector::SwapEnd: {
            constexpr auto packed_swap_size = display::scanout_size;
            constexpr std::size_t swap_token_offset = 0x18;
            // The extended LP64 layout adds timestamp data before the
            // token and layers. The scanout fields retain their offsets
            // relative to the end of the packet in both layouts.
            auto packet = std::span<const std::byte> { request.inband_input };
            if (state.darwin_version >= DarwinGeneration::Ios8 && packet.size() == 0x1c0)
                packet = packet.last(packed_swap_size);
            if (packet.size() == display::extended_three_plane_size)
                packet = packet.first(display::three_plane_size);
            const bool three_plane = state.darwin_version >= DarwinGeneration::Ios9 &&
                packet.size() == display::three_plane_size;
            const auto current =
                state.iokit_display_connections.find(connection);
            if (request.scalar_input_count != 0 ||
                (!three_plane && packet.size() != packed_swap_size) ||
                current == state.iokit_display_connections.end() ||
                current->second.pending_swap_token == 0 ||
                read_little_word(packet, swap_token_offset) !=
                    current->second.pending_swap_token)
                return error(iokit_abi::bad_argument);
            const auto result = state.arm64_display->submit_swap(
                process.pid, connection, packet, current->second.signaled_swap_layers);
            if (result == iokit_abi::success) {
                current->second.pending_swap_token = 0;
                current->second.signaled_swap_layers = 0;
                display::complete_arm64_swap_waits_locked(state);
            }
            return error(result);
        }
        case Selector::SwapSignal:
            if (request.scalar_input_count != 2 || !request.inband_input.empty() ||
                request.scalar_output_capacity != 0 || request.inband_output_capacity != 0 ||
                request.scalar_input[0] > std::numeric_limits<std::uint32_t>::max() ||
                request.scalar_input[1] > std::numeric_limits<std::uint32_t>::max()) {
                return error(iokit_abi::bad_argument);
            }
            return error(display::signal_arm64_swap_locked(state,
                state.iokit_connections.at(connection).service_port,
                static_cast<std::uint32_t>(request.scalar_input[0]),
                static_cast<std::uint32_t>(request.scalar_input[1])));
        case Selector::GetDotPitch: {
            if (!no_inputs || request.scalar_output_capacity < 1)
                return error(iokit_abi::bad_argument);
            const auto provider = find_registry_path_locked(
                state, "IODeviceTree:/arm-io/disp0");
            if (provider == 0)
                return error(iokit_abi::not_found);
            const auto& properties = state.iokit_services.at(provider).properties;
            const auto pitch = properties.find("dot-pitch");
            if (pitch == properties.end() || pitch->second.value.size() != 4)
                return error(iokit_abi::not_found);
            return display::MethodResult { iokit_abi::success,
                { read_little_word(pitch->second.value, 0) }, { } };
        }
        default:
            return std::nullopt;
        }
    }

    void user_client_method(AddressSpace64& memory, KernelSharedState& state,
        const ProcessContext& process, Message& message, std::uint32_t id,
        UserClient kind, std::uint32_t transferred_surface = 0)
    {
        std::uint32_t error = 0;
        auto request = ConnectMethodCodec::decode(
            message.bytes, state.darwin_version, error);
        if (!request || !request->profile.wide) {
            status_reply(state, message, id, darwin::mig::bad_arguments);
            return;
        }
        const auto& input = request->out_of_line_input;
        const auto& output = request->out_of_line_output;
        if (is_baseband_client(kind) &&
            (input.address != 0 || output.address != 0)) {
            status_reply(state, message, id, iokit_abi::ipc_error);
            return;
        }
        if ((kind == UserClient::AppleKeyStore || kind == UserClient::AesAccelerator) &&
            (input.address != 0 || input.size != 0 ||
                output.address != 0 || output.size != 0)) {
            status_reply(state, message, id, iokit_abi::bad_argument);
            return;
        }
        // CopyValue rounds its output buffer up to 4 KiB and retries on
        // kIOReturnNoSpace. Larger values travel out of line in both
        // directions.
        const bool surface_values =
            kind == UserClient::CoreSurface && transferred_surface == 0 &&
            request->selector >= 9 && request->selector <= 13;
        const auto maximum =
            surface_values ? Arm64DisplayResources::maximum_value_bytes
                           : iokit_abi::connect_method::maximum_inband_size;
        if (input.address != 0) {
            if (!request->inband_input.empty() || input.size > maximum) {
                status_reply(state, message, id, iokit_abi::ipc_error);
                return;
            }
            request->inband_input.resize(static_cast<std::size_t>(input.size));
            if (!memory.copy_out(input.address, request->inband_input)) {
                status_reply(state, message, id, iokit_abi::ipc_error);
                return;
            }
        }
        const auto scalars = std::span { request->scalar_input }.first(
            request->scalar_input_count);
        const auto output_capacity =
            output.address != 0
                ? static_cast<std::uint32_t>(
                      std::min<std::uint64_t>(output.size, maximum))
                : request->inband_output_capacity;
        if (output.address != 0 &&
            !memory.accessible(
                output.address, output_capacity, MemoryPermission::Write)) {
            status_reply(state, message, id, iokit_abi::ipc_error);
            return;
        }
        std::optional<display::MethodResult> result;
        if (transferred_surface != 0) {
            // LookupFromMachPort uses method 0 on the transferred object,
            // but its returned reference belongs to the caller's root client.
            const auto client = std::ranges::find_if(
                state.iokit_connections, [&](const auto& entry) {
                    return connection_kind(state, process, entry.first) ==
                           UserClient::CoreSurface;
                });
            if (request->selector != 0 || !scalars.empty() ||
                !request->inband_input.empty() ||
                client == state.iokit_connections.end()) {
                status_reply(state, message, id, iokit_abi::bad_argument);
                return;
            }
            result = state.arm64_display->import_surface(memory, process.pid,
                client->first, transferred_surface, output_capacity);
        } else if (kind == UserClient::CoreSurface) {
            result = state.arm64_display->surface_method(memory, process.pid,
                message.destination, request->selector, scalars,
                request->inband_input, request->scalar_output_capacity,
                output_capacity);
        } else if (is_hid_event_client(kind)) {
            auto hid_result =
                hid::arm64_method_locked(state, message.destination,
                    request->selector, scalars, request->inband_input,
                    request->scalar_output_capacity);
            result = display::MethodResult { hid_result.return_code,
                std::move(hid_result.scalar_output),
                std::move(hid_result.inband_output) };
        } else if (is_baseband_client(kind)) {
            auto control = baseband::dispatch_arm64_connect_method_locked(
                state, process, message.destination, request->selector,
                scalars, request->inband_input, request->scalar_output_capacity,
                output_capacity);
            result = display::MethodResult { control.return_code,
                std::move(control.scalar_output),
                std::move(control.inband_output) };
        } else if (kind == UserClient::AesAccelerator) {
            auto method = keybag::dispatch_arm64_aes_method_locked(memory, state, process.pid,
                request->selector, scalars, request->inband_input,
                request->scalar_output_capacity, output_capacity);
            result = display::MethodResult { method.return_code, {}, std::move(method.inband_output) };
        } else if (kind == UserClient::AppleKeyStore) {
            auto method = keybag::dispatch_connect_method_locked(state, process,
                message.destination, request->selector, scalars, request->inband_input,
                request->scalar_output_capacity, output_capacity);
            if (method)
                result = display::MethodResult { method->return_code,
                    std::move(method->scalar_output), std::move(method->inband_output) };
        } else if (kind == UserClient::GraphicsAccelerator) {
            const auto type = state.iokit_connections.at(message.destination).type;
            const bool acquires_gpu_resources =
                (type == graphics::arm64_gl_context_connection_type && request->selector == 2) ||
                (type == graphics::arm64_shared_connection_type && request->selector == 0);
            if (acquires_gpu_resources && process.execution_policy->gpu_denied()) {
                status_reply(state, message, id, iokit_abi::not_permitted);
                return;
            }
            auto device_result = graphics::dispatch_arm64_device_method_locked(
                memory, state, message.destination, request->selector, scalars,
                request->inband_input, request->scalar_output_capacity,
                output_capacity);
            result = display::MethodResult { device_result.return_code,
                std::move(device_result.scalar_output),
                std::move(device_result.inband_output) };
        } else if (kind == UserClient::Display) {
            const auto main =
                state.iokit_connections.at(message.destination).service_port ==
                state.mobile_framebuffer_service;
            constexpr auto swap_wait = static_cast<std::uint32_t>(
                iokit_abi::MobileFramebufferSelector::SwapWait);
            if (main && state.arm64_display && request->selector == swap_wait) {
                const auto status = wait_framebuffer_swap(state, *request);
                if (!status) {
                    const auto mode = static_cast<Arm64DisplayResources::SwapWaitKind>(
                        static_cast<std::uint32_t>(request->scalar_input[1]));
                    display::defer_arm64_swap_wait_locked(state, message,
                        static_cast<std::uint32_t>(request->scalar_input[0]),
                        mode,
                        static_cast<std::uint32_t>(request->scalar_input[2]));
                    return;
                }
                result = display::MethodResult { *status, { }, { } };
            } else if (main && state.arm64_display) {
                result = framebuffer_method(
                    state, process, message.destination, *request);
            }
            if (!result)
                result = display::dispatch_connect_method_locked(state, process,
                    message.destination, request->selector, scalars,
                    request->inband_input, request->scalar_output_capacity,
                    output_capacity);
        }
        if (!result) {
            status_reply(state, message, id, iokit_abi::unsupported);
            return;
        }
        ConnectMethodCodec::Result reply { result->return_code,
            result->scalar_output, result->inband_output };
        std::uint64_t copied = 0;
        if (output.address != 0 && reply.return_code == iokit_abi::success) {
            if (reply.inband_output.size() > output.size ||
                !memory.copy_to_user(output.address, reply.inband_output)) {
                status_reply(state, message, id, iokit_abi::ipc_error);
                return;
            }
            copied = reply.inband_output.size();
            reply.inband_output.clear();
        }
        const auto payload = ConnectMethodCodec::encode_reply_payload(
            reply, request->profile, copied);
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, message, id, payload));
    }

} // namespace

bool dispatch_arm64_display_locked(AddressSpace64& memory,
    KernelSharedState& state, const ProcessContext& process,
    KernelSharedState::MachMessage& request)
{
    namespace device_mig = xnu::mig::device;
    constexpr std::uint32_t matching_service_ool = 2874;
    constexpr std::uint32_t io_server_version = 2877;
    constexpr std::uint32_t set_notification_port_lp64 = 2867;
    constexpr std::uint32_t matching_notification_lp64 = 2868;
    constexpr std::uint32_t interest_notification_lp64 = 2869;
    constexpr std::uint32_t matching_notification_ool_lp64 = 2870;
    const auto id = read_little_word(request.bytes, header_identifier_offset);
    const auto object = request.destination;
    if (id == device_mig::id(device_mig::Routine::io_object_get_class) ||
        id == device_mig::id(device_mig::Routine::io_registry_entry_get_name)) {
        object_name(state, request, id);
        return true;
    }
    constexpr auto all_properties =
        device_mig::id(device_mig::Routine::io_registry_entry_get_properties);
    constexpr auto property_bytes =
        device_mig::id(device_mig::Routine::io_registry_entry_get_property_bytes);
    constexpr auto options_object = mach_task_identity::initial_io_registry_options_name;
    if (id >= properties_bin && id <= notification_bin &&
        state.darwin_version < DarwinGeneration::Ios8)
        return false;
    const bool read_all = id == all_properties || id == properties_bin;
    const bool registry_entry = (seatbelt::reads_properties(id) || read_all || id == property_bin) &&
        (state.iokit_services.contains(object) ||
            object == state.iokit_registry_root_object ||
            ((read_all || id == property_bytes || id == property_bin) && object == options_object));
    const bool connection = state.iokit_connections.contains(object);
    if (registry_entry && !seatbelt::can_read_locked(state, process.pid)) {
        status_reply(state, request, id, iokit_abi::not_permitted);
        return true;
    }
    if (read_all) {
        if (request.bytes.size() != message_header_size || is_complex(request)) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
        } else if (auto properties =
                       serialize_registry_properties_locked(state, object, options_object, id == properties_bin)) {
            property_reply(state, request, id, std::move(properties->bytes));
        } else {
            status_reply(state, request, id, iokit_abi::bad_argument);
        }
        return true;
    }
    if (id == property_bytes) {
        read_property_bytes(state, request, id, registry_entry);
        return true;
    }
    if (id == device_mig::id(device_mig::Routine::io_registry_entry_get_path)) {
        registry_entry_path(state, request, id);
        return true;
    }
    if (id == device_mig::id(device_mig::Routine::io_connect_set_properties) &&
        connection && !seatbelt::can_write_locked(state, process.pid)) {
        property_set_result(state, request, id, iokit_abi::not_permitted);
        return true;
    }
    if (seatbelt::uses_connection(id) &&
        (connection ||
            state.surface_transport_port_surfaces.contains(object)) &&
        !seatbelt::can_use_locked(state, process.pid, object)) {
        status_reply(state, request, id, iokit_abi::not_permitted);
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::RegistryEntryFromPath) &&
        (object == mach_task_identity::initial_io_master_name ||
            state.iokit_services.contains(object))) {
        registry_entry_from_path(state, request, id);
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::RegistryGetRootEntry) &&
        (object == mach_task_identity::initial_io_master_name ||
            state.iokit_services.contains(object))) {
        if (request.bytes.size() != message_header_size || is_complex(request))
            status_reply(state, request, id, darwin::mig::bad_arguments);
        else if (object != mach_task_identity::initial_io_master_name)
            status_reply(state, request, id, iokit_abi::not_privileged);
        else
            port_reply(state, request, id, state.iokit_registry_root_object);
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::ConnectMethod) &&
        state.arm64_display) {
        const auto transfer =
            state.surface_transport_port_surfaces.find(object);
        if (transfer != state.surface_transport_port_surfaces.end()) {
            user_client_method(memory, state, process, request, id,
                UserClient::CoreSurface, transfer->second);
            return true;
        }
    }
    if (object == mach_task_identity::initial_io_master_name) {
        switch (id) {
        case device_mig::id(device_mig::Routine::io_registry_create_iterator):
            registry_create_iterator(state, request, id);
            return true;
        case io_server_version: {
            if (state.darwin_version < DarwinGeneration::Ios8)
                return false;
            if (request.bytes.size() != message_header_size || is_complex(request)) {
                status_reply(state, request, id, darwin::mig::bad_arguments);
                return true;
            }
            // device.defs returns IOKIT_SERVER_VERSION as a packed uint64_t.
            const auto version = state.darwin_version >= DarwinGeneration::Ios9
                ? 20150715U : 20140421U;
            static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(state, request,
                id, std::array { 0U, 1U, iokit_abi::success, version, 0U }));
            return true;
        }
        case notification_bin:
        case matching_notification_lp64:
        case matching_notification_ool_lp64:
            match_with_notification(state, process, request, id,
                id == matching_notification_ool_lp64);
            return true;
        case static_cast<std::uint32_t>(
            Routine::ServiceGetMatchingServiceAfterVariableOutput):
        case matching_service_bin:
        case matching_service_ool:
            match_services(
                state, request, id, id == matching_service_ool, false);
            return true;
        case matching_services_bin:
        case static_cast<std::uint32_t>(Routine::ServiceGetMatchingServices):
        case device_mig::id(
            device_mig::Routine::io_service_get_matching_services_ool):
            match_services(state, request, id,
                id == device_mig::id(device_mig::Routine::io_service_get_matching_services_ool),
                true);
            return true;
        }
    }
    constexpr auto is_valid =
        device_mig::id(device_mig::Routine::io_iterator_is_valid);
    if (id == static_cast<std::uint32_t>(Routine::IteratorNext) ||
        id == is_valid) {
        const auto iterator = state.iokit_iterators.find(object);
        if (request.bytes.size() != message_header_size ||
            is_complex(request)) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
        } else if (iterator == state.iokit_iterators.end()) {
            status_reply(state, request, id, iokit_abi::bad_argument);
        } else if (id == is_valid) {
            // Each iterator owns its snapshot. Consuming the last element
            // exhausts it without invalidating the collection.
            static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(state,
                request, id, std::array { 0U, 1U, iokit_abi::success, 1U }));
        } else if (iterator->second.pending.empty()) {
            port_reply(state, request, id, 0);
        } else if (port_reply(state, request, id, iterator->second.pending.front())) {
            iterator->second.pending.pop_front();
        }
        return true;
    }
    constexpr auto property =
        static_cast<std::uint32_t>(Routine::RegistryEntryGetProperty);
    constexpr auto recursive_property = device_mig::id(
        device_mig::Routine::io_registry_entry_get_property_recursively);
    const auto service = state.iokit_services.find(object);
    if (id == device_mig::id(
                  device_mig::Routine::io_registry_entry_get_parent_iterator) &&
        (service != state.iokit_services.end() ||
            object == state.iokit_registry_root_object)) {
        registry_parent_iterator(state, request, id,
            service == state.iokit_services.end() ? nullptr : &service->second);
        return true;
    }
    const bool service_plane = object == state.iokit_registry_root_object ||
        (service != state.iokit_services.end() &&
            !service->second.registry_path.starts_with("IODeviceTree:"));
    const bool includes_state =
        id == device_mig::id(device_mig::Routine::io_service_get_state);
    const bool wait_for_quiet =
        id == device_mig::id(device_mig::Routine::io_service_wait_quiet);
    if (id == static_cast<std::uint32_t>(Routine::ServiceGetBusyState) ||
        includes_state || wait_for_quiet) {
        constexpr auto timeout = device_mig::io_service_wait_quiet_arguments[1];
        const auto request_size = wait_for_quiet
            ? timeout.request_offset + timeout.wire_size
            : message_header_size;
        if (request.bytes.size() != request_size || is_complex(request))
            status_reply(state, request, id, darwin::mig::bad_arguments);
        else if (!service_plane)
            status_reply(state, request, id, iokit_abi::bad_argument);
        else if (wait_for_quiet) {
            // IOService publication and matching complete synchronously.
            status_reply(state, request, id, iokit_abi::success);
        } else {
            // Registry publication here completes synchronously, so there is
            // no outstanding match work or initial busy-state transition.
            const std::array busy { 0U, 1U, iokit_abi::success,
                iokit_abi::service_busy_state_quiet };
            // N51's two BusyState wrappers call io_service_get_state, with
            // the 64-bit state and time words packed at four-byte alignment.
            const std::array state_and_time { 0U, 1U, iokit_abi::success,
                iokit_abi::published_service_state, 0U,
                iokit_abi::service_busy_state_quiet, 0U, 0U };
            static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
                state, request, id,
                includes_state ? std::span<const std::uint32_t> { state_and_time }
                               : std::span<const std::uint32_t> { busy }));
        }
        return true;
    }
    if (id == interest_notification_lp64 &&
        (object == state.iokit_registry_root_object ||
            service != state.iokit_services.end())) {
        register_interest(state, process, request, id, service_plane);
        return true;
    }
    if ((id == property || id == recursive_property || id == property_bin) &&
        registry_entry) {
        registry_property(state, request, id, id != property);
        return true;
    }
    if (service != state.iokit_services.end()) {
        if (id == device_mig::id(device_mig::Routine::io_object_conforms_to)) {
            conforms_to(state, request, service->second, id);
            return true;
        }
        if (id ==
            static_cast<std::uint32_t>(Routine::RegistryEntrySetProperties)) {
            set_registry_properties(
                state, process, request, id, service->second);
            return true;
        }
        if (id == static_cast<std::uint32_t>(Routine::RegistryEntryGetId)) {
            if (request.bytes.size() == message_header_size) {
                const std::array payload { 0U, 1U, iokit_abi::success, object,
                    0U };
                static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
                    state, request, id, payload));
            } else {
                status_reply(state, request, id, darwin::mig::bad_arguments);
            }
            return true;
        }
        const auto kind = service->second.user_client_kind;
        if (id == static_cast<std::uint32_t>(Routine::ServiceOpenExtended)) {
            open_user_client(state, process, request, id, kind);
            return true;
        }
    }
    const auto kind = connection_kind(state, process, object);
    if (!handles_client(state, kind))
        return false;
    if (is_hid_event_client(kind) &&
        hid::dispatch_arm64_request_locked(memory, state, process, request, id))
        return true;
    if (id == set_notification_port_lp64) {
        if (kind == UserClient::Display)
            register_notification_port(state, process, request, id);
        else
            status_reply(state, request, id, iokit_abi::unsupported);
        return true;
    }
    if (kind == UserClient::GraphicsAccelerator &&
        (id == arm64_map_memory || id == arm64_unmap_memory)) {
        accelerator_memory(memory, state, process, request, id);
        return true;
    }
    if (kind == UserClient::GraphicsAccelerator &&
        id == device_mig::id(device_mig::Routine::io_connect_add_client)) {
        status_reply(state, request, id,
            link_accelerator_client(state, process, request));
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::ConnectMethod)) {
        user_client_method(memory, state, process, request, id, kind);
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::ServiceClose)) {
        if (is_baseband_client(kind) || kind == UserClient::NetworkStack ||
            kind == UserClient::AppleKeyStore || kind == UserClient::AesAccelerator) {
            if (request.bytes.size() != message_header_size ||
                is_complex(request)) {
                status_reply(state, request, id, darwin::mig::bad_arguments);
            } else {
                status_reply(state, request, id, iokit_abi::success);
                mach_support::terminate_receive_object_locked(state, object);
            }
            return true;
        }
        if (kind == UserClient::Display)
            display::close_connection_locked(state, object);
        else if (is_hid_event_client(kind))
            hid::close_arm64_connection_locked(memory, state, object);
        else if (kind == UserClient::GraphicsAccelerator)
            graphics::close_arm64_device_locked(memory, state, object);
        else if (kind == UserClient::CoreSurface)
            state.arm64_display->close_surface_client(
                memory, process.pid, object);
        state.iokit_connections.erase(object);
        status_reply(state, request, id, iokit_abi::success);
        return true;
    }
    return false;
}

} // namespace ilemu::kernel_iokit
