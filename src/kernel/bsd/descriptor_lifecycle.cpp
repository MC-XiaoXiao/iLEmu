// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Release guest file descriptors and close-on-exec resources.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_descrip.c

#include "kernel/kernel.hpp"
#include "kernel/darwin_kqueue_abi.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ilemu {

bool CompatibilityKernel::release_file_descriptor(std::uint32_t descriptor)
{
    // The workqueue kqueue is process-private and is not an open file
    // descriptor. close(-1) must report EBADF without destroying it.
    if (descriptor == darwin::kqueue::workqueue_descriptor)
        return false;
    // Inspect before close drops process locks and before the final fileglob
    // can publish a content event or release flock/OFD locks. Unknown and
    // shared descriptions retain the conservative cross-process wake.
    bool local_only = false;
    if (userland_hle_.routine_policy() ==
            UserlandHleRegistry::RoutinePolicy::AllowHostAcceleration &&
        !duplicated_descriptors_.contains(descriptor)) {
        if (const auto file = regular_file_open_descriptions_.find(descriptor);
            file != regular_file_open_descriptions_.end()) {
            const auto& description = file->second;
            local_only = description.use_count() == 1 &&
                description->is_regular_file() && (poll_gate_.attached() || !description->written()) &&
                !virtual_block_descriptors_.contains(descriptor) &&
                !shared_state_->advisory_file_locks->has_locks_for_close(
                    *description, process_.pid);
        } else if (const auto device = virtual_descriptors_.find(descriptor);
                   device != virtual_descriptors_.end() && device->second == "kqueue") {
            // dup, fork and descriptor transfer copy the registration vector
            // by value. Detaching knotes affects only this descriptor table.
            local_only = kqueues_.contains(descriptor);
        }
    }
    const auto object = poll_gate_.attached() ? socket_io_object_locked(descriptor) : 0U;
    release_record_locks_for_descriptor(descriptor);
    if (host_sockets_.contains(descriptor))
        close_host_socket_waits(descriptor);
    if (const auto file = regular_file_open_descriptions_.find(descriptor);
        file != regular_file_open_descriptions_.end())
        file->second->set_close_owner(process_.pid);
    const auto erased = file_descriptors_.erase(descriptor) +
                        virtual_descriptors_.erase(descriptor) +
                        baseband_open_descriptions_.erase(descriptor) +
                        bluetooth_reset_open_descriptions_.erase(descriptor) +
                        duplicated_descriptors_.erase(descriptor);
    posix_semaphore_descriptors_.erase(descriptor);
    network_policy_descriptors_.erase(descriptor);
    fsevent_descriptors_.erase(descriptor);
    nexus_controllers_.erase(descriptor);
    if (erased != 0)
        detach_kevents_for_descriptor(descriptor);
    file_offsets_.erase(descriptor);
    regular_file_open_descriptions_.erase(descriptor);
    file_status_flags_.erase(descriptor);
    virtual_block_descriptors_.erase(descriptor);
    bpf_descriptors_.erase(descriptor);
    descriptor_flags_.erase(descriptor);
    descriptor_guards_.erase(descriptor);
    host_sockets_.erase(descriptor);
    wifi_driver_event_streams_.erase(descriptor);
    virtual_udp_sockets_.erase(descriptor);
    isolated_stream_sockets_.erase(descriptor);
    kernel_control_endpoints_.erase(descriptor);
    system_event_filters_.erase(descriptor);
    apple80211_scan_delivered_.erase(descriptor);
    system_event_next_identifiers_.erase(descriptor);
    route_socket_states_.erase(descriptor);
    // This may destroy the final listening open description. Its queued
    // endpoints then close and clients observe the resulting stream state.
    unix_listener_states_.erase(descriptor);
    socket_pair_endpoints_.erase(descriptor);
    kqueues_.erase(descriptor);
    bound_socket_names_.erase(descriptor);
    listening_sockets_.erase(descriptor);
    socket_options_.erase(descriptor);
    if (erased != 0 && object) {
        note_local_io_event_transition_locked(true);
        shared_state_->note_io_object_transition(object);
    } else if (erased != 0 && local_only) {
        note_local_io_event_transition_locked(true);
    } else if (erased != 0) {
        // Closing a watched descriptor can detach even a vnode-only knote.
        if (poll_gate_.attached())
            note_local_io_event_transition_locked(true);
        else
            ++host_poll_descriptor_generation_;
        shared_state_->note_io_event_transition();
    }
    return erased != 0;
}

void CompatibilityKernel::release_close_on_exec_descriptors()
{
    std::vector<std::uint32_t> descriptors;
    descriptors.reserve(descriptor_flags_.size());
    for (const auto& [descriptor, flags] : descriptor_flags_) {
        if ((flags & 1U) != 0U)
            descriptors.push_back(descriptor);
    }
    for (const auto descriptor : descriptors)
        static_cast<void>(release_file_descriptor(descriptor));
    if (!descriptors.empty()) {
        output_.write(
            "[process] exec close-on-exec pid=" + std::to_string(process_.pid) +
            " count=" + std::to_string(descriptors.size()) + "\n");
    }
}

} // namespace ilemu
