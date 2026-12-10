/* SPDX-License-Identifier: MPL-2.0 */
// Darwin ARM32 /dev/fsevents device and cloned fileglob ABI, XNU 2050.
#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "support.hpp"
#include "filesystem/fsevent_info.hpp"

namespace ilemu {

namespace {
void publish_record(KernelSharedState& state,
    const std::filesystem::path& rootfs, FseventType type, std::uint32_t pid,
    const std::filesystem::path& source,
    std::optional<std::filesystem::path> destination,
    std::optional<FseventFileInfo> source_info,
    std::optional<FseventFileInfo> destination_info)
{
    const auto guest_path = [&](const std::filesystem::path& host)
        -> std::optional<std::string> {
        const auto relative = host.lexically_normal().lexically_relative(
            rootfs.lexically_normal());
        if (relative.empty() || (!relative.empty() && *relative.begin() == ".."))
            return {};
        const auto path = (std::filesystem::path {"/"} / relative)
            .lexically_normal().generic_string();
        // need_fsevent excludes VT_DEVFS, not journal/log directory names.
        const KernelSharedState::MountEntry* selected = nullptr;
        for (const auto& mount : state.mounts) {
            if ((selected && selected->path.size() >= mount.path.size()) ||
                !path.starts_with(mount.path))
                continue;
            if (mount.path == "/" || path.size() == mount.path.size() ||
                path[mount.path.size()] == '/')
                selected = &mount;
        }
        if (selected && selected->type == "devfs")
            return {};
        return path;
    };
    const auto path = guest_path(source);
    if (!path)
        return;
    FseventRecord event {type, pid, state.clock.now(), {*path, source_info}, {}};
    if (destination) {
        const auto target = guest_path(*destination);
        if (!target)
            return;
        event.destination = FseventPath {*target, destination_info};
    }
    state.fsevents.publish(std::move(event));
    state.note_kernel_event_transition();
}
} // namespace

void publish_fsevent_record(KernelSharedState& state,
    const std::filesystem::path& rootfs, FseventType type, std::uint32_t pid,
    const std::filesystem::path& source,
    std::optional<std::filesystem::path> destination,
    std::optional<FseventFileInfo> source_info,
    std::optional<FseventFileInfo> destination_info)
{
    if (state.fsevents.interested(type))
        publish_record(state, rootfs, type, pid, source, std::move(destination),
            source_info, destination_info);
}

std::optional<FseventFileInfo> CompatibilityKernel::fsevent_file_info(
    const std::filesystem::path& path) const
{
    const auto metadata = query_hfs_metadata(path, false, false, -1,
        hfs::MetadataQueryFields::Stat);
    if (!metadata)
        return {};
    return make_fsevent_file_info(*metadata);
}

void CompatibilityKernel::publish_fsevent(FseventType type,
    const std::filesystem::path& source,
    std::optional<std::filesystem::path> destination,
    std::optional<FseventFileInfo> source_info,
    std::optional<FseventFileInfo> destination_info, std::uint32_t owner)
{
    if (!shared_state_->fsevents.interested(type))
        return;
    if (!source_info)
        source_info = fsevent_file_info(source);
    // Rename destination info describes the replaced vnode, not the vnode
    // found at the destination after the successful rename.
    if (destination && !destination_info && type != FseventType::Rename)
        destination_info = fsevent_file_info(*destination);
    publish_record(*shared_state_, rootfs_, type,
        owner != 0 ? owner : process_.pid, source, std::move(destination),
        source_info, destination_info);
}

bool CompatibilityKernel::ioctl_fsevents(Cpu& cpu, std::uint32_t fd)
{
    const auto descriptor = virtual_descriptors_.find(fd);
    if (descriptor == virtual_descriptors_.end() ||
        (descriptor->second != "fsevents-device" &&
            descriptor->second != "fsevents-stream"))
        return false;
    auto& registers = cpu.registers();
    const auto command = registers[1], address = registers[2];
    // Generic fileglob flags are retained/shared by dup, like other devices.
    if (command == darwin::socket::ioctl_non_block)
        return false;
    if (command == 0x8004667dU) { // FIOASYNC
        const auto enabled = memory_.read32(address);
        if (!enabled)
            bsd_error(cpu, darwin::error::bad_address);
        else {
            file_status_flags_[fd].replace(darwin::open_flag::asynchronous,
                *enabled ? darwin::open_flag::asynchronous : 0);
            bsd_success(cpu, 0);
        }
        return true;
    }
    if (descriptor->second == "fsevents-device") {
        if (command != 0x80107301U && command != 0x80187301U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return true;
        }
        const auto padded = command == 0x80187301U;
        if (address == 0 || !memory_.accessible(address, padded ? 24U : 16U,
                MemoryPermission::Read)) {
            bsd_error(cpu, darwin::error::bad_address);
            return true;
        }
        const auto event_list = memory_.read32(address);
        const auto count = memory_.read32(address + (padded ? 8U : 4U));
        const auto depth = memory_.read32(address + (padded ? 12U : 8U));
        const auto result = memory_.read32(address + (padded ? 16U : 12U));
        if (!event_list || !count || !depth || !result) {
            bsd_error(cpu, darwin::error::bad_address);
            return true;
        }
        if (*count > 4096U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return true;
        }
        const auto actions = *count == 0 ? std::optional {std::vector<std::byte> {}}
            : memory_.read_bytes(*event_list, *count);
        if (!actions || *result == 0 || !memory_.accessible(*result, 4,
                MemoryPermission::Write)) {
            bsd_error(cpu, darwin::error::bad_address);
            return true;
        }
        const auto allocated = allocate_file_descriptor();
        if (!allocated) {
            bsd_error(cpu, darwin::error::too_many_open_files);
            return true;
        }
        auto subscription = shared_state_->fsevents.subscribe(*actions,
            static_cast<std::int32_t>(*depth));
        if (!subscription) {
            bsd_error(cpu, 28); // ENOSPC: XNU MAX_WATCHERS
            return true;
        }
        if (!memory_.write32(*result, *allocated)) {
            bsd_error(cpu, darwin::error::bad_address);
            return true;
        }
        virtual_descriptors_[*allocated] = "fsevents-stream";
        fsevent_descriptors_[*allocated] = std::move(subscription);
        file_status_flags_[*allocated] = darwin::open_flag::read_write;
        descriptor_flags_[*allocated] = 0;
        bsd_success(cpu, 0);
        return true;
    }
    const auto found = fsevent_descriptors_.find(fd);
    if (found == fsevent_descriptors_.end()) {
        bsd_error(cpu, darwin::error::bad_file_descriptor);
        return true;
    }
    switch (command) {
    case 0x20007365U: // FSEVENTS_WANT_COMPACT_EVENTS
        found->second->set_compact();
        bsd_success(cpu, 0);
        break;
    case 0x20007366U: // FSEVENTS_WANT_EXTENDED_INFO
        found->second->set_extended();
        bsd_success(cpu, 0);
        break;
    case 0x40087367U: // FSEVENTS_GET_CURRENT_ID
        if (!memory_.write64(address, found->second->state().current_id))
            bsd_error(cpu, darwin::error::bad_address);
        else
            bsd_success(cpu, 0);
        break;
    case 0x80087364U: // OLD_FSEVENTS_DEVICE_FILTER
    case 0x800c7364U: { // ARM32 padded FSEVENTS_DEVICE_FILTER
        if (address == 0 || !memory_.accessible(address,
                command == 0x80087364U ? 8U : 12U, MemoryPermission::Read)) {
            bsd_error(cpu, darwin::error::bad_address);
            break;
        }
        const auto count = memory_.read32(address);
        const auto devices = memory_.read32(address + 4U);
        if (!count || !devices) {
            bsd_error(cpu, darwin::error::bad_address);
            break;
        }
        if (*count > 256U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            break;
        }
        if (*count != 0 && (*devices == 0 || !memory_.accessible(*devices,
                *count * 4U, MemoryPermission::Read))) {
            bsd_error(cpu, darwin::error::bad_address);
            break;
        }
        std::vector<std::uint32_t> excluded;
        bool valid = true;
        for (std::uint32_t i = 0; i < *count; ++i) {
            const auto device = memory_.read32(*devices + i * 4U);
            if (!device) { valid = false; break; }
            excluded.push_back(*device);
        }
        if (!valid)
            bsd_error(cpu, darwin::error::bad_address);
        else {
            found->second->exclude_devices(std::move(excluded));
            bsd_success(cpu, 0);
        }
        break;
    }
    default:
        bsd_error(cpu, darwin::error::invalid_argument);
        break;
    }
    return true;
}

bool CompatibilityKernel::read_fsevents(Cpu& cpu,
    const std::shared_ptr<FseventRead>& read, std::uint32_t address,
    std::uint32_t size, const std::vector<GuestReadVector>& vectors)
{
    const auto result = read->read(size, [&](std::span<const std::byte> bytes) {
        return GuestReadBuffer {address, vectors}.copy(memory_, bytes);
    });
    if (!result.complete)
        return false;
    if (result.error)
        bsd_error(cpu, result.error);
    else
        bsd_success(cpu, result.count);
    return true;
}

} // namespace ilemu
