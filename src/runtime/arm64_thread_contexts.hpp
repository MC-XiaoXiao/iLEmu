/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/cpu64.hpp"

#include <cstdint>
#include <map>
#include <optional>

namespace ilemu {

class XnuScheduler;
struct Arm64ThreadStart;

namespace runtime_detail {

    class Arm64ThreadContexts {
    public:
        Arm64ThreadContexts(XnuScheduler& scheduler, std::uint32_t pid,
            const Arm64State& initial);

        void add(const Arm64ThreadStart& start);
        void restart(const Arm64ThreadStart& start, Cpu64& cpu);
        void set_task_priority(std::int32_t priority);
        void activate(std::uint32_t slot, Cpu64& cpu);
        void deactivate(Cpu64& cpu);
        [[nodiscard]] std::optional<std::uint32_t> active_slot() const
        {
            return active_;
        }
        [[nodiscard]] const Arm64State* saved_state(std::uint32_t slot) const;
        void complete_wait(std::uint32_t slot, Cpu64& cpu, std::uint64_t x0,
            std::optional<bool> carry);
        void reset_after_exec(
            std::uint32_t survivor, Cpu64& cpu, const Arm64State& initial);
        // The session completes the scheduler slice with Terminate before
        // discarding the saved registers.
        void retire(std::uint32_t slot, Cpu64& cpu);

    private:
        void apply_workqueue_policy(const Arm64ThreadStart& start);

        XnuScheduler& scheduler_;
        std::uint32_t pid_;
        std::int32_t task_priority_;
        std::map<std::uint32_t, Arm64State> states_;
        std::optional<std::uint32_t> active_;
    };

} // namespace runtime_detail
} // namespace ilemu
