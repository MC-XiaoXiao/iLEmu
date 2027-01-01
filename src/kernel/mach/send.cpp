// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch guest Mach message send and receive operations.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/mach_msg.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/ipc_mqueue.c

#include "port/rights.hpp"
#include "port/attributes.hpp"
#include "port/membership.hpp"
#include "port/context.hpp"
#include "port/guarded_mig.hpp"
#include "../clock/server.hpp"
#include "execution/kernel_entry.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "kernel/graphics_services_input.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kernel_clock.hpp"
#include "kernel/kernel_iokit.hpp"
#include "kernel/kernel_mach_ipc.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "kernel/mach_descriptor_transport.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "kernel/mach_task_info_abi.hpp"
#include "kernel/protocol_vproc_contract.hpp"
#include "mach/bootstrap_mig_ids.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mach_port_mig_ids.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/thread_act_mig_ids.hpp"
#include "mach/vm_map_mig_ids.hpp"
#include "mach/xnu_mig_adapter.hpp"
#include "media/celestial_volume_protocol.hpp"
#include "media/media_library_service.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"

#include "host/service_ports.hpp"
#include "host/information.hpp"
#include "vm/allocate.hpp"
#include "vm/deallocate.hpp"
#include "vm/protect.hpp"
#include "vm/region.hpp"
#include "vm/wire_format.hpp"
#include "port/notifications.hpp"
#include "port/lifecycle.hpp"
#include "port/queries.hpp"
#include "task/enumeration.hpp"
#include "task/information.hpp"
#include "task/trace_memory.hpp"
#include "task/special_ports.hpp"
#include "task/lifecycle.hpp"
#include "thread/state_server.hpp"
#include "thread/policy.hpp"
#include "thread/info_server.hpp"
#include "transport/copyin_cleanup.hpp"
#include "transport/kernel_reply.hpp"
#include "transport/message_qos.hpp"
#include "transport/message_importance.hpp"
#include "mach/device_mig_ids.hpp"
#include "kernel/iokit_abi.hpp"
#include "transport/ool_copyin.hpp"
#include "transport/port_copyin.hpp"
#include "transport/user_header.hpp"
#include "transport/voucher_header.hpp"
#include "transport/message_trace.hpp"
#include "transport/pseudo_copyout.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <span>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "support.hpp"

namespace ilemu {
using namespace mach_support;

namespace {
    constexpr std::uint32_t maximum_lane_descriptors = 8U;

    void trace_user_enqueue(Output& output, const KernelSharedState& state,
        std::uint32_t sender, std::uint32_t remote_port, std::uint32_t remote_object,
        std::uint32_t remote_owner, std::size_t remote_queue_depth, std::uint32_t message_id,
        const std::string& bootstrap_service_name, std::uint32_t caller_header_size, std::uint32_t size)
    {
        output.write("[mach] enqueue sender=" + std::to_string(sender) +
                      " port=" + std::to_string(remote_port) +
                      " object=" + std::to_string(remote_object) +
                      " owner=" + std::to_string(remote_owner) +
                      " depth=" + std::to_string(remote_queue_depth) +
                      " id=" + std::to_string(message_id) +
                      mig_message_label(state.mig_reference, message_id) +
                      (bootstrap_service_name.empty()
                              ? std::string { }
                              : " service=" + bootstrap_service_name) +
                      " caller-header=" + std::to_string(caller_header_size) +
                      " bytes=" + std::to_string(size) + "\n");
    }

    // The caller holds mach_mutex until copyout. Only operations that leave
    // the reply right and queue intact can commit on an execution lane.
    bool direct_port_rpc_locked(KernelSharedState& state, std::uint32_t pid,
        std::uint32_t reply, std::span<const std::byte> bytes)
    {
        using namespace xnu::mig::mach_port;
        using xnu::ipc::Right;
        const auto routine = static_cast<Routine>(read_little_word(bytes, 20U));
        switch (routine) {
        case Routine::mach_port_allocate:
            return bytes.size() == 36U;
        case Routine::mach_port_allocate_name:
            return bytes.size() == 40U;
        case Routine::mach_port_set_mscount:
        case Routine::mach_port_set_seqno:
            return bytes.size() == 40U &&
                state.mach_namespaces.resolve(pid, read_little_word(bytes, 32U)) != reply;
        case Routine::mach_port_deallocate:
            if (bytes.size() != 36U)
                return false;
            break;
        case Routine::mach_port_mod_refs:
            if (bytes.size() != 44U || read_little_word(bytes, 36U) != static_cast<unsigned>(Right::Send))
                return false;
            break;
        case Routine::mach_port_insert_right:
            // Only a COPY/MAKE into the source name can coalesce in place.
            if (bytes.size() != 52U || read_little_word(bytes, 28U) != read_little_word(bytes, 48U))
                return false;
            break;
        case Routine::mach_port_extract_right:
            if (bytes.size() != 40U)
                return false;
            break;
        case Routine::mach_port_get_attributes:
            return bytes.size() == 44U;
        case Routine::mach_port_set_attributes:
            if (bytes.size() < 44U)
                return false;
            break;
        default:
            return false;
        }

        const bool inserting = routine == Routine::mach_port_insert_right;
        const auto name = read_little_word(bytes, inserting ? 48U : 32U);
        const auto* entry = state.mach_namespaces.lookup_ptr(pid, name);
        if (!entry || entry->object == reply || !state.mach_port_objects.contains(entry->object))
            return false;
        const auto object = entry->object;
        if (routine == Routine::mach_port_set_attributes) {
            // Raising the queue limit may grant a slot or post SEND_POSSIBLE.
            return read_little_word(bytes, 36U) != 1U ||
                (!state.mach_send_waiters.contains(object) &&
                    !state.mach_send_possible_armed_destinations.contains(object));
        }

        // A retained send uref cannot cancel a name request, post no-senders
        // or release the underlying service, even on a watched port.
        const auto refs = entry->user_references[static_cast<std::size_t>(Right::Send)];
        const bool adjusting_refs = routine == Routine::mach_port_deallocate ||
            routine == Routine::mach_port_mod_refs;
        if (adjusting_refs) {
            if (!refs)
                return false;
            const auto delta = routine == Routine::mach_port_deallocate
                ? -1 : static_cast<std::int32_t>(read_little_word(bytes, 40U));
            if (static_cast<std::int64_t>(refs) + delta != 0)
                return true;
        }

        if (state.task_resume_port_pids.contains(object) ||
            state.mach_notifications.contains({ object, mach_notify_no_senders }) ||
            state.mach_notifications.contains({ object, mach_notify_port_destroyed }) ||
            state.mach_dead_name_notifications.contains({ pid, name }) ||
            state.notifications_by_target.contains(object) ||
            state.mach_receive_waiters.first(object) || state.mach_send_waiters.contains(object) ||
            state.mach_fileports.contains(object) || state.mach_vouchers.contains(object) ||
            state.mach_memory_entries.contains(object) ||
            state.surface_transport_port_surfaces.contains(object) ||
            state.iokit_connections.contains(object) || state.iokit_iterators.contains(object) ||
            state.iokit_interest_notifications.contains(object))
            return false;

        if (adjusting_refs)
            return true;

        // Ordinary send rights coalesce with this existing name. A send-once
        // extraction needs a new name and can fall back to a queued reply.
        if (entry->type & xnu::ipc::type_mask(Right::SendOnce))
            return false;
        const auto descriptor = read_little_word(bytes, 36U);
        const auto disposition = inserting ? (descriptor >> 16U) & 0xffU : descriptor;
        return (disposition == darwin::mig_wire::disposition_copy_send && refs) ||
            (disposition == darwin::mig_wire::disposition_make_send &&
                (entry->type & xnu::ipc::type_mask(Right::Receive)));
    }

