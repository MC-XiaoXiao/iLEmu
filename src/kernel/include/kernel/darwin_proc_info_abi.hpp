// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define guest process-information selectors and fixed-width result layouts.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1228.15.4/bsd/sys/proc_info.h

#pragma once

#include <cstddef>
#include <cstdint>

namespace ilemu::darwin::proc_info {

// Darwin 9 introduced the private __proc_info syscall used by libproc.
inline constexpr std::uint32_t syscall_number = 336U;

inline constexpr std::uint32_t call_list_pids = 1U;
inline constexpr std::uint32_t call_pid_info = 2U;
inline constexpr std::uint32_t list_all = 1U;
inline constexpr std::uint32_t list_group = 2U;
inline constexpr std::uint32_t list_terminal = 3U;
inline constexpr std::uint32_t list_effective_uid = 4U;
inline constexpr std::uint32_t list_real_uid = 5U;
inline constexpr std::uint32_t list_parent = 6U;
inline constexpr std::uint32_t call_terminate = 7U;
inline constexpr std::uint32_t call_dirty_control = 8U;
inline constexpr std::uint32_t call_pid_rusage = 9U;
inline constexpr std::uint32_t rusage_info_v0 = 0U;
inline constexpr std::uint32_t rusage_info_v1 = 1U;
inline constexpr std::size_t rusage_info_v0_size = 96U;
inline constexpr std::size_t rusage_info_v1_size = 144U;
inline constexpr std::uint32_t dirty_control_track = 1U;
inline constexpr std::uint32_t dirty_control_set = 2U;
inline constexpr std::uint32_t dirty_control_get = 3U;
inline constexpr std::uint32_t dirty_control_clear = 4U;
inline constexpr std::uint32_t dirty_track = 0x1U;
inline constexpr std::uint32_t dirty_allow_idle_exit = 0x2U;
inline constexpr std::uint32_t dirty_defer = 0x4U;
inline constexpr std::uint32_t dirty_launch_in_progress = 0x8U;
inline constexpr std::uint32_t dirty_is_dirty = 0x4U;
inline constexpr std::uint32_t flavor_pid_bsd_info = 3U;
inline constexpr std::uint32_t flavor_pid_path_info = 11U;
inline constexpr std::uint32_t flavor_pid_workqueue_info = 12U;
inline constexpr std::uint32_t workqueue_info_size = 16U;
inline constexpr std::uint8_t workqueue_constrained_limit = 0x1U;
inline constexpr std::uint8_t workqueue_total_limit = 0x2U;
inline constexpr std::uint32_t flavor_pid_short_bsd_info = 13U;
inline constexpr std::uint32_t flavor_pid_unique_identifier_info = 17U;
inline constexpr std::uint32_t flavor_pid_bsd_info_with_identity = 18U;
inline constexpr std::uint32_t short_bsd_info_size = 64U;
inline constexpr std::uint32_t unique_identifier_info_size = 56U;
inline constexpr std::uint32_t bsd_info_size = 136U;
inline constexpr std::uint32_t flag_lp64 = 0x00000010U;
inline constexpr std::uint32_t flag_exec = 0x00004000U;
inline constexpr std::uint32_t flag_adaptive = 0x00100000U;
inline constexpr std::uint32_t flag_adaptive_important = 0x00200000U;
inline constexpr std::uint32_t flag_importance_donor = 0x00400000U;
inline constexpr std::uint32_t flag_application = 0x01000000U;

// PROC_PIDPATHINFO accepts one to four MAXPATHLEN buffers. The kernel clears
// and copies out the complete caller-provided range, not only the string.
inline constexpr std::uint32_t path_info_size = 1024U;
inline constexpr std::uint32_t path_info_max_size = 4U * path_info_size;

} // namespace ilemu::darwin::proc_info
