// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "device_tree.hpp"

#include "../mach/support.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/display_geometry.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "network/wifi_state.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <span>

namespace ilemu::kernel_iokit {
namespace {
    constexpr std::string_view device_tree_plane = "IODeviceTree:";
    constexpr std::size_t property_name_size = 32;
    constexpr std::size_t maximum_tree_size = 4U * 1024U * 1024U;
    constexpr std::size_t maximum_tree_depth = 64;

    using Properties =
        std::map<std::string, KernelSharedState::IOKitRegistryProperty>;

    struct DeviceTreeNode {
        std::string path;
        Properties properties;
        std::size_t parent;
    };

    std::string_view string_bytes(std::span<const std::byte> bytes)
    {
        if (bytes.empty())
            return { };
        const auto text =
            std::string_view { reinterpret_cast<const char*>(bytes.data()),
                bytes.size() };
        return text.substr(0, text.find('\0'));
    }

    std::string_view property_string(
        const Properties& properties, const char* name)
    {
        const auto found = properties.find(name);
        return found == properties.end() ? std::string_view { }
                                         : string_bytes(found->second.value);
    }

    class FlattenedDeviceTree {
    public:
        explicit FlattenedDeviceTree(std::span<const std::byte> bytes)
            : remaining_ { bytes }
        {
        }

        std::vector<DeviceTreeNode> parse(std::string_view expected_model)
        {
            if (!read_node(0, 0) ||
                property_string(nodes_.front().properties, "model") !=
                    expected_model ||
                remaining_.size() >= 16U ||
                std::ranges::any_of(remaining_,
                    [](auto byte) { return byte != std::byte { }; }))
                return { };
            return std::move(nodes_);
        }

    private:
        std::uint32_t read_word(std::size_t offset = 0) const
        {
            return mach_support::read_little_word(remaining_, offset);
        }

        bool read_node(std::size_t parent, std::size_t depth)
        {
            constexpr std::size_t header_size = 8;
            constexpr std::size_t property_header_size =
                property_name_size + 4U;
            if (depth >= maximum_tree_depth || remaining_.size() < header_size)
                return false;
            const auto property_count = read_word();
            const auto child_count = read_word(4U);
            remaining_ = remaining_.subspan(header_size);
            if (property_count > remaining_.size() / property_header_size)
                return false;

            Properties properties;
            for (std::uint32_t index = 0; index < property_count; ++index) {
                if (remaining_.size() < property_header_size)
                    return false;
                const auto key =
                    string_bytes(remaining_.first(property_name_size));
                const auto size =
                    static_cast<std::size_t>(read_word(property_name_size));
                remaining_ = remaining_.subspan(property_header_size);
                if (key.empty() || key.size() == property_name_size ||
                    size > remaining_.size())
                    return false;
                const auto padded_size = (size + 3U) & ~std::size_t { 3 };
                if (padded_size > remaining_.size())
                    return false;
                const auto value = remaining_.first(size);
                const auto [unused, inserted] = properties.emplace(key,
                    KernelSharedState::IOKitRegistryProperty {
                        KernelSharedState::IOKitRegistryProperty::Kind::Data,
                        { value.begin(), value.end() } });
                if (!inserted)
                    return false;
                remaining_ = remaining_.subspan(padded_size);
            }

            const auto name = property_string(properties, "name");
            if (name.empty() ||
                name.find_first_of("/@:") != std::string_view::npos)
                return false;
            std::string path { device_tree_plane };
            if (depth != 0) {
                path = nodes_[parent].path;
                if (!path.ends_with('/'))
                    path += '/';
                path += name;
                if (const auto unit =
                        property_string(properties, "AAPL,unit-string");
                    !unit.empty() &&
                    unit.find_first_of("/@:") == std::string_view::npos) {
                    path += '@';
                    path += unit;
                } else if (const auto reg = properties.find("reg");
                    reg != properties.end() && reg->second.value.size() >= 4U) {
                    std::array<char, 8> unit_buffer;
                    const auto address =
                        mach_support::read_little_word(reg->second.value, 0);
                    const auto formatted = std::to_chars(unit_buffer.data(),
                        unit_buffer.data() + unit_buffer.size(), address, 16);
                    path += '@';
                    path.append(unit_buffer.data(), formatted.ptr);
                }
                properties.erase("AAPL,unit-string");
            } else {
                path += '/';
            }

            const auto node_index = nodes_.size();
            nodes_.push_back(
                { std::move(path), std::move(properties), parent });
            for (std::uint32_t index = 0; index < child_count; ++index) {
                if (!read_node(node_index, depth + 1U))
                    return false;
            }
            return true;
        }

        std::span<const std::byte> remaining_;
        std::vector<DeviceTreeNode> nodes_;
    };

    void publish_chosen_properties(
        const KernelSharedState& state, DeviceTreeNode& node, bool synthetic)
    {
        // Keep loader state private. Only fill slots reserved by this board,
        // using the running virtual hardware even on a restored volume.
        Properties visible;
        visible.insert(node.properties.extract("name"));
        if (node.path == "IODeviceTree:/chosen") {
            const auto publish = [&](const char* key,
                                     std::span<const std::byte> value) {
                if (synthetic) {
                    visible.emplace(key, KernelSharedState::IOKitRegistryProperty {
                        KernelSharedState::IOKitRegistryProperty::Kind::Data,
                        { value.begin(), value.end() } });
                    return;
                }
                auto slot = node.properties.extract(key);
                if (slot.empty() || slot.mapped().value.size() != value.size())
                    return;
                std::ranges::copy(value, slot.mapped().value.begin());
                visible.insert(std::move(slot));
            };
            std::array<std::byte, 4> scale { };
            mach_support::write_little_word(scale, 0,
                display_scale_factor(
                    state.display_geometry, state.user_interface_geometry));
            publish("display-scale", scale);
            publish("unique-chip-id", virtual_chip_id(state));
            publish("mac-address-wifi0", wifi_interface_mac_address);
            // MobileGestalt reads both addresses for UniqueDeviceID. A zero
            // Bluetooth address describes the absent controller.
            publish("mac-address-bluetooth0", std::array<std::byte, 6> { });
        }
        node.properties = std::move(visible);
    }

