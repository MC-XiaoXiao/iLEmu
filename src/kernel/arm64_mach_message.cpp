// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"
#include "arm64_wait_compaction.hpp"

#include "bsd/security/sandbox.hpp"
#include "clock/server.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "iokit/arm64_display.hpp"
#include "iokit/hid/arm64.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_mach_ipc.hpp"
#include "kernel/mach_descriptor_transport.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "mach/host_priv_mig_ids.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/thread_act_mig_ids.hpp"

#include "mach/host/information.hpp"
#include "mach/host/calendar_notifications.hpp"
#include "mach/host/service_ports.hpp"
#include "mach/host/special_port.hpp"
#include "mach/port/attributes.hpp"
#include "mach/port/context.hpp"
#include "mach/port/membership.hpp"
#include "mach/port/notifications.hpp"
#include "mach/port/peek.hpp"
#include "mach/port/queries.hpp"
#include "mach/support.hpp"
#include "mach/task/enumeration.hpp"
#include "mach/task/exception_ports.hpp"
#include "mach/task/information.hpp"
#include "mach/task/registered_ports.hpp"
#include "mach/task/semaphore.hpp"
#include "mach/task/special_ports.hpp"
#include "mach/task/trace_memory.hpp"
#include "mach/thread/info_server.hpp"
#include "mach/thread/policy.hpp"
#include "mach/thread/state_server.hpp"
#include "mach/transport/copyin_cleanup.hpp"
#include "mach/transport/message_importance.hpp"
#include "mach/transport/port_copyin.hpp"
#include "mach/transport/port_copyout.hpp"
#include "mach/transport/user_header.hpp"
#include "mach/transport/voucher_header.hpp"
#include "mach/transport/message_qos.hpp"
#include "mach/voucher_creation.hpp"
#include "mach/mach_voucher_mig_ids.hpp"
#include "mach/vm/arm64_transfer.hpp"
#include "mach/vm/arm64_memory_entry.hpp"
#include "mach/vm/arm64_purgable.hpp"
#include "mach/vm/arm64_region.hpp"
#include "mach/vm/arm64_remap.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <string>

namespace ilemu {
namespace {

    using namespace mach_support;
    using namespace darwin::mig_wire;
    using namespace darwin::mach_message;
    namespace ipc = xnu::ipc;
    using Message = KernelSharedState::MachMessage;
    using Transfer = Message::PortTransfer;
    using SendWaiters = KernelSharedState::MachSendWaiters;
    using mach_transport::DescriptorKind;

    // XNU 2422 osfmk/mach/message.h packs AArch64 descriptors to four
    // bytes. Port descriptors retain their 12-byte width, while OOL memory
    // and port array descriptors each have a full-width address.
    constexpr std::size_t wide_descriptor_size = 16;
    constexpr auto user_page_mask = AddressSpace64::user_page_size - 1;
    constexpr std::size_t inline_message_limit = 1024;

    // Queued sends and handoffs must own their storage. Reuse one retired
    // allocation per host lane, detached before copyin or any nested dispatch.
    thread_local std::vector<std::byte> spare_message_bytes;

    void recycle_message_bytes(Message& message)
    {
        if (message.bytes.capacity() <= inline_message_limit &&
            message.bytes.capacity() > spare_message_bytes.capacity()) {
            message.bytes.clear();
            spare_message_bytes.swap(message.bytes);
        }
    }

    struct UserDescriptor {
        mach_transport::Descriptor canonical;
        std::uint64_t address;
    };

    struct UserDescriptors {
        std::vector<UserDescriptor> entries;
        std::uint32_t error { };
    };

    std::uint64_t read_little_address(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        return std::uint64_t { read_little_word(bytes, offset) } |
               (std::uint64_t { read_little_word(bytes, offset + 4U) } << 32U);
    }

    void write_little_address(
        std::span<std::byte> bytes, std::size_t offset, std::uint64_t address)
    {
        write_little_word(bytes, offset, static_cast<std::uint32_t>(address));
        write_little_word(
            bytes, offset + 4U, static_cast<std::uint32_t>(address >> 32U));
    }

    UserDescriptors canonicalize_descriptors(std::vector<std::byte>& bytes)
    {
        if (bytes.size() < complex_descriptor_base)
            return { { }, send_message_too_small };

        const auto count =
            read_little_word(bytes, complex_descriptor_count_offset);
        UserDescriptors result;
        result.entries.reserve(std::min<std::size_t>(
            count, (bytes.size() - complex_descriptor_base) / descriptor_size));
        std::size_t source = complex_descriptor_base;
        for (std::uint32_t index = 0; index < count; ++index) {
            if (bytes.size() - source < descriptor_size)
                return { { }, send_message_too_small };
            const auto metadata = read_little_word(bytes, source + 8U);
            const auto type = metadata >> descriptor_type_shift;
            if (type > ool_volatile_descriptor_type)
                return { { }, send_invalid_type };
            const auto offset = descriptor_offset(index);
            if (type == port_descriptor_type) {
                const auto name = read_little_word(bytes, source);
                result.entries.push_back(
                    { { DescriptorKind::Port, offset, name, 0, metadata }, 0 });
                source += descriptor_size;
                continue;
            }
            if (bytes.size() - source < wide_descriptor_size)
                return { { }, send_message_too_small };
            const auto kind = type == ool_ports_descriptor_type
                                  ? DescriptorKind::OutOfLinePorts
                                  : DescriptorKind::OutOfLineMemory;
            if (kind == DescriptorKind::OutOfLineMemory &&
                ((metadata >> descriptor_copy_shift) & 0xffU) >
                    ool_copy_virtual)
                return { { }, send_invalid_type };
            const auto size = read_little_word(bytes, source + 12U);
            result.entries.push_back({ { kind, offset, 0, size, metadata },
                read_little_address(bytes, source) });
            source += wide_descriptor_size;
        }

        const auto canonical_end = descriptor_offset(count);
        // Copy the trailing inline payload before overwriting the wire
        // descriptors with the common queue's compact descriptor records.
        if (canonical_end != source)
            std::copy(bytes.begin() + static_cast<std::ptrdiff_t>(source),
                bytes.end(), bytes.begin() + canonical_end);
        bytes.resize(canonical_end + (bytes.size() - source));
        write_little_word(bytes, header_size_offset,
            static_cast<std::uint32_t>(bytes.size()));
        for (const auto& entry : result.entries) {
            const auto& descriptor = entry.canonical;
            write_little_word(
                bytes, descriptor.offset, descriptor.address_or_name);
            write_little_word(
                bytes, descriptor.offset + 4U, descriptor.count_or_size);
            write_little_word(
                bytes, descriptor.offset + 8U, descriptor.metadata);
        }
        return result;
    }

    bool is_moved(std::uint32_t disposition)
    {
        return disposition >= disposition_move_receive &&
               disposition <= disposition_move_send_once;
    }

    bool can_move_header_rights(KernelSharedState& state, std::uint32_t pid,
        std::span<const Transfer> transfers)
    {
        // Header copyin is atomic. A name used twice with MOVE_SEND requires
        // two urefs, whereas two different rights on one name are independent.
        // Voucher aliases are checked separately by VoucherHeader.
        const Transfer* first_move = nullptr;
        for (const auto& transfer : transfers) {
            if (!is_moved(transfer.disposition))
                continue;
            const auto count = first_move && first_move->sender_name == transfer.sender_name &&
                first_move->right == transfer.right ? 2U : 1U;
            first_move = &transfer;
            const auto entry =
                state.mach_namespaces.lookup(pid, transfer.sender_name);
            if (!entry || entry->user_references[static_cast<std::size_t>(
                              transfer.right)] < count)
                return false;
        }
        return true;
    }

    bool retain_message_right(
        KernelSharedState& state, std::uint32_t pid, const Transfer& transfer)
    {
        if (is_moved(transfer.disposition)) {
            if (transfer.right == ipc::Right::DeadName) {
                return modify_port_references_locked(state, pid,
                           transfer.sender_name, ipc::Right::DeadName,
                           -1) == darwin::mach::success;
            }
            if (!consume_moved_right_locked(
                    state, pid, transfer.sender_name, transfer.right, true))
                return false;
        }
        if (transfer.right == ipc::Right::Send)
            ++state.mach_inflight_send_rights[transfer.object];
        if (transfer.disposition == disposition_make_send)
            static_cast<void>(state.mach_port_objects.increment_make_send_count(
                transfer.object));
        if (transfer.disposition == disposition_make_send_once)
            state.mach_port_objects.make_send_once(transfer.object);
        return true;
    }

