/* SPDX-License-Identifier: MPL-2.0 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace ilemu {

// Caller holds KernelSharedState::mach_mutex for subscriptions, source
// transitions and delivery. The knote owns its pending notification state.
class KeventNotifications {
public:
    struct Signal {
        std::uint32_t pid;
        std::uint64_t number;
        std::int64_t pending { };
    };

    struct Filesystem {
        std::uint32_t interest;
        std::uint32_t pending { };
    };

    std::shared_ptr<Signal> watch_signal(std::uint32_t pid,
        std::uint64_t number)
    {
        auto note = std::make_shared<Signal>(Signal { pid, number });
        std::erase_if(signals_, [](const auto& watch) { return watch.expired(); });
        signals_.push_back(note);
        return note;
    }

    std::shared_ptr<Filesystem> watch_filesystem(std::uint32_t interest)
    {
        auto note = std::make_shared<Filesystem>(Filesystem { interest });
        std::erase_if(filesystems_,
            [](const auto& watch) { return watch.expired(); });
        filesystems_.push_back(note);
        return note;
    }

    void post_signal(std::uint32_t pid, std::uint32_t number)
    {
        for (const auto& watch : signals_) {
            if (const auto note = watch.lock(); note && note->pid == pid &&
                note->number == number &&
                note->pending < std::numeric_limits<std::int64_t>::max()) {
                ++note->pending;
            }
        }
    }

    void post_filesystem(std::uint32_t events)
    {
        for (const auto& watch : filesystems_) {
            if (const auto note = watch.lock(); note &&
                (note->interest == 0 || (note->interest & events) != 0)) {
                note->pending |= events;
            }
        }
    }

private:
    std::vector<std::weak_ptr<Signal>> signals_;
    std::vector<std::weak_ptr<Filesystem>> filesystems_;
};

} // namespace ilemu
