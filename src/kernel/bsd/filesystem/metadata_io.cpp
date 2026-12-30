// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "../support.hpp"
#include "kernel/kernel.hpp"
#include "mounted_volume.hpp"
#include "fsevent_info.hpp"
#include "foundation/performance.hpp"
#include <algorithm>
#include <chrono>
#include <iomanip>
#include <limits>
#include <sstream>

namespace ilemu {
namespace {
    struct MetadataWork {
        std::filesystem::path path;
        std::optional<hfs::Metadata> metadata;
        hfs::MetadataOverride update;
        std::uint32_t error { darwin::error::io };
        bool created { };
        std::uint64_t started_ns { };
        std::uint64_t elapsed_ns { };
    };

    std::uint64_t steady_nanoseconds()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    bool valid_attribute_request(const hfs::AttributeRequest& request, std::uint32_t options)
    {
        return hfs::MetadataProvider::valid_request(request) &&
            (request.volume || !(request.common & 0x00180000U) || (options & 0x20U)) &&
            (!(options & 8U) || (request.common & hfs::attribute::common_returned_attributes));
    }

    // Both the FIFO completion and the lane use one mount/override snapshot.
    std::optional<std::vector<std::byte>> pack_attributes_locked(
        const KernelSharedState& state, const hfs::VolumeLayout& volumes,
        const std::filesystem::path& root, hfs::Metadata& metadata,
        const hfs::AttributeRequest& request, std::uint32_t options, std::uint32_t capacity)
    {
        const auto volume = kernel_bsd::mounted_volume_for_host_path(
            volumes, root, state.mounts, metadata.host_path);
        kernel_bsd::set_volume_identity(metadata, volume);
        if (const auto update = state.hfs_metadata_overrides.find(metadata.host_identity);
            update != state.hfs_metadata_overrides.end())
            hfs::MetadataProvider::apply_override(metadata, update->second);

        std::string guest;
        if (request.volume || (request.common & hfs::attribute::common_full_path))
            guest = (std::filesystem::path { "/" } / metadata.host_path.lexically_relative(root))
                        .lexically_normal().generic_string();
        std::vector<std::byte> bytes;
        if (request.volume) {
            const auto mount = std::ranges::find(state.mounts, guest, &KernelSharedState::MountEntry::path);
            if (mount == state.mounts.end())
                return std::nullopt;
            auto mounted = volumes.volume_for_path(volume.mount_point);
            mounted.mount_point = mount->path;
            if (!mount->source.empty())
                mounted.mounted_device = mount->source;
            bytes = hfs::MetadataProvider::pack_volume_attributes(metadata, mounted, request);
        } else {
            bytes = (request.common & hfs::attribute::common_returned_attributes)
                ? hfs::MetadataProvider::pack_returned_attributes(metadata, request, guest, (options & 8U) != 0U)
                : hfs::MetadataProvider::pack_attributes(metadata, request, guest);
        }
        const auto full_size = static_cast<std::uint32_t>(bytes.size());
        if (bytes.size() > capacity)
            bytes.resize(capacity);
        if (bytes.size() >= sizeof(std::uint32_t)) {
            const auto size = (options & 4U) ? full_size : static_cast<std::uint32_t>(bytes.size());
            for (std::size_t byte = 0; byte < sizeof(size); ++byte)
                bytes[byte] = static_cast<std::byte>(size >> (byte * 8U));
        }
        return bytes;
    }
}

bool CompatibilityKernel::try_lane_getattrlist(Cpu& cpu)
{
    const auto& r = cpu.registers();
    std::array<std::uint32_t, 6> list;
    const auto path = memory_.read_resident_c_string(r[0]);
    if (!path || r[1] > UINT32_MAX - (sizeof(list) - 1U))
        return false;
    // Constant attrlists may live in a resident image, outside the heap.
    for (std::uint32_t i = 0; i < list.size(); ++i) {
        const auto word = memory_.read_resident_u32(r[1] + 4U * i);
        if (!word)
            return false;
        list[i] = *word;
    }
    const hfs::AttributeRequest request { list[1], list[2], list[3], list[4], list[5] };
    if ((list[0] & 0xffffU) != 5U || !valid_attribute_request(request, r[4])) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    const bool follow = !(r[4] & 1U);
    auto metadata = hfs_metadata_.query(resolve_guest_path(cpu, *path, follow),
        follow, false, -1, hfs::MetadataQueryFields::All, &request);
    if (!metadata) {
        bsd_error(cpu, darwin::error::no_entry);
        return true;
    }
    // A combined file/directory bitmap only needs a child walk for directories.
    if (metadata->directory && (request.directory & hfs::attribute::directory_entry_count))
        return false;
    const auto bytes = pack_attributes_locked(*shared_state_, hfs_volumes_, rootfs_,
        *metadata, request, r[4], r[3]);
    if (bytes && !bytes->empty() &&
        !memory_.writable_private_data_range(r[2], static_cast<std::uint32_t>(bytes->size())))
        return false;
    if (!bytes)
        bsd_error(cpu, bsd_support::invalid_argument);
    else if (!memory_.copy_to_user(r[2], *bytes))
        bsd_error(cpu, bsd_support::bad_address);
    else
        bsd_success(cpu, 0);
    return true;
}

void CompatibilityKernel::dispatch_bsd_filesystem_metadata(Cpu& cpu, std::uint32_t number)
{
    const auto& registers = cpu.registers();
    const auto path = number == 475U
        ? read_guest_path_at(cpu, registers[0], registers[1])
        : memory_.read_c_string(registers[0]);
    if (!path) {
        if (number != 475U)
            bsd_error(cpu, bsd_support::bad_address);
        return;
    }
    auto work = std::make_shared<MetadataWork>();
    auto operation = std::make_shared<FileIoOperation>();
    operation->kind = FileIoOperation::Kind::HostCall;
    operation->owner = process_.pid;
    operation->descriptor = std::numeric_limits<std::uint32_t>::max();
    const auto root = rootfs_;
    const auto directory = working_directory(cpu.processor_id());
    const auto state = shared_state_;
    const auto provider = hfs_metadata_;
    const auto diagnostic = performance_counters().cpu_source_diagnostics_enabled();
    const auto report = [work, diagnostic, number, pid = process_.pid,
                            output = &output_] {
        if (diagnostic && work->elapsed_ns >= 50'000'000U) {
            std::ostringstream message;
            message << "[perf] filesystem-host pid=" << pid << " number=" << number
                    << " path=" << std::quoted(work->path.generic_string())
                    << " started-ns=" << work->started_ns
                    << " elapsed-ns=" << work->elapsed_ns;
            output->line(message.str());
        }
    };
    if (number == 220U) { // getattrlist
        operation->read_only_host_call = true;
        const auto bitmap_count = memory_.read16(registers[1]);
        if (!bitmap_count || *bitmap_count != 5U) {
            bsd_error(cpu, bitmap_count ? bsd_support::invalid_argument : bsd_support::bad_address);
            return;
        }
        std::array<std::uint32_t, 5> masks { };
        for (std::uint32_t index = 0; index < masks.size(); ++index) {
            const auto mask = memory_.read32(registers[1] + 4U + index * 4U);
            if (!mask) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            masks[index] = *mask;
        }
        const hfs::AttributeRequest request { masks[0], masks[1], masks[2], masks[3], masks[4] };
        if (!valid_attribute_request(request, registers[4])) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto options = registers[4];
        const auto follow = (options & 1U) == 0U;
        operation->host_call = [work, root, directory, path = *path, provider,
                                  follow, request] {
            work->started_ns = steady_nanoseconds();
            work->path = bsd_support::resolve_guest_path(RootfsPathResolver { root }, directory, path, follow);
            work->metadata = provider.query(work->path, follow,
                (request.directory & hfs::attribute::directory_entry_count) != 0U,
                -1, hfs::MetadataQueryFields::All, &request);
            work->error = work->metadata ? 0U : 2U;
            work->elapsed_ns = steady_nanoseconds() - work->started_ns;
        };
        operation->host_complete = [work, state, root, request, options,
                                      volumes = hfs_volumes_.snapshot(),
                                      address = registers[2], capacity = registers[3], report](
                                      FileIoOperation& result, AddressSpace* memory) {
            report();
            result.error = work->error;
            if (result.error || !memory)
                return true;
            const auto bytes = [&] {
                const std::shared_lock lock { state->filesystem_mutex };
                return pack_attributes_locked(*state, volumes, root, *work->metadata,
                    request, options, capacity);
            }();
            const TaskVmEvents::Scope user_access { memory->task_vm_events() };
            if (!bytes)
                result.error = bsd_support::invalid_argument;
            else if (!memory->copy_to_user(address, *bytes))
                result.error = bsd_support::bad_address;
            else
                result.result = 0;
            return true;
        };
    } else {
        const auto mode = registers[number == 475U ? 2U : 1U] & ~process_.file_creation_mask;
        operation->host_call = [work, root, directory, path = *path, provider, state,
                                  volumes = hfs_volumes_.snapshot(), mounts = state->mount_snapshot(),
                                  mode, uid = process_.effective_uid,
                                  gid = process_.effective_gid]() mutable {
            work->started_ns = steady_nanoseconds();
            // CREATE looks up the leaf itself, including a dangling symlink;
            // only parent symlinks are followed for mkdir.
            work->path = bsd_support::resolve_guest_path(RootfsPathResolver { root }, directory, path, false);
            const auto execute = [&] {
                if (path.empty()) {
                    work->error = darwin::error::no_entry;
                    return;
                }
                std::error_code error;
                const auto existing = std::filesystem::symlink_status(work->path, error);
                if (std::filesystem::exists(existing)) {
                    work->error = 17U;
                    return;
                }
                if (error && error != std::errc::no_such_file_or_directory) {
                    work->error = bsd_support::darwin_filesystem_error(error);
                    return;
                }
                error.clear();
                const auto parent = work->path.parent_path();
                const auto parent_status = std::filesystem::status(parent, error);
                if (error) {
                    work->error = bsd_support::darwin_filesystem_error(error);
                    return;
                }
                if (!std::filesystem::is_directory(parent_status)) {
                    work->error = std::filesystem::exists(parent_status) ? 20U : 2U;
                    return;
                }
                // XNU finishes name lookup (and EEXIST/ENOENT/ENOTDIR) before
                // authorizing creation on the resolved parent's mounted volume.
                // Check before quota accounting or any host namespace mutation.
                const auto& volume = kernel_bsd::mounted_volume_for_host_path(
                    volumes, root, mounts, parent);
                const auto* mount = kernel_bsd::mounted_entry_for_host_path(root, mounts, parent);
                if (((mount ? mount->flags : volume.mount_flags) & 1U) != 0U) {
                    work->error = 30U; // EROFS
                    return;
                }
                const auto now = static_cast<std::uint32_t>(state->clock.now() / 1'000'000'000U);
                const auto quota_error = volumes.quotas.change(volume.mount_point,
                    uid, gid, 0, 1, uid == 0U, now);
                if (quota_error) {
                    work->error = quota_error;
                    return;
                }
                error.clear();
                if (!std::filesystem::create_directory(work->path, error)) {
                    static_cast<void>(volumes.quotas.change(volume.mount_point, uid, gid, 0, -1, true, now));
                    work->error = error ? bsd_support::darwin_filesystem_error(error)
                                       : 17U; // A creator won the lookup/create race.
                    return;
                }
                work->created = true;
                work->metadata = provider.query(work->path, true, false, -1,
                    hfs::MetadataQueryFields::Stat);
                if (!work->metadata)
                    return;
                auto& update = work->update;
                update.observe(*work->metadata);
                update.mode = 0040000U | (mode & 07777U);
                update.owner = uid;
                update.group = gid;
                const auto timestamp = bsd_support::guest_filesystem_timestamp(state->clock);
                update.creation_time = timestamp;
                update.modification_time = timestamp;
                update.change_time = timestamp;
                if ((volume.mount_flags & 1U) == 0U &&
                    hfs::MetadataProvider::persist_override(*work->metadata, update)) {
                    provider.observe_persisted(*work->metadata, update);
                }
                work->error = 0;
            };
            execute();
            work->elapsed_ns = steady_nanoseconds() - work->started_ns;
        };
        operation->host_complete = [work, state, report, root,
                                      volumes = hfs_volumes_.snapshot()](
                                      FileIoOperation& result, AddressSpace*) {
            report();
            std::optional<FseventFileInfo> event_info;
            if (work->metadata) {
                const std::lock_guard lock { state->filesystem_mutex };
                kernel_bsd::set_volume_identity(*work->metadata,
                    kernel_bsd::mounted_volume_for_host_path(
                        volumes, root, state->mounts, work->path));
                state->hfs_metadata_overrides[work->metadata->host_identity] = work->update;
                event_info = make_fsevent_file_info(*work->metadata, &work->update);
            }
            if (work->created) {
                state->guest_file_generation_registry->publish_subtree_create(work->path);
                publish_fsevent_record(*state, root,
                    FseventType::CreateDirectory, result.owner, work->path,
                    {}, event_info);
            }
            result.error = work->error;
            result.result = 0;
            return true;
        };
    }
    auto& queue = shared_state_->file_io;
    if (queue.can_submit(0))
        queue.push(operation);
    else
        queue.wait(operation);
    wait_for_file_io(cpu, std::move(operation));
}
} // namespace ilemu