    std::uint32_t copyin_body(KernelSharedState& state, AddressSpace64& memory,
        std::uint32_t pid, std::span<const UserDescriptor> descriptors,
        Message& message, mach_transport::CopyinCleanup& cleanup)
    {
        const mach_transport::PortCopyin copyin { state, pid };
        bool circular = false;
        for (const auto& entry : descriptors) {
            const auto& descriptor = entry.canonical;
            const auto copy_port = [&](std::uint32_t name,
                                       std::optional<std::uint32_t> index) {
                if (name == ipc::null_name)
                    return true;
                const auto mark_dead = [&] {
                    if (index)
                        message.ool_port_arrays.back().dead_elements.push_back(
                            *index);
                    else
                        write_little_word(
                            message.bytes, descriptor.offset, ipc::dead_name);
                };
                if (name == ipc::dead_name) {
                    mark_dead();
                    return true;
                }
                const auto transfer = copyin.capture(
                    name, descriptor.disposition(), descriptor.offset, index);
                if (!transfer || !retain_message_right(state, pid, *transfer))
                    return false;
                if (transfer->right == ipc::Right::DeadName) {
                    mark_dead();
                    return true;
                }
                message.port_transfers.push_back(*transfer);
                if (transfer->right == ipc::Right::Receive &&
                    state.mach_port_objects.check_circularity(
                        transfer->object, message.destination))
                    circular = true;
                return true;
            };
            if (descriptor.kind == DescriptorKind::Port) {
                if (!copy_port(descriptor.address_or_name, std::nullopt))
                    return send_invalid_right;
                continue;
            }

            const auto ports =
                descriptor.kind == DescriptorKind::OutOfLinePorts;
            const auto element_size = ports ? word_size : 1U;
            const auto limit = ports ? maximum_message_io : maximum_ool_payload;
            if (descriptor.count_or_size > limit / element_size)
                return send_too_large;
            std::vector<std::byte> payload(
                descriptor.count_or_size * element_size);
            if (!memory.copy_out(entry.address, payload))
                return send_invalid_memory;
            if (descriptor.deallocate() && !payload.empty()) {
                const auto start = entry.address & ~user_page_mask;
                const auto size = (payload.size() + (entry.address - start) +
                                      user_page_mask) &
                                  ~user_page_mask;
                if (!memory.unmap(start, size))
                    return send_invalid_memory;
            }
            if (!ports) {
                message.ool_payloads.push_back(
                    { descriptor.offset, std::move(payload) });
                continue;
            }
            message.ool_port_arrays.push_back(
                { descriptor.offset, descriptor.count_or_size, { } });
            for (std::uint32_t index = 0; index < descriptor.count_or_size;
                ++index) {
                if (!copy_port(
                        read_little_word(payload, index * word_size), index)) {
                    cleanup.failed_array(descriptor.offset);
                    return send_invalid_right;
                }
            }
        }
        if (circular)
            cleanup.discard();
        return 0;
    }

    std::optional<std::uint32_t> reply_port_locked(KernelSharedState& state,
        Message& request, std::uint32_t id, std::uint32_t object)
    {
        const std::array payload { 1U, object, 0U,
            port_descriptor_metadata(disposition_move_send) };
        const std::array ports { Transfer { 28U, 0U, std::nullopt, object,
            ipc::Right::Send, disposition_move_send } };
        const auto count = object == ipc::null_name || object == ipc::dead_name ? 0U : 1U;
        return mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload,
            std::span { ports }.first(count), {}, true);
    }

