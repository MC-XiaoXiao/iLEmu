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

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mach/mach_message.hpp>
#include <mach/mach_port_request_table.hpp>
#include <mach/mach_receive_wait_queue.hpp>
#include <mach/task_importance.hpp>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace ilemu { struct Fileport; }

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

struct PortObjectInfo {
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
    std::shared_ptr<ImportancePort> importance {
        std::make_shared<ImportancePort>()
    };

    [[nodiscard]] std::uint32_t status_flags() const
    {
        constexpr std::uint32_t temporary_owner_flag = 0x01U;
        constexpr std::uint32_t guarded_flag = 0x02U;
        constexpr std::uint32_t strict_guard_flag = 0x04U;
        constexpr std::uint32_t importance_donation_flag = 0x08U;
        return (importance_receiver
                       ? importance_donation_flag |
                             (temporary_owner ? temporary_owner_flag : 0U)
                       : 0U) |
               (guard ? guarded_flag | (strict_guard ? strict_guard_flag : 0U)
                      : 0U);
    }
};

using PortReceiveWaiters =
    MachReceiveWaitQueue<MachMessage, PendingMachReceive>;
using PortMqueue = IpcMqueue<MachMessage, PendingMachReceive>;

// A queue guard retains its mqueue independently of the object registry.
// This view is read-only; dequeue and destruction use mqueue transactions.
class LockedMessageQueue {
public:
    LockedMessageQueue() = default;
    explicit LockedMessageQueue(std::shared_ptr<PortMqueue> queue)
        : queue_ { std::move(queue) }
    {
        if (queue_)
            lock_ = std::unique_lock { queue_->mutex };
    }
    LockedMessageQueue(LockedMessageQueue&&) = default;
    const std::deque<MachMessage>* operator->() const { return &queue_->messages; }
    const std::deque<MachMessage>& operator*() const { return queue_->messages; }
    bool operator==(std::nullptr_t) const { return queue_ == nullptr; }
    void unlock() const { lock_.unlock(); queue_.reset(); }
private:
    mutable std::shared_ptr<PortMqueue> queue_;
    mutable std::unique_lock<std::mutex> lock_;
};

struct PortObject : PortObjectInfo {
    PortObject(TaskIdentity owner, std::shared_ptr<PortMqueue> messages)
        : queue { std::move(messages) }
    {
        receive_owner = owner;
        kernel_owned = owner == 0U;
    }
    bool active { true };
    // IKOT_FILEPORT owns its fileglob through this payload. Diagnostic
    // PortObjectInfo copies do not extend the payload's lifetime.
    std::shared_ptr<ilemu::Fileport> fileport;
    std::shared_ptr<PortMqueue> queue;
};

struct PortSet {
    std::vector<std::uint32_t> members;
    std::shared_ptr<PortMqueue> queue;
};

class PortObjectTable {
public:
    using Handle = std::shared_ptr<PortObject>;
    using QueueFactory = std::function<std::shared_ptr<PortMqueue>(PortObjectId, bool)>;
    using ImportanceTaskResolver =
        std::function<std::shared_ptr<TaskImportance>(TaskIdentity)>;

    class LockedPort {
    public:
        explicit LockedPort(Handle port) : port_ { std::move(port) }
        {
            if (port_) {
                lock_ = std::unique_lock { port_->queue->mutex };
                if (!port_->active) {
                    lock_.unlock();
                    port_.reset();
                }
            }
        }
        [[nodiscard]] explicit operator bool() const { return port_ != nullptr; }
        PortObject* operator->() const { return port_.get(); }
    private:
        Handle port_;
        std::unique_lock<std::mutex> lock_;
    };

