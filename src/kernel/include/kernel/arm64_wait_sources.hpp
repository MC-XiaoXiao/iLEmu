// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "mach/receive_queue_generation.hpp"

namespace ilemu {

// A snapshot of the sources left after a task has checked its waiters.
// Deadlines and directly targeted wakes are tracked independently.
struct Arm64WaitSources {
    using Generation = xnu::ipc::ReceiveQueueGeneration;
    bool host {};
    bool guest_io {};
    bool notifications {};
    bool vnode {};
    bool mach_send {};
    Generation::DependencyMask ports {};

    bool operator==(const Arm64WaitSources&) const = default;

    explicit operator bool() const
    {
        return host || guest_io || notifications || vnode || mach_send || ports.any();
    }

    bool is_subset_of(const Arm64WaitSources& other) const
    {
        return (!host || other.host) && (!guest_io || other.guest_io) &&
            (!notifications || other.notifications) && (!vnode || other.vnode) &&
            (!mach_send || other.mach_send) && (ports & ~other.ports).none();
    }

    bool changed(bool probe_host, bool io_changed, bool notes_changed,
        const Generation& queues, std::uint64_t observed, bool files_changed = false) const
    {
        return (host && probe_host) || (guest_io && io_changed) ||
            (notifications && notes_changed) || (vnode && files_changed) ||
            (queues.snapshot() != observed && (mach_send ||
                (ports.any() && queues.changed_since(observed, ports, 256))));
    }
};

} // namespace ilemu
