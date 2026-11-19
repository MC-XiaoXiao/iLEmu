// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Initialize and inherit guest task-port identities and capabilities.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/ipc_tt.c

#pragma once

#include <cstdint>

namespace ilemu {

struct KernelSharedState;
struct ProcessContext;

namespace mach_task_identity {

    // libSystem exposes these task-local names during the earliest iPhoneOS 1.0
    // startup. Task, thread and bootstrap names may repeat in every ipc_space
    // and have distinct object identities. Fixed host/clock/IO service objects
    // use these values as their global identity too; a task may rename or drop
    // its capability without changing that kernel-owned identity.
    inline constexpr std::uint32_t initial_task_self_name = 0x103U;
    inline constexpr std::uint32_t initial_thread_self_name = 0x203U;
    inline constexpr std::uint32_t initial_host_self_name = 0x303U;
    inline constexpr std::uint32_t initial_bootstrap_name = 0x503U;
    inline constexpr std::uint32_t initial_clock_name = 0x603U;
    inline constexpr std::uint32_t initial_calendar_clock_name = 0x613U;
    inline constexpr std::uint32_t initial_io_master_name = 0x703U;
    inline constexpr std::uint32_t initial_io_registry_options_name = 0x713U;

    // Call with mach_mutex held. Control identity is independent of TASK_KERNEL_PORT.
    [[nodiscard]] std::uint32_t control_port_locked(
        const KernelSharedState& state, const ProcessContext& process);
    [[nodiscard]] std::uint32_t special_port_locked(
        const KernelSharedState& state, std::uint32_t task, std::uint32_t which);
    [[nodiscard]] std::uint32_t name_port_locked(
        KernelSharedState& state, std::uint32_t pid);

    enum class InitialBootstrapPort { Null, CompatibilityReceive };

    // Installs the task-local names for PID 1 and its task and thread objects.
    [[nodiscard]] bool initialize_root(
        KernelSharedState& state, ProcessContext& process);
    [[nodiscard]] bool initialize_root(KernelSharedState& state,
        ProcessContext& process, InitialBootstrapPort bootstrap);

    // Creates a child ipc_space. Task/thread self names intentionally reuse the
    // initial local ABI values. The bootstrap special-port object is inherited
    // and a Mach task creation may copy its child capability out to the parent.
    [[nodiscard]] bool inherit_child(KernelSharedState& state,
        const ProcessContext& parent, ProcessContext& child,
        bool inherit_registered_ports, bool copyout_child_task = true);

} // namespace mach_task_identity
} // namespace ilemu