    void stamp_sender(KernelSharedState::MachMessage& queued, const ProcessContext& process,
        const KernelSharedState::ProcessRecord* sender)
    {
        queued.sender_pid = process.pid;
        if (sender) {
            queued.sender_audit_token = sender->audit_token(process.pid);
        }
        if (performance_counters().cpu_source_diagnostics_configured()) {
            queued.host_enqueue_nanoseconds = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        }
        queued.sender_uid = process.effective_uid;
        queued.sender_gid = process.effective_gid;
    }
}

bool CompatibilityKernel::try_synchronous_mach_rpc(Cpu& cpu, std::uint32_t trap,
    bool allow_vm_mutations, std::span<const std::byte> bytes)
{
    using namespace darwin::mach_message;
    const auto& args = cpu.registers();
    // Inline servers use only the first five arguments. Keep copyout and
    // trailer flags, leaving restart and send-only policy to the transport.
    const std::array r { args[0], args[1] & mach_ipc::rpc_options, args[2], args[3], args[4] };
    const bool receiving = (r[1] & option_receive) != 0U;
    const auto reply_name = read_little_word(bytes, 12);
    const bool separate_poll = receiving && r[4] != reply_name;
    if (!reply_name || (separate_poll && (!(args[1] & option_receive_timeout) || args[5])))
        return false;
    const auto receive_address = trap == 32U && args[8] ? args[8] : r[0];
    const auto identifier = read_little_word(bytes, 20);
    const auto raw_bits = read_little_word(bytes, 0);
    const auto header = mach_transport::UserHeader::copyin_bits(
        raw_bits, reply_name, shared_state_->darwin_version);
    if (!header)
        return false;
    const auto bits = *header;
    if (bytes.size() > 256U && (bits & darwin::mig_wire::message_complex_bit))
        return false;
    const bool inserting = identifier == xnu::mig::mach_port::id(
        xnu::mig::mach_port::Routine::mach_port_insert_right);
    const bool mapping = identifier == mach_vm_support::mach_vm_map_identifier;
    const bool region = vm_mig::Region::handles(identifier);
    // Legacy VM providers reply in place and do not format extended trailers.
    if ((mapping || region) && (!receiving || receive_address != r[0] || (r[1] & 0xff00'0000U)))
        return false;
    if (mapping && !allow_vm_mutations && !memory_.owns_exclusive_access())
        return false;
    if (bits != darwin::mig_wire::message_bits(darwin::mig_wire::disposition_copy_send,
            darwin::mig_wire::disposition_make_send_once, inserting || mapping))
        return false;
    // Most user RPCs have the same COPY_SEND/MAKE_SEND_ONCE header as
    // MIG. Reject unrelated IDs before taking mach_mutex for a second time.
    const bool port_routine = identifier >= xnu::mig::mach_port::subsystem_base &&
        identifier <= xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_unguard);
    if (!port_routine && !mapping && !region && !kernel_clock::Server::handles(identifier) &&
        !host_mig::Information::handles(identifier) && !host_mig::ServicePorts::handles(identifier) &&
        !task_mig::Information::handles(identifier) &&
        identifier != xnu::mig::task::id(xnu::mig::task::Routine::task_get_special_port) &&
        identifier != xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_get_state) &&
        !vm_mig::Allocation::handles(identifier) && !vm_mig::Deallocation::handles(identifier) &&
        !vm_mig::Protection::handles(identifier))
        return false;
    const std::lock_guard lock { shared_state_->mach_mutex };
    std::optional<std::uint32_t> result;
    if (const auto target = resolve_name_with_right(*shared_state_, process_.pid,
            read_little_word(bytes, 8), xnu::ipc::Right::Send)) {
        const auto clock = kernel_clock::Server::identify(*target, identifier);
        const bool clock_query = clock &&
            identifier != xnu::mig::clock::id(xnu::mig::clock::Routine::clock_alarm);
        const bool host_query = *target == mach_task_identity::initial_host_self_name &&
            host_mig::Information::handles(identifier);
        const bool host_service_query =
            *target == mach_task_identity::initial_host_self_name &&
            host_mig::ServicePorts::handles(identifier);
        const auto* target_port = shared_state_->mach_port_objects.find(*target);
        if (target_port && !target_port->kernel_owned && !clock_query && !host_query && !host_service_query)
            return false; // Ordinary user IPC needs no MIG reply-port preflight.
        const bool port_query = target_port && target_port->kernel_owned &&
            port_mig::Queries::handles(identifier) &&
            identifier != xnu::mig::mach_port::id(
                xnu::mig::mach_port::Routine::mach_port_names) &&
            identifier != xnu::mig::mach_port::id(
                xnu::mig::mach_port::Routine::mach_port_get_set_status);
        const auto task = shared_state_->task_port_pids.find(*target);
        const bool task_port = task != shared_state_->task_port_pids.end();
        const bool self_task = task_port && task->second == process_.pid;
        // These flavors read only the process record protected by mach_mutex.
        // BASIC, EVENTS and thread times require scheduler statistics.
        const bool task_info = task_port &&
            task_mig::Information::handles(identifier) &&
            bytes.size() == 40U && [&] {
                using namespace darwin::mach::task_info;
                const auto flavor = read_little_word(bytes, 32);
                return flavor == security_token_flavor || flavor == audit_token_flavor ||
                    flavor == dyld_info_flavor;
            }();
        // The read-only servers validate the target task's own namespace.
        // Setters and VM changes remain restricted to the caller's task.
        const bool special_port_query = task_port && bytes.size() == 36U &&
            identifier == xnu::mig::task::id(xnu::mig::task::Routine::task_get_special_port);
        const bool get_context = task_port && identifier == port_mig::Context::get_identifier;
        const bool context_query = get_context || (self_task && identifier == port_mig::Context::set_identifier);
        const bool vm_query = self_task && memory_.owns_exclusive_access() &&
            (vm_mig::Allocation::handles(identifier) ||
                vm_mig::Deallocation::handles(identifier) ||
                vm_mig::Protection::handles(identifier));
        const bool get_attributes = task_port && bytes.size() == 44U && identifier ==
            xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_get_attributes);
        const bool read_only = clock_query || host_query || host_service_query ||
            port_query || task_info || special_port_query || get_attributes || get_context;
        if (const auto* entry = execution::KernelEntryScope::current();
            entry && entry->file_service_only && !read_only)
            return false;
        if (!read_only && (!receiving || separate_poll || raw_bits != bits))
            return false;
        const auto reply_destination = resolve_name_with_right(
            *shared_state_, process_.pid, reply_name, xnu::ipc::Right::Receive);
        const auto* reply_port = reply_destination ? shared_state_->mach_port_objects.find(*reply_destination) : nullptr;
        if (!reply_port || shared_state_->preferred_mach_receive_waiter_locked(*reply_destination) ||
            preferred_pending_mach_receiver_locked(*reply_destination, false))
            return false;
        const auto queue = shared_state_->mach_queues.find(*reply_destination);
        const bool queued = queue != shared_state_->mach_queues.end() && !queue->second.empty();
        if (!receiving || separate_poll || (read_only && queued)) {
            const auto reply = *reply_destination;
            const auto depth = queued ? queue->second.size() : 0U;
            if (depth + shared_state_->mach_send_waiters.reserved(reply) >= reply_port->queue_limit)
                return false;
            // A read-only MIG request can append its reply behind an older
            // message. Certify that head before creating the send-once right.
            std::optional<PendingMachReceive> receive;
            if (separate_poll) {
                // A read-only server posts only to its reply port. Certify a
                // distinct empty receive under the same IPC lock. A set
                // containing the reply port can gain a prepost from it.
                const auto poll = resolve_receive_object(*shared_state_, process_.pid, r[4]);
                if (!poll || *poll == reply || !receive_queue_empty_locked(*shared_state_, *poll))
                    return false;
                const auto links = shared_state_->mach_port_set_links_by_member.find(reply);
                if (links != shared_state_->mach_port_set_links_by_member.end() &&
                    std::ranges::any_of(links->second, [&](const auto& link) { return link.set_object == *poll; }))
                    return false;
            } else if (receiving) {
                receive.emplace(PendingMachReceive { receive_address, r[3], reply_name, args[1],
                    cpu.processor_id(), 0, reply, false, HidEventSystemHle::can_retry_receive(cpu), 0, 0 });
                if (!lane_mach_receive_safe_locked(*receive, reply, queue->second.front()))
                    return false;
            }
            KernelSharedState::MachMessage request;
            request.bytes.assign(bytes.begin(), bytes.end());
            if (!mach_ipc::normalize_send_header(request.bytes, r[2], bits))
                return false;
            request.destination = *target;
            request.reply_object = reply;
            request.reply_right = xnu::ipc::Right::SendOnce;
            shared_state_->mach_port_objects.make_send_once(reply);
            std::optional<std::uint32_t> dispatched;
            if (clock_query)
                dispatched = kernel_clock::Server::dispatch_locked(
                    *shared_state_, *clock, request);
            else if (host_query)
                dispatched = host_mig::Information::dispatch_locked(memory_,
                    *shared_state_, virtual_processor_count_,
                    device_model_.memory.usable_ram_bytes, *target, request);
            else if (host_service_query)
                dispatched = host_mig::ServicePorts::dispatch_locked(*shared_state_, *target, request);
            else if (special_port_query)
                dispatched = task_mig::SpecialPorts::dispatch_locked(*shared_state_, *target, request);
            else if (get_attributes)
                dispatched = port_mig::Attributes::dispatch_locked(*shared_state_, *target, request);
            else if (context_query)
                dispatched = port_mig::Context::dispatch_locked(*shared_state_, *target, request);
            else if (port_query)
                dispatched = port_mig::Queries::dispatch_locked(
                    *shared_state_, *target, request);
            else
                dispatched = task_mig::Information::dispatch_locked(
                    memory_, *shared_state_, process_.pid, *target, request, {}, {});
            if (!dispatched && request.reply_object)
                shared_state_->mach_port_objects.release_send_once(*request.reply_object);
            if (dispatched && poll_gate_.attached())
                poll_gate_.signal()->notify();
            cpu.registers()[0] = receive
                ? receive_mach_message_locked(*receive, false, false, &shared_state_->mach_queues.at(reply)).value().status
                : separate_poll ? receive_timed_out : darwin::mach::success;
            if (receiving && pending_event_processors_.empty())
                process_.waiting_for_events = false;
            return true;
        }
        // A fresh or drained reply port has no queue node. The lock pins
        // both rights and excludes competing delivery until direct copyout.
        if (shared_state_->mach_port_set_links_by_member.contains(*reply_destination) ||
            queued ||
            shared_state_->mach_send_waiters.contains(*reply_destination) ||
            shared_state_->mach_send_possible_armed_destinations.contains(*reply_destination))
            return false;
        // Native SVC entry has materialized the caller's general registers.
        // No other thread's state is available without the scheduler.
        if (allow_vm_mutations && identifier == xnu::mig::thread_act::id(
                xnu::mig::thread_act::Routine::thread_get_state)) {
            using namespace darwin::arm_thread;
            if (bytes.size() != 40U || read_little_word(bytes, 32U) != general_state_flavor ||
                read_little_word(bytes, 36U) < general_state_word_count ||
                !target_port || !target_port->kernel_owned ||
                find_thread_owner(*shared_state_, *target) !=
                    std::pair { process_.pid, static_cast<std::uint32_t>(cpu.processor_id()) })
                return false;
            std::array<std::uint32_t, 4U + general_state_word_count> payload {
                0U, 1U, darwin::mach::success, general_state_word_count };
            const auto capacity = mach_ipc::rpc_reply_size(*shared_state_, r, 24U + sizeof(payload));
            if (r[3] < capacity || !memory_.writable_private_data_range(receive_address, capacity) ||
                !read_state(cpu, general_state_flavor, std::span { payload }.subspan(4)))
                return false;
            shared_state_->mach_port_objects.make_send_once(*reply_destination);
            cpu.registers()[0] = mach_ipc::copyout_kernel_reply_locked<payload.size()>(
                memory_, *shared_state_, receive_address, r, *reply_destination, identifier, payload);
            return true;
        }
        // A large advertised receive buffer can cross a mapping boundary.
        // Classify only the maximum output of the selected fixed-layout MIG
        // routine, including its trailer. Each server checks actual capacity.
        const auto bound = port_query || special_port_query || host_service_query ? 40U
            : clock_query || get_context ? 44U
            : task_info ? 40U + 4U * darwin::mach::task_info::audit_token_word_count
            : get_attributes ? 40U + 17U * 4U
            : host_query ? 24U + 4U * host_mig::InformationResult::maximum_words
            : 0U;
        const auto maximum = bound ? mach_ipc::rpc_reply_size(*shared_state_, r, bound)
                                   : mach_ipc::maximum_inline_reply_size;
        if (!memory_.writable_private_data_range(receive_address, std::min(r[3], maximum)))
            return false;
        if (mapping) {
            // This legacy provider replies in place. Admit only the captured
            // null descriptor, with no rights to transfer or queue.
            return self_task && target_port && target_port->kernel_owned &&
                try_anonymous_vm_map_locked(cpu, bytes);
        }
        if (region && self_task && target_port && target_port->kernel_owned && !output_.enabled("[vm]")) {
            result = vm_mig::Region::try_synchronous_locked(memory_,
                shared_state_->darwin_version, r, bytes);
        } else if (clock_query) {
            result = kernel_clock::Server::try_synchronous_locked(memory_,
                *shared_state_, process_, *clock, r, bits,
                reply_name, receive_address, bytes);
        } else if (host_query) {
            result = host_mig::Information::try_synchronous_locked(memory_,
                *shared_state_, process_, virtual_processor_count_,
                device_model_.memory.usable_ram_bytes, r, bits,
                reply_name, receive_address, bytes);
        } else if (host_service_query) {
            result = host_mig::ServicePorts::try_synchronous_locked(memory_,
                *shared_state_, process_, r, bits,
                reply_name, receive_address, bytes);
        } else if (port_query) {
            result = port_mig::Queries::try_synchronous_locked(memory_,
                *shared_state_, process_, r, bits,
                reply_name, identifier, receive_address, bytes);
        } else if (task_info) {
            result = task_mig::Information::try_synchronous_locked(memory_,
                *shared_state_, process_, r, bits,
                reply_name, receive_address, {}, {}, bytes);
        } else if (special_port_query) {
            result = task_mig::SpecialPorts::try_synchronous_locked(memory_,
                *shared_state_, process_, r, bits,
                reply_name, receive_address, bytes);
        } else if (context_query) {
            if (identifier == port_mig::Context::set_identifier &&
                (bytes.size() < 36U || shared_state_->mach_namespaces.resolve(process_.pid,
                    read_little_word(bytes, 32U)) == reply_destination))
                return false;
            result = port_mig::Context::try_synchronous_locked(memory_,
                *shared_state_, process_, r, bits, reply_name, receive_address, bytes);
        } else if (vm_query) {
            const auto width = mach_vm_support::MachVmWireFormat::for_interface(
                identifier >= 4800U && identifier <= 4802U, shared_state_->darwin_version).address_size();
            const auto fields_end = 32U + 2U * width;
            if (vm_mig::Allocation::handles(identifier)) {
                const darwin::mach::vm_allocation::Contract contract { shared_state_->darwin_version };
                if (bytes.size() != fields_end + 4U ||
                    contract.replaces_mapping(read_little_word(bytes, fields_end)))
                    return false;
            } else {
                const bool protect = vm_mig::Protection::handles(identifier);
                if (bytes.size() != fields_end + (protect ? 8U : 0U) ||
                    (protect && (read_little_word(bytes, fields_end + 4U) & 4U)))
                    return false;
                const auto read_address = [&](std::size_t offset) {
                    return std::uint64_t { read_little_word(bytes, offset) } |
                        (width == 8U ? std::uint64_t { read_little_word(bytes, offset + 4U) } << 32U : 0U);
                };
                const auto address = read_address(32U);
                const auto size = read_address(32U + width);
                if (address > UINT32_MAX || size > UINT32_MAX - address)
                    return false;
                // Shared file mappings can require writeback on removal.
                const auto start = static_cast<std::uint32_t>(address);
                const auto length = static_cast<std::uint32_t>(size);
                if (length && (!memory_.private_anonymous_range(start, length) ||
                        memory_.has_executable_pages(start, length)))
                    return false;
            }
            result = vm_mig::Allocation::handles(identifier)
                ? vm_mig::Allocation::try_synchronous_locked(memory_, *shared_state_,
                    process_, r, bits, reply_name,
                    receive_address, identifier, bytes)
                : vm_mig::Protection::handles(identifier)
                ? vm_mig::Protection::try_synchronous_locked(memory_, cpu, *shared_state_,
                    process_, r, bits, reply_name,
                    receive_address, identifier, true, bytes)
                : vm_mig::Deallocation::try_synchronous_locked(memory_, cpu, *shared_state_,
                    process_, r, bits, reply_name,
                    receive_address, identifier, true, bytes);
        } else if (get_attributes || (self_task &&
            direct_port_rpc_locked(*shared_state_, process_.pid, *reply_destination, bytes))) {
            // The helpers check their exact reply capacity before mutation.
            // Dispatch the same snapshot we admitted, even if a sibling writes
            // the request buffer while this lane holds mach_mutex.
            const auto dispatch = [&](auto service) -> std::optional<std::uint32_t> {
                const auto reply = service(memory_, *shared_state_, process_, r, bits,
                    reply_name, receive_address, bytes);
                if (!reply)
                    return std::nullopt;
                return reply->received_status.value();
            };
            if (port_mig::Attributes::handles(identifier))
                result = dispatch(port_mig::Attributes::try_synchronous_locked);
            else if (port_mig::Rights::handles(identifier))
                result = dispatch(port_mig::Rights::try_synchronous_locked);
            else
                result = dispatch(port_mig::Lifecycle::try_synchronous_locked);
        }
    }
    if (!result)
        return false;
    cpu.registers()[0] = *result;
    return true;
}

// Called with the task and IPC locks held. Combined calls must finish this
// check before committing any send rights: serial retry would send twice.
bool CompatibilityKernel::lane_mach_receive_safe_locked(const PendingMachReceive& receive,
    std::uint32_t member, const KernelSharedState::MachMessage& message, bool allow_ool_mapping) const
{
    using namespace darwin::mach_message;
    using namespace darwin::mig_wire;
    using xnu::ipc::Right;
    const auto& state = *shared_state_;
    if (message.bytes.size() < message_header_size || message.bytes.size() > mach_support::maximum_message_io)
        return false;
    const auto size = mach_ipc::receive_buffer_size(message.bytes.size(), receive.options, state.darwin_version);
    if (size > receive.receive_size && (receive.options & option_receive_large)) {
        // LARGE reports only msgh_size, without allocating, inspecting
        // the body, dequeuing or copying out rights.
        return receive.receive_size < header_remote_port_offset ||
            (receive.message_address <= UINT32_MAX - (header_remote_port_offset - 1U) &&
                memory_.writable_private_data_range(receive.message_address + header_size_offset, word_size));
    }
    if (message.bytes.size() > 65536U)
        return false;
    // A dequeue grants slots under mach_mutex. Indexed senders subscribe
    // to the destination generation published by grant_mach_send_slots_locked.
    // Armed send-possible notifications can post to a different queue.
    if (message.graphics_input_sequence || message.display_vsync_connection_object ||
        graphics_services_input::event_type(message.bytes) ||
        (state.mach_send_waiters.contains(member) && (!native_thread_execution_ || !poll_gate_.attached())) ||
        state.mach_send_possible_armed_destinations.contains(member) ||
        (message.sender_pid == 1U && state.pending_bootstrap_service_requests.contains(message.destination)))
        return false;
    // Inline fixups only rewrite offsets in the private receive buffer.
    // Exclude the destructive malformed-fixup path before touching rights.
    for (const auto& fixup : message.receive_pointer_fixups)
        if (fixup.value_offset > message.bytes.size() - word_size || fixup.target_offset >= message.bytes.size())
            return false;
    const auto safe_right = [&](std::uint32_t object, Right right) {
        const auto* port = state.mach_port_objects.find(object);
        if (!port || state.task_resume_port_pids.contains(object))
            return false;
        if (right == Right::SendOnce)
            return true;
        if (right != Right::Send || state.mach_notifications.contains({ object, mach_notify_no_senders }))
            return false;
        if (!port->kernel_owned)
            return port->receive_owner != 0;
        // A kernel hold survives a concurrent namespace MOVE in this same
        // combined transaction, including a failed receiver copyout.
        const auto held = state.mach_kernel_send_rights.find(object);
        return held != state.mach_kernel_send_rights.end() && held->second;
    };
    // Copyout must never resolve an uncaptured sender name, move a receive
    // right or publish a bootstrap service. A native VM-capable lane can
    // install bounded, already captured OOL bytes into fresh anonymous pages,
    // exactly as in the ordinary copyout. Never map on a restricted I/O lane.
    if (read_little_word(message.bytes, 0) & message_complex_bit) {
        const auto count = read_little_word(message.bytes, complex_descriptor_count_offset);
        if (count > maximum_lane_descriptors ||
            message.bytes.size() < descriptor_offset(count))
            return false;
        std::size_t captured = 0, payloads = 0, arrays = 0;
        std::uint32_t elements = maximum_lane_descriptors;
        std::size_t remaining = 65536U;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto metadata = read_little_word(message.bytes, descriptor_metadata_offset(i));
            const auto type = metadata >> descriptor_type_shift;
            if (type == ool_descriptor_type || type == ool_volatile_descriptor_type) {
                if (payloads == message.ool_payloads.size())
                    return false;
                const auto& payload = message.ool_payloads[payloads++];
                if (payload.descriptor_offset != descriptor_offset(i) || payload.bytes.size() > remaining ||
                    (!allow_ool_mapping && !payload.bytes.empty()) ||
                    read_little_word(message.bytes, descriptor_offset(i) + word_size) != payload.bytes.size())
                    return false;
                remaining -= payload.bytes.size();
                continue;
            }
            if (type == ool_ports_descriptor_type) {
                if (arrays == message.ool_port_arrays.size())
                    return false;
                const auto& array = message.ool_port_arrays[arrays++];
                if (array.descriptor_offset != descriptor_offset(i) || array.count > elements ||
                    (!allow_ool_mapping && array.count) || array.count * word_size > remaining ||
                    read_little_word(message.bytes, descriptor_offset(i) + word_size) != array.count ||
                    array.dead_elements.size() > array.count)
                    return false;
                elements -= array.count;
                remaining -= array.count * word_size;
                std::uint32_t occupied = 0;
                const auto occupy = [&](std::uint32_t slot) {
                    if (slot >= array.count || (occupied & (1U << slot)))
                        return false;
                    occupied |= 1U << slot;
                    return true;
                };
                for (const auto dead : array.dead_elements)
                    if (!occupy(dead))
                        return false;
                while (captured < message.port_transfers.size()) {
                    const auto& token = message.port_transfers[captured];
                    if (token.descriptor_offset != array.descriptor_offset)
                        break;
                    if (!token.array_index || !occupy(*token.array_index) || !safe_right(token.object, token.right))
                        return false;
                    ++captured;
                }
                continue;
            }
            if (type != port_descriptor_type)
                return false;
            const auto name = read_little_word(message.bytes, descriptor_offset(i));
            if (!name || name == xnu::ipc::dead_name)
                continue;
            if (captured == message.port_transfers.size())
                return false;
            const auto& token = message.port_transfers[captured++];
            if (token.descriptor_offset != descriptor_offset(i) || token.array_index ||
                !safe_right(token.object, token.right))
                return false;
        }
        if (captured != message.port_transfers.size() || payloads != message.ool_payloads.size() ||
            arrays != message.ool_port_arrays.size())
            return false;
    } else if (!message.port_transfers.empty() || !message.ool_payloads.empty() ||
        !message.ool_port_arrays.empty()) {
        return false;
    }
    const auto reply_name = read_little_word(message.bytes, header_local_port_offset);
    if (message.reply_object) {
        if (!reply_name || reply_name == xnu::ipc::dead_name || !message.reply_right ||
            !safe_right(*message.reply_object, *message.reply_right))
            return false;
    } else if (message.reply_right || (reply_name && reply_name != xnu::ipc::dead_name)) {
        return false;
    }
    // ReceiveImportance interns values under mach_mutex and propagates
    // donations under the importance lock. Neither operation enters the
    // scheduler. Require a retained sender for the incoming voucher so its
    // release cannot retire the object, even if inheritance replaces it.
    if (message.voucher_object) {
        const auto object = *message.voucher_object;
        const auto voucher = state.mach_vouchers.find(object);
        if (message.voucher_right != Right::Send || voucher == state.mach_vouchers.end() ||
            !state.mach_port_objects.contains(object) ||
            !state.mach_namespaces.right_reference_count(object, Right::Send) ||
            state.mach_notifications.contains({ object, mach_notify_no_senders }))
            return false;
    } else if (message.voucher_right) {
        return false;
    }
    if ((message.destination_send_object || message.destination_send_once_object) &&
        ((message.destination_send_object && (*message.destination_send_object != member ||
            state.mach_notifications.contains({ member, mach_notify_no_senders }))) ||
            (message.destination_send_once_object && *message.destination_send_once_object != member) ||
            state.task_resume_port_pids.contains(member) || state.mach_fileports.contains(member) ||
            state.mach_vouchers.contains(member) || state.mach_memory_entries.contains(member)))
        return false;
    if (size > receive.receive_size) {
        // Without LARGE, discard is terminal. Avoid generating notifications
        // or releasing any body, voucher or reply capabilities on this path.
        return !message.reply_object && !message.voucher_object && message.port_transfers.empty() &&
            !message.importance;
    }
    return memory_.writable_private_data_range(receive.message_address, static_cast<std::uint32_t>(size));
}