    bool matches_device_tree_path(
        std::string_view stored, std::string_view requested)
    {
        if (!stored.starts_with(device_tree_plane) ||
            !requested.starts_with(device_tree_plane))
            return false;
        stored.remove_prefix(device_tree_plane.size());
        requested.remove_prefix(device_tree_plane.size());
        while (stored.starts_with('/') && requested.starts_with('/')) {
            stored.remove_prefix(1);
            requested.remove_prefix(1);
            const auto stored_end = stored.find('/');
            const auto requested_end = requested.find('/');
            const auto component = stored.substr(0, stored_end);
            const auto match = requested.substr(0, requested_end);
            if (component != match &&
                component.substr(0, component.find('@')) != match)
                return false;
            if (stored_end == std::string_view::npos ||
                requested_end == std::string_view::npos)
                return stored_end == requested_end;
            stored.remove_prefix(stored_end);
            requested.remove_prefix(requested_end);
        }
        return false;
    }
}

std::vector<std::byte> virtual_chip_id(const KernelSharedState& state)
{
    // The same board has the same eight-byte chip ID on either guest ABI.
    const auto identity = "iLEmu-chip-v1/" + state.device_product_type + "/" +
                          state.device_board_config + "/" +
                          state.device_model_number;
    const auto digest = sha256(std::as_bytes(std::span { identity })).digest;
    return { digest.begin(), digest.begin() + 8 };
}

void publish_firmware_device_tree_locked(
    KernelSharedState& state, const std::filesystem::path& rootfs)
{
    const auto path = rootfs.parent_path() / "firmware" / "DeviceTree.bin";
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    const bool synthetic = error == std::errc::no_such_file_or_directory;
    std::vector<DeviceTreeNode> nodes;
    if (synthetic) {
        // Rootfs-only extractions lack a flattened tree. MobileGestalt
        // still needs the bootloader's display scale on /chosen.
        nodes.push_back({ "IODeviceTree:/", {}, 0 });
        nodes.push_back({ "IODeviceTree:/chosen", {}, 0 });
        nodes.push_back({ "IODeviceTree:/arm-io", {}, 0 });
        // Legacy phone and tablet panels use 163 and 132 points per
        // inch respectively. IOMobileFramebuffer reports physical pixels.
        const auto points_per_inch = state.device_product_type.starts_with("iPad") ? 132U : 163U;
        const auto scale = display_scale_factor(state.display_geometry, state.user_interface_geometry);
        std::vector<std::byte> pitch(4);
        mach_support::write_little_word(pitch, 0, points_per_inch * scale);
        nodes.push_back({ "IODeviceTree:/arm-io/disp0",
            { { "dot-pitch", { KernelSharedState::IOKitRegistryProperty::Kind::Data,
                                  std::move(pitch) } } }, 2 });
        // MobileGestalt expects the product node even when the bootloader
        // has no enclosure color override. Leave the color cells unset.
        using Kind = KernelSharedState::IOKitRegistryProperty::Kind;
        nodes.push_back({ "IODeviceTree:/product",
            { { "device-colors", { Kind::Data, std::vector<std::byte>(16) } },
              { "device-color-policy", { Kind::Data, std::vector<std::byte>(4) } } }, 0 });
    } else {
        if (error || size > maximum_tree_size)
            return;
        std::ifstream stream { path, std::ios::binary };
        std::vector<std::byte> bytes(static_cast<std::size_t>(size));
        if (!stream.read(reinterpret_cast<char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size())))
            return;
        nodes = FlattenedDeviceTree(bytes).parse(state.device_product_type);
    }
    std::vector<std::uint32_t> objects;
    objects.reserve(nodes.size());
    for (auto& node : nodes) {
        if (node.path == "IODeviceTree:/chosen" ||
            node.path.starts_with("IODeviceTree:/chosen/"))
            publish_chosen_properties(state, node, synthetic);
        const auto parent = objects.empty() ? state.iokit_registry_root_object
                                            : objects[node.parent];
        const auto object = state.allocate_mach_object();
        static_cast<void>(state.mach_port_objects.create(object));
        state.mach_queues.try_emplace(object);
        state.iokit_services.emplace(object,
            KernelSharedState::IOKitService { "IOService",
                { "IORegistryEntry", "OSObject" }, std::move(node.properties),
                std::move(node.path), parent });
        objects.push_back(object);
    }
}

std::uint32_t find_registry_path_locked(
    const KernelSharedState& state, std::string_view path)
{
    if (path.empty())
        return 0;
    const auto found =
        std::ranges::find_if(state.iokit_services, [path](const auto& service) {
            const auto& stored = service.second.registry_path;
            return stored == path || matches_device_tree_path(stored, path);
        });
    return found == state.iokit_services.end() ? 0U : found->first;
}

} // namespace ilemu::kernel_iokit
