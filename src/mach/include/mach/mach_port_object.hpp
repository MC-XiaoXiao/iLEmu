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
#include <array>
#include <bitset>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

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
        const auto index = direct_index(object);
        PortObject* port;
        if (index == sparse) [[unlikely]] {
            const auto [it, created] = overflow_.try_emplace(object, receive_owner, receive_owner == 0);
            if (!created)
                return false;
            port = &it->second;
        } else {
            const auto page = index / page_size;
            if (page >= pages_.size())
                pages_.resize(page + 1);
            auto& chunk = pages_[page];
            if (!chunk)
                chunk = std::make_unique<Page>();
            auto& slot = chunk->slots[index % page_size];
            if (slot)
                return false;
            const auto id = synthetic_index(object);
            if (id < dense_limit && id >= dense_.size())
                dense_.resize((id / page_size + 1) * page_size);
            port = &slot.emplace(receive_owner, receive_owner == 0);
            chunk->occupied[index % page_size] = true;
            if (id < dense_limit)
                dense_[id] = port;
            ++direct_size_;
        }
        if (receive_owner != 0 && importance_task_)
            port->importance->set_owner(importance_task_(receive_owner));
        return true;
    }

    [[nodiscard]] bool contains(PortObjectId object) const
    {
        return find(object) != nullptr;
    }

    // Hold mach_mutex while changing native request-table occupancy.
    [[nodiscard]] PortRequestTable* request_table(PortObjectId object)
    {
        auto* port = find(object);
        return port ? &port->requests : nullptr;
    }

    [[nodiscard]] std::optional<PortObject> lookup(PortObjectId object) const
    {
        const auto* port = find(object);
        return port ? std::optional { *port } : std::nullopt;
    }

    [[nodiscard]] bool set_receive_owner(
        PortObjectId object, TaskIdentity receive_owner)
    {
        auto* found = find(object);
        if (!found)
            return false;
        found->receive_owner = receive_owner;
        found->transit_destination = 0;
        if (receive_owner != 0) {
            found->temporary_owner = false;
            found->importance->set_owner(importance_task_
                ? importance_task_(receive_owner) : nullptr);
        } else {
            found->importance->clear_receiver();
        }
        return true;
    }

    [[nodiscard]] bool set_temporary_owner(PortObjectId object)
    {
        auto* found = find(object);
        if (!found || found->kernel_owned)
            return false;
        found->temporary_owner = true;
        found->importance_receiver = true;
        found->importance->set_temporary_owner();
        return true;
    }

    [[nodiscard]] bool set_importance_receiver(PortObjectId object)
    {
        auto* found = find(object);
        if (!found || found->kernel_owned)
            return false;
        found->importance_receiver = true;
        if (!found->temporary_owner && importance_task_)
            found->importance->set_owner(
                importance_task_(found->receive_owner));
        return true;
    }

    [[nodiscard]] bool clear_receiver(PortObjectId object)
    {
        auto* port = find(object);
        if (!port)
            return false;
        port->receive_owner = 0;
        port->transit_destination = 0;
        port->make_send_count = 0;
        port->sequence_number = 0;
        port->guard.reset();
        port->strict_guard = false;
        port->importance->clear_receiver();
        return true;
    }

    // Caller serializes the entire chain with mach_mutex. Match
    // ipc_port_check_circularity: leave a cyclic right in limbo; otherwise
    // link it to the message destination. Existing chains are acyclic, so
    // this needs no visited set or scan of unrelated queues/namespaces.
    [[nodiscard]] bool check_circularity(
        PortObjectId object, PortObjectId destination)
    {
        auto* source = find(object);
        if (!source)
            return false;
        const auto* target = find(destination);
        if (!target)
            throw std::out_of_range("Mach destination not found");
        for (const auto* port = target; port; port = find(port->transit_destination)) {
            if (port == source)
                return true;
            if (port->receive_owner != 0 || !port->transit_destination)
                break;
        }
        source->transit_destination = destination;
        source->importance->set_transit(target->importance);
        return false;
    }

    [[nodiscard]] bool set_make_send_count(
        PortObjectId object, std::uint32_t count)
    {
        auto* found = find(object);
        if (!found)
            return false;
        found->make_send_count = count;
        return true;
    }

    [[nodiscard]] bool set_guard(PortObjectId object,
        std::optional<std::uint64_t> guard, bool strict = false)
    {
        auto* found = find(object);
        if (!found)
            return false;
        found->guard = guard;
        found->strict_guard = guard.has_value() && strict;
        return true;
    }

    [[nodiscard]] bool increment_make_send_count(PortObjectId object)
    {
        auto* found = find(object);
        if (!found)
            return false;
        ++found->make_send_count;
        return true;
    }

    // Hold mach_mutex. MAKE creates one token; MOVE and namespace copyout
    // preserve it. Only destination consumption releases it. Dead ports no
    // longer have observable status and their tokens may finish cleanup later.
    PortObject* make_send_once(PortObjectId object)
    {
        auto* found = find(object);
        if (found && ++found->send_once_rights == 1U)
            mark_send_once(object, true);
        return found;
    }

    void release_send_once(PortObjectId object)
    {
        if (auto* found = find(object)) {
            assert(found->send_once_rights != 0U);
            if (!--found->send_once_rights)
                mark_send_once(object, false);
        }
    }

    // A receive set can contain hundreds of cold ports. Reject members
    // without reply tokens before fetching their individual port records.
    [[nodiscard]] const PortObject* find_send_once(PortObjectId object) const
    {
        const auto id = synthetic_index(object);
        if (!(object & 0xffU) && id < dense_limit && !send_once_[id])
            return nullptr;
        const auto* port = find(object);
        return port && port->send_once_rights ? port : nullptr;
    }

    [[nodiscard]] std::optional<std::uint32_t> sequence_number(
        PortObjectId object) const
    {
        auto* found = find(object);
        if (!found)
            return std::nullopt;
        return found->sequence_number;
    }

    // ipc_mqueue_set_seqno changes the next receive sequence, including
    // messages already queued. The caller holds mach_mutex.
    [[nodiscard]] bool set_sequence_number(
        PortObjectId object, std::uint32_t sequence)
    {
        auto* found = find(object);
        if (!found)
            return false;
        found->sequence_number = sequence;
        return true;
    }

    [[nodiscard]] const PortObject* find(PortObjectId object) const
    {
        const auto id = synthetic_index(object);
        if (!(object & 0xffU) && id < dense_.size()) [[likely]]
            return dense_[id];
        const auto index = direct_index(object);
        if (index == sparse) [[unlikely]] {
            const auto it = overflow_.find(object);
            return it == overflow_.end() ? nullptr : &it->second;
        }
        const auto page = index / page_size;
        if (page >= pages_.size()) [[unlikely]]
            return nullptr;
        const auto* chunk = pages_[page].get();
        const auto offset = index % page_size;
        if (!chunk || !chunk->occupied[offset])
            return nullptr;
        return &*chunk->slots[offset];
    }

    [[nodiscard]] PortObject* find(PortObjectId object)
    {
        return const_cast<PortObject*>(std::as_const(*this).find(object));
    }

    [[nodiscard]] std::uint32_t fetch_increment_sequence_number(PortObjectId object)
    {
        auto* port = find(object);
        return port ? port->sequence_number++ : 0;
    }

    [[nodiscard]] bool increment_sequence_number(PortObjectId object)
    {
        auto* found = find(object);
        if (!found)
            return false;
        ++found->sequence_number;
        return true;
    }

    [[nodiscard]] bool set_queue_limit(
        PortObjectId object, std::uint32_t queue_limit)
    {
        auto* found = find(object);
        if (!found || queue_limit > maximum_queue_limit)
            return false;
        found->queue_limit = queue_limit;
        return true;
    }

    [[nodiscard]] bool erase(PortObjectId object)
    {
        const auto index = direct_index(object);
        if (index == sparse) {
            const auto it = overflow_.find(object);
            if (it == overflow_.end())
                return false;
            it->second.importance->deactivate();
            overflow_.erase(it);
            return true;
        }
        const auto page = index / page_size;
        if (page >= pages_.size() || !pages_[page])
            return false;
        auto& chunk = pages_[page];
        auto& slot = chunk->slots[index % page_size];
        if (!slot)
            return false;
        slot->importance->deactivate();
        if (const auto id = synthetic_index(object); id < dense_limit) {
            dense_[id] = nullptr;
            send_once_.reset(id);
        }
        slot.reset();
        --direct_size_;
        chunk->occupied[index % page_size] = false;
        if (chunk->occupied.none())
            chunk.reset();
        return true;
    }

    [[nodiscard]] std::size_t size() const { return direct_size_ + overflow_.size(); }

