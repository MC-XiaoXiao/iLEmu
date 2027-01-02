/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/kernel_entry.h"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu::kernel_bsd {

// Only the task can change these credentials. Parent and group membership
// are looked up at the trap because another task can change them.
inline IlemuKernelView identity_view(const ProcessContext& task)
{
    return { task.pid, task.uid, task.effective_uid, task.gid, task.effective_gid,
        0, UINT64_MAX, 0, 0, 0, 0, 1 };
}

} // namespace ilemu::kernel_bsd