    std::optional<std::uint32_t> voucher_message_locked(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id)
    {
        namespace voucher = xnu::mig::mach_voucher;
        const auto reply = [&](std::uint32_t status) {
            return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
                std::array { 0U, 1U, status });
        };
        const std::span<const std::byte> bytes = request.bytes;
        if (read_little_word(bytes, header_bits_offset) & message_complex_bit)
            return reply(darwin::mig::bad_arguments);
        if (request.destination == mach_task_identity::initial_host_self_name) {
            if (bytes.size() < 36)
                return reply(darwin::mig::bad_arguments);
            const auto count = read_little_word(bytes, 32);
            if (count > 5120 || count > bytes.size() - 36)
                return reply(darwin::mach::invalid_argument);
            const auto [error, created] = mach_voucher::create_locked(state, process,
                bytes.subspan(36, count));
            if (error)
                return reply(error);
            // A missing reply destination must also retire a newly interned object.
            retain_kernel_send_right_locked(state, created.object);
            const auto result = reply_port_locked(state, request, id, created.object);
            release_kernel_send_right_locked(state, created.object);
            return result;
        }
        const auto content = id == voucher::id(voucher::Routine::extract_attr_content);
        const auto command = id == voucher::id(voucher::Routine::attr_command);
        if (!content && !command && id != voucher::id(voucher::Routine::extract_attr_recipe))
            return reply(darwin::mig::bad_id);
        if (bytes.size() < (command ? 48U : 40U))
            return reply(darwin::mig::bad_arguments);
        const auto key = read_little_word(bytes, 32);
        auto capacity = read_little_word(bytes, 36);
        auto& value = state.mach_vouchers.at(request.destination);
        std::vector<std::byte> data;
        if (command) {
            const auto count = read_little_word(bytes, 40);
            if (count > 4096 || ((count + 3U) & ~3U) > bytes.size() - 48)
                return reply(darwin::mig::bad_arguments);
            const auto operation = capacity;
            capacity = read_little_word(bytes, 44 + ((count + 3U) & ~3U));
            if (const auto error = value.command(key, operation, bytes.subspan(44, count),
                    capacity, process.pid, state.next_subactivity_id, data))
                return reply(error);
        } else {
            data = value.extract(key, !content);
        }
        if (data.size() > capacity)
            return reply(darwin::mach::no_space);
        std::vector<std::uint32_t> payload(4 + (data.size() + 3) / 4);
        payload[1] = 1;
        payload[3] = static_cast<std::uint32_t>(data.size());
        std::ranges::copy(data, std::as_writable_bytes(std::span { payload }.subspan(4)).begin());
        return mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload);
    }

    // The dyld image notifications in task.defs feed kdebug, independently
    // of TASK_DYLD_INFO. With tracing disabled XNU consumes the OOL copy
    // without retaining an image list.
    constexpr std::uint32_t register_dyld_images = 3444;
    constexpr std::uint32_t unregister_dyld_images = 3445;
    constexpr std::uint32_t register_dyld_cache = 3447;

    std::uint32_t dyld_notification(
        const Message& request, std::uint32_t id, std::uint32_t task_pid)
    {
        constexpr std::uint32_t image_size = 40; // dyld_kernel_image_info_t
        const auto& bytes = request.bytes;
        const auto complex =
            read_little_word(bytes, header_bits_offset) & message_complex_bit;
        if (id == register_dyld_cache) {
            // One inline image, no_cache and private_cache.
            if (complex || bytes.size() != message_header_size +
                                               ndr_record_size + image_size +
                                               2 * word_size)
                return darwin::mig::bad_arguments;
            return task_pid == request.sender_pid ? 0U
                                                  : darwin::mach::invalid_task;
        }
        constexpr auto count_offset =
            complex_descriptor_base + descriptor_size + ndr_record_size;
        if (!complex || bytes.size() != count_offset + word_size ||
            read_little_word(bytes, complex_descriptor_count_offset) != 1 ||
            request.ool_payloads.size() != 1)
            return darwin::mig::bad_arguments;
        const auto& images = request.ool_payloads.front();
        const auto count = read_little_word(bytes, count_offset);
        if (images.descriptor_offset != complex_descriptor_base ||
            images.bytes.size() != std::uint64_t { count } * image_size)
            return darwin::mig::bad_arguments;
        return count ? 0U : darwin::mach::invalid_address;
    }

    std::optional<std::uint32_t> dispatch_kernel_message(
        KernelSharedState& state, AddressSpace64& memory,
        const DeviceModel& device, Output& output, const ProcessContext& process,
        Message& request, XnuScheduler* scheduler, const Cpu64& cpu,
        std::uint32_t caller_slot,
        const Arm64DarwinKernel::ThreadStateQuery& saved_state)
    {
        const auto id =
            read_little_word(request.bytes, header_identifier_offset);
        if (state.darwin_version >= DarwinGeneration::Ios8 &&
            ((request.destination == mach_task_identity::initial_host_self_name &&
                 id == xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_create_mach_voucher)) ||
                state.mach_vouchers.contains(request.destination)))
            return voucher_message_locked(state, process, request, id);
        if (id == vm_mig::arm64_region::identifier)
            return vm_mig::arm64_region::dispatch_locked(
                state, memory, process, request);
        if (vm_mig::arm64_transfer::handles(id))
            return vm_mig::arm64_transfer::dispatch_locked(state, request, id);
        if (vm_mig::arm64_memory_entry::handles(id))
            return vm_mig::arm64_memory_entry::dispatch_locked(state, request, id);
        if (id == vm_mig::arm64_purgable::identifier)
            return vm_mig::arm64_purgable::dispatch_locked(state, request);
        if (id == vm_mig::arm64_remap::identifier)
            return vm_mig::arm64_remap::dispatch_locked(state, request, output);
        const auto task = state.task_port_pids.find(request.destination);
        const bool is_task = task != state.task_port_pids.end();
        if (is_task && state.darwin_version >= DarwinGeneration::Ios10 &&
            (id == register_dyld_images || id == unregister_dyld_images ||
                id == register_dyld_cache)) {
            const auto result = dyld_notification(request, id, task->second);
            return mach_ipc::enqueue_kernel_reply_locked(
                state, request, id, std::array { 0U, 1U, result });
        }
        if (is_task && task_mig::TraceMemory::handles(id))
            return task_mig::TraceMemory::dispatch_locked(
                memory, state, process.pid, request.destination, request);
        if (is_task && port_mig::Membership::handles(id))
            return port_mig::Membership::dispatch_locked(
                state, request.destination, request);
        if (is_task && port_mig::Notifications::handles(id))
            return port_mig::Notifications::dispatch_locked(
                state, request.destination, request);
        if (is_task && port_mig::Attributes::handles(id))
            return port_mig::Attributes::dispatch_locked(
                state, request.destination, request);
        if (is_task && port_mig::Context::handles(id))
            return port_mig::Context::dispatch_locked(
                state, request.destination, request);
        if (is_task && id == port_mig::Peek::identifier)
            return port_mig::Peek::dispatch_arm64_locked(state, request);
        if (is_task && port_mig::Queries::handles(id))
            return port_mig::Queries::dispatch_locked(
                state, request.destination, request);
        if (is_task && task_mig::SpecialPorts::handles(id)) {
            using namespace xnu::mig::task;
            if (id == xnu::mig::task::id(Routine::task_get_special_port) &&
                request.bytes.size() == 36U &&
                (read_little_word(request.bytes, 0U) & message_complex_bit) == 0) {
                const auto selector = read_little_word(request.bytes, 32U);
                std::string_view operation;
                if (selector == 4U)
                    operation = "mach-bootstrap";
                else if (selector == 3U)
                    operation = "mach-task-name";
                else if (selector == 1U && task->second != request.sender_pid)
                    operation = "mach-priv-task-port";
                if (!operation.empty() && bsd::sandbox::enforce_locked(
                        state, request.sender_pid, { .operation = operation })) {
                    return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
                        std::array { 0U, 1U, 8U }); // KERN_NO_ACCESS
                }
            }
            return task_mig::SpecialPorts::dispatch_locked(
                state, request.destination, request);
        }
        if (is_task && task_mig::RegisteredPorts::handles(id))
            return task_mig::RegisteredPorts::dispatch_locked(
                state, request.destination, request);
        if (task_mig::Enumeration::handles(id)) {
            const auto* reply = request.reply_object
                ? state.mach_port_objects.find(*request.reply_object) : nullptr;
            if (request.destination_send_object != request.destination ||
                !is_task || task->second != process.pid ||
                !reply || reply->receive_owner != process.pid) {
                return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
                    std::array { 0U, 1U, darwin::mach::invalid_argument });
            }
            return task_mig::Enumeration::dispatch_locked(
                state, request.destination, request);
        }
        if (task_mig::Information::handles(id))
            return task_mig::Information::dispatch_arm64_locked(
                state, process, request, scheduler);
        if (is_task && task_mig::Semaphore::handles(id))
            return task_mig::Semaphore::dispatch_locked(
                state, request.destination, request);
        using ThreadRoutine = xnu::mig::thread_act::Routine;
        if (id == xnu::mig::thread_act::id(ThreadRoutine::thread_get_exception_ports))
            return mach_exception_ports::get_locked(state, request);
        if (id == xnu::mig::thread_act::id(ThreadRoutine::thread_set_exception_ports))
            return mach_exception_ports::thread_set_locked(state, request);
        const bool suspends = id == xnu::mig::thread_act::id(ThreadRoutine::thread_suspend);
        if (suspends || id == xnu::mig::thread_act::id(ThreadRoutine::thread_resume)) {
            const auto reply = [&](std::uint32_t result) {
                return mach_ipc::enqueue_kernel_reply_locked(
                    state, request, id, std::array { 0U, 1U, result });
            };
            if (request.bytes.size() != message_header_size ||
                (read_little_word(request.bytes, header_bits_offset) & message_complex_bit) != 0)
                return reply(darwin::mig::bad_arguments);
            const auto owner = find_thread_owner(state, request.destination);
            if (!scheduler || !owner || request.destination_send_object != request.destination)
                return reply(darwin::mach::invalid_argument);
            const XnuThreadId thread { owner->first, owner->second };
            if (!scheduler->contains(thread))
                return reply(darwin::mach::terminated);
            const bool changed = suspends ? scheduler->suspend_thread(thread)
                                          : scheduler->resume_thread(thread);
            return reply(changed ? darwin::mach::success : darwin::mach::failure);
        }
        if (thread_mig::State::handles_arm64_get(id)) {
            return thread_mig::State::dispatch_arm64_get_locked(
                state, process, request, [&](std::uint32_t slot) {
                    if (slot == caller_slot)
                        return &cpu.state();
                    return saved_state ? saved_state(slot) : nullptr;
                });
        }
        if ((thread_mig::Information::handles(id) || thread_mig::Policy::handles(id)) &&
            find_thread_owner(state, request.destination)) {
            const std::function<std::optional<XnuThreadStatistics>(
                std::uint32_t, std::uint32_t)> query =
                [scheduler](std::uint32_t pid, std::uint32_t slot) {
                    return scheduler ? scheduler->statistics({ pid, slot })
                                     : std::nullopt;
                };
            if (thread_mig::Information::handles(id))
                return thread_mig::Information::dispatch_locked(
                    state, request.destination, request, query);

            const auto priority = [&](std::uint32_t pid) {
                return xnu::scheduler::default_base_priority -
                       state.processes.at(pid).nice_value;
            };
            const std::function<bool(std::uint32_t, std::uint32_t,
                std::uint32_t, std::int32_t)> legacy =
                [&](std::uint32_t pid, std::uint32_t slot,
                    std::uint32_t policy, std::int32_t requested) {
                    return scheduler && state.processes.contains(pid) &&
                           scheduler->set_legacy_policy({ pid, slot },
                               policy == darwin::mach::thread_policy::legacy_timeshare_policy,
                               priority(pid), requested);
                };
            const std::function<bool(std::uint32_t, std::uint32_t, std::uint32_t,
                std::span<const std::uint32_t>)> apply =
                [&](std::uint32_t pid, std::uint32_t slot, std::uint32_t flavor,
                    std::span<const std::uint32_t> words) {
                    using namespace darwin::mach::thread_policy;
                    const XnuThreadId thread { pid, slot };
                    if (!scheduler || !state.processes.contains(pid))
                        return false;
                    if (flavor == extended_policy) {
                        return scheduler->set_requested_qos(thread, { }) &&
                               scheduler->set_timeshare(thread,
                                   words.empty() || words.front() == 1U);
                    }
                    if (flavor == time_constraint_policy &&
                        words.size() >= time_constraint_policy_word_count) {
                        return scheduler->set_realtime_policy(thread,
                                   { words[realtime_period_index],
                                       words[realtime_computation_index],
                                       words[realtime_constraint_index],
                                       words[realtime_preemptible_index] },
                                   cpu.counter_frequency()) &&
                               scheduler->set_requested_qos(thread, { });
                    }
                    if (flavor == precedence_policy && !words.empty()) {
                        return scheduler->set_precedence(thread, priority(pid),
                            std::bit_cast<std::int32_t>(words.front()));
                    }
                    return false;
                };
            return thread_mig::Policy::dispatch_locked(state, request.destination,
                request, apply, legacy, query, cpu.counter_frequency());
        }
        if (id == xnu::mig::task::id(
                      xnu::mig::task::Routine::task_get_exception_ports) &&
            is_task)
            return mach_exception_ports::get_locked(state, request);
        if (id == xnu::mig::task::id(
                      xnu::mig::task::Routine::task_set_exception_ports) &&
            is_task)
            return mach_exception_ports::task_set_locked(state, request);
        if (request.destination == mach_task_identity::initial_host_self_name) {
            // mach_host.defs: mach_zone_force_gc(host_t) takes no body.
            // There is no separate zone cache here. Unused IPC allocations
            // are already released when their final references disappear.
            constexpr std::uint32_t mach_zone_force_gc = 221;
            if (id == mach_zone_force_gc && state.darwin_version >= DarwinGeneration::Ios9) {
                const auto valid = request.bytes.size() == message_header_size &&
                    !(read_little_word(request.bytes, 0) & message_complex_bit);
                return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
                    std::array { 0U, 1U, valid ? 0U : darwin::mig::bad_arguments });
            }
            namespace host_priv = xnu::mig::host_priv;
            const auto set_special = id ==
                host_priv::id(host_priv::Routine::host_set_special_port);
            const auto set_exception = id ==
                host_priv::id(host_priv::Routine::host_set_exception_ports);
            const auto get_special = id ==
                host_priv::id(host_priv::Routine::host_get_special_port);
            const auto get_exception = id ==
                host_priv::id(host_priv::Routine::host_get_exception_ports);
            if (set_special || set_exception || get_special || get_exception) {
                // The compatibility host object represents both public and
                // privileged host ports. Only root receives host_priv in XNU.
                if (request.sender_uid != 0U) {
                    const std::array<std::uint32_t, 3> reply {
                        0, 1, darwin::mach::invalid_argument
                    };
                    return mach_ipc::enqueue_kernel_reply_locked(
                        state, request, id, reply);
                }
                if (bsd::sandbox::enforce_locked(state, request.sender_pid,
                        { .operation = "mach-priv-host-port" })) {
                    return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
                        std::array { 0U, 1U, 8U }); // KERN_NO_ACCESS
                }
                if (get_exception)
                    return mach_exception_ports::get_locked(state, request);
                if (get_special) {
                    if (request.bytes.size() != 40 ||
                        (read_little_word(request.bytes, 0) & message_complex_bit))
                        return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
                            std::array { 0U, 1U, darwin::mig::bad_arguments });
                    const auto which = read_little_word(request.bytes, 36);
                    // XNU ignores the node argument, normally HOST_LOCAL_NODE (-1).
                    if (!which || which > host_mig::maximum_special_port(state.darwin_version))
                        return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
                            std::array { 0U, 1U, darwin::mach::invalid_argument });
                    if (which == 1 || which == 2)
                        return reply_port_locked(state, request, id,
                            mach_task_identity::initial_host_self_name);
                    if (which == 3)
                        return reply_port_locked(state, request, id,
                            mach_task_identity::initial_io_master_name);
                    const auto port = state.host_special_ports.find(which);
                    return reply_port_locked(state, request, id,
                        port == state.host_special_ports.end() ? ipc::null_name : port->second);
                }
                return set_special
                    ? host_mig::set_special_port_locked(state, request)
                    : mach_exception_ports::host_set_locked(state, request);
            }
        }
        if (host_mig::ServicePorts::handles(id))
            return host_mig::ServicePorts::dispatch_locked(
                state, request.destination, request);
        if (id == xnu::mig::mach_host::id(
                      xnu::mig::mach_host::Routine::host_request_notification))
            return host_mig::CalendarNotifications::dispatch_locked(state, request);
        if (host_mig::Information::handles(id))
            return host_mig::Information::dispatch_locked(memory, state,
                device.processor.topology.logical_cpu_count,
                device.memory.usable_ram_bytes, request.destination, request);
        if (const auto clock =
                kernel_clock::Server::identify(request.destination, id))
            return kernel_clock::Server::dispatch_locked(state, *clock, request);
        if (kernel_iokit::dispatch_arm64_display_locked(
                memory, state, process, request))
            return 0;
        output.line(
            "[arm64] unimplemented kernel MIG id=" + std::to_string(id));
        const std::array<std::uint32_t, 3> reply { 0, 1, darwin::mig::bad_id };
        return mach_ipc::enqueue_kernel_reply_locked(state, request, id, reply);
    }

    std::uint32_t return_unsent_message(KernelSharedState& state,
        AddressSpace64& memory, std::uint32_t pid, std::uint64_t address,
        Message& message, std::uint32_t error);

    std::uint64_t deadline_after(std::uint64_t now, std::uint64_t duration)
    {
        return now + std::min(
                         duration, std::numeric_limits<std::uint64_t>::max() - now);
    }

    std::uint64_t tick_deadline(std::uint64_t now, std::uint32_t timeout,
        std::uint32_t frequency)
    {
        const auto scaled = std::uint64_t { timeout } * frequency;
        return deadline_after(now, scaled / 1000 + (scaled % 1000 != 0));
    }

    std::uint64_t send_receive_deadline(const KernelSharedState& state,
        std::uint32_t timeout)
    {
        return deadline_after(state.clock.now(),
            std::uint64_t { timeout } * darwin::mach::scheduler::nanoseconds_per_millisecond);
    }

    std::uint32_t send_message(KernelSharedState& state, AddressSpace64& memory,
        const DeviceModel& device, Output& output,
        const ProcessContext& process, std::uint32_t slot,
        std::uint64_t address, std::uint32_t size, std::uint32_t options,
        std::uint32_t timeout, std::uint32_t override_priority, SendWaiters::Handle& pending,
        XnuScheduler* scheduler, const Cpu64& cpu,
        const Arm64DarwinKernel::ThreadStateQuery& saved_state)
    {
        if (size < message_header_size || size % word_size != 0)
            return send_message_too_small;
        if (size > maximum_message_io)
            return send_too_large;
        Message message;
        if (size <= spare_message_bytes.capacity())
            message.bytes.swap(spare_message_bytes);
        message.bytes.resize(size);
        if (!memory.copy_out(address, message.bytes))
            return send_invalid_data;
        const auto destination_name =
            read_little_word(message.bytes, header_remote_port_offset);
        const auto reply_name =
            read_little_word(message.bytes, header_local_port_offset);
        const auto bits = mach_transport::UserHeader::copyin_bits(
            read_little_word(message.bytes, header_bits_offset), reply_name,
            state.darwin_version);
        if (!bits ||
            !mach_ipc::normalize_send_header(message.bytes, size, *bits))
            return send_invalid_header;

        const auto voucher_name = read_little_word(message.bytes, header_voucher_offset);
        const auto voucher = mach_transport::VoucherHeader::validate_locked(state,
            process.pid, destination_name, reply_name, *bits, voucher_name);
        if (voucher.error)
            return voucher.error;
        const auto voucher_type = (*bits >> 16U) & 0x1fU;
        if (voucher_type && !voucher.object)
            write_little_word(message.bytes, header_bits_offset,
                (*bits & ~0x001f0000U) | (disposition_move_send << 16U));
        const mach_transport::PortCopyin copyin { state, process.pid };
        const auto destination = copyin.capture(
            destination_name, *bits & 0xffU, header_remote_port_offset);
        if (!destination || (destination->right != ipc::Right::Send &&
                                destination->right != ipc::Right::SendOnce))
            return send_invalid_destination;
        const auto* port = state.mach_port_objects.find(destination->object);
        if (!port)
            return send_invalid_destination;
        // Copyin may move rights and change port state. Snapshot only the
        // fields needed after it, retaining the donation target if applicable.
        const bool kernel_owned = port->kernel_owned;
        const auto queue_limit = port->queue_limit;
        const auto importance = !kernel_owned && port->importance_receiver &&
                state.darwin_version == DarwinGeneration::Ios7 &&
                !(options & mach_transport::option_send_no_importance)
            ? port->importance : nullptr;
        std::array<Transfer, 2> header_rights { *destination, { } };
        std::size_t rights_count = 1;
        if (reply_name != ipc::null_name && reply_name != ipc::dead_name) {
            const auto reply = copyin.capture(
                reply_name, (*bits >> 8U) & 0xffU, header_local_port_offset);
            if (!reply)
                return send_invalid_reply;
            header_rights[rights_count++] = *reply;
        }
        const auto transfers = std::span { header_rights }.first(rights_count);
        if (!can_move_header_rights(state, process.pid, transfers))
            return send_invalid_right;
        if (!retain_message_right(state, process.pid, *destination))
            return send_invalid_right;
        if (destination->right == ipc::Right::Send)
            message.destination_send_object = destination->object;
        else
            message.destination_send_once_object = destination->object;
        mach_transport::CopyinCleanup cleanup { state, message,
            message.destination_send_once_object };

        if (rights_count == 2) {
            const auto& reply = header_rights[1];
            if (!retain_message_right(state, process.pid, reply))
                return send_invalid_right;
            if (reply.right == ipc::Right::DeadName) {
                write_little_word(
                    message.bytes, header_local_port_offset, ipc::dead_name);
            } else {
                message.reply_object = reply.object;
                message.reply_right = reply.right;
            }
        }
        if (voucher.object) {
            const Transfer transfer { header_voucher_offset, voucher_name, std::nullopt,
                *voucher.object, ipc::Right::Send, voucher_type };
            if (!retain_message_right(state, process.pid, transfer))
                return send_invalid_voucher;
            message.voucher_object = voucher.object;
            message.voucher_right = ipc::Right::Send;
        }
        message.destination = destination->object;
        message.sender_pid = process.pid;
        message.sender_uid = process.effective_uid;
        message.sender_gid = process.effective_gid;
        if (const auto sender = state.processes.find(process.pid);
            sender != state.processes.end())
            message.sender_audit_token =
                sender->second.audit_token(process.pid);
        if ((*bits & message_complex_bit) != 0) {
            const auto descriptors = canonicalize_descriptors(message.bytes);
            if (descriptors.error != 0U)
                return descriptors.error;
            if (const auto error = copyin_body(state, memory, process.pid,
                    descriptors.entries, message, cleanup))
                return error;
            // A circular receive capability was already destroyed during copyin.
            if (!message.destination_send_object &&
                !message.destination_send_once_object)
                return 0;
        }
        cleanup.commit();
        if (kernel_owned) {
            if (message.destination_send_once_object) {
                state.mach_port_objects.release_send_once(
                    *message.destination_send_once_object);
                message.destination_send_once_object.reset();
            }
            static_cast<void>(dispatch_kernel_message(
                state, memory, device, output, process, message, scheduler, cpu,
                slot, saved_state));
            recycle_message_bytes(message);
            return 0;
        }

        // Darwin 13 takes a fixed port assertion at send time, including
        // while waiting for queue capacity. The sender's later policy
        // transitions do not change a message already copied into the kernel.
        try {
            if (state.darwin_version >= DarwinGeneration::Ios8) {
                message.qos = mach_transport::copyin_message_qos(state, message, options, override_priority);
                mach_transport::copyin_message_importance(state, process, message,
                    options, state.mach_port_objects.find(message.destination));
            } else if (importance && process.execution_policy->importance()->donating()) {
                message.importance = ipc::ImportanceAssertion::create(importance, {}, true);
            }
        } catch (const std::bad_alloc&) {
            return return_unsent_message(state, memory, process.pid, address, message, send_no_buffer);
        }

        const auto depth = state.mach_message_count_locked(message.destination);
        constexpr std::size_t kernel_queue_limit = 65'536;
        if (depth >= queue_limit &&
            (destination->right != ipc::Right::SendOnce || depth >= kernel_queue_limit)) {
            if ((options & option_send_notify) != 0U &&
                destination->right == ipc::Right::Send) {
                const auto notify = state.mach_dead_name_notifications.find(
                    { process.pid, destination_name });
                if (notify != state.mach_dead_name_notifications.end() &&
                    notify->second.send_possible) {
                    notify->second.armed = true;
                    state.mach_send_possible_armed_destinations.insert(message.destination);
                }
            }
            const bool timed = (options & option_send_timeout) != 0U;
            if (timed && timeout == 0U)
                return return_unsent_message(
                    state, memory, process.pid, address, message, send_timed_out);
            if (depth >= kernel_queue_limit)
                return return_unsent_message(
                    state, memory, process.pid, address, message, send_no_buffer);

            const auto deadline = timed
                ? std::optional { send_receive_deadline(state, timeout) }
                : std::nullopt;
            // Wait on the object rather than its receive owner or local name.
            // A moved receive right leaves its queue and reservations intact.
            try {
                pending = state.mach_send_waiters.wait(std::move(message),
                    process.pid, slot, destination->object, deadline);
            } catch (const std::bad_alloc&) {
                return return_unsent_message(
                    state, memory, process.pid, address, message, send_no_buffer);
            }
            return 0;
        }
        // IODataQueue sends a nonblocking, header-only wake to a single-slot
        // port. Only a queued wake can signal pressure on a forwarding client.
        const bool queue_wake =
            queue_limit == 1 && size == message_header_size &&
            (options & option_send_timeout) != 0 && timeout == 0 &&
            *bits == message_bits(disposition_copy_send) &&
            read_little_word(message.bytes, header_identifier_offset) == 0;
        const auto receiver = state.enqueue_mach_message_locked(
            destination->object, std::move(message));
        if (!receiver && queue_wake)
            kernel_iokit::hid::note_arm64_queue_wake_locked(
                state, process.pid, destination->object);
        return 0;
    }

    struct ReceiveDescriptor {
        mach_transport::Descriptor canonical;
        std::size_t offset;
        std::uint64_t address { };
    };

    struct WireReceive {
        std::vector<ReceiveDescriptor> descriptors;
        std::vector<std::byte> bytes;
        std::size_t message_size;
    };

    std::optional<WireReceive> make_user_wire(const Message& message,
        std::vector<std::byte> bytes, std::size_t message_size)
    {
        const auto descriptors =
            mach_transport::parse_descriptors(message.bytes);
        if (!descriptors || !message.receive_pointer_fixups.empty())
            return std::nullopt;
        WireReceive result { { }, { }, message_size };
        if (descriptors->empty()) {
            result.bytes = std::move(bytes);
            write_little_word(result.bytes, header_size_offset,
                static_cast<std::uint32_t>(result.message_size));
            return result;
        }
        result.descriptors.reserve(descriptors->size());
        result.bytes.reserve(bytes.size() + descriptors->size() *
            (wide_descriptor_size - descriptor_size));
        result.bytes.insert(result.bytes.end(), bytes.begin(),
            bytes.begin() + complex_descriptor_base);
        for (const auto& descriptor : *descriptors) {
            const auto port = descriptor.kind == DescriptorKind::Port;
            const auto offset = result.bytes.size();
            result.descriptors.push_back({ descriptor, offset });
            result.bytes.resize(
                offset + (port ? descriptor_size : wide_descriptor_size));
            if (port)
                write_little_word(
                    result.bytes, offset, descriptor.address_or_name);
            else {
                result.message_size += wide_descriptor_size - descriptor_size;
                write_little_word(
                    result.bytes, offset + 12U, descriptor.count_or_size);
            }
            auto metadata = descriptor.metadata;
            if (port || descriptor.kind == DescriptorKind::OutOfLinePorts) {
                metadata = replace_descriptor_disposition(metadata,
                    received_port_disposition(descriptor.disposition()));
            }
            if (descriptor.kind == DescriptorKind::OutOfLineMemory) {
                const auto copy = (metadata >> descriptor_copy_shift) & 0xffU;
                metadata = (metadata & ~descriptor_deallocate_mask) |
                           (copy == ool_copy_virtual ? 1U : 0U);
            }
            write_little_word(result.bytes, offset + 8U, metadata);
        }
        const auto body = descriptor_offset(descriptors->size());
        result.bytes.insert(result.bytes.end(), bytes.begin() + body, bytes.end());
        write_little_word(result.bytes, header_size_offset,
            static_cast<std::uint32_t>(result.message_size));
        return result;
    }

    std::optional<WireReceive> make_receive_wire(const Message& message,
        std::uint32_t name, std::uint32_t options, std::uint32_t sequence,
        std::uint64_t context, DarwinVersion version)
    {
        std::vector<std::byte> storage(
            mach_ipc::receive_buffer_size(message.bytes.size(), options, version));
        auto received = mach_ipc::prepare_received_message(
            message, storage, name, options, sequence, context, version);
        return received ? make_user_wire(
                              message, std::move(storage), received->message_size)
                        : std::nullopt;
    }

    class ReceiveMappings {
    public:
        explicit ReceiveMappings(AddressSpace64& memory)
            : memory_(memory)
        {
        }
        ~ReceiveMappings()
        {
            if (!committed_)
                for (const auto& [address, size] : allocations_)
                    static_cast<void>(memory_.unmap(address, size));
        }

        std::optional<std::uint64_t> allocate(std::size_t size)
        {
            if (size == 0)
                return 0;
            const auto rounded = (size + user_page_mask) & ~user_page_mask;
            const auto permissions =
                MemoryPermission::Read | MemoryPermission::Write;
            const auto address = memory_.allocate(
                rounded, permissions, 0, AddressSpace64::user_page_size);
            if (address)
                allocations_.emplace_back(*address, rounded);
            return address;
        }

        void commit() { committed_ = true; }

    private:
        AddressSpace64& memory_;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> allocations_;
        bool committed_ { };
    };

    std::optional<std::uint32_t> copyout_right(KernelSharedState& state,
        std::uint32_t pid, std::uint32_t object, ipc::Right right)
    {
        const auto name =
            mach_transport::PortCopyout { state, pid }(object, right);
        if (!name)
            return std::nullopt;
        if (right == ipc::Right::Send)
            release_inflight_send_right_locked(state, object);
        if (right == ipc::Right::Receive) {
            state.note_mach_queue_topology_change_locked(object);
            static_cast<void>(
                state.remove_mach_port_set_member_from_all_locked(object));
            static_cast<void>(
                state.mach_port_objects.set_receive_owner(object, pid));
        }
        return name;
    }

    bool map_descriptor(AddressSpace64& memory, const Message& message,
        WireReceive& received, ReceiveDescriptor& wire, ReceiveMappings& mappings)
    {
        const auto& d = wire.canonical;
        if (d.kind == DescriptorKind::Port)
            return true;
        const auto ports = d.kind == DescriptorKind::OutOfLinePorts;
        const auto limit =
            ports ? maximum_message_io / word_size : maximum_ool_payload;
        if (d.count_or_size > limit)
            return false;
        const auto address =
            mappings.allocate(d.count_or_size * (ports ? word_size : 1U));
        if (!address)
            return false;
        wire.address = *address;
        write_little_address(received.bytes, wire.offset, *address);
        if (d.count_or_size == 0)
            return true;
        if (ports) {
            const auto array = std::ranges::find(message.ool_port_arrays,
                d.offset, &Message::OolPortArray::descriptor_offset);
            if (array == message.ool_port_arrays.end() ||
                array->count != d.count_or_size)
                return false;
            for (const auto index : array->dead_elements) {
                if (index >= array->count ||
                    !memory.write32(
                        *address + std::uint64_t { index } * word_size,
                        ipc::dead_name))
                    return false;
            }
            return true;
        }
        const auto payload = std::ranges::find(message.ool_payloads,
            d.offset, &Message::OolPayload::descriptor_offset);
        return payload != message.ool_payloads.end() &&
               payload->bytes.size() == d.count_or_size &&
               memory.copy_to_user(*address, payload->bytes);
    }

    bool copyout_descriptors(KernelSharedState& state, AddressSpace64& memory,
        std::uint32_t pid, Message& message, WireReceive& received,
        ReceiveMappings& mappings)
    {
        for (auto& wire : received.descriptors) {
            if (!map_descriptor(memory, message, received, wire, mappings))
                return false;
        }
        for (auto& transfer : message.port_transfers) {
            const auto wire = std::ranges::find_if(
                received.descriptors, [&](const auto& entry) {
                    return entry.canonical.offset == transfer.descriptor_offset;
                });
            if (wire == received.descriptors.end())
                return false;
            const auto name =
                copyout_right(state, pid, transfer.object, transfer.right);
            if (!name)
                return false;
            transfer.right = ipc::Right::DeadName;
            if (transfer.array_index) {
                if (*transfer.array_index >= wire->canonical.count_or_size ||
                    !memory.write32(
                        wire->address +
                            std::uint64_t { *transfer.array_index } * word_size,
                        *name))
                    return false;
            } else {
                write_little_word(received.bytes, wire->offset, *name);
            }
        }
        return true;
    }

    std::uint32_t return_unsent_message(KernelSharedState& state,
        AddressSpace64& memory, std::uint32_t pid, std::uint64_t address,
        Message& message, std::uint32_t error)
    {
        auto wire = make_user_wire(message, message.bytes, message.bytes.size());
        if (!wire) {
            discard_mach_message_rights_locked(state, message);
            return error | ipc_space;
        }

        // Pseudo-copyout returns the rights without swapping the header
        // ports, and uses the same LP64 descriptors as normal copyout.
        const auto bits = read_little_word(wire->bytes, header_bits_offset);
        const auto converted_bits = (bits & 0xff00'0000U & ~bits_circular) |
            received_port_disposition(bits & 0xffU) |
            (received_port_disposition((bits >> 8U) & 0xffU) << 8U) |
            (received_port_disposition((bits >> 16U) & 0xffU) << 16U);
        write_little_word(wire->bytes, header_bits_offset, converted_bits);
        const auto restore_header = [&](std::size_t offset,
                                        std::optional<std::uint32_t>& object,
                                        ipc::Right right) {
            if (!object)
                return;
            const auto name = copyout_right(state, pid, *object, right);
            write_little_word(wire->bytes, offset, name.value_or(ipc::null_name));
            if (name)
                object.reset();
            else
                error |= ipc_space;
        };
        restore_header(header_remote_port_offset,
            message.destination_send_object, ipc::Right::Send);
        restore_header(header_remote_port_offset,
            message.destination_send_once_object, ipc::Right::SendOnce);
        if (message.voucher_right)
            restore_header(header_voucher_offset, message.voucher_object, *message.voucher_right);
        if (message.reply_right)
            restore_header(header_local_port_offset, message.reply_object,
                *message.reply_right);

        for (auto& descriptor : wire->descriptors) {
            if (descriptor.canonical.kind == DescriptorKind::OutOfLinePorts) {
                const auto offset = descriptor.offset + 8U;
                const auto metadata = read_little_word(wire->bytes, offset);
                write_little_word(wire->bytes, offset,
                    (metadata & ~0xffffU) | (ool_copy_virtual << 8U) | 1U);
            }
            ReceiveMappings mappings { memory };
            if (map_descriptor(memory, message, *wire, descriptor, mappings)) {
                mappings.commit();
            } else {
                descriptor.address = 0;
                write_little_address(wire->bytes, descriptor.offset, 0);
                write_little_word(wire->bytes, descriptor.offset + 12U, 0);
                error |= vm_space;
            }
        }
        for (auto& transfer : message.port_transfers) {
            const auto descriptor = std::ranges::find_if(
                wire->descriptors, [&](const auto& entry) {
                    return entry.canonical.offset == transfer.descriptor_offset;
                });
            if (descriptor == wire->descriptors.end() ||
                (transfer.array_index && descriptor->address == 0))
                continue;
            const auto name = copyout_right(state, pid, transfer.object, transfer.right);
            if (name)
                transfer.right = ipc::Right::DeadName;
            else
                error |= ipc_space;
            if (transfer.array_index) {
                if (!memory.write32(descriptor->address +
                        std::uint64_t { *transfer.array_index } * word_size,
                        name.value_or(ipc::null_name)))
                    error |= vm_space;
            } else {
                write_little_word(wire->bytes, descriptor->offset,
                    name.value_or(ipc::null_name));
            }
        }
        discard_mach_message_rights_locked(state, message);

        // An inaccessible tail does not replace the send error or prevent
        // native copyout of the preceding writable pages.
        std::span<const std::byte> bytes = wire->bytes;
        while (!bytes.empty()) {
            const auto count = std::min<std::size_t>(bytes.size(),
                AddressSpace64::page_size - (address & (AddressSpace64::page_size - 1U)));
            if (!memory.copy_to_user(address, bytes.first(count)))
                break;
            address += count;
            bytes = bytes.subspan(count);
        }
        return error;
    }

    std::uint32_t receive_large_status(AddressSpace64& memory,
        std::uint64_t address, std::uint32_t capacity, std::uint32_t size)
    {
        if (capacity >= header_remote_port_offset &&
            (!memory.accessible(
                 address, header_remote_port_offset, MemoryPermission::Write) ||
                !memory.write32(address + header_size_offset, size)))
            return receive_invalid_data;
        return receive_too_large;
    }

    std::optional<std::uint32_t> receive_message(KernelSharedState& state,
        AddressSpace64& memory, const ProcessContext& process, std::uint32_t receive_name,
        std::uint64_t address, std::uint32_t capacity, std::uint32_t options,
        std::uint32_t timeout,
        KernelSharedState::MachReceiveWaiters::Ticket* ticket = nullptr,
        std::uint64_t* message_size = nullptr,
        std::vector<bsd::sandbox::AuditToken>* senders = nullptr,
        PendingMachReceive* pending = nullptr, bool include_trailer = false)
    {
        using WaitState = KernelSharedState::MachReceiveWaiters::State;
        const auto pid = process.pid;
        if (ticket) {
            if (ticket->state == WaitState::TooLarge)
                return receive_large_status(
                    memory, address, capacity, ticket->message_size);
            if (ticket->state == WaitState::PortChanged)
                return receive_port_changed;
            if (ticket->state == WaitState::TimedOut)
                return receive_timed_out;
        }
        const auto object =
            ticket ? ticket->receive.receive_object
                   : resolve_receive_object(state, pid, receive_name);
        if (!object)
            return receive_invalid_name;
        const bool handed_off = ticket && ticket->message.has_value();
        if (ticket && !handed_off) {
            const auto port_set = ticket->receive.receive_is_port_set;
            const auto right =
                port_set ? ipc::Right::PortSet : ipc::Right::Receive;
            if (!(port_set ? state.mach_port_sets.contains(*object)
                           : state.mach_port_objects.contains(*object)) ||
                !state.mach_namespaces.owns_right(pid, *object, right))
                return receive_port_changed;
        }
        bool saw_message = false;
        decltype(state.mach_queues)::mapped_type* selected_queue = nullptr;
        const auto queued = [&](std::uint32_t candidate) {
            const auto queue = state.mach_queues.find(candidate);
            if (queue == state.mach_queues.end() || queue->second.empty())
                return false;
            saw_message = true;
            const auto* first =
                state.preferred_mach_receive_waiter_locked(candidate);
            if (first && first != ticket)
                return false;
            selected_queue = &queue->second;
            return true;
        };
        auto destination = handed_off ? ticket->destination : *object;
        if (!handed_off) {
            if (const auto member = state.select_mach_port_set_member_locked(*object, queued)) {
                destination = *member;
            } else if (!queued(destination)) {
                // A waiter ahead of us can retire without a new enqueue.
                // Only a genuinely empty queue is stable until its next change.
                if ((options & option_receive_timeout) != 0U && timeout == 0U)
                    return receive_timed_out;
                if (ticket)
                    pending = &ticket->receive;
                if (pending) {
                    pending->receive_object = *object;
                    pending->observed_queue_generation = saw_message ? 0 :
                        state.mach_receive_generation_snapshot(*object);
                }
                return std::nullopt;
            }
        }

        const auto trailer =
            (options >> trailer_elements_shift) & trailer_elements_mask;
        std::uint64_t context = 0;
        if (trailer == 4U) { // MACH_RCV_TRAILER_CTX
            const auto found = state.mach_port_contexts.find(destination);
            if (found != state.mach_port_contexts.end())
                context = found->second;
        }
        const auto sequence = handed_off ? ticket->sequence_number
            : trailer == trailer_null ? 0U
            : state.mach_port_objects.sequence_number(destination).value_or(0);
        const auto local_name = [&]() -> std::optional<std::uint32_t> {
            if (handed_off && !state.mach_port_objects.contains(destination))
                return ipc::dead_name;
            if (handed_off && !state.mach_namespaces.owns_right(
                                  pid, destination, ipc::Right::Receive))
                return ipc::null_name;
            return state.mach_namespaces.copyout(
                pid, destination, ipc::type_mask(ipc::Right::Receive));
        }();
        if (!local_name)
            return receive_invalid_name;
        auto& source = handed_off ? *ticket->message : selected_queue->front();
        // Keep the original queued message untouched until MACH_RCV_LARGE
        // has been checked. The common formatter initializes padding and the
        // requested trailer, including voucher and audit fields.
        std::array<std::byte, inline_message_limit + trailer_audit_size + 8> scratch;
        std::optional<WireReceive> expanded;
        std::span<std::byte> bytes;
        std::size_t size = source.bytes.size();
        if (size >= message_header_size && size <= inline_message_limit &&
            source.receive_pointer_fixups.empty() && source.port_transfers.empty() &&
            !(read_little_word(source.bytes, header_bits_offset) & message_complex_bit)) {
            if (auto received = mach_ipc::prepare_received_message(source, scratch,
                    *local_name, options, sequence, context, state.darwin_version)) {
                bytes = received->bytes;
                write_little_word(bytes, header_size_offset, static_cast<std::uint32_t>(size));
            }
        } else {
            expanded = make_receive_wire(source, *local_name, options, sequence,
                context, state.darwin_version);
            if (expanded) {
                bytes = expanded->bytes;
                size = expanded->message_size;
            }
        }
        if (!bytes.empty() && message_size)
            *message_size = include_trailer && bytes.size() <= capacity
                                ? bytes.size()
                                : size;
        if (!handed_off && bytes.size() > capacity && (options & option_receive_large) != 0)
            return receive_large_status(memory, address, capacity, static_cast<std::uint32_t>(size));

        auto message = std::move(source);
        if (handed_off) {
            ticket->message.reset();
        } else {
            selected_queue->pop_front();
            state.note_mach_message_dequeued_locked(destination);
            static_cast<void>(
                state.mach_port_objects.increment_sequence_number(destination));
        }
        if (message.destination_send_once_object) {
            state.mach_port_objects.release_send_once(
                *message.destination_send_once_object);
            message.destination_send_once_object.reset();
        }
        const auto finish = [&](std::uint32_t status) {
            discard_mach_message_rights_locked(state, message);
            recycle_message_bytes(message);
            return status;
        };
        if (bytes.empty())
            return finish(receive_invalid_data);
        if (bytes.size() > capacity)
            return finish(receive_too_large);
        // An inline message without rights or importance has no copyout
        // side effects to stage. A single-page write checks protection and
        // copies under one mapping lock. Keep the full preflight for split
        // buffers and before installing any mappings or rights.
        const bool direct = !expanded && !message.reply_object && !message.importance &&
            !message.voucher_object &&
            bytes.size() <= AddressSpace64::page_size - (address & (AddressSpace64::page_size - 1U));
        if (!direct && !memory.accessible(address, bytes.size(), MemoryPermission::Write))
            return finish(receive_invalid_data);

        ReceiveMappings mappings { memory };
        if (expanded && !copyout_descriptors(
                state, memory, pid, message, *expanded, mappings))
            return finish(receive_invalid_data);
        if (message.reply_object && message.reply_right) {
            const auto sender = copyout_right(
                state, pid, *message.reply_object, *message.reply_right);
            if (!sender)
                return finish(receive_invalid_data);
            write_little_word(bytes, header_remote_port_offset, *sender);
            message.reply_object.reset();
            message.reply_right.reset();
        }
        std::optional<mach_transport::ReceiveImportance> importance;
        if (message.importance || message.voucher_object) {
            const auto receive_flags = state.darwin_version >= DarwinGeneration::Ios8 ? options : 0U;
            importance.emplace(state, process, message, receive_flags, bytes);
            if (importance->error())
                return finish(importance->error());
            if (message.voucher_object && (receive_flags & option_receive_voucher)) {
                const auto name = copyout_right(state, pid, *message.voucher_object, ipc::Right::Send);
                if (!name)
                    return finish(receive_invalid_data);
                write_little_word(bytes, header_voucher_offset, *name);
                message.voucher_object.reset();
                message.voucher_right.reset();
            }
        }
        if (!(direct ? memory.write(address, bytes) : memory.copy_to_user(address, bytes)))
            return finish(receive_invalid_data);
        if (importance)
            importance->commit();
        mappings.commit();
        if (senders && trailer >= trailer_audit && message.sender_pid != 0 &&
            message.sender_audit_token[5] == message.sender_pid &&
            (pid == 1U || bsd::sandbox::is_preferences_manager_locked(state, pid))) {
            try {
                if (state.darwin_version >= DarwinGeneration::Ios8) {
                    // Keep one kernel-supplied token per live sender. An exec
                    // changes the generation checked again by sandbox_check.
                    const auto previous = std::ranges::find_if(*senders,
                        [&](const auto& token) { return token[5] == message.sender_pid; });
                    if (previous != senders->end()) {
                        *previous = message.sender_audit_token;
                        return finish(0);
                    }
                    std::erase_if(*senders, [&](const auto& token) {
                        const auto owner = state.processes.find(token[5]);
                        return owner == state.processes.end() || owner->second.exited;
                    });
                }
                senders->push_back(message.sender_audit_token);
            } catch (const std::bad_alloc&) {
                // Copyout completed. A later query can only deny without proof.
            }
        }
        return finish(0);
    }

} // namespace