private:
    // One pointer load for the dense allocator prefix. Keep storage in
    // stable pages, and bound the extra directory even for sparse high IDs.
    // Unsigned subtraction puts fixed boot objects outside the prefix.
    static constexpr std::uint32_t synthetic_index(PortObjectId object) noexcept
    {
        return (object >> 8U) - 0x100U;
    }
    static constexpr std::size_t dense_limit = 128 * 1024;
    std::vector<PortObject*> dense_;
    std::bitset<dense_limit> send_once_;

    void mark_send_once(PortObjectId object, bool present) noexcept
    {
        const auto id = synthetic_index(object);
        if (!(object & 0xffU) && id < dense_limit)
            send_once_[id] = present;
    }

    // KernelSharedState::allocate_mach_object starts at 0x10000 and
    // advances by 0x100. Pack that entire sequence after the fixed boot
    // IDs. Even the last aligned uint32_t needs only a 512 KiB directory
    // (plus the fixed pages' pointers). Preserve arbitrary out-of-band IDs.
    static constexpr std::uint32_t sparse = 0xffff'ffffU;
    static constexpr std::uint32_t direct_index(PortObjectId object) noexcept
    {
        if (object >= 0x10000U) [[likely]]
            return (object & 0xffU) ? sparse : 0xff00U + (object >> 8U);
        return object;
    }

    // Only the directory moves on growth. Borrowed port and request-table
    // pointers survive until their own erase. Empty slots own no importance
    // object, and the final erase releases the whole page.
    static constexpr std::size_t page_size = 256;
    struct Page {
        // Keep presence probes together instead of loading the trailing
        // optional discriminator in each large, otherwise cold port.
        std::bitset<page_size> occupied;
        std::array<std::optional<PortObject>, page_size> slots;
    };
    std::vector<std::unique_ptr<Page>> pages_;
    std::size_t direct_size_ {};
    std::unordered_map<PortObjectId, PortObject> overflow_;
    ImportanceTaskResolver importance_task_;
};

} // namespace ilemu::xnu::ipc