    void set_queue_factory(QueueFactory factory) { make_queue_ = std::move(factory); }
    void set_importance_task_resolver(ImportanceTaskResolver resolve)
    {
        importance_task_ = std::move(resolve);
    }
    [[nodiscard]] Handle find(PortObjectId object) const
    {
        const std::lock_guard lock { registry_mutex_ };
        const auto found = objects_.find(object);
        return found == objects_.end() ? nullptr : found->second;
    }
    [[nodiscard]] LockedPort lock(PortObjectId object) const
    {
        return LockedPort { find(object) };
    }
    [[nodiscard]] std::shared_ptr<PortMqueue> queue(PortObjectId object) const
    {
        const auto port = find(object);
        return port ? port->queue : nullptr;
    }
    [[nodiscard]] bool create(PortObjectId object, TaskIdentity receive_owner = 0)
    {
        if (object == 0 || object == 0xffff'ffffU)
            return false;
        assert(make_queue_);
        auto port = std::make_shared<PortObject>(receive_owner, make_queue_(object, false));
        if (receive_owner != 0 && importance_task_)
            port->importance->set_owner(importance_task_(receive_owner));
        const std::lock_guard lock { registry_mutex_ };
        return objects_.emplace(object, std::move(port)).second;
    }
    [[nodiscard]] bool contains(PortObjectId object) const
    {
        return static_cast<bool>(lock(object));
    }
    [[nodiscard]] std::optional<PortObjectInfo> lookup(PortObjectId object) const
    {
        const auto port = lock(object);
        if (!port)
            return std::nullopt;
        auto result = static_cast<const PortObjectInfo&>(*port.operator->());
        result.sequence_number = port->queue->sequence_number;
        result.queue_limit = port->queue->queue_limit;
        return result;
    }
    [[nodiscard]] bool set_receive_owner(PortObjectId object, TaskIdentity owner)
    {
        const std::lock_guard chain_lock { transit_mutex_ };
        const auto task = owner != 0 && importance_task_ ? importance_task_(owner) : nullptr;
        const auto port = lock(object);
        if (!port)
            return false;
        port->receive_owner = owner;
        port->transit_destination = 0;
        if (owner != 0) {
            port->temporary_owner = false;
            port->importance->set_owner(task);
        } else {
            port->importance->clear_receiver();
        }
        return true;
    }
    [[nodiscard]] bool set_temporary_owner(PortObjectId object)
    {
        const auto port = lock(object);
        if (!port || port->kernel_owned)
            return false;
        port->temporary_owner = true;
        port->importance_receiver = true;
        port->importance->set_temporary_owner();
        return true;
    }
    [[nodiscard]] bool set_importance_receiver(PortObjectId object)
    {
        const auto port = lock(object);
        if (!port || port->kernel_owned)
            return false;
        port->importance_receiver = true;
        if (!port->temporary_owner && importance_task_)
            port->importance->set_owner(importance_task_(port->receive_owner));
        return true;
    }
    [[nodiscard]] bool clear_receiver(PortObjectId object)
    {
        const std::lock_guard chain_lock { transit_mutex_ };
        const auto port = lock(object);
        if (!port)
            return false;
        port->receive_owner = 0;
        port->transit_destination = 0;
        port->make_send_count = 0;
        port->queue->sequence_number = 0;
        port->queue->context = 0;
        port->guard.reset();
        port->strict_guard = false;
        port->importance->clear_receiver();
        return true;
    }
    // ipc_port_check_circularity serializes destination-chain edits, without
    // retaining registry or unrelated queue locks while following a chain.
    [[nodiscard]] bool check_circularity(PortObjectId object, PortObjectId destination)
    {
        const std::lock_guard chain_lock { transit_mutex_ };
        auto base = destination;
        for (;;) {
            if (base == object)
                return true;
            const auto port = lookup(base);
            if (!port || port->receive_owner != 0 || port->transit_destination == 0)
                break;
            base = port->transit_destination;
        }
        const auto target = lookup(destination);
        const auto port = lock(object);
        if (!port)
            return false;
        port->transit_destination = destination;
        port->importance->set_transit(target->importance);
        return false;
    }
    [[nodiscard]] bool set_make_send_count(PortObjectId object, std::uint32_t count)
    {
        const auto port = lock(object);
        if (!port) return false;
        port->make_send_count = count;
        return true;
    }
    [[nodiscard]] bool set_guard(PortObjectId object,
        std::optional<std::uint64_t> guard, bool strict = false)
    {
        const auto port = lock(object);
        if (!port) return false;
        port->guard = guard;
        port->strict_guard = guard.has_value() && strict;
        return true;
    }
    [[nodiscard]] bool increment_make_send_count(PortObjectId object)
    {
        const auto port = lock(object);
        if (!port) return false;
        ++port->make_send_count;
        return true;
    }
    void make_send_once(PortObjectId object)
    {
        if (const auto port = lock(object))
            ++port->send_once_rights;
    }
    void release_send_once(PortObjectId object)
    {
        if (const auto port = lock(object)) {
            assert(port->send_once_rights != 0U);
            --port->send_once_rights;
        }
    }
    [[nodiscard]] std::optional<std::uint32_t> sequence_number(PortObjectId object) const
    {
        const auto port = lock(object);
        return port ? std::optional { port->queue->sequence_number } : std::nullopt;
    }
    [[nodiscard]] bool set_sequence_number(PortObjectId object, std::uint32_t sequence)
    {
        const auto port = lock(object);
        if (!port) return false;
        port->queue->sequence_number = sequence;
        return true;
    }
    [[nodiscard]] bool set_queue_limit(PortObjectId object, std::uint32_t limit)
    {
        const auto port = lock(object);
        if (!port || limit > maximum_queue_limit) return false;
        port->queue->queue_limit = limit;
        return true;
    }
    [[nodiscard]] bool erase(PortObjectId object)
    {
        const std::lock_guard chain_lock { transit_mutex_ };
        auto port = find(object);
        if (!port) return false;
        {
            const std::lock_guard lock { port->queue->mutex };
            if (!port->active) return false;
            port->active = false;
            port->importance->deactivate();
        }
        const std::lock_guard lock { registry_mutex_ };
        objects_.erase(object);
        return true;
    }
    [[nodiscard]] std::size_t size() const
    {
        const std::lock_guard lock { registry_mutex_ };
        return objects_.size();
    }
private:
    mutable std::mutex registry_mutex_;
    std::mutex transit_mutex_;
    std::unordered_map<PortObjectId, Handle> objects_;
    ImportanceTaskResolver importance_task_;
    QueueFactory make_queue_;
};

} // namespace ilemu::xnu::ipc