// Admit only headers whose complete right copyin can be checked before the
// namespace changes. Keep the Mach lock from lookup through ordinary post.
bool CompatibilityKernel::try_lane_mach_send(
    Cpu& cpu, std::uint32_t trap, bool allow_vm_mutations, bool concurrent_io)
{
    using namespace darwin::mach_message;
    using namespace darwin::mig_wire;
    using xnu::ipc::Right;
    const auto& r = cpu.registers();
    // Larger requests still pass the same MIG routine and wire checks.
    // Keep descriptor-bearing requests within the original audited bound.
    constexpr std::uint32_t maximum_rpc_request = 1024U;
    // Match the ordinary adapter: pass the complete option word through
    // QoS, importance, timeout and receive processing. Unused hints alone
    // do not require serial dispatch. Direct servers mask their own options.
    const bool receiving = r[1] & option_receive;
    if (pending_mach_receives_.contains(cpu.processor_id()) ||
        pending_mach_sends_.contains(cpu.processor_id()))
        return false;
    if (r[2] < message_header_size || r[2] % word_size) {
        // A malformed zero-size send+receive can still be an HID retry.
        if (HidEventSystemHle::can_retry_receive(cpu) && hid_event_system_hle_.has_pending_or_consumer(
                process_.pid, cpu.processor_id()))
            return false;
        cpu.registers()[0] = send_message_too_small;
        return true;
    }
    // Valid sends have a nonzero size, so prepare_pending_event cannot
    // intercept them. Keep one snapshot even if direct MIG dispatch misses.
    if (r[2] > 65536U || r[0] > UINT32_MAX - (r[2] - 1U))
        return false;
    const bool anonymous = memory_.private_anonymous_range(r[0], r[2]);
    if (!anonymous && r[2] > maximum_rpc_request)
        return false;
    std::optional<std::vector<std::byte>> bytes;
    if (!anonymous || (receiving && r[2] <= maximum_rpc_request)) {
        std::array<std::byte, maximum_rpc_request> storage;
        const auto request = std::span { storage }.first(r[2]);
        if (anonymous) {
            if (!memory_.copy_out(r[0], request))
                return false;
        } else if (!memory_.try_read_resident(r[0], request))
            return false;
        if (receiving && (r[3] >= 44U || r[4] != read_little_word(request, 12)) &&
            read_little_word(request, 12) && !read_little_word(request, 16) &&
            try_synchronous_mach_rpc(cpu, trap, allow_vm_mutations, request))
            return true;
        bytes.emplace(request.begin(), request.end());
    } else {
        bytes = memory_.read_bytes(r[0], r[2]);
        if (!bytes)
            return false;
    }
    const auto reply_name = read_little_word(*bytes, 12);
    const auto voucher_name = read_little_word(*bytes, 16);
    if (!receiving && reply_name && !voucher_name && r[2] <= maximum_rpc_request &&
        try_synchronous_mach_rpc(cpu, trap, allow_vm_mutations, *bytes))
        return true;
    const auto header = mach_transport::UserHeader::copyin_bits(
        read_little_word(*bytes, 0), reply_name, shared_state_->darwin_version);
    if (!header) {
        cpu.registers()[0] = send_invalid_header;
        return true;
    }
    if ((*header & message_complex_bit) &&
        read_little_word(*bytes, complex_descriptor_count_offset) > maximum_lane_descriptors)
        return false;
    const auto descriptors = mach_transport::preflight_copyin_descriptors(*bytes);
    if (descriptors.error)
        return false;
    KernelSharedState::MachMessage message;
    std::uint32_t remaining = 65536U;
    std::array<std::uint32_t, maximum_lane_descriptors> array_names;
    std::size_t array_count = 0;
    for (const auto& descriptor : descriptors.descriptors) {
        if (descriptor.kind == mach_transport::DescriptorKind::Port)
            continue;
        // Snapshot bounded non-destructive arrays before taking mach_mutex.
        // Resolve names in wire order with the other body rights below.
        if (descriptor.kind == mach_transport::DescriptorKind::OutOfLinePorts) {
            const auto count = descriptor.count_or_size;
            if (descriptor.deallocate() || count > array_names.size() - array_count ||
                descriptor.disposition() < disposition_move_send ||
                descriptor.disposition() > disposition_make_send_once)
                return false;
            const auto size = count * word_size;
            if (size > remaining)
                return false;
            if (size) {
                std::array<std::byte, maximum_lane_descriptors * word_size> storage;
                const auto words = std::span { storage }.first(size);
                const auto address = descriptor.address_or_name;
                if (memory_.private_anonymous_range(address, size)
                        ? !memory_.copy_out(address, words)
                        : !memory_.try_read_resident(address, words))
                    return false;
                for (std::uint32_t i = 0; i < count; ++i)
                    array_names[array_count++] = read_little_word(words, i * word_size);
            }
            remaining -= size;
            continue;
        }
        if (descriptor.kind != mach_transport::DescriptorKind::OutOfLineMemory ||
            descriptor.deallocate() || descriptor.count_or_size > remaining)
            return false;
        const auto size = descriptor.count_or_size;
        if (size && !memory_.private_anonymous_range(descriptor.address_or_name, size)) {
            if (size > maximum_rpc_request)
                return false;
            std::vector<std::byte> payload(size);
            if (!memory_.try_read_resident(descriptor.address_or_name, payload))
                return false;
            message.ool_payloads.push_back({ descriptor.offset, std::move(payload) });
        } else {
            auto region = mach_transport::OolCopyin { memory_ }.capture(descriptor);
            if (region.error)
                return false;
            message.ool_payloads.push_back({ descriptor.offset, std::move(region.bytes) });
        }
        remaining -= descriptor.count_or_size;
    }
    const auto remote = *header & 0xffU;
    const auto local = (*header >> 8U) & 0xffU;
    const auto voucher_type = (*header >> 16U) & 0x1fU;
    const auto id = read_little_word(*bytes, 20);
    // These messages can enter a service or trigger a session observation.
    if ((id >= xnu::mig::device::subsystem_base && id <= static_cast<std::uint32_t>(
            iokit_abi::Message::ServiceGetMatchingServiceAfterVariableOutput)) ||
        protocol_vproc::contract_for_log_message(id) ||
        id == mig_message_id(xnu::mig::bootstrap::Routine::look_up) ||
        id == mig_message_id(xnu::mig::bootstrap::Routine::get_self) ||
        id == mig_message_id(xnu::mig::bootstrap::Routine::check_in) ||
        id == mig_message_id(xnu::mig::bootstrap::Routine::mig_register) ||
        media_library_service::is_request_identifier(id) ||
        celestial_volume_protocol::observation(id) != celestial_volume_protocol::Observation::None ||
        graphics_services_input::event_type(*bytes))
        return false;
    auto& state = *shared_state_;
    std::unique_lock lock { state.mach_mutex };
    const auto remote_name = read_little_word(*bytes, 8);
    const auto* entry = state.mach_namespaces.lookup_ptr(process_.pid, remote_name);
    const bool send_once = remote == disposition_move_send_once || remote == disposition_make_send_once;
    const auto right = send_once ? Right::SendOnce : Right::Send;
    const bool make = remote == disposition_make_send || remote == disposition_make_send_once;
    // Old MIG clients reuse a received MAKE header. Prefer the receive
    // right, otherwise use the existing token without minting another one.
    if (!entry) {
        const auto validation = mach_transport::VoucherHeader::validate_locked(
            state, process_.pid, remote_name, reply_name, *header, voucher_name);
        cpu.registers()[0] = validation.error ? validation.error : send_invalid_destination;
        return true;
    }
    const bool mint = make && (entry->type & xnu::ipc::type_mask(Right::Receive));
    if (!mint && !(entry->type & xnu::ipc::type_mask(right)))
        return false; // Preserve the ordinary unknown-destination diagnostic.
    const auto object = entry->object;
    if (state.task_resume_port_pids.contains(object) || kernel_clock::Server::identify(object, id))
        return false;
    const auto* port = state.mach_port_objects.find(object);
    if (!port || port->kernel_owned || !port->receive_owner)
        return false;
    if (!send_once && state.mach_message_count_locked(object) >= port->queue_limit) {
        // Mirror dispatch_mach_message's immediate COPY_SEND timeout. Its
        // pseudo-copyout adds a send uref even though nothing was enqueued.
        if (!(r[1] & option_send_timeout) || r[5] || *header != disposition_copy_send ||
            reply_name || voucher_name || !memory_.writable_private_data_range(r[0], r[2]))
            return false;
        const auto name = state.mach_namespaces.copyout(process_.pid, object, xnu::ipc::type_mask(Right::Send));
        write_little_word(*bytes, header_bits_offset, disposition_move_send);
        write_little_word(*bytes, header_size_offset, r[2]);
        write_little_word(*bytes, header_remote_port_offset, name.value_or(0));
        mach_transport::PseudoCopyout::write_back(memory_, r[0], *bytes);
        if (r[1] & option_send_notify) {
            const auto notification = state.mach_dead_name_notifications.find({ process_.pid, remote_name });
            if (notification != state.mach_dead_name_notifications.end() && notification->second.send_possible) {
                notification->second.armed = true;
                state.mach_send_possible_armed_destinations.insert(object);
            }
        }
        cpu.registers()[0] = send_timed_out | (name ? 0U : ipc_space);
        return true;
    }
    // A handoff completes a FIFO ticket under mach_mutex. Only an indexed
    // receiver can defer its copyout and scheduler wake to the owner poll.
    const auto* waiter = state.preferred_mach_receive_waiter_locked(object);
    if (waiter && (!native_thread_execution_ || !poll_gate_.attached() ||
            waiter->task != port->receive_owner || state.mach_send_waiters.contains(object) ||
            state.mach_send_possible_armed_destinations.contains(object)))
        return false;
    std::optional<PendingMachReceive> receive;
    auto result = darwin::mach::success;
    bool receive_new_send = false;
    const auto target = receiving ? resolve_receive_object(state, process_.pid, r[4]) : std::nullopt;
    if (receiving && !target) {
        // Admitted sends cannot create or transfer a receive or set right.
        // An invalid receive name is terminal, but only after send succeeds.
        result = receive_invalid_name;
    } else if (target) {
        // A distinct empty queue is terminal only for a zero-timeout poll.
        // Keep the lock through both operations so no waiter or new head
        // can invalidate this decision after the send commits.
        const bool is_set = state.mach_port_sets.contains(*target);
        const auto address = trap == 32U && r[8] ? r[8] : r[0];
        receive.emplace(PendingMachReceive { address, r[3], r[4], r[1], cpu.processor_id(),
            0, target, is_set, HidEventSystemHle::can_retry_receive(cpu), 0, 0 });
        auto queue = state.mach_queues.find(*target);
        bool sends_to_target = *target == object;
        if (is_set) {
            // Posting a new member appends it behind existing preposts.
            // Never predict the result of a competing direct handoff.
            const auto links = state.mach_port_set_links_by_member.find(object);
            sends_to_target = links != state.mach_port_set_links_by_member.end() &&
                std::ranges::any_of(links->second, [&](const auto& link) { return link.set_object == *target; });
            if ((sends_to_target && waiter) ||
                (queue != state.mach_queues.end() && !queue->second.empty()))
                return false;
            const auto posts = state.mach_port_set_preposts.find(*target);
            if (posts != state.mach_port_set_preposts.end()) {
                for (const auto member : posts->second) {
                    queue = state.mach_queues.find(member);
                    if (queue != state.mach_queues.end() && !queue->second.empty())
                        break;
                    if (member == object)
                        return false; // A stale prepost could become the first visible head.
                }
            }
        }
        const bool visible = queue != state.mach_queues.end() && !queue->second.empty();
        // A poll of a distinct empty queue cannot take a waiter's message.
        if ((visible || sends_to_target) && (state.preferred_mach_receive_waiter_locked(*target) ||
                preferred_pending_mach_receiver_locked(*target, false)))
            return false;
        if (visible) {
            if ((is_set && (state.preferred_mach_receive_waiter_locked(queue->first) ||
                    preferred_pending_mach_receiver_locked(queue->first, false))) ||
                !lane_mach_receive_safe_locked(*receive, queue->first, queue->second.front(),
                    allow_vm_mutations && !concurrent_io))
                return false;
        } else if (!sends_to_target) {
            if (!(r[1] & option_receive_timeout) || r[5])
                return false;
            result = receive_timed_out;
        } else {
            if (preferred_pending_mach_receiver_locked(object, false) ||
                (is_set && !receive_queue_empty_locked(state, object)))
                return false;
            receive_new_send = true;
        }
    }
    const bool move = remote == disposition_move_send || (send_once && !mint);
    // Validate every destructive transfer before consuming the first uref.
    // Reject aliases involving a MOVE so body copyin cannot observe a name
    // already consumed by the header or by an earlier descriptor.
    // Header, inline descriptors and the separately bounded array elements.
    std::array<std::pair<std::uint32_t, Right>, 2U * maximum_lane_descriptors + 3U> moves;
    std::size_t move_count = 0;
    const auto add_move = [&](std::uint32_t name, Right source) {
        if (state.mach_dead_name_notifications.contains({ process_.pid, name }) ||
            !state.mach_namespaces.user_references(process_.pid, name, source).value_or(0U))
            return false;
        for (const auto& prior : std::span { moves }.first(move_count))
            if (prior.first == name)
                return false;
        moves[move_count++] = { name, source };
        return true;
    };
    if (move && !add_move(remote_name, right))
        return false;
    using Transfer = mach_transport::PortCopyin::Transfer;
    const auto capture = [&](std::uint32_t name, std::uint32_t disposition,
                             std::uint32_t offset, std::optional<Transfer>& token) {
        if (name == xnu::ipc::null_name || name == xnu::ipc::dead_name)
            return true;
        token = mach_transport::PortCopyin { state, process_.pid }.capture(name, disposition, offset);
        return token && token->right != Right::DeadName &&
            !state.task_resume_port_pids.contains(token->object) &&
            state.mach_port_objects.contains(token->object);
    };
    std::optional<Transfer> reply;
    if (!capture(reply_name, local, header_local_port_offset, reply))
        return false;
    if (reply && (local == disposition_move_send || local == disposition_move_send_once) &&
        !add_move(reply_name, reply->right))
        return false;
    const auto voucher = mach_transport::VoucherHeader::validate_locked(
        state, process_.pid, remote_name, reply_name, *header, voucher_name);
    if (voucher.error) {
        cpu.registers()[0] = voucher.error;
        return true;
    }
    if (voucher.object && voucher_type == disposition_move_send && !add_move(voucher_name, Right::Send))
        return false;
    std::size_t array_index = 0;
    for (const auto& descriptor : descriptors.descriptors) {
        if (descriptor.kind == mach_transport::DescriptorKind::OutOfLinePorts) {
            auto& array = message.ool_port_arrays.emplace_back(
                KernelSharedState::MachMessage::OolPortArray { descriptor.offset, descriptor.count_or_size, {} });
            for (std::uint32_t i = 0; i < array.count; ++i) {
                const auto name = array_names[array_index++];
                if (name == xnu::ipc::dead_name) {
                    array.dead_elements.push_back(i);
                    continue;
                }
                for (const auto& prior : std::span { moves }.first(move_count))
                    if (prior.first == name)
                        return false;
                std::optional<Transfer> token;
                const auto disposition = descriptor.disposition();
                if (!capture(name, disposition, descriptor.offset, token))
                    return false;
                if (token) {
                    if ((disposition == disposition_move_send || disposition == disposition_move_send_once) &&
                        !add_move(name, token->right))
                        return false;
                    token->array_index = i;
                    message.port_transfers.push_back(*token);
                }
            }
            continue;
        }
        if (descriptor.kind != mach_transport::DescriptorKind::Port)
            continue;
        const auto name = descriptor.address_or_name;
        const auto disposition = descriptor.disposition();
        for (const auto& prior : std::span { moves }.first(move_count))
            if (prior.first == name)
                return false;
        std::optional<Transfer> body;
        if (!capture(name, disposition, descriptor.offset, body))
            return false;
        if (!body)
            continue;
        if (body->right == Right::Receive ||
            ((disposition == disposition_move_send || disposition == disposition_move_send_once) &&
                !add_move(name, body->right)))
            return false;
        message.port_transfers.push_back(*body);
    }
    if (state.darwin_version < DarwinGeneration::IphoneOs3 && descriptors.descriptors.size() > 1U)
        return false;
    const auto sender = state.processes.find_ipc(process_.pid);
    if (sender != state.processes.end() && sender->second.core_animation_remote_abi) {
        const auto& profile = *sender->second.core_animation_remote_abi;
        if (profile.is_transaction_message(id))
            return false;
        if (profile.render_server_port_rendezvous) {
            static const std::string service { graphics_services_input::render_server_service };
            const auto server = state.bootstrap_service_objects.find(service);
            if (server != state.bootstrap_service_objects.end() && server->second == object)
                return false;
        }
    }
    const auto owner = port->receive_owner;
    const auto receiver = owner == process_.pid ? sender : state.processes.find_ipc(owner);
    auto signal = receiver == state.processes.end() ? nullptr : receiver->second.poll_signal.lock();
    if (waiter && (!signal || receiver->second.exited))
        return false;
    const auto msg_header_size = read_little_word(*bytes, 4);
    const auto bits = voucher_type && !voucher.object
        ? (*header & ~0x001f0000U) | (disposition_move_send << 16U) : *header;
    if (!mach_ipc::normalize_send_header(*bytes, r[2], bits))
        return false;
    message.bytes = std::move(*bytes);
    message.destination = object;
    message.sender_pid = process_.pid;
    if (send_once)
        message.destination_send_once_object = object;
    else
        message.destination_send_object = object;
    if (reply) {
        message.reply_object = reply->object;
        message.reply_right = reply->right;
    }
    if (voucher.object) {
        message.voucher_object = voucher.object;
        message.voucher_right = Right::Send;
    }
    // Inspect the fully captured self-send before committing any MOVE.
    // A moved voucher could lose its final sender during this transaction.
    if (receive_new_send && ((voucher.object && voucher_type == disposition_move_send) ||
            (port->importance_receiver && !(r[1] & option_receive_large) &&
                mach_ipc::receive_buffer_size(message.bytes.size(), r[1], state.darwin_version) > r[3]) ||
            !lane_mach_receive_safe_locked(*receive, object, message, allow_vm_mutations && !concurrent_io)))
        return false;
    for (const auto& [name, source] : std::span { moves }.first(move_count)) {
        const bool consumed = consume_moved_right_locked(state, process_.pid, name, source, true);
        assert(consumed);
        static_cast<void>(consumed);
    }
    mach_transport::retain_inflight_locked(state, object, right,
        mint ? remote : received_port_disposition(remote));
    if (reply)
        mach_transport::retain_inflight_locked(state, reply->object, reply->right, local);
    if (voucher.object)
        mach_transport::retain_inflight_locked(state, *voucher.object, Right::Send, voucher_type);
    for (const auto& body : message.port_transfers)
        mach_transport::retain_inflight_locked(state, body.object, body.right, body.disposition);
    message.qos = mach_transport::copyin_message_qos(state, message, r[1], r[6]);
    mach_transport::copyin_message_importance(state, process_, message, r[1], port);
    // The ordinary handoff publishes the selected direct or set ticket's
    // generation. The receiver's retained poll signal is notified after unlock.
    stamp_sender(message, process_, sender == state.processes.end() ? nullptr : &sender->second);
    const bool had_waiter = waiter != nullptr;
    enqueue_user_mach_message_locked(cpu, std::move(message), owner, !had_waiter);
    const bool trace = output_.enabled("[mach]");
    const auto trace_queue = trace ? state.mach_queues.find(object) : state.mach_queues.end();
    const auto depth = trace_queue != state.mach_queues.end() ? trace_queue->second.size() : 0U;
    if (receive && result == darwin::mach::success) {
        // Reacquire after a possible table insertion. Sets reselect
        // the validated member while the same lock is still held.
        auto* queue = receive->receive_is_port_set ? nullptr
            : &state.mach_queues.at(*receive->receive_object);
        result = receive_mach_message_locked(*receive, false, false, queue).value().status;
    }
    lock.unlock();
    if (trace) [[unlikely]]
        trace_user_enqueue(output_, state, process_.pid, remote_name, object, owner, depth, id, {}, msg_header_size, r[2]);
    if (receive && pending_event_processors_.empty())
        process_.waiting_for_events = false;
    cpu.registers()[0] = result;
    if (signal)
        signal->notify();
    // LARGE and timeout can complete a ticket without taking the message.
    // Give the owner a checkpoint for those completions as well.
    if (had_waiter)
        cpu.request_host_checkpoint();
    return true;
}

