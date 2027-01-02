/* SPDX-License-Identifier: GPL-3.0-or-later */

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

    struct VmPressure {
        std::uint32_t pid;
        bool pending { };
        bool notified { };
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

    std::shared_ptr<VmPressure> watch_vm_pressure(std::uint32_t pid)
    {
        auto note = std::make_shared<VmPressure>(VmPressure { pid });
        std::erase_if(vm_pressure_, [](const auto& watch) { return watch.expired(); });
        vm_pressure_.push_back(note);
        return note;
    }

    [[nodiscard]] std::uint64_t generation() const { return generation_; }
    void note_process_change() { ++generation_; }

    [[nodiscard]] bool has_vm_pressure_watches() const
    {
        return std::ranges::any_of(vm_pressure_,
            [](const auto& watch) { return !watch.expired(); });
    }

    [[nodiscard]] static bool under_vm_pressure(
        std::uint64_t total_pages, std::uint64_t resident_pages)
    {
        // N51 uses the Darwin 13 jetsam pressure threshold without a device
        // tree override.
        constexpr std::uint64_t delta_percent = 5;
        constexpr std::uint64_t pressure_percent = 15;
        const auto threshold = (pressure_percent / delta_percent) *
                               (total_pages * delta_percent / 100U);
        const auto available = total_pages - std::min(total_pages, resident_pages);
        return total_pages != 0 && available <= threshold;
    }

    template <typename Footprint>
    void update_vm_pressure(std::uint64_t total_pages, std::uint64_t resident_pages,
        const Footprint& eligible_footprint)
    {
        // Track a notification per eligible task per episode.
        const auto pressured = under_vm_pressure(total_pages, resident_pages);
        std::uint32_t candidate = 0;
        std::uint64_t largest = 0;
        for (const auto& watch : vm_pressure_) {
            const auto note = watch.lock();
            if (!note)
                continue;
            if (!pressured) {
                note->notified = false;
            } else if (!note->notified) {
                const auto footprint = eligible_footprint(note->pid);
                if (footprint > largest) {
                    largest = footprint;
                    candidate = note->pid;
                }
            }
        }
        if (candidate == 0)
            return;
        ++generation_;
        for (const auto& watch : vm_pressure_) {
            if (const auto note = watch.lock(); note && note->pid == candidate) {
                note->notified = true;
                note->pending = true;
            }
        }
    }

    void post_signal(std::uint32_t pid, std::uint32_t number)
    {
        for (const auto& watch : signals_) {
            if (const auto note = watch.lock(); note && note->pid == pid &&
                note->number == number &&
                note->pending < std::numeric_limits<std::int64_t>::max()) {
                if (note->pending++ == 0)
                    ++generation_;
            }
        }
    }

    void post_filesystem(std::uint32_t events)
    {
        for (const auto& watch : filesystems_) {
            if (const auto note = watch.lock(); note &&
                (note->interest == 0 || (note->interest & events) != 0)) {
                if (note->pending == 0 && events != 0)
                    ++generation_;
                note->pending |= events;
            }
        }
    }

private:
    std::vector<std::weak_ptr<Signal>> signals_;
    std::vector<std::weak_ptr<Filesystem>> filesystems_;
    std::vector<std::weak_ptr<VmPressure>> vm_pressure_;
    std::uint64_t generation_ {};
};

} // namespace ilemu
