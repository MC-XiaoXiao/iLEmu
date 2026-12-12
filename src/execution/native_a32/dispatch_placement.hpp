/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#if defined(__ANDROID__)
#include "execution/factory.hpp"
#include "runner/run_exchange.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <string_view>
#include <sched.h>

namespace ilemu::execution::native_a32 {

// The control owner and the active helper exchange short, synchronous
// messages. Polling only helps if they can run at the same time. Keep the
// stream transport on small, restricted or unrecognised CPU topologies.
class DispatchPlacement final : public ExecutorFactory::ControlScope {
public:
    static std::unique_ptr<ControlScope> enter(std::size_t channels)
    {
        if (channels != 1 || active_)
            return {};
        auto scope = std::make_unique<DispatchPlacement>();
        if (!scope->choose())
            return {};
        active_ = scope.get();
        return scope;
    }

    ~DispatchPlacement() override
    {
        if (active_ == this) {
            on_idle();
            if (placed_)
                sched_setaffinity(0, sizeof(original_), &original_);
            active_ = nullptr;
        }
    }

    static DispatchPlacement* current() noexcept { return active_; }

    // Keep the last two helpers available across a synchronous IPC handoff
    // when they can wait on separate CPUs. The weak pointers follow the
    // shared mappings, and a third helper displaces the oldest offer.
    void track(pid_t child, const std::shared_ptr<IlemuA32FrameSlot>& slot) noexcept
    {
        const auto latest = latest_.lock();
        if (latest == slot)
            return;
        if (auto older = previous_.lock(); older && older != slot)
            publish_frame(older.get(), ILEMU_A32_STREAM);
        if (latest) {
            cpu_set_t available {};
            if (sched_getaffinity(child, sizeof(available), &available) == 0)
                CPU_AND(&available, &available, &runners_);
            else
                CPU_ZERO(&available);
            if (CPU_COUNT(&available) < 2)
                publish_frame(latest.get(), ILEMU_A32_STREAM);
        }
        previous_ = std::move(latest_);
        latest_ = slot;
    }

    void on_idle() noexcept override
    {
        // Only a listening offer can be withdrawn. A published request
        // remains owned by the runner until it has returned its reply.
        for (auto* offer : { &latest_, &previous_ }) {
            if (auto slot = offer->lock())
                publish_frame(slot.get(), ILEMU_A32_STREAM);
            offer->reset();
        }
    }

    bool place_runner(pid_t child) const noexcept
    {
        return placed_ && sched_setaffinity(child, sizeof(runners_), &runners_) == 0;
    }

    void refresh() noexcept
    {
        // Android may change a thread's effective cpuset while it is live.
        // Only request CPUs from the original set. The kernel still applies
        // the current cpuset and online-CPU restrictions.
        if ((runs_++ & 255U) == 0 && sched_setaffinity(0, sizeof(owner_), &owner_) == 0)
            placed_ = true;
    }

private:
    // On mobile kernels sched_getaffinity can transiently omit parked
    // cores. Preserve the thread's configured mask, including those CPUs,
    // both for selection and for restoring it on exit.
    static bool read_allowed(cpu_set_t& cpus) noexcept
    {
        auto* status = std::fopen("/proc/thread-self/status", "re");
        if (!status)
            return false;
        constexpr std::string_view key = "Cpus_allowed_list:";
        char line[4096];
        std::string_view list;
        while (std::fgets(line, sizeof(line), status)) {
            const std::string_view field { line };
            if (field.starts_with(key) && field.ends_with('\n')) {
                list = field.substr(key.size(), field.size() - key.size() - 1);
                break;
            }
        }
        std::fclose(status);
        const auto start = list.find_first_not_of(" \t");
        if (start == list.npos)
            return false;
        const auto* cursor = list.data() + start;
        const auto* end = list.data() + list.size();
        for (;;) {
            unsigned first;
            auto parsed = std::from_chars(cursor, end, first);
            if (parsed.ec != std::errc {})
                return false;
            unsigned last = first;
            if (parsed.ptr != end && *parsed.ptr == '-') {
                parsed = std::from_chars(parsed.ptr + 1, end, last);
                if (parsed.ec != std::errc {} || first > last)
                    return false;
            }
            if (last >= CPU_SETSIZE)
                return false;
            for (auto cpu = first; cpu <= last; ++cpu)
                CPU_SET(cpu, &cpus);
            if (parsed.ptr == end)
                return true;
            if (*parsed.ptr != ',')
                return false;
            cursor = parsed.ptr + 1;
        }
    }

    bool choose() noexcept
    {
        if (!read_allowed(original_))
            return false;
        struct Core { unsigned id, capacity; };
        std::array<Core, CPU_SETSIZE> cores;
        unsigned count = 0;
        for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &original_))
                continue;
            char path[96];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cpu_capacity", cpu);
            auto* file = std::fopen(path, "re");
            if (!file)
                return false;
            unsigned capacity = 0;
            const int fields = std::fscanf(file, "%u", &capacity);
            std::fclose(file);
            if (fields != 1 || !capacity)
                return false;
            cores[count++] = { cpu, capacity };
        }
        if (count < 4)
            return false;
        std::sort(cores.begin(), cores.begin() + count, [](Core a, Core b) {
            return a.capacity != b.capacity ? a.capacity > b.capacity : a.id > b.id;
        });
        // Leave at least two comparable candidates for each role, so a
        // single occupied or offline core does not stall all guest work.
        while (count && cores[count - 1].capacity * 4 < cores[0].capacity * 3)
            --count;
        if (count < 4)
            return false;
        // The configured set may include parked CPUs. Give the first
        // two usable candidates to opposite roles, keeping parked cores
        // as alternatives for when the system brings them back online.
        cpu_set_t available {};
        if (sched_getaffinity(0, sizeof(available), &available) != 0)
            available = original_;
        unsigned assigned = 0;
        for (const bool usable : { true, false }) {
            for (unsigned i = 0; i < count; ++i) {
                if (static_cast<bool>(CPU_ISSET(cores[i].id, &available)) != usable)
                    continue;
                auto* group = (assigned % 4 == 0 || assigned % 4 == 3) ? &owner_ : &runners_;
                CPU_SET(cores[i].id, group);
                ++assigned;
            }
        }
        return true;
    }

    static inline thread_local DispatchPlacement* active_ = nullptr;
    std::weak_ptr<IlemuA32FrameSlot> latest_, previous_;
    cpu_set_t original_ {}, owner_ {}, runners_ {};
    unsigned runs_ = 0;
    bool placed_ = false;
};

} // namespace ilemu::execution::native_a32
#endif