void CompatibilityKernel::begin_mach_receive(
    Cpu& cpu, std::optional<std::uint32_t> receive_address)
{
    auto& registers = cpu.registers();
    const auto message_address = registers[0];
    const auto timeout_enabled =
        (registers[1] & darwin::mach_message::option_receive_timeout) != 0;
    const auto timeout_milliseconds = registers[5];
    const bool poll = timeout_enabled && timeout_milliseconds == 0;
    std::optional<std::uint64_t> deadline;
    if (poll) {
        deadline = 0; // Already expired. Queued messages still take precedence.
    } else if (timeout_enabled) {
        const auto interval =
            static_cast<std::uint64_t>(timeout_milliseconds) *
            darwin::mach::scheduler::nanoseconds_per_millisecond;
        const auto now = shared_state_->clock.now();
        deadline = interval > std::numeric_limits<std::uint64_t>::max() - now
                       ? std::numeric_limits<std::uint64_t>::max()
                       : now + interval;
    }
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        const auto receive_object =
            resolve_receive_object(*shared_state_, process_.pid, registers[4]);
        if (!receive_object) {
            registers[0] = darwin::mach_message::receive_invalid_name;
            return;
        }
        const bool empty = !pending_mach_receives_.contains(cpu.processor_id()) &&
            receive_queue_empty_locked(*shared_state_, *receive_object);
        if (empty && (poll || (deadline && shared_state_->clock.now() >= *deadline))) {
            process_.waiting_for_events = false;
            registers[0] = darwin::mach_message::receive_timed_out;
            cpu.clear_halt();
            return;
        }
        PendingMachReceive receive { receive_address.value_or(message_address),
            registers[3], registers[4], registers[1], cpu.processor_id(),
            deadline, receive_object,
            shared_state_->mach_port_sets.contains(*receive_object),
            HidEventSystemHle::can_retry_receive(cpu), 0, 0 };
        process_.waiting_for_events = true;
        // With no competing FIFO waiters, attempt the receive before
        // allocating a map node. Publish only a genuinely blocked receive.
        const bool competing = !pending_mach_receives_.empty();
        if (empty) {
            // The right, empty queue and its stamp are all protected by
            // this lock. No ticket lookup or compound FIFO walk is needed.
            receive.observed_queue_generation = shared_state_->mach_receive_generation_snapshot(*receive_object);
        } else if (!competing) {
            if (const auto result = receive_mach_message_locked(receive, false, false)) {
                registers[0] = result->status;
                process_.waiting_for_events = false;
                cpu.clear_halt();
                return;
            }
        }
        // Allocate a FIFO position only on registration. No sender, set
        // insertion or competing receiver can interleave under mach_mutex.
        receive.wait_queue_sequence = shared_state_->allocate_mach_wait_queue_sequence_locked();
        pending_mach_receives_.insert_or_assign(receive);
        if (!empty && competing && deliver_pending_mach_locked(cpu, false))
            return;
        // With an expired deadline receive_mach_message_locked always
        // returns either the message or a terminal error under this lock.
        mach_dependencies_pending_.store(true, std::memory_order_release);
        shared_state_->mach_receive_waiters.wait(process_.pid,
            pending_mach_receives_.at(cpu.processor_id()));
        // Only a genuinely parked receive acquires a dependency. Publish
        // the ticket under the same IPC lock as FIFO registration.
        shared_state_->queued_mach_dependencies.track_wait(process_.pid,
            receive.wait_queue_sequence, wait_slot_count, [&](auto sequence) {
                const auto* ticket = shared_state_->mach_receive_waiters.find(sequence);
                return ticket && ticket->task == process_.pid &&
                    ticket->state == KernelSharedState::MachReceiveWaiters::State::Waiting;
            });
    }
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