std::uint32_t Arm64DarwinKernel::mach_voucher_trap(
    std::uint32_t trap, const Arguments& args)
{
    namespace mach = darwin::mach;
    auto& state = *shared_state_;
    constexpr std::uint32_t maximum_recipe_size = 5120;
    if (trap == 43) {
        const auto count = static_cast<std::uint32_t>(args[1]);
        if (!count || count > 16)
            return mach::invalid_argument;
        state.next_activity_id += count;
        return memory_.write64(args[2], state.next_activity_id - 1)
            ? mach::success : mach::memory_error;
    }
    const auto object = mach_support::resolve_name_with_right(state, pid(),
        static_cast<std::uint32_t>(args[0]), ipc::Right::Send);
    if (trap == 72) {
        const auto capacity = memory_.read32(args[3]);
        if (!capacity)
            return mach::memory_error;
        if (*capacity > maximum_recipe_size)
            return static_cast<std::uint32_t>(-307); // MIG_ARRAY_TOO_LARGE
        if (!object || !state.mach_vouchers.contains(*object))
            return send_invalid_destination;
        const auto recipe = state.mach_vouchers.at(*object).extract(
            static_cast<std::uint32_t>(args[1]), true);
        if (*capacity && !memory_.accessible(args[2], *capacity, MemoryPermission::Read))
            return mach::memory_error;
        if (recipe.size() > *capacity)
            return mach::no_space;
        if (!recipe.empty() && !memory_.copy_to_user(args[2], recipe))
            return mach::memory_error;
        return memory_.write32(args[3], static_cast<std::uint32_t>(recipe.size()))
            ? mach::success : mach::memory_error;
    }
    if (!object || *object != mach_task_identity::initial_host_self_name)
        return send_invalid_destination;
    const auto count = static_cast<std::uint32_t>(args[2]);
    if (count > maximum_recipe_size)
        return mach::invalid_argument;
    std::vector<std::byte> recipes(count);
    if (count && !memory_.copy_out(args[1], recipes))
        return mach::memory_error;
    const auto [error, voucher] = mach_voucher::create_locked(state, *process_, recipes);
    if (error)
        return error;
    retain_kernel_send_right_locked(state, voucher.object);
    const auto name = mach_self_port(voucher.object);
    release_kernel_send_right_locked(state, voucher.object);
    if (voucher.object && !name)
        return mach::resource_shortage;
    if (memory_.write32(args[3], name))
        return mach::success;
    if (name)
        static_cast<void>(mach_support::modify_port_references_locked(
            state, pid(), name, ipc::Right::Send, -1));
    return mach::memory_error;
}

