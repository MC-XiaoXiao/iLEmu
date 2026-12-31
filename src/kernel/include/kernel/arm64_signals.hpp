// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, you can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "kernel/darwin_signal_state.hpp"

namespace ilemu {

class AddressSpace64;
struct Arm64SpawnAttributes;

class Arm64SignalState {
public:
    explicit Arm64SignalState(DarwinVersion version);
    [[nodiscard]] std::uint32_t sigaction(AddressSpace64& memory,
        std::uint64_t signum, std::uint64_t input, std::uint64_t output);
    [[nodiscard]] std::uint32_t sigmask(AddressSpace64& memory,
        std::size_t thread, bool thread_only, std::uint64_t how,
        std::uint64_t input, std::uint64_t output);
    [[nodiscard]] bool suppress_child_exit_signal() const;
    [[nodiscard]] std::uint32_t pending(std::size_t thread) const;
    [[nodiscard]] std::optional<std::size_t> post(std::uint32_t signum,
        std::optional<std::size_t> target = std::nullopt);
    [[nodiscard]] std::optional<std::uint32_t> take_default_action();
    struct CaughtSignal {
        std::uint32_t number, return_mask;
        std::uint64_t handler, trampoline;
        bool with_information;
    };
    [[nodiscard]] std::optional<std::uint32_t> caught_signal(std::size_t thread) const;
    [[nodiscard]] std::optional<CaughtSignal> take_caught_signal(std::size_t thread);
    void suspend(std::size_t thread, std::uint32_t mask);
    void restore_mask(std::size_t thread, std::uint32_t mask);

    void initialize_thread(std::size_t thread, std::size_t parent);
    void disable_thread_signals(std::size_t thread);
    [[nodiscard]] bool thread_signals_enabled(std::size_t thread) const;
    void reset_workqueue_thread(std::size_t thread);
    void retire_thread(std::size_t thread);
    void inherit_for_image(const Arm64SignalState& parent, std::size_t thread,
        bool replace, const Arm64SpawnAttributes& attributes);
    void inherit_for_fork(const Arm64SignalState& parent, std::size_t thread);

private:
    struct Action {
        std::uint64_t handler { };
        std::uint64_t trampoline { };
        std::uint32_t mask { };
        std::uint32_t flags { darwin::signal::restart_action_flag };
    };

    void discard_ignored(std::uint32_t signum) noexcept;

    std::array<Action, darwin::signal::count> actions_ { };
    DarwinSignalState masks_;
};

} // namespace ilemu