std::optional<XnuThreadId> CompatibilityKernel::enqueue_user_mach_message_locked(
    Cpu& cpu, KernelSharedState::MachMessage&& queued, std::uint32_t remote_owner, bool no_waiter)
{
    const auto remote_object = queued.destination;
    const auto message_qos = queued.qos.override_tier;
    const auto reply_object = queued.reply_object;
    // Preserve only bounded object IDs across queue ownership transfer.
    // XPC also passes send-once rights in descriptors and forwards tokens.
    std::array<std::uint32_t, maximum_lane_descriptors + 1U> replies;
    std::size_t reply_count = 0;
    if (native_thread_execution_ && remote_owner && remote_owner != process_.pid) {
        if (reply_object && queued.reply_right == xnu::ipc::Right::SendOnce)
            replies[reply_count++] = *reply_object;
        const auto count = std::min<std::size_t>(maximum_lane_descriptors, queued.port_transfers.size());
        for (const auto& transfer : std::span { queued.port_transfers }.first(count))
            if (transfer.right == xnu::ipc::Right::SendOnce)
                replies[reply_count++] = transfer.object;
    }
    try {
        if (queued.importance) {
            const auto reply = queued.reply_object
                ? shared_state_->mach_port_objects.find(*queued.reply_object)
                : nullptr;
            if (!queued.reply_object || reply) {
                mach_dependencies_pending_.store(true, std::memory_order_release);
                static const std::shared_ptr<xnu::ipc::ImportancePort> no_reply;
                shared_state_->queued_mach_dependencies.track(process_.pid,
                    queued.destination, queued.reply_object.value_or(0U),
                    process_.execution_policy->importance(),
                    reply ? reply->importance : no_reply, queued.importance);
            }
        }
    } catch (const std::bad_alloc&) {
        // A reply-port snapshot is optional host dispatch metadata too.
    }
    mach_transport::trace_foreground_message(*shared_state_, output_, queued,
        process_.pid, cpu.processor_id(), cpu.registers()[1], "send");
    std::optional<XnuThreadId> receiver;
    if (no_waiter)
        shared_state_->queue_mach_message_locked(remote_object, std::move(queued));
    else
        receiver = shared_state_->enqueue_mach_message_locked(remote_object, std::move(queued));
    // Retire only the donation for this reply port after a successful enqueue.
    if (shared_state_->foreground_ipc_boosts_active.load(
            std::memory_order_relaxed)) {
        auto& boosts = shared_state_->foreground_ipc_boosts;
        std::erase_if(boosts, [&](const auto& boost) {
            return boost.pid == process_.pid && boost.reply_object == remote_object;
        });
        if (boosts.empty())
            shared_state_->foreground_ipc_boosts_active.store(false, std::memory_order_release);
    }
    if (!remote_owner || remote_owner == process_.pid || (!reply_object && !reply_count))
        return receiver;
    const bool foreground = message_qos >= XnuQosTier::UserInitiated ||
        process_.execution_policy->type() == DarwinProcessType::InteractiveDaemon ||
        shared_state_->foreground_application_attempt_process_id == process_.pid ||
        process_.execution_policy->visible().value_or(false) ||
        (shared_state_->active_application_scene &&
            shared_state_->active_application_scene->process_id == process_.pid);
    if (reply_object && (foreground ||
            shared_state_->foreground_ipc_boosts_active.load(std::memory_order_relaxed)))
        shared_state_->note_foreground_ipc_boost_locked(process_.pid,
            remote_owner, foreground, std::chrono::steady_clock::now(), *reply_object);

    for (const auto object : std::span { replies }.first(reply_count)) {
        const auto* reply = shared_state_->mach_port_objects.find(object);
        if (!reply || !reply->receive_owner || reply->receive_owner == remote_owner)
            continue;
        auto& hints = shared_state_->queued_mach_dependencies.reply_recipients;
        const auto occupied = hints.occupied.load(std::memory_order_relaxed);
        bool eligible = foreground || system_ui_process();
        if (!eligible && reply_object == object)
            eligible = std::ranges::any_of(shared_state_->foreground_ipc_boosts,
                [&](const auto& entry) {
                    return entry.pid == remote_owner && entry.reply_object == object;
                });
        // Forwarding and repeated sends share one scan. A matching slot
        // must not advance the eviction cursor, even when the table is full.
        if (!eligible && reply->receive_owner == process_.pid)
            continue;
        auto slot = hints.entries.size();
        for (auto bits = occupied; bits; bits &= bits - 1U) {
            const auto index = static_cast<std::size_t>(std::countr_zero(bits));
            const auto& prior = hints.entries[index];
            if (prior.object != object || prior.client != reply->receive_owner)
                continue;
            if (prior.server == remote_owner)
                slot = index;
            // Follow only a previously tracked client's live token.
            if (!eligible && prior.server == process_.pid &&
                KernelSharedState::MachDependencies::same_owner(prior.identity, reply->importance))
                eligible = true;
            if (eligible && slot != hints.entries.size())
                break;
        }
        if (!eligible)
            continue;
        if (slot == hints.entries.size())
            slot = ~occupied ? static_cast<std::size_t>(std::countr_zero(~occupied))
                             : hints.next++ % hints.entries.size();
        hints.entries[slot] = { reply->receive_owner, remote_owner, object, reply->importance };
        hints.occupied.store(occupied | (std::uint64_t { 1 } << slot), std::memory_order_release);
    }
    return receiver;
}

