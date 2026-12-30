// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Represent Mach port objects, queue limits and right lifetimes.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/port.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1228.15.4/osfmk/mach/port.h

#pragma once

#include <mach/mach_port_request_table.hpp>
#include <mach/task_importance.hpp>
#include <functional>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <optional>

namespace ilemu::xnu::ipc {

using PortObjectId = std::uint32_t;
using TaskIdentity = std::uint32_t;
inline constexpr std::uint32_t basic_queue_limit = 5;
inline constexpr std::uint32_t small_queue_limit = 16;
inline constexpr std::uint32_t framework_queue_limit = 64;
inline constexpr std::uint32_t large_queue_limit = 1024;
inline constexpr std::uint32_t default_queue_limit = basic_queue_limit;
// Public xnu defines 16 as MACH_PORT_QLIMIT_MAX, but the iPhone OS 1.0
// firmware's unmodified CoreFoundation/configd clients request 64 and 1024
// during normal startup. This matches the later Apple BASIC/SMALL/LARGE split
// and is an observable target-device kernel ABI difference.
inline constexpr std::uint32_t maximum_queue_limit = large_queue_limit;

struct PortObject {
    // Zero denotes the kernel ipc_space or an active port whose receive right
    // is temporarily in transit. This is never a task-local Mach name.
    TaskIdentity receive_owner { };
    // Preserve the receiver's identity across MOVE_RECEIVE. A user port in
    // transit also has a zero receive_owner, but it must remain routable to its
    // eventual user-space server; only ports created in the kernel ipc_space
    // are kernel objects serviced by the in-kernel MIG demux.
    bool kernel_owned { };
    std::uint32_t make_send_count { };
    // ip_sorights counts tokens, including kernel/message-held rights.
    std::uint32_t send_once_rights { };
    PortRequestTable requests { };
    std::uint32_t sequence_number { };
    std::uint32_t queue_limit { default_queue_limit };
    // Receive rights prepared for transfer do not attribute queued-message
    // importance to their temporary holder.
    bool temporary_owner { };
    // ip_impdonation belongs to the port, not the current receive owner.
    // TEMPOWNER enables it; receive-right copyout only clears tempowner.
    bool importance_receiver { };
    std::optional<std::uint64_t> guard { };
    bool strict_guard { };
    // ipc_port.ip_destination: one edge while the receive right is in a
    // message (including a blocked sender), zero while owned or in limbo.
    PortObjectId transit_destination { };
    std::shared_ptr<ImportancePort> importance { std::make_shared<ImportancePort>() };

    [[nodiscard]] std::uint32_t status_flags() const
    {
        constexpr std::uint32_t temporary_owner_flag = 0x01U;
        constexpr std::uint32_t guarded_flag = 0x02U;
        constexpr std::uint32_t strict_guard_flag = 0x04U;
        constexpr std::uint32_t importance_donation_flag = 0x08U;
        return (importance_receiver ? importance_donation_flag |
                    (temporary_owner ? temporary_owner_flag : 0U) : 0U) |
               (guard ? guarded_flag | (strict_guard ? strict_guard_flag : 0U) : 0U);
    }
};

class PortObjectTable {
public:
    using ImportanceTaskResolver =
        std::function<std::shared_ptr<TaskImportance>(TaskIdentity)>;
    void set_importance_task_resolver(ImportanceTaskResolver resolve)
    {
        importance_task_ = std::move(resolve);
    }
    [[nodiscard]] bool create(
        PortObjectId object, TaskIdentity receive_owner = 0)
    {
        if (object == 0 || object == 0xffff'ffffU)
            return false;
        const auto [found, created] = objects_.emplace(
            object, PortObject { receive_owner, receive_owner == 0 });
        if (created && receive_owner != 0 && importance_task_)
            found->second.importance->set_owner(importance_task_(receive_owner));
        return created;
    }

    [[nodiscard]] bool contains(PortObjectId object) const
    {
        return objects_.contains(object);
    }

    // Hold mach_mutex while changing native request-table occupancy.
    [[nodiscard]] PortRequestTable* request_table(PortObjectId object)
    {
        const auto found = objects_.find(object);
        return found == objects_.end() ? nullptr : &found->second.requests;
    }

    [[nodiscard]] std::optional<PortObject> lookup(PortObjectId object) const
    {
        const auto found = objects_.find(object);
        return found == objects_.end() ? std::nullopt
                                       : std::optional { found->second };
    }

    [[nodiscard]] bool set_receive_owner(
        PortObjectId object, TaskIdentity receive_owner)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        found->second.receive_owner = receive_owner;
        found->second.transit_destination = 0;
        if (receive_owner != 0) {
            found->second.temporary_owner = false;
            found->second.importance->set_owner(importance_task_
                ? importance_task_(receive_owner) : nullptr);
        } else {
            found->second.importance->clear_receiver();
        }
        return true;
    }

