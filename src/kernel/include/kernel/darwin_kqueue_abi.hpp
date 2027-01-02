// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define guest kqueue filter, event and notification constants.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/sys/event.h

#pragma once

#include <cstdint>

namespace ilemu::darwin::kqueue {

enum class WireFormat { Legacy32, Legacy64, Extended64, QualityOfService };

// Process-private kqueue selected by KEVENT_FLAG_WORKQ (no descriptor).
inline constexpr std::uint32_t workqueue_descriptor = UINT32_MAX;
inline constexpr std::uint32_t event_manager_qos_flag = 0x0200'0000U;
inline constexpr std::uint32_t workqueue_qos_class_mask = 0x003f'ff00U;
[[nodiscard]] constexpr std::uint32_t workqueue_qos_bucket(
    std::uint32_t qos)
{
    return (qos & event_manager_qos_flag) != 0U
        ? event_manager_qos_flag : qos & workqueue_qos_class_mask;
}

inline constexpr std::int16_t filter_read = -1;
inline constexpr std::int16_t filter_write = -2;
inline constexpr std::int16_t filter_vnode = -4;
inline constexpr std::int16_t filter_process = -5;
inline constexpr std::int16_t filter_signal = -6;
inline constexpr std::int16_t filter_timer = -7;
inline constexpr std::int16_t filter_mach_port = -8;
inline constexpr std::int16_t filter_filesystem = -9;
inline constexpr std::int16_t filter_user = -10;
inline constexpr std::int16_t filter_vm = -12;
inline constexpr std::int16_t filter_socket = -13;

inline constexpr std::uint16_t event_add = 0x0001;
inline constexpr std::uint16_t event_delete = 0x0002;
inline constexpr std::uint16_t event_enable = 0x0004;
inline constexpr std::uint16_t event_disable = 0x0008;
inline constexpr std::uint16_t event_one_shot = 0x0010;
inline constexpr std::uint16_t event_clear = 0x0020;
inline constexpr std::uint16_t event_receipt = 0x0040;
inline constexpr std::uint16_t event_dispatch = 0x0080;
inline constexpr std::uint16_t event_udata_specific = 0x0100;
inline constexpr std::uint16_t event_trigger = 0x0100;
inline constexpr std::uint16_t event_error = 0x4000;
inline constexpr std::uint16_t event_end_of_file = 0x8000;

// EVFILT_SOCK reports NOTE_* changes in fflags and SOCKEV_* state in data.
inline constexpr std::uint32_t socket_note_read_closed = 0x00000002U;
inline constexpr std::uint32_t socket_note_write_closed = 0x00000004U;
inline constexpr std::uint32_t socket_note_connected = 0x00000800U;
inline constexpr std::uint32_t socket_note_disconnected = 0x00001000U;
inline constexpr std::uint32_t socket_state_connected = 1U;
inline constexpr std::uint32_t socket_state_disconnected = 2U;

inline constexpr std::uint32_t process_note_exec = 0x20000000U;
inline constexpr std::uint32_t timer_note_seconds = 0x00000001U;
inline constexpr std::uint32_t timer_note_microseconds = 0x00000002U;
inline constexpr std::uint32_t timer_note_nanoseconds = 0x00000004U;
inline constexpr std::uint32_t timer_note_absolute = 0x00000008U;
inline constexpr std::uint32_t process_note_fork = 0x40000000U;
inline constexpr std::uint32_t process_note_exit = 0x80000000U;
inline constexpr std::uint32_t process_note_exit_status = 0x04000000U;
inline constexpr std::uint32_t process_note_exit_detail = 0x02000000U;

// VQ_MOUNT, VQ_UNMOUNT and VQ_UPDATE from XNU bsd/sys/mount.h.
inline constexpr std::uint32_t filesystem_note_mount = 0x0008U;
inline constexpr std::uint32_t filesystem_note_unmount = 0x0010U;
inline constexpr std::uint32_t filesystem_note_update = 0x0100U;

inline constexpr std::uint32_t vnode_note_delete = 0x00000001U;
inline constexpr std::uint32_t vnode_note_write = 0x00000002U;
inline constexpr std::uint32_t vnode_note_extend = 0x00000004U;
inline constexpr std::uint32_t vnode_note_attrib = 0x00000008U;
inline constexpr std::uint32_t vnode_note_rename = 0x00000020U;

inline constexpr std::uint32_t user_note_trigger = 0x01000000U;
inline constexpr std::uint32_t user_note_ff_and = 0x40000000U;
inline constexpr std::uint32_t user_note_ff_or = 0x80000000U;
inline constexpr std::uint32_t user_note_ff_copy = 0xc0000000U;
inline constexpr std::uint32_t user_note_ff_control_mask = 0xc0000000U;
inline constexpr std::uint32_t user_note_flags_mask = 0x00ffffffU;
inline constexpr std::uint32_t vm_note_pressure = 0x80000000U;

namespace arm32_event {
    inline constexpr std::uint32_t identifier_offset = 0;
    inline constexpr std::uint32_t filter_offset = 4;
    inline constexpr std::uint32_t flags_offset = 6;
    inline constexpr std::uint32_t filter_flags_offset = 8;
    inline constexpr std::uint32_t data_offset = 12;
    inline constexpr std::uint32_t user_data_offset = 16;
    inline constexpr std::uint32_t size = 20;
} // namespace arm32_event

namespace arm32_timespec {
    inline constexpr std::uint32_t seconds_offset = 0;
    inline constexpr std::uint32_t nanoseconds_offset = 4;
    inline constexpr std::uint32_t size = 8;
} // namespace arm32_timespec

inline constexpr std::uint64_t nanoseconds_per_second = 1'000'000'000ULL;

} // namespace ilemu::darwin::kqueue