void CompatibilityKernel::post_mach_send(Cpu& cpu,
    KernelSharedState::MachMessage&& queued, std::uint32_t caller_header_size,
    bool kernel_service, std::optional<std::uint32_t> receive_address,
    std::unique_lock<std::mutex>& mach_lock, bool scheduler_completion)
{
    auto& registers = cpu.registers();
    const auto wants_receive =
        (registers[1] & darwin::mach_message::option_receive) != 0;
    auto remote_object = queued.destination;
    if (scheduler_completion && !shared_state_->mach_port_objects.contains(remote_object)) {
        discard_mach_message_rights_locked(*shared_state_, queued);
        mach_lock.unlock();
        if (wants_receive)
            begin_mach_receive(cpu, receive_address);
        else
            registers[0] = darwin::mach::success;
        return;
    }
    // Keep only decoded observations across queue ownership transfer.
    // Audio notifications still run after the Mach lock is released.
    const auto& bytes = queued.bytes;
    const auto remote_port = read_little_word(bytes, 8U);
    const auto message_id = read_little_word(bytes, 20U);
    const auto reply_object = queued.reply_object;
    const auto& ool_payloads = queued.ool_payloads;
    const auto clock_service =
        kernel_clock::Server::identify(remote_object, message_id);
    std::uint32_t remote_owner = 0;
    std::size_t remote_queue_depth = 0;
    std::optional<XnuThreadId> wake_receiver;
    std::string bootstrap_service_name;
    bool kernel_service_handled = false;
    bool task_suspended = false;
    const auto graphics_event_type =
        graphics_services_input::event_type(bytes);
    std::optional<std::string> service_source_create_path;
    std::optional<std::uint32_t> transferred_receive;
    for (const auto& transfer : queued.port_transfers)
        if (transfer.right == xnu::ipc::Right::Receive)
            transferred_receive = transfer.object;
    const auto bootstrap_lookup =
        message_id == mig_message_id(xnu::mig::bootstrap::Routine::look_up);
    const auto bootstrap_registration =
        message_id ==
        mig_message_id(xnu::mig::bootstrap::Routine::mig_register);
    const auto bootstrap_check_in =
        message_id == mig_message_id(xnu::mig::bootstrap::Routine::check_in);
    std::optional<std::size_t> service_offset;
    if (bootstrap_lookup) {
        service_offset =
            xnu::mig::bootstrap::look_up_arguments[2].request_offset;
    } else if (bootstrap_registration) {
        service_offset =
            xnu::mig::bootstrap::mig_register_arguments[2].request_offset;
    } else if (bootstrap_check_in) {
        service_offset =
            xnu::mig::bootstrap::check_in_arguments[1].request_offset;
    }
    if (service_offset) {
        constexpr std::size_t maximum_service_length = 128;
        for (std::size_t index = 0; index < maximum_service_length &&
                                    *service_offset + index < bytes.size();
            ++index) {
            const auto character = std::to_integer<unsigned char>(
                bytes[*service_offset + index]);
            if (character == 0)
                break;
            if (character < 0x20U || character > 0x7eU) {
                bootstrap_service_name.clear();
                break;
            }
            bootstrap_service_name.push_back(static_cast<char>(character));
        }
    }
    for (const auto& payload : ool_payloads) {
        service_source_create_path =
            celestial_volume_protocol::decode_source_create_path(
                message_id, payload.bytes);
        if (service_source_create_path)
            break;
    }
    if (bootstrap_lookup && !bootstrap_service_name.empty() && reply_object) {
        graphics_services_input::record_bootstrap_lookup_locked(*shared_state_,
            *reply_object, bootstrap_service_name, process_.pid);
    }
    if (bootstrap_check_in && !bootstrap_service_name.empty() && reply_object) {
        graphics_services_input::record_bootstrap_check_in_locked(
            *shared_state_, *reply_object, bootstrap_service_name,
            process_.pid);
    }
    if (bootstrap_registration && !bootstrap_service_name.empty()) {
        graphics_services_input::record_bootstrap_registration_locked(
            *shared_state_, bootstrap_service_name);
    }
    if (bootstrap_check_in && !bootstrap_service_name.empty()) {
        shared_state_->bootstrap_checked_in_services.insert(
            bootstrap_service_name);
    }
    const auto sender = shared_state_->processes.find_ipc(process_.pid);
    if (sender != shared_state_->processes.end() && sender->second.core_animation_remote_abi) {
        const auto& profile = *sender->second.core_animation_remote_abi;
        const auto exact_transaction =
            profile.is_transaction_message(message_id);
        const auto render_server_request = [&] {
            if (!profile.render_server_port_rendezvous)
                return false;
            static const std::string service { graphics_services_input::render_server_service };
            const auto server = shared_state_->bootstrap_service_objects.find(service);
            return server != shared_state_->bootstrap_service_objects.end() &&
                   server->second == remote_object;
        };
        if (exact_transaction || render_server_request()) {
            graphics_services_input::
                record_application_remote_scene_commit_locked(*shared_state_,
                    process_.pid, remote_object, scene_coordinator_.get());
        }
    }
    stamp_sender(queued, process_, sender == shared_state_->processes.end() ? nullptr : &sender->second);
    using celestial_volume_protocol::Observation;
    const auto observation = celestial_volume_protocol::observation(message_id);
    const auto created = observation == Observation::SourceCreated
        ? celestial_volume_protocol::decode_source_create_reply(message_id, bytes)
        : std::nullopt;
    const auto property = observation == Observation::SourceProperty
        ? celestial_volume_protocol::decode_source_float_property_request(message_id, bytes)
        : std::nullopt;
    const auto update = observation == Observation::CategoryVolume
        ? celestial_volume_protocol::decode_reply(message_id, bytes)
        : std::nullopt;
    // ipc_kobject_server consumes the request destination, including invalid
    // routines. Its reply token remains live until the reply is received.
    if ((kernel_service || clock_service) &&
        queued.destination_send_once_object) {
        shared_state_->mach_port_objects.release_send_once(
            *queued.destination_send_once_object);
        queued.destination_send_once_object.reset();
    }
    if (kernel_service) {
        kernel_service_handled = true;
        const auto destination = vm_mig::Allocation::handles(message_id)
            ? vm_mig::Allocation::dispatch_locked(memory_, *shared_state_,
                  process_.pid, remote_object, queued)
            : vm_mig::Protection::handles(message_id)
            ? vm_mig::Protection::dispatch_locked(memory_, cpu, *shared_state_,
                  process_.pid, remote_object, queued)
            : vm_mig::Deallocation::handles(message_id)
            ? vm_mig::Deallocation::dispatch_locked(memory_, cpu, *shared_state_,
                  process_.pid, remote_object, queued)
            : port_mig::Queries::handles(message_id)
            ? port_mig::Queries::dispatch_locked(*shared_state_, remote_object, queued)
            : port_mig::Rights::handles(message_id)
            ? port_mig::Rights::dispatch_locked(*shared_state_, remote_object, queued)
            : port_mig::Lifecycle::handles(message_id)
            ? port_mig::Lifecycle::dispatch_locked(*shared_state_, remote_object, queued)
            : port_mig::Guarded::handles(message_id)
            ? port_mig::Guarded::dispatch_locked(*shared_state_, remote_object, queued)
            : port_mig::Context::handles(message_id)
            ? port_mig::Context::dispatch_locked(*shared_state_, remote_object, queued)
            : port_mig::Membership::handles(message_id)
            ? port_mig::Membership::dispatch_locked(*shared_state_, remote_object, queued)
            : port_mig::Attributes::handles(message_id)
            ? port_mig::Attributes::dispatch_locked(*shared_state_, remote_object, queued)
            : port_mig::Notifications::handles(message_id)
            ? port_mig::Notifications::dispatch_locked(*shared_state_, remote_object, queued)
            : task_mig::TraceMemory::handles(message_id)
            ? task_mig::TraceMemory::dispatch_locked(memory_, *shared_state_,
                  process_.pid, remote_object, queued)
            : task_mig::Information::handles(message_id)
            ? task_mig::Information::dispatch_locked(memory_, *shared_state_, process_.pid,
                  remote_object, queued, task_memory_statistics_query_, task_statistics_query_)
            : task_mig::Enumeration::handles(message_id)
            ? task_mig::Enumeration::dispatch_locked(*shared_state_, remote_object, queued)
            : task_mig::SpecialPorts::handles(message_id)
            ? task_mig::SpecialPorts::dispatch_locked(*shared_state_, remote_object, queued)
            : task_mig::Lifecycle::handles(message_id)
            ? task_mig::Lifecycle::dispatch_locked(*shared_state_, process_.pid,
                  remote_object, queued, task_suspended)
            : thread_mig::Information::handles(message_id)
            ? thread_mig::Information::dispatch_locked(*shared_state_, remote_object, queued,
                  thread_statistics_query_)
            : thread_mig::State::handles(message_id)
            ? thread_mig::State::dispatch_locked(cpu, *shared_state_, process_,
                  remote_object, queued, thread_state_query_, thread_state_update_handler_, mach_lock)
            : thread_mig::Policy::handles(message_id)
            ? thread_mig::Policy::dispatch_locked(*shared_state_, remote_object, queued,
                  thread_policy_handler_, legacy_thread_policy_handler_, thread_statistics_query_)
            : host_mig::Information::handles(message_id)
            ? host_mig::Information::dispatch_locked(memory_, *shared_state_,
                  virtual_processor_count_, device_model_.memory.usable_ram_bytes,
                  remote_object, queued)
            : host_mig::ServicePorts::handles(message_id)
            ? host_mig::ServicePorts::dispatch_locked(*shared_state_, remote_object, queued)
            : [&] {
                  trace_unknown(cpu, "MIG routine", message_id);
                  return mach_ipc::enqueue_kernel_reply_locked(*shared_state_,
                      queued, message_id,
                      std::array { 0U, 1U, darwin::mig::bad_id });
              }();
        remote_object = destination.value_or(0U);
    } else if (clock_service) {
        kernel_service_handled = true;
        const auto destination = kernel_clock::Server::dispatch_locked(
            *shared_state_, *clock_service, queued);
        remote_object = destination.value_or(0U);
    } else {
        if (const auto* port = shared_state_->mach_port_objects.find(remote_object))
            remote_owner = port->receive_owner;
        wake_receiver = enqueue_user_mach_message_locked(cpu, std::move(queued), remote_owner, false);
    }
    if (kernel_service_handled) {
        if (const auto* port = shared_state_->mach_port_objects.find(remote_object))
            remote_owner = port->receive_owner;
    }
    const bool trace_enqueue = !kernel_service_handled && output_.enabled("[mach]");
    if (trace_enqueue) {
        const auto queue = shared_state_->mach_queues.find(remote_object);
        if (queue != shared_state_->mach_queues.end())
            remote_queue_depth = queue->second.size();
    }
    // A direct delivery names its receiver. A new search can find an older
    // completed ticket that still awaits copyout.
    if (!scheduler_completion && !wake_receiver && thread_wake_handler_ &&
        remote_owner == process_.pid) {
        if (const auto processor =
                preferred_pending_mach_receiver_locked(remote_object))
            wake_receiver = XnuThreadId { process_.pid,
                static_cast<std::uint32_t>(*processor) };
    }
    mach_lock.unlock();

    XnuThreadWakeResult receiver_wake_result { };
    // During event polling the candidate list is already a snapshot. A newly
    // ready receiver must complete copyout on the next generation-driven poll
    // before becoming runnable; waking it here could resume its raw syscall.
    if (!scheduler_completion && wake_receiver && thread_wake_handler_) {
        receiver_wake_result = thread_wake_handler_(
            wake_receiver->process, wake_receiver->thread);
    } else if (!scheduler_completion && remote_owner != process_.pid &&
               mach_message_wake_handler_ && remote_owner != 0) {
        // The sender's CompatibilityKernel does not own the receiver's
        // pending-mach map. The app-level callback resolves that map
        // and wakes the selected receiver without touching Dynarmic
        // from a different host thread.
        receiver_wake_result =
            mach_message_wake_handler_(remote_owner, remote_object);
    }
    if (receiver_wake_result.preemption_needed && scheduler_preemption_query_ &&
        scheduler_preemption_query_(cpu.processor_id())) {
        cpu.request_guest_preemption();
    }
    if (service_source_create_path && reply_object) {
        audio_service_->observe_service_source_create_request(
            *reply_object, *service_source_create_path);
    }
    if (created) {
        if (const auto path =
                audio_service_->observe_service_source_create_reply(
                    remote_object, created->source)) {
            output_.line("[audio] source-create source=" +
                         std::to_string(created->source) +
                         " path=" + path->string());
        }
    }
    // A forwarded current-player rate change belongs to the guest. Retrying
    // the fallback here could start a second player after a failed host start.
    if (property && (property->source || property->property != "rate")) {
        if (audio_service_->observe_service_source_property(
                property->source, property->property, property->value)) {
            output_.line(
                "[audio] source-property source=" +
                (property->source ? std::to_string(*property->source)
                                  : std::string { "current" }) +
                " key=" + property->property +
                " value=" + std::to_string(property->value));
        }
    }
    if (update) {
        audio_service_->observe_category_volume(
            update->category, update->value);
        output_.write(
            "[audio] category-volume category=" + update->category +
            " value=" + std::to_string(update->value) + "\n");
    }
    if (transferred_receive && output_.enabled("[mach]")) {
        output_.write("[mach] move-receive in-transit port=" +
                      std::to_string(*transferred_receive) +
                      " from=" + std::to_string(process_.pid) + "\n");
    }
    if (trace_enqueue)
        trace_user_enqueue(output_, *shared_state_, process_.pid, remote_port, remote_object, remote_owner,
            remote_queue_depth, message_id, bootstrap_service_name, caller_header_size, registers[2]);
    if (process_.pid != 0) {
        if (graphics_event_type) {
            output_.write(
                "[graphics-event] sender=" + std::to_string(process_.pid) +
                " type=" + std::to_string(*graphics_event_type) +
                " bytes=" + std::to_string(registers[2]) + "\n");
        }
    }
    if (wants_receive) {
        begin_mach_receive(cpu, receive_address);
    } else {
        registers[0] = 0;
    }
    // A synchronous receive clears the CPU wait halt. Install the task AST
    // afterwards so self suspension cannot return to guest instructions.
    if (task_suspended || (kernel_service_handled && scheduler_preemption_query_ &&
            scheduler_preemption_query_(cpu.processor_id())))
        cpu.request_guest_preemption();
    return;
}

