// SPDX-License-Identifier: GPL-3.0-or-later

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/filesystem/fsevents.hpp"
#include "bsd/hfs_disk_device.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <bit>
#include <span>
#include <sys/stat.h>
#include <type_traits>

namespace ilemu {
namespace {

    namespace error = darwin::error;
    using bsd::Fsevent;
    using bsd::FseventVnode;
    using bsd::FseventWatch;
    constexpr std::uint32_t clone_watch = 0x80187301U;
    constexpr std::uint32_t device_filter = 0x800c7364U;
    constexpr std::uint32_t compact_events = 0x20007365U;
    constexpr std::uint32_t extended_events = 0x20007366U;
    constexpr std::uint32_t current_event_id = 0x40087367U;
    constexpr std::size_t event_read_minimum = 2048;
    constexpr std::size_t maximum_event_depth = 8192;
    constexpr std::size_t maximum_watchers = 8;
    constexpr std::uint16_t event_done = 0xb33fU;

    template<class Integer>
    void append(std::vector<std::byte>& bytes, Integer value)
    {
        const auto bits = static_cast<std::make_unsigned_t<Integer>>(value);
        for (std::size_t byte = 0; byte < sizeof(value); ++byte)
            bytes.push_back(static_cast<std::byte>(bits >> (byte * 8)));
    }

    template<class Integer>
    void append_integer(std::vector<std::byte>& bytes, std::uint16_t type, Integer value)
    {
        append(bytes, type);
        append(bytes, static_cast<std::uint16_t>(sizeof(value)));
        append(bytes, value);
    }

    void append_vnode(std::vector<std::byte>& bytes, const FseventVnode& vnode,
        bool compact)
    {
        append(bytes, std::uint16_t { 2 }); // FSE_ARG_STRING
        append(bytes, static_cast<std::uint16_t>(vnode.path.size() + 1));
        const auto path = std::as_bytes(std::span(vnode.path));
        bytes.insert(bytes.end(), path.begin(), path.end());
        bytes.push_back(std::byte { 0 });
        if (vnode.device == 0 && vnode.inode == 0)
            return;
        if (compact) {
            append(bytes, std::uint16_t { 12 }); // FSE_ARG_FINFO
            append(bytes, std::uint16_t { 24 });
            append(bytes, vnode.inode);
            append(bytes, vnode.device);
            append(bytes, vnode.mode);
            append(bytes, vnode.uid);
            append(bytes, vnode.gid);
        } else {
            append_integer(bytes, 9, vnode.device);
            append_integer(bytes, 7, vnode.inode);
            append_integer(bytes, 10, vnode.mode);
            append_integer(bytes, 8, vnode.uid);
            append_integer(bytes, 11, vnode.gid);
        }
    }

