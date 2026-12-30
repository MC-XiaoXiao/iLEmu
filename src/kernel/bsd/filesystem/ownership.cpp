// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Apply guest filesystem ownership, permission and flag changes.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/vfs/vfs_syscalls.c

#include "kernel/kernel.hpp"

#include "guest_file_security.hpp"
#include "fsevent_info.hpp"
#include "mounted_volume.hpp"
#include "kernel/darwin_abi.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "../support.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t unchanged_identity =
        std::numeric_limits<std::uint32_t>::max();
    constexpr std::uint32_t permission_bits = 07777U;

    struct ModeChangeWork {
        std::optional<hfs::Metadata> metadata;
        hfs::MetadataOverride update;
        std::map<std::string, std::optional<std::vector<std::byte>>> attributes;
        std::vector<std::string> persisted_attributes;
        std::uint32_t error { darwin::error::io };
        bool persisting { };
        bool finished { };
        bool persisted { };
    };

} // namespace

std::optional<std::string> CompatibilityKernel::read_guest_path_at(
    Cpu& cpu, std::uint32_t directory_fd, std::uint32_t path_address)
{
    auto path = memory_.read_c_string(path_address);
    if (!path) {
        bsd_error(cpu, bsd_support::bad_address);
        return std::nullopt;
    }
    return guest_path_at(cpu, directory_fd, std::move(*path));
}

std::optional<std::string> CompatibilityKernel::guest_path_at(
    Cpu& cpu, std::uint32_t directory_fd, std::string path)
{
    if (path.empty()) {
        bsd_error(cpu, darwin::error::no_entry);
        return std::nullopt;
    }
    constexpr auto at_fdcwd = static_cast<std::uint32_t>(-2);
    if (path.front() == '/' || directory_fd == at_fdcwd)
        return path;
    if (const auto duplicate = duplicated_descriptors_.find(directory_fd);
        duplicate != duplicated_descriptors_.end())
        directory_fd = duplicate->second;
    const auto descriptor = file_descriptors_.find(directory_fd);
    if (descriptor == file_descriptors_.end()) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return std::nullopt;
    }
    std::error_code error;
    if (!std::filesystem::is_directory(descriptor->second, error)) {
        bsd_error(cpu, darwin::error::not_directory);
        return std::nullopt;
    }
    const auto directory = descriptor->second.lexically_relative(rootfs_);
    if (directory.empty() || *directory.begin() == "..") {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return std::nullopt;
    }
    return (std::filesystem::path { "/" } / directory / path).generic_string();
}