bool CompatibilityKernel::complete_pending_mach_send(Cpu& cpu)
{
    const auto found = pending_mach_sends_.find(cpu.processor_id());
    if (found == pending_mach_sends_.end() ||
        !found->second.ticket->ready(shared_state_->clock.now()))
        return false;
    std::unique_lock mach_lock { shared_state_->mach_mutex };
    using State = KernelSharedState::MachSendWaiters::State;
    const auto state =
        found->second.ticket->state.load(std::memory_order_relaxed);
    if (state == State::Waiting &&
        (!found->second.ticket->deadline ||
            shared_state_->clock.now() < *found->second.ticket->deadline))
        return false;
    auto pending = std::move(found->second);
    pending_mach_sends_.erase(found);
    shared_state_->mach_send_waiters.retire(pending.ticket);
    auto& registers = cpu.registers();
    std::copy(
        pending.arguments.begin(), pending.arguments.end(), registers.begin());
    cpu.clear_halt();
    process_.waiting_for_events = false;
    auto& message = pending.ticket->message;
    if (state == State::Waiting || state == State::TimedOut ||
        state == State::Interrupted) {
        const auto descriptors =
            mach_transport::preflight_copyin_descriptors(message.bytes);
        const auto original_name = read_little_word(
            message.bytes, darwin::mig_wire::header_remote_port_offset);
        mach_transport::PseudoCopyout copyout { *shared_state_, memory_,
            process_.pid };
        const auto error =
            copyout.restore(message, message.bytes, descriptors.descriptors,
                pending.ticket->destination, xnu::ipc::Right::Send);
        mach_transport::PseudoCopyout::write_back(
            memory_, pending.arguments[0], message.bytes);
        if (state != State::Interrupted &&
            (pending.arguments[1] & darwin::mach_message::option_send_notify) !=
                0U) {
            const auto notify =
                shared_state_->mach_dead_name_notifications.find(
                    std::pair { process_.pid, original_name });
            if (notify != shared_state_->mach_dead_name_notifications.end() &&
                notify->second.send_possible) {
                notify->second.armed = true;
                shared_state_->mach_send_possible_armed_destinations.insert(
                    pending.ticket->destination);
            }
        }
        registers[0] = (state == State::Interrupted
                           ? darwin::mach_message::send_interrupted
                           : darwin::mach_message::send_timed_out) | error;
        return true;
    }
    if (state == State::Cancelled)
        return true;
    post_mach_send(cpu, std::move(message), pending.caller_header_size, false,
        pending.receive_address, mach_lock, true);
    return !pending_mach_receives_.contains(cpu.processor_id());
}

void KernelSharedState::grant_mach_send_slots_locked(
    std::uint32_t object, std::size_t slots)
{
    if (mach_send_waiters.grant(object, slots, clock.now()))
        mach_queue_generation.note_enqueue(object);
}

void KernelSharedState::cancel_mach_sends_locked(
    std::uint32_t task, std::optional<std::uint32_t> processor)
{
    mach_send_waiters.cancel(task, processor, [&](auto& ticket) {
        discard_mach_message_rights_locked(*this, ticket.message);
        ticket.message = { };
        const auto port = mach_port_objects.lookup(ticket.destination);
        if (port && !mach_ports_being_removed.contains(ticket.destination)) {
            const auto count = mach_message_count_locked(ticket.destination);
            if (count < port->queue_limit)
                grant_mach_send_slots_locked(
                    ticket.destination, port->queue_limit - count);
            notify_send_possible_locked(ticket.destination);
        }
    });
}

} // namespace ilemu