    void append_event(std::vector<std::byte>& bytes, const Fsevent& event, bool compact,
        bool extended, bool combined)
    {
        const auto type = static_cast<std::uint32_t>(event.type);
        append(bytes, type | (extended && combined ? 0x1000U : 0U));
        append(bytes, event.pid);
        append_vnode(bytes, event.vnode, compact);
        if (event.destination)
            append_vnode(bytes, *event.destination, compact);
        append_integer(bytes, 5, event.time);
        append(bytes, event_done);
    }

} // namespace

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::fsevents_ioctl(
    const OpenFile& file, const Arguments& args)
{
    const auto label = seatbelt_label();
    const auto command = static_cast<std::uint32_t>(args[1]);
    bool system_service = false;
    if (command == clone_watch) {
        const std::scoped_lock lock { shared_state_->mach_mutex };
        const auto owner = shared_state_->processes.find(pid());
        if (owner != shared_state_->processes.end()) {
            const auto name = std::filesystem::path(owner->second.executable_path).filename();
            system_service = name == "fseventsd" || name == "coreservicesd" || name == "mds";
        }
    }
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    if (const auto denied = check_seatbelt_vnode(label, "file-ioctl",
            rootfs_ / std::filesystem::path(bsd::fsevents_device_path).relative_path(),
            bsd::fsevents_node_mode))
        return ReturnValue::failure(denied);

    const auto address = args[2];
    const auto& watch = file.description->fsevent_watch();
    if (!watch) {
        if (command != clone_watch)
            return ReturnValue::failure(error::invalid_argument);
        if (!memory_.accessible(address, 24, MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        const auto mask = *memory_.read64(address);
        const auto count = std::bit_cast<std::int32_t>(*memory_.read32(address + 8));
        const auto depth = std::bit_cast<std::int32_t>(*memory_.read32(address + 12));
        const auto output = *memory_.read64(address + 16);
        if (count < 0 || count > 4096)
            return ReturnValue::failure(error::invalid_argument);
        if (!memory_.accessible(mask, static_cast<std::size_t>(count), MemoryPermission::Read) ||
            !memory_.accessible(output, 4, MemoryPermission::Write))
            return ReturnValue::failure(error::bad_address);

        auto& watchers = shared_state_->fsevent_watchers;
        std::erase_if(watchers, [](const auto& item) { return item.expired(); });
        if (watchers.size() >= maximum_watchers)
            return ReturnValue::failure(error::no_space_on_device);
        const auto descriptor = available_descriptor();
        if (descriptor < 0)
            return ReturnValue::failure(error::too_many_open_files);
        auto created = std::make_shared<FseventWatch>();
        created->system_service = system_service;
        for (std::size_t i = 0; i < created->report.size() &&
                i < static_cast<std::size_t>(count); ++i)
            created->report[i] = memory_.read8(mask + i) == 1;
        created->capacity = depth <= 0 || depth > 409'600 ? 4096 :
            std::min(static_cast<std::size_t>(depth), maximum_event_depth);
        auto description = shared_state_->advisory_file_locks->open(0, -1);
        description->set_fsevent_watch(created);
        OpenFile opened { std::move(description), file.path, file.guest_path,
            OpenFileStatusFlags { darwin::open_flag::read_write }, false };
        if (!memory_.write32(output, static_cast<std::uint32_t>(descriptor)))
            return ReturnValue::failure(error::bad_address);
        watchers.push_back(created);
        static_cast<void>(install_open_file(descriptor, std::move(opened), false));
        return { };
    }
    switch (command) {
    case compact_events:
        watch->compact = true;
        return { };
    case extended_events:
        watch->extended = true;
        return { };
    case current_event_id:
        return memory_.write64(address, watch->max_event_id)
            ? ReturnValue { } : ReturnValue::failure(error::bad_address);
    case device_filter: {
        if (!memory_.accessible(address, 12, MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        const auto count = *memory_.read32(address);
        const auto devices = *memory_.read64(address + 4);
        if (count > 256)
            return ReturnValue::failure(error::invalid_argument);
        if (!memory_.accessible(devices, count * 4U, MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        std::set<std::uint32_t> excluded;
        for (std::uint32_t index = 0; index < count; ++index)
            excluded.insert(*memory_.read32(devices + index * 4U));
        watch->excluded_devices = std::move(excluded);
        std::erase_if(watch->queue, [&](const auto& queued) {
            return watch->excluded_devices.contains(queued.event->vnode.device);
        });
        return { };
    }
    default:
        return ReturnValue::failure(error::invalid_argument);
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::read_fsevents(
    const OpenFile& file, std::uint64_t address, std::uint64_t length,
    bool positioned)
{
    if (positioned)
        return ReturnValue::failure(error::illegal_seek);
    if ((file.status_flags & darwin::open_flag::access_mode) == darwin::open_flag::write_only)
        return ReturnValue::failure(error::bad_file_descriptor);
    const auto label = seatbelt_label();
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    if (const auto denied = check_seatbelt_vnode(label, "file-read-data",
            rootfs_ / std::filesystem::path(bsd::fsevents_device_path).relative_path(),
            bsd::fsevents_node_mode))
        return ReturnValue::failure(denied);
    const auto& watch = file.description->fsevent_watch();
    if (!watch)
        return ReturnValue::failure(error::io);
    if (length < event_read_minimum)
        return ReturnValue::failure(error::invalid_argument);
    if (!memory_.accessible(address, 1, MemoryPermission::Write))
        return ReturnValue::failure(error::bad_address);
    if (watch->reader)
        return ReturnValue::failure(error::would_block);
    if (watch->dropped || !watch->queue.empty())
        return copy_fsevents_locked(*watch, address, length);

    invalidate_wait_sources();
    fsevent_read_waits_.emplace(current_thread_slot_, FseventReadWait {
        watch, address, length });
    watch->reader = { pid(), current_thread_slot_ };
    thread_blocked_ = true;
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::copy_fsevents_locked(
    FseventWatch& watch, std::uint64_t address, std::uint64_t length)
{
    std::vector<std::byte> bytes;
    if (watch.dropped) {
        append(bytes, static_cast<std::uint32_t>(bsd::FseventType::EventsDropped));
        append(bytes, 0U);
        append(bytes, event_done);
    }
    std::size_t events = 0;
    for (const auto& queued : watch.queue) {
        const auto before = bytes.size();
        append_event(bytes, *queued.event, watch.compact, watch.extended, queued.combined);
        if (bytes.size() > length) {
            bytes.resize(before);
            break;
        }
        ++events;
    }
    if (!memory_.copy_to_user(address, bytes))
        return ReturnValue::failure(error::bad_address);
    watch.dropped = false;
    for (std::size_t index = 0; index < events; ++index)
        watch.queue.pop_front();
    return { .first = bytes.size() };
}

void Arm64DarwinKernel::collect_ready_fsevents(std::vector<Arm64ThreadWake>& ready)
{
    if (fsevent_read_waits_.empty())
        return;
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    for (auto entry = fsevent_read_waits_.begin(); entry != fsevent_read_waits_.end();) {
        const auto& [slot, wait] = *entry;
        const auto watch = wait.watch.lock();
        if (watch && watch->queue.empty() && !watch->dropped) {
            ++entry;
            continue;
        }
        const auto value = watch ? copy_fsevents_locked(*watch, wait.address, wait.length)
                                 : ReturnValue { };
        if (watch)
            watch->reader.reset();
        ready.push_back({ slot, value.error ? value.error : value.first, value.error != 0 });
        invalidate_wait_sources();
        entry = fsevent_read_waits_.erase(entry);
    }
}

void Arm64DarwinKernel::clear_fsevent_waits()
{
    if (fsevent_read_waits_.empty())
        return;
    const std::scoped_lock lock { shared_state_->filesystem_mutex };
    for (const auto& [slot, wait] : fsevent_read_waits_) {
        if (const auto watch = wait.watch.lock())
            watch->reader.reset();
    }
    invalidate_wait_sources();
    fsevent_read_waits_.clear();
}

void Arm64DarwinKernel::publish_fsevent_locked(bsd::FseventType type,
    const hfs::Metadata& metadata, const hfs::Metadata* destination)
{
    auto& watchers = shared_state_->fsevent_watchers;
    std::erase_if(watchers, [](const auto& item) { return item.expired(); });
    if (watchers.empty())
        return;
    const auto device = [&](const std::filesystem::path& path) {
        const auto& volume = hfs_volumes_.for_host_path(path);
        const auto disk = bsd::hfs_disk::partition(volume.mounted_device);
        return disk ? disk->device() : hfs::filesystem_identifier;
    };
    const auto mount = device(metadata.host_path);
    const auto source_path = metadata.host_path.lexically_relative(rootfs_);
    if (source_path.empty() || *source_path.begin() == "..")
        return;
    const auto guest_source = ("/" / source_path).lexically_normal().generic_string();
    const bool reserved_directory = guest_source.find("/.Spotlight-V100/") != std::string::npos ||
        guest_source.find("/.MobileBackups/") != std::string::npos ||
        guest_source.find("/Backups.backupdb/") != std::string::npos;
    const auto index = static_cast<std::size_t>(type);
    std::shared_ptr<const Fsevent> event;
    const auto vnode = [&](const hfs::Metadata& item) {
        const auto relative = item.host_path.lexically_relative(rootfs_);
        const auto path = ("/" / relative).lexically_normal().generic_string();
        auto mode = item.mode;
        if (!item.directory && item.link_count > 1)
            mode |= 1U << 31U; // FSE_MODE_HLINK
        return FseventVnode { path, item.permanent_id,
            item.permanent_id ? device(item.host_path) : 0, mode, item.owner, item.group };
    };
    for (const auto& weak : watchers) {
        const auto watch = weak.lock();
        if (!watch || index >= watch->report.size() || !watch->report[index] ||
            watch->excluded_devices.contains(mount) || (reserved_directory && !watch->system_service))
            continue;
        if (!event) {
            const auto nanos = shared_state_->clock.now();
            constexpr auto ns_per_second = VirtualClock::nanoseconds_per_second;
            constexpr auto frequency = arm64_counter_frequency;
            const auto ticks = nanos / ns_per_second * frequency +
                nanos % ns_per_second * frequency / ns_per_second;
            event = std::make_shared<Fsevent>(Fsevent { type, pid(), ticks,
                vnode(metadata), destination ? std::optional(vnode(*destination)) : std::nullopt });
        }
        if (!watch->queue.empty() && type == bsd::FseventType::ContentModified) {
            auto& last = watch->queue.back();
            if (last.event->type == type && last.event->pid == event->pid &&
                last.event->vnode.inode == event->vnode.inode &&
                last.event->vnode.path == event->vnode.path) {
                last = { event, true };
                watch->max_event_id = event->time;
                ++watch->generation;
                continue;
            }
        }
        if (watch->queue.size() >= watch->capacity)
            watch->dropped = true;
        else
            watch->queue.push_back({ event });
        watch->max_event_id = event->time;
        ++watch->generation;
    }
    if (event)
        shared_state_->note_io_event_transition();
}

void Arm64DarwinKernel::publish_file_fsevent_locked(bsd::FseventType type,
    const std::filesystem::path& host, bool follow, int descriptor)
{
    if (shared_state_->fsevent_watchers.empty())
        return;
    if (const auto metadata = guest_vnode_metadata_locked(host, follow, descriptor))
        publish_fsevent_locked(type, *metadata);
}

} // namespace ilemu