bool CompatibilityKernel::dispatch_bsd_filesystem_ownership(
    Cpu& cpu, std::uint32_t number)
{
    auto& registers = cpu.registers();
    const auto update_socket_permissions =
        [&](const std::string& path, bool follow_symlink, bool owner,
            std::uint32_t first, std::uint32_t second = 0U) {
            const auto node_path =
                resolve_guest_path(cpu, path, follow_symlink).generic_string();
            std::lock_guard socket_lock { shared_state_->socket_mutex };
            const auto node = shared_state_->unix_socket_nodes.find(node_path);
            if (node == shared_state_->unix_socket_nodes.end())
                return false;
            const auto error =
                owner ? node->second.change_owner(process_.effective_uid,
                            process_.effective_gid, first, second)
                      : node->second.change_mode(process_.effective_uid, first);
            if (error != 0U)
                bsd_error(cpu, error);
            else
                bsd_success(cpu, 0);
            return true;
        };
    const auto change_owner = [&](const hfs::Metadata& metadata,
                                  std::uint32_t requested_owner,
                                  std::uint32_t requested_group) {
        if (process_.effective_uid != 0) {
            const bool owns_vnode = process_.effective_uid == metadata.owner;
            const bool owner_unchanged =
                requested_owner == unchanged_identity ||
                requested_owner == metadata.owner;
            const bool group_allowed =
                requested_group == unchanged_identity ||
                requested_group == metadata.group ||
                requested_group == process_.effective_gid;
            if (!owns_vnode || !owner_unchanged || !group_allowed) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return false;
            }
        }
        const auto owner = requested_owner == unchanged_identity ? metadata.owner : requested_owner;
        const auto group = requested_group == unchanged_identity ? metadata.group : requested_group;
        const auto& mount = hfs_volumes_.for_host_path(metadata.host_path).mount_point;
        if (hfs_volumes_.quotas.active(mount) &&
            (owner != metadata.owner || group != metadata.group)) {
            const auto bytes = static_cast<std::int64_t>(
                hfs::quota_allocation(metadata.data_length) + metadata.resource_allocation_size);
            const auto now = static_cast<std::uint32_t>(shared_state_->clock.now() / 1'000'000'000U);
            const auto error = hfs_volumes_.quotas.change(mount,
                owner != metadata.owner ? owner : 0,
                group != metadata.group ? group : 0, bytes, 1,
                process_.effective_uid == 0, now);
            if (error) {
                bsd_error(cpu, error);
                return false;
            }
            static_cast<void>(hfs_volumes_.quotas.change(mount,
                owner != metadata.owner ? metadata.owner : 0,
                group != metadata.group ? metadata.group : 0, -bytes, -1, true, now));
        }
        std::unique_lock filesystem_lock {
            shared_state_->filesystem_mutex
        };
        auto& metadata_override =
            shared_state_->hfs_metadata_overrides[metadata.host_identity];
        metadata_override.observe(metadata);
        if (requested_owner != unchanged_identity)
            metadata_override.owner = requested_owner;
        if (requested_group != unchanged_identity)
            metadata_override.group = requested_group;
        metadata_override.change_time =
            bsd_support::guest_filesystem_timestamp(shared_state_->clock);
        persist_hfs_metadata(metadata, metadata_override);
        const auto event_info = make_fsevent_file_info(metadata, &metadata_override);
        filesystem_lock.unlock();
        publish_fsevent(FseventType::Chown, metadata.host_path, {}, event_info);
        return true;
    };
    const auto change_mode = [&](const hfs::Metadata& metadata,
                                 std::uint32_t requested_mode) {
        if (process_.effective_uid != 0 &&
            process_.effective_uid != metadata.owner) {
            bsd_error(cpu, darwin::error::operation_not_permitted);
            return false;
        }
        std::unique_lock filesystem_lock {
            shared_state_->filesystem_mutex
        };
        auto& metadata_override =
            shared_state_->hfs_metadata_overrides[metadata.host_identity];
        metadata_override.observe(metadata);
        metadata_override.mode = (metadata.mode & ~permission_bits) |
                                 (requested_mode & permission_bits);
        metadata_override.change_time =
            bsd_support::guest_filesystem_timestamp(shared_state_->clock);
        persist_hfs_metadata(metadata, metadata_override);
        const auto event_info = make_fsevent_file_info(metadata, &metadata_override);
        filesystem_lock.unlock();
        publish_fsevent(FseventType::Chown, metadata.host_path, {}, event_info);
        return true;
    };
    switch (number) {
    case 467: // fchmodat
    case 468: { // fchownat
        constexpr std::uint32_t at_symlink_nofollow = 0x0020;
        const auto flags = registers[number == 467 ? 3 : 4];
        if ((flags & ~at_symlink_nofollow) != 0) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        const auto path = read_guest_path_at(cpu, registers[0], registers[1]);
        if (!path)
            return true;
        const auto follow = (flags & at_symlink_nofollow) == 0;
        if (update_socket_permissions(
                *path, follow, number == 468, registers[2], registers[3]))
            return true;
        const auto metadata =
            query_hfs_metadata(resolve_guest_path(cpu, *path, follow), follow);
        if (!metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }
        const auto changed =
            number == 467 ? change_mode(*metadata, registers[2])
                          : change_owner(*metadata, registers[2], registers[3]);
        if (changed)
            bsd_success(cpu, 0);
        return true;
    }
    case darwin::syscall::change_mode: {
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
        if (update_socket_permissions(*path, true, false, registers[1]))
            return true;
        std::error_code error;
        const auto host = resolve_guest_path(cpu, *path);
        const auto metadata = query_hfs_metadata(host, true, false, -1,
            hfs::MetadataQueryFields::Stat);
        if (!std::filesystem::exists(host, error) || !metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }
        if (!change_mode(*metadata, registers[1]))
            return true;
        output_.write("[vfs] chmod " + *path + " mode=" +
                      std::to_string(registers[1] & permission_bits) + "\n");
        bsd_success(cpu, 0);
        return true;
    }
    case darwin::syscall::change_mode_fd: {
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        const auto descriptor = file_descriptors_.find(fd);
        if (descriptor == file_descriptors_.end()) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return true;
        }
        const auto description = ensure_regular_file_open_description(fd);
        auto work = std::make_shared<ModeChangeWork>();
        auto operation = std::make_shared<FileIoOperation>();
        operation->kind = FileIoOperation::Kind::HostCall;
        operation->owner = process_.pid;
        operation->descriptor = fd;
        operation->description = description;
        const auto path = descriptor->second;
        const auto provider = hfs_metadata_;
        const auto state = shared_state_;
        const auto relative = path.lexically_relative(rootfs_);
        const auto read_only = relative.empty() || *relative.begin() == ".." ||
            (hfs_volumes_.for_host_path(path).mount_flags & 1U) != 0U;
        const auto guest_path =
            (std::filesystem::path { "/" } / relative).generic_string();
        operation->host_call = [work, provider, path, description] {
            work->metadata = provider.query(path, true, false,
                description ? description->host_descriptor() : -1,
                hfs::MetadataQueryFields::Stat);
            work->error = work->metadata ? 0U : darwin::error::no_entry;
        };
        operation->host_complete = [work, state, provider, read_only, guest_path, fd,
                                      root = rootfs_, volumes = hfs_volumes_.snapshot(),
                                      uid = process_.effective_uid,
                                      mode = registers[1], output = &output_](
                                      FileIoOperation& result, AddressSpace*) {
            result.error = work->error;
            if (result.error)
                return true;
            if (!work->persisting) {
                auto& metadata = *work->metadata;
                {
                    const std::shared_lock lock { state->filesystem_mutex };
                    if (const auto previous = state->hfs_metadata_overrides.find(
                            metadata.host_identity);
                        previous != state->hfs_metadata_overrides.end()) {
                        work->update = previous->second;
                        hfs::MetadataProvider::apply_override(
                            metadata, work->update);
                    }
                    if (uid != 0U && uid != metadata.owner) {
                        result.error = darwin::error::operation_not_permitted;
                        return true;
                    }
                    work->update.observe(metadata);
                    work->update.mode = (metadata.mode & ~permission_bits) |
                                        (mode & permission_bits);
                    work->update.change_time =
                        bsd_support::guest_filesystem_timestamp(state->clock);
                    if (const auto attributes =
                            state->hfs_named_attribute_overrides.find(
                                metadata.host_identity);
                        attributes != state->hfs_named_attribute_overrides.end())
                        work->attributes = attributes->second;
                }
                if (!read_only) {
                    work->persisting = true;
                    // Keep the FIFO admission and retained fileglob while the
                    // host persists. Neither phase occupies a Guest channel.
                    result.host_call = [work, provider] {
                        const auto& persisted_metadata = *work->metadata;
                        work->persisted = hfs::MetadataProvider::persist_override(
                            persisted_metadata, work->update);
                        if (work->persisted) {
                            for (const auto& [name, value] : work->attributes)
                                if (hfs::MetadataProvider::persist_named_attribute(
                                        persisted_metadata, name, value))
                                    work->persisted_attributes.push_back(name);
                            provider.observe_persisted(persisted_metadata, work->update);
                        }
                        work->finished = true;
                    };
                    return false;
                }
            } else if (!work->finished) {
                result.error = darwin::error::io;
                return true;
            }
            const auto& metadata = *work->metadata;
            {
                const std::lock_guard lock { state->filesystem_mutex };
                state->hfs_metadata_overrides[metadata.host_identity] = work->update;
                if (const auto attributes = state->hfs_named_attribute_overrides.find(
                        metadata.host_identity);
                    attributes != state->hfs_named_attribute_overrides.end())
                    for (const auto& name : work->persisted_attributes)
                        attributes->second.erase(name);
            }
            if (work->persisting && !work->persisted && metadata.object_type != 5U)
                output->write("[vfs] could not persist guest metadata: " +
                              guest_path + "\n");
            output->write("[vfs] fchmod fd=" + std::to_string(fd) + " mode=" +
                          std::to_string(mode & permission_bits) + "\n");
            auto event_metadata = metadata;
            kernel_bsd::set_volume_identity(event_metadata,
                kernel_bsd::mounted_volume_for_host_path(
                    volumes, root, state->mount_snapshot(), metadata.host_path));
            publish_fsevent_record(*state, root, FseventType::Chown,
                result.owner, metadata.host_path, {},
                make_fsevent_file_info(event_metadata, &work->update));
            result.result = 0;
            return true;
        };
        auto& queue = shared_state_->file_io;
        if (queue.can_submit(0))
            queue.push(operation);
        else
            queue.wait(operation);
        wait_for_file_io(cpu, std::move(operation));
        return true;
    }
    case darwin::syscall::change_mode_extended: {
        const auto requested_owner = registers[1];
        const auto requested_group = registers[2];
        const auto requested_mode = registers[3];
        const auto extended_security = registers[4];
        // Unlike fchmod_extended, NULL leaves the ACL unchanged.
        constexpr std::uint32_t remove_acl = 1;
        std::optional<std::vector<std::byte>> requested_acl;
        if (extended_security != 0 && extended_security != remove_acl) {
            auto security = bsd::file_security::GuestFileSecurity::read(
                memory_, extended_security);
            if (security.error != 0U) {
                bsd_error(cpu, security.error);
                return true;
            }
            requested_acl = std::move(security.bytes);
        }

        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
        const auto host = resolve_guest_path(cpu, *path);
        std::error_code error;
        const auto metadata = query_hfs_metadata(host, true);
        if (!std::filesystem::exists(host, error) || !metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }

        if (process_.effective_uid != 0) {
            const bool owns_vnode = process_.effective_uid == metadata->owner;
            const bool owner_unchanged =
                requested_owner == unchanged_identity ||
                requested_owner == metadata->owner;
            const bool group_allowed =
                requested_group == unchanged_identity ||
                requested_group == metadata->group ||
                requested_group == process_.effective_gid;
            if (!owns_vnode || !owner_unchanged || !group_allowed) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return true;
            }
        }

        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            auto& metadata_override =
                shared_state_->hfs_metadata_overrides[metadata->host_identity];
            metadata_override.observe(*metadata);
            if (requested_mode != unchanged_identity) {
                metadata_override.mode = (metadata->mode & ~permission_bits) |
                                         (requested_mode & permission_bits);
            }
            if (requested_owner != unchanged_identity)
                metadata_override.owner = requested_owner;
            if (requested_group != unchanged_identity)
                metadata_override.group = requested_group;
            if (extended_security == remove_acl || requested_acl)
                shared_state_->hfs_named_attribute_overrides[metadata
                        ->host_identity][bsd::file_security::attribute_name] =
                    requested_acl;
            metadata_override.change_time =
                bsd_support::guest_filesystem_timestamp(shared_state_->clock);
            persist_hfs_metadata(*metadata, metadata_override);
        }
        output_.write("[vfs] chmod_extended " + *path +
                      " uid=" + std::to_string(requested_owner) +
                      " gid=" + std::to_string(requested_group) + " mode=" +
                      std::to_string(requested_mode & permission_bits) + "\n");
        publish_fsevent(FseventType::Chown, host);
        bsd_success(cpu, 0);
        return true;
    }
    case darwin::syscall::change_mode_extended_fd: {
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        const auto descriptor = file_descriptors_.find(fd);
        if (descriptor == file_descriptors_.end()) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return true;
        }
        const auto description = ensure_regular_file_open_description(fd);
        const auto metadata = query_hfs_metadata(descriptor->second, true,
            false, description ? description->host_descriptor() : -1);
        if (!metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }

        const auto requested_owner = registers[1];
        const auto requested_group = registers[2];
        const auto requested_mode = registers[3];
        const auto extended_security = registers[4];
        // fchmod_extended uses -1 to leave the ACL unchanged. NULL and 1
        // both remove it.
        std::optional<std::vector<std::byte>> requested_acl;
        if (extended_security != 0 && extended_security != unchanged_identity) {
            if (extended_security != 1U) {
                auto security = bsd::file_security::GuestFileSecurity::read(
                    memory_, extended_security);
                if (security.error != 0U) {
                    bsd_error(cpu, security.error);
                    return true;
                }
                requested_acl = std::move(security.bytes);
            }
        }

        if (process_.effective_uid != 0) {
            const bool owns_vnode = process_.effective_uid == metadata->owner;
            const bool owner_unchanged =
                requested_owner == unchanged_identity ||
                requested_owner == metadata->owner;
            const bool group_allowed =
                requested_group == unchanged_identity ||
                requested_group == metadata->group ||
                requested_group == process_.effective_gid;
            const bool mode_allowed =
                requested_mode == unchanged_identity || owns_vnode;
            if (!owns_vnode || !owner_unchanged || !group_allowed ||
                !mode_allowed) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return true;
            }
        }

        {
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            auto& metadata_override =
                shared_state_->hfs_metadata_overrides[metadata->host_identity];
            metadata_override.observe(*metadata);
            if (requested_mode != unchanged_identity) {
                metadata_override.mode = (metadata->mode & ~permission_bits) |
                                         (requested_mode & permission_bits);
            }
            if (requested_owner != unchanged_identity)
                metadata_override.owner = requested_owner;
            if (requested_group != unchanged_identity)
                metadata_override.group = requested_group;
            if (extended_security != unchanged_identity)
                shared_state_->hfs_named_attribute_overrides[metadata
                        ->host_identity][bsd::file_security::attribute_name] =
                    requested_acl;
            metadata_override.change_time =
                bsd_support::guest_filesystem_timestamp(shared_state_->clock);
            persist_hfs_metadata(*metadata, metadata_override);
        }
        output_.write("[vfs] fchmod_extended fd=" + std::to_string(fd) +
                      " uid=" + std::to_string(requested_owner) +
                      " gid=" + std::to_string(requested_group) + " mode=" +
                      std::to_string(requested_mode & permission_bits) + "\n");
        const auto changed = query_hfs_metadata(descriptor->second, true,
            false, description ? description->host_descriptor() : -1);
        const auto event_info = changed
            ? std::optional { make_fsevent_file_info(*changed) } : std::nullopt;
        publish_fsevent(FseventType::Chown, descriptor->second, {}, event_info);
        bsd_success(cpu, 0);
        return true;
    }
    case darwin::syscall::change_owner:
    case darwin::syscall::change_owner_no_follow: {
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
        const bool follow_symlink =
            number != darwin::syscall::change_owner_no_follow;
        if (update_socket_permissions(
                *path, follow_symlink, true, registers[1], registers[2]))
            return true;
        const auto host = resolve_guest_path(cpu, *path, follow_symlink);
        std::error_code error;
        // lchown changes the link vnode, including a dangling link. Both
        // operations share credential checks and the guest metadata overlay.
        const auto status = follow_symlink
                                ? std::filesystem::status(host, error)
                                : std::filesystem::symlink_status(host, error);
        const auto metadata = query_hfs_metadata(host, follow_symlink);
        if (path->empty() || error || !std::filesystem::exists(status) ||
            !metadata) {
            bsd_error(cpu, bsd_support::darwin_filesystem_error(
                               error, darwin::error::no_entry));
            return true;
        }
        const auto requested_owner = registers[1];
        const auto requested_group = registers[2];
        if (!change_owner(*metadata, requested_owner, requested_group))
            return true;
        output_.write(
            std::string { follow_symlink ? "[vfs] chown " : "[vfs] lchown " } +
            *path + " uid=" + std::to_string(requested_owner) +
            " gid=" + std::to_string(requested_group) + "\n");
        bsd_success(cpu, 0);
        return true;
    }
    case darwin::syscall::change_owner_fd: {
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        const auto descriptor = file_descriptors_.find(fd);
        if (descriptor == file_descriptors_.end()) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return true;
        }
        const auto description = ensure_regular_file_open_description(fd);
        const auto metadata = query_hfs_metadata(descriptor->second, true,
            false, description ? description->host_descriptor() : -1);
        if (!metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }
        if (!change_owner(*metadata, registers[1], registers[2]))
            return true;
        output_.write("[vfs] fchown fd=" + std::to_string(fd) +
                      " uid=" + std::to_string(registers[1]) +
                      " gid=" + std::to_string(registers[2]) + "\n");
        bsd_success(cpu, 0);
        return true;
    }
    case darwin::syscall::change_flags: {
        const auto path = memory_.read_c_string(registers[0]);
        if (!path) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
        std::error_code error;
        const auto host = resolve_guest_path(cpu, *path);
        const auto metadata = query_hfs_metadata(host, true);
        if (!std::filesystem::exists(host, error) || !metadata) {
            bsd_error(cpu, darwin::error::no_entry);
            return true;
        }
        if (process_.effective_uid != 0 &&
            process_.effective_uid != metadata->owner) {
            bsd_error(cpu, darwin::error::operation_not_permitted);
            return true;
        }
        std::unique_lock filesystem_lock {
            shared_state_->filesystem_mutex
        };
        auto& metadata_override =
            shared_state_->hfs_metadata_overrides[metadata->host_identity];
        metadata_override.observe(*metadata);
        metadata_override.flags = registers[1];
        metadata_override.change_time =
            bsd_support::guest_filesystem_timestamp(shared_state_->clock);
        persist_hfs_metadata(*metadata, metadata_override);
        const auto event_info = make_fsevent_file_info(*metadata, &metadata_override);
        filesystem_lock.unlock();
        publish_fsevent(FseventType::StatChanged, host, {}, event_info);
        bsd_success(cpu, 0);
        return true;
    }
    case darwin::syscall::change_flags_fd: {
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        if (const auto descriptor = file_descriptors_.find(fd);
            descriptor != file_descriptors_.end()) {
            const auto description = ensure_regular_file_open_description(fd);
            const auto metadata = query_hfs_metadata(descriptor->second, true,
                false, description ? description->host_descriptor() : -1);
            if (!metadata) {
                bsd_error(cpu, darwin::error::no_entry);
                return true;
            }
            if (process_.effective_uid != 0 &&
                process_.effective_uid != metadata->owner) {
                bsd_error(cpu, darwin::error::operation_not_permitted);
                return true;
            }
            std::unique_lock filesystem_lock {
                shared_state_->filesystem_mutex
            };
            auto& metadata_override =
                shared_state_->hfs_metadata_overrides[metadata->host_identity];
            metadata_override.observe(*metadata);
            metadata_override.flags = registers[1];
            metadata_override.change_time =
                bsd_support::guest_filesystem_timestamp(shared_state_->clock);
            bsd_success(cpu, 0);
            persist_hfs_metadata(*metadata, metadata_override);
            const auto event_info = make_fsevent_file_info(*metadata, &metadata_override);
            filesystem_lock.unlock();
            publish_fsevent(FseventType::StatChanged, descriptor->second, {}, event_info);
        } else if (fd > 2 && !virtual_descriptors_.contains(fd)) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
        } else {
            bsd_success(cpu, 0);
        }
        return true;
    }
    default:
        return false;
    }
}

} // namespace ilemu