struct Arm64DarwinKernel::MachSendWait {
    SendWaiters::Handle ticket;
    Arguments arguments;
    std::uint32_t trap;
    std::uint32_t frequency;
    std::optional<std::uint64_t> deadline;
};

std::optional<std::uint32_t> Arm64DarwinKernel::receive_kevent_mach_message_locked(
    std::uint32_t receive_name, std::uint64_t address, std::uint64_t capacity,
    std::uint32_t options, std::uint64_t& message_size,
    SandboxAuditSenders* senders, bool include_trailer)
{
    constexpr std::uint32_t trailer_mask = 0xff00'0000U;
    const auto receive_options =
        (options & (option_receive | option_receive_large | option_receive_voucher | trailer_mask)) |
        option_receive_timeout;
    const auto result = receive_message(*shared_state_, memory_, *process_,
        receive_name, address, static_cast<std::uint32_t>(capacity),
        receive_options, 0, nullptr, &message_size, senders, nullptr, include_trailer);
    return result == receive_timed_out ? std::nullopt : result;
}

std::uint32_t Arm64DarwinKernel::mach_message(
    Cpu64& cpu, std::uint32_t trap, const Arguments& args)
{
    const auto options = static_cast<std::uint32_t>(args[1]);
    const auto timeout = static_cast<std::uint32_t>(args[5]);
    if ((options & option_send) != 0) {
        SendWaiters::Handle pending;
        const auto error =
            send_message(*shared_state_, memory_, device_, output_, *process_,
                current_thread_slot_, args[0], static_cast<std::uint32_t>(args[2]),
                options, timeout, static_cast<std::uint32_t>(args[6]), pending, scheduler_, cpu, thread_state_query_);
        if (error)
            return error;
        if (pending) {
            const auto deadline = pending->deadline
                ? std::optional { tick_deadline(cpu.counter_ticks(), timeout,
                      cpu.counter_frequency()) }
                : std::nullopt;
            try {
                invalidate_wait_summary();
                const auto inserted = mach_send_waits_.try_emplace(
                    current_thread_slot_, std::make_shared<MachSendWait>(
                        MachSendWait { pending, args, trap, cpu.counter_frequency(),
                            deadline }));
                if (inserted.second) {
                    thread_blocked_ = true;
                    return 0;
                }
            } catch (const std::bad_alloc&) {
                // Retire the already-registered send before returning its rights.
            }
            shared_state_->mach_send_waiters.retire(pending);
            return return_unsent_message(*shared_state_, memory_, pid(), args[0],
                pending->message, send_no_buffer);
        }
    }
    if (!(options & option_receive)) {
        thread_blocked_ = false;
        return 0;
    }
    // Only a blocking timed receive can install a counter deadline. Sample
    // at the original boundary (after send, before probing the receive).
    const bool timed = (options & option_receive_timeout) && timeout;
    const auto result = begin_mach_receive_locked(current_thread_slot_, trap, args,
        timed ? cpu.counter_ticks() : 0, cpu.counter_frequency());
    thread_blocked_ = !result;
    return result.value_or(0U);
}

