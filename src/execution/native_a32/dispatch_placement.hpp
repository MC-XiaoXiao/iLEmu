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
    using ControlMode = ExecutorFactory::ControlMode;

    static std::unique_ptr<ControlScope> enter(std::size_t channels,
        ControlMode mode = ControlMode::Interactive)
    {
        if (channels != 1 || active_)
            return {};
        auto scope = std::make_unique<DispatchPlacement>();
        scope->mode_ = mode;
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

    bool headless() const noexcept { return mode_ == ControlMode::Headless; }

    // Keep the last two helpers available across a synchronous IPC handoff
    // when they can wait on separate CPUs. The weak pointers follow the
    // shared mappings, and a third helper displaces the oldest offer.
    bool track(pid_t child, const std::shared_ptr<IlemuA32FrameSlot>& slot) noexcept
    {
        if (backoff_ && --backoff_)
            return false;
        const auto latest = latest_.lock();
        const bool sample = (++frames_ & 127U) == 0;
        if (latest == slot && !sample)
            return true;

        // Reuse the handoff check to catch helpers still on the old CPUs
        // after another process triggered a repartition.
        const auto workers = group_size(child, runners_);
        if (!placed_ || !workers || (sample && !group_size(0, owner_))) {
            if (!repartition(child))
                return false;
        } else if (latest == slot) {
            return true;
        }
        if (auto older = previous_.lock(); older && older != slot)
            publish_frame(older.get(), ILEMU_A32_STREAM);
        if (latest && workers < 2)
            publish_frame(latest.get(), ILEMU_A32_STREAM);
        previous_ = std::move(latest_);
        latest_ = slot;
        return true;
    }

    // The new helper must wake from its stream. Don't let the last
    // helper's speculative poll occupy a CPU until its offer times out.
    void on_stream_request() noexcept
    {
        if (!headless())
            withdraw(previous_);
    }

    void on_idle() noexcept override
    {
        withdraw(latest_);
        withdraw(previous_);
    }

    bool place_runner(pid_t child) noexcept
    {
        if (backoff_ && --backoff_)
            return false;
        return (placed_ && sched_setaffinity(child, sizeof(runners_), &runners_) == 0) ||
            repartition(child);
    }

private:
    static void withdraw(std::weak_ptr<IlemuA32FrameSlot>& offer) noexcept
    {
        // Only a listening offer can be withdrawn. A published request
        // remains owned by the runner until it has returned its reply.
        if (auto slot = offer.lock())
            publish_frame(slot.get(), ILEMU_A32_STREAM);
        offer.reset();
    }

    static int group_size(pid_t pid, const cpu_set_t& group) noexcept
    {
        cpu_set_t current {}, members {};
        if (sched_getaffinity(pid, sizeof(current), &current) != 0)
            return 0;
        CPU_AND(&members, &current, &group);
        return CPU_EQUAL(&current, &members) ? CPU_COUNT(&members) : 0;
    }

    // Android can park a whole group and silently widen a thread's mask.
    // Rebuild from the original allowed set, never from a single role's
    // restricted mask. Stay on the stream while no split is possible.
    bool repartition(pid_t child) noexcept
    {
        on_idle();
        backoff_ = 128;
        if (placed_ && sched_setaffinity(0, sizeof(original_), &original_) != 0)
            return false;
        placed_ = false;
        cpu_set_t available {};
        if (sched_getaffinity(0, sizeof(available), &available) != 0 || !assign(available) ||
            sched_setaffinity(0, sizeof(owner_), &owner_) != 0)
            return false;
        placed_ = true;
        if (sched_setaffinity(child, sizeof(runners_), &runners_) != 0)
            return false;
        backoff_ = 0;
        return true;
    }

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
        for (unsigned i = 0; i < count; ++i)
            preferred_[i] = cores[i].id;
        // On a split top tier the lone fastest CPU can clock down
        // between short control bursts. Let a runner use it and keep
        // the interactive owner in the tier shared with the other
        // runner. Both roles retain alternatives if a CPU is parked.
        if (!headless() && cores[0].capacity > cores[1].capacity &&
            cores[1].capacity == cores[3].capacity)
            std::swap(preferred_[0], preferred_[1]);
        count_ = count;
        return true;
    }

    // Split the two fastest usable CPUs between runner and owner. Keep
    // parked CPUs as alternatives for when the system brings them back.
    bool assign(const cpu_set_t& available) noexcept
    {
        CPU_ZERO(&owner_);
        CPU_ZERO(&runners_);
        unsigned assigned = 0;
        for (const bool usable : { true, false }) {
            for (unsigned i = 0; i < count_; ++i) {
                const auto cpu = preferred_[i];
                if (static_cast<bool>(CPU_ISSET(cpu, &available)) != usable)
                    continue;
                // Prioritize the event owner for interactive sessions and
                // the guest on a dedicated headless loop.
                const bool first = assigned % 4 == 0 || assigned % 4 == 3;
                auto* group = first == headless() ? &runners_ : &owner_;
                ++assigned;
                CPU_SET(cpu, group);
            }
            if (usable && assigned < 2)
                return false;
        }
        return true;
    }

    ControlMode mode_ = ControlMode::Interactive;
    std::array<unsigned, CPU_SETSIZE> preferred_ {};
    unsigned count_ = 0;
    static inline thread_local DispatchPlacement* active_ = nullptr;
    std::weak_ptr<IlemuA32FrameSlot> latest_, previous_;
    cpu_set_t original_ {}, owner_ {}, runners_ {};
    unsigned frames_ = 0;
    unsigned backoff_ = 0;
    bool placed_ = false;
};

} // namespace ilemu::execution::native_a32
#endif
