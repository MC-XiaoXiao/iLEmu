// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>

namespace ilemu {

struct HostCompletionWake {
    virtual ~HostCompletionWake() = default;
    virtual void notify() noexcept = 0;
};

struct HostCompletionSource {
    virtual ~HostCompletionSource() = default;
    virtual bool watch(std::uint64_t sequence,
        const std::shared_ptr<HostCompletionWake>& wake) = 0;
};

// Sequence numbers are local to a producer. Weak ownership distinguishes
// restarts without keeping a retired worker alive through a parked call.
struct HostCompletionTicket {
    std::uint64_t sequence { };
    std::weak_ptr<HostCompletionSource> source;

    explicit operator bool() const noexcept { return sequence != 0; }

    bool operator==(const HostCompletionTicket& other) const noexcept
    {
        return sequence == other.sequence && !source.owner_before(other.source) &&
            !other.source.owner_before(source);
    }
};

} // namespace ilemu