Arm64DarwinKernel::SandboxAuditSenders* Arm64DarwinKernel::audit_senders(
    std::uint32_t slot, bool begin_receive)
{
    if (shared_state_->darwin_version >= DarwinGeneration::Ios8)
        return &xpc_audit_senders_;
    if (pid() != 1U)
        return nullptr;
    auto& senders = sandbox_audit_senders_[slot];
    if (begin_receive)
        senders.clear();
    return &senders;
}

std::optional<std::uint32_t> Arm64DarwinKernel::begin_mach_receive_locked(
    std::uint32_t slot, std::uint32_t trap, const Arguments& args,
    std::uint64_t now, std::uint32_t frequency)
{
    const auto options = static_cast<std::uint32_t>(args[1]);
    if ((options & option_receive) == 0)
        return 0;
    auto* senders = audit_senders(slot, true);
    const auto timeout = static_cast<std::uint32_t>(args[5]);
    const auto address = trap == 32 && args[7] != 0 ? args[7] : args[0];
    const auto name = static_cast<std::uint32_t>(args[4]);
    const auto capacity = static_cast<std::uint32_t>(args[3]);
    PendingMachReceive pending {
        .receive_size = capacity,
        .receive_name = name,
        .options = options,
        .processor = slot,
        .deadline = std::nullopt,
        .receive_object = std::nullopt,
    };
    if (const auto result = receive_message(*shared_state_, memory_,
            *process_, name, address, capacity, options, timeout,
            nullptr, nullptr, senders, &pending))
        return *result;

    const auto ticket =
        shared_state_->allocate_mach_wait_queue_sequence_locked();
    std::optional<std::uint64_t> deadline;
    if ((options & option_receive_timeout) != 0) {
        deadline = tick_deadline(now, timeout, frequency);
        pending.deadline = send_receive_deadline(*shared_state_, timeout);
    }
    invalidate_wait_deadline();
    const auto [entry, inserted] = mach_receive_waits_.try_emplace(
        slot, MachReceiveWait { address, ticket, deadline });
    if (!inserted)
        return receive_interrupted;
    empty_receive_generation_.reset();
    pending.receive_is_port_set = shared_state_->mach_port_sets.contains(*pending.receive_object);
    pending.wait_queue_sequence = ticket;
    shared_state_->mach_receive_waiters.wait(process_->pid, pending, true);
    return std::nullopt;
}