    [[nodiscard]] bool set_temporary_owner(PortObjectId object)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end() || found->second.kernel_owned)
            return false;
        found->second.temporary_owner = true;
        found->second.importance_receiver = true;
        found->second.importance->set_temporary_owner();
        return true;
    }

    [[nodiscard]] bool set_importance_receiver(PortObjectId object)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end() || found->second.kernel_owned)
            return false;
        found->second.importance_receiver = true;
        if (!found->second.temporary_owner && importance_task_)
            found->second.importance->set_owner(
                importance_task_(found->second.receive_owner));
        return true;
    }

    [[nodiscard]] bool clear_receiver(PortObjectId object)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        auto& port = found->second;
        port.receive_owner = 0;
        port.transit_destination = 0;
        port.make_send_count = 0;
        port.sequence_number = 0;
        port.guard.reset();
        port.strict_guard = false;
        port.importance->clear_receiver();
        return true;
    }

    // Caller serializes the entire chain with mach_mutex. Match
    // ipc_port_check_circularity: leave a cyclic right in limbo; otherwise
    // link it to the message destination. Existing chains are acyclic, so
    // this needs no visited set or scan of unrelated queues/namespaces.
    [[nodiscard]] bool check_circularity(
        PortObjectId object, PortObjectId destination)
    {
        const auto source = objects_.find(object);
        if (source == objects_.end())
            return false;
        auto base = destination;
        for (;;) {
            if (base == object)
                return true;
            const auto found = objects_.find(base);
            if (found == objects_.end() || found->second.receive_owner != 0 ||
                found->second.transit_destination == 0)
                break;
            base = found->second.transit_destination;
        }
        source->second.transit_destination = destination;
        source->second.importance->set_transit(objects_.at(destination).importance);
        return false;
    }

    [[nodiscard]] bool set_make_send_count(
        PortObjectId object, std::uint32_t count)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        found->second.make_send_count = count;
        return true;
    }

    [[nodiscard]] bool set_guard(PortObjectId object,
        std::optional<std::uint64_t> guard, bool strict = false)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        found->second.guard = guard;
        found->second.strict_guard = guard.has_value() && strict;
        return true;
    }

    [[nodiscard]] bool increment_make_send_count(PortObjectId object)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        ++found->second.make_send_count;
        return true;
    }

    // Hold mach_mutex. MAKE creates one token; MOVE and namespace copyout
    // preserve it. Only destination consumption releases it. Dead ports no
    // longer have observable status and their tokens may finish cleanup later.
    void make_send_once(PortObjectId object)
    {
        if (const auto found = objects_.find(object); found != objects_.end())
            ++found->second.send_once_rights;
    }

    void release_send_once(PortObjectId object)
    {
        if (const auto found = objects_.find(object); found != objects_.end()) {
            assert(found->second.send_once_rights != 0U);
            --found->second.send_once_rights;
        }
    }

    [[nodiscard]] std::optional<std::uint32_t> sequence_number(
        PortObjectId object) const
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return std::nullopt;
        return found->second.sequence_number;
    }

    // ipc_mqueue_set_seqno changes the next receive sequence, including
    // messages already queued. The caller holds mach_mutex.
    [[nodiscard]] bool set_sequence_number(
        PortObjectId object, std::uint32_t sequence)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        found->second.sequence_number = sequence;
        return true;
    }

    [[nodiscard]] const PortObject* find(PortObjectId object) const
    {
        const auto it = objects_.find(object);
        return it == objects_.end() ? nullptr : &it->second;
    }

    [[nodiscard]] PortObject* find(PortObjectId object)
    {
        const auto it = objects_.find(object);
        return it == objects_.end() ? nullptr : &it->second;
    }

    [[nodiscard]] std::uint32_t fetch_increment_sequence_number(PortObjectId object)
    {
        const auto it = objects_.find(object);
        return it == objects_.end() ? 0 : it->second.sequence_number++;
    }

    [[nodiscard]] bool increment_sequence_number(PortObjectId object)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        ++found->second.sequence_number;
        return true;
    }

    [[nodiscard]] bool set_queue_limit(
        PortObjectId object, std::uint32_t queue_limit)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end() || queue_limit > maximum_queue_limit)
            return false;
        found->second.queue_limit = queue_limit;
        return true;
    }

    [[nodiscard]] bool erase(PortObjectId object)
    {
        const auto found = objects_.find(object);
        if (found == objects_.end())
            return false;
        found->second.importance->deactivate();
        objects_.erase(found);
        return true;
    }

    [[nodiscard]] std::size_t size() const { return objects_.size(); }

private:
    // Node addresses (including borrowed request tables) survive rehash.
    std::unordered_map<PortObjectId, PortObject> objects_;
    ImportanceTaskResolver importance_task_;
};

} // namespace ilemu::xnu::ipc
