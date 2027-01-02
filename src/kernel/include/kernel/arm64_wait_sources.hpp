// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mach/receive_queue_generation.hpp"

namespace ilemu {

enum class Arm64WakeMask : unsigned {
    None = 0, Mach = 1, Io = 2, Notes = 4, Files = 8, Host = 16,
    Deadline = 32, Direct = 64, Sources = 31, All = 127
};

constexpr Arm64WakeMask operator|(Arm64WakeMask a, Arm64WakeMask b)
{
    return static_cast<Arm64WakeMask>(static_cast<unsigned>(a) | static_cast<unsigned>(b));
}

constexpr bool intersects(Arm64WakeMask a, Arm64WakeMask b)
{
    return (static_cast<unsigned>(a) & static_cast<unsigned>(b)) != 0;
}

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
        return host || guest_io || notifications || vnode || mach_send || !ports.none();
    }

    bool is_subset_of(const Arm64WaitSources& other) const
    {
        auto combined = other.ports;
        combined.merge(ports);
        return (!host || other.host) && (!guest_io || other.guest_io) &&
            (!notifications || other.notifications) && (!vnode || other.vnode) &&
            (!mach_send || other.mach_send) && combined == other.ports;
    }

    Arm64WakeMask changes(bool probe_host, bool io_changed, bool notes_changed,
        const Generation& queues, std::uint64_t observed, bool files_changed = false) const
    {
        using M = Arm64WakeMask;
        auto mask = M::None;
        if (host && probe_host) mask = mask | M::Host;
        if (guest_io && io_changed) mask = mask | M::Io;
        if (notifications && notes_changed) mask = mask | M::Notes;
        if (vnode && files_changed) mask = mask | M::Files;
        if ((mach_send || !ports.none()) && queues.snapshot() != observed &&
            (mach_send || queues.changed_since(observed, ports, 256)))
            mask = mask | M::Mach;
        return mask;
    }

    bool changed(bool probe_host, bool io_changed, bool notes_changed,
        const Generation& queues, std::uint64_t observed, bool files_changed = false) const
    {
        return changes(probe_host, io_changed, notes_changed, queues, observed,
            files_changed) != Arm64WakeMask::None;
    }
};

} // namespace ilemu