std::optional<std::uint64_t> Arm64DarwinKernel::next_mach_deadline() const
{
    std::optional<std::uint64_t> earliest;
    for (const auto& [slot, wait] : mach_receive_waits_) {
        if (wait.deadline && (!earliest || *wait.deadline < *earliest))
            earliest = wait.deadline;
    }
    for (const auto& [slot, wait] : mach_send_waits_) {
        if (wait->deadline && (!earliest || *wait->deadline < *earliest))
            earliest = wait->deadline;
    }
    return earliest;
}

bool Arm64DarwinKernel::receive_poll_required(std::uint64_t now) const
{
    return !mach_receive_waits_.empty() &&
        (!empty_receive_generation_ || (receive_deadline_ && now >= *receive_deadline_) ||
            shared_state_->mach_queue_generation.dirty_since(
                receive_subscription_, *empty_receive_generation_));
}

void Arm64DarwinKernel::collect_ready_mach_messages_locked(
    std::uint64_t now, std::vector<Arm64ThreadWake>& ready)
{
    for (auto entry = mach_send_waits_.begin(); entry != mach_send_waits_.end();) {
        const auto slot = entry->first;
        const auto& wait = *entry->second;
        const auto& ticket = wait.ticket;
        const auto state = ticket->state.load(std::memory_order_relaxed);
        if (state == SendWaiters::State::Waiting &&
            (!wait.deadline || now < *wait.deadline)) {
            ++entry;
            continue;
        }
        shared_state_->mach_send_waiters.retire(ticket);
        std::optional<std::uint32_t> result;
        switch (state) {
        case SendWaiters::State::Waiting:
        case SendWaiters::State::TimedOut:
        case SendWaiters::State::Interrupted:
            result = return_unsent_message(*shared_state_, memory_, pid(),
                wait.arguments[0], ticket->message,
                state == SendWaiters::State::Interrupted ? send_interrupted
                                                         : send_timed_out);
            break;
        case SendWaiters::State::Granted:
        case SendWaiters::State::Destroyed:
            if (state == SendWaiters::State::Granted &&
                shared_state_->mach_port_objects.contains(ticket->destination)) {
                shared_state_->enqueue_mach_message_locked(
                    ticket->destination, std::move(ticket->message));
            } else {
                // XNU accepts a copied-in message when the receive side
                // disappears during the wait, and destroys its body.
                discard_mach_message_rights_locked(*shared_state_, ticket->message);
            }
            result = begin_mach_receive_locked(
                slot, wait.trap, wait.arguments, now, wait.frequency);
            break;
        case SendWaiters::State::Cancelled:
            break;
        }
        if (result)
            ready.push_back({ slot, *result, std::nullopt });
        invalidate_wait_summary();
        entry = mach_send_waits_.erase(entry);
    }

    // A granted send can enqueue or install a receive above. Test the
    // stamps afterwards, while the IPC lock still pins every ticket.
    if (!receive_poll_required(now))
        return;
    auto& waiters = shared_state_->mach_receive_waiters;
    const auto first_wake = ready.size();
    empty_receive_generation_ = shared_state_->mach_queue_generation_snapshot();
    Arm64WaitSources::Generation::DependencyMask dependencies;
    receive_deadline_.reset();
    for (const auto& [slot, wait] : mach_receive_waits_) {
        auto* ticket = waiters.find(wait.ticket);
        std::optional<std::uint32_t> result = receive_port_changed;
        if (ticket) {
            const auto& receive = ticket->receive;
            // A handoff or terminal ticket always wins over a simultaneous
            // timeout. Only a genuinely empty, still-waiting ticket can skip
            // the receive transaction and audit lookup.
            if (ticket->state == KernelSharedState::MachReceiveWaiters::State::Waiting &&
                !ticket->message && receive.receive_object &&
                receive.observed_queue_generation == shared_state_->mach_receive_generation_snapshot(
                    *receive.receive_object)) {
                result = std::nullopt;
            } else {
                auto* senders = audit_senders(slot, false);
                result = receive_message(*shared_state_, memory_, *process_,
                    receive.receive_name, wait.address, receive.receive_size,
                    receive.options, 1, ticket, nullptr, senders);
            }
        }
        if (!result && wait.deadline && *wait.deadline <= now)
            result = receive_timed_out;
        if (!result) {
            // A queued message behind an older waiter can become eligible
            // without an enqueue. Only cache genuinely empty receives.
            if (!ticket || !ticket->receive.receive_object ||
                !ticket->receive.observed_queue_generation) {
                empty_receive_generation_.reset();
            } else {
                dependencies.set(Arm64WaitSources::Generation::bucket(
                    *ticket->receive.receive_object));
            }
            if (wait.deadline && (!receive_deadline_ || *wait.deadline < *receive_deadline_))
                receive_deadline_ = wait.deadline;
            continue;
        }
        // A selected message that could not copy out still owns its rights.
        if (ticket && ticket->message)
            shared_state_->cancel_mach_receives_locked(process_->pid, slot);
        else
            waiters.retire(wait.ticket);
        ready.push_back({ slot, *result, std::nullopt });
    }
    if (ready.size() != first_wake) {
        empty_receive_generation_.reset();
        invalidate_wait_deadline();
        erase_woken_slots(mach_receive_waits_, std::span { ready }.subspan(first_wake));
    }
    // Direct handoffs, terminal tickets and port-set changes stamp the
    // receive object under mach_mutex. Arm only after a complete empty
    // pass. Any retirement can expose a FIFO successor without an enqueue.
    auto& queues = shared_state_->mach_queue_generation;
    if (empty_receive_generation_ && *empty_receive_generation_ == queues.snapshot()) {
        try {
            queues.update_subscription(receive_subscription_, dependencies);
        } catch (const std::bad_alloc&) {
            empty_receive_generation_.reset();
        }
    } else {
        empty_receive_generation_.reset();
        if (mach_receive_waits_.empty() && queues.matches(receive_subscription_))
            queues.update_subscription(receive_subscription_, {});
    }
}

void Arm64DarwinKernel::clear_mach_waits()
{
    const std::lock_guard lock { shared_state_->mach_mutex };
    sandbox_audit_senders_.clear();
    xpc_audit_senders_.clear();
    if (!mach_send_waits_.empty()) {
        shared_state_->cancel_mach_sends_locked(process_->pid);
        invalidate_wait_summary();
        mach_send_waits_.clear();
    }
    for (const auto& [slot, wait] : mach_receive_waits_)
        shared_state_->cancel_mach_receives_locked(process_->pid, slot);
    invalidate_wait_deadline();
    empty_receive_generation_.reset();
    auto& queues = shared_state_->mach_queue_generation;
    if (queues.matches(receive_subscription_))
        queues.update_subscription(receive_subscription_, {});
    mach_receive_waits_.clear();
}

} // namespace ilemu
