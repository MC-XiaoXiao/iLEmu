// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace ilemu {

class UserlandHleCall;

// An IOProc ID is local to its HAL device. The scheduler uses a separate
// process-wide key so a replacement route may coexist with the retiring one.
inline auto find_native_io_proc(auto& registrations, std::uint32_t process,
    std::uint32_t device, std::uint32_t id, bool accept_callback = false)
{
    auto callback = registrations.end();
    for (auto it = registrations.begin(); it != registrations.end(); ++it) {
        const auto& proc = it->second;
        if (proc.process_id != process || proc.device != device)
            continue;
        if (proc.io_proc_id == id)
            return it;
        if (accept_callback && proc.callback == id)
            callback = it;
    }
    return callback;
}

void trace_native_io_entry(UserlandHleCall& call);
void set_native_io_result(UserlandHleCall& call, std::uint32_t result);

} // namespace ilemu
