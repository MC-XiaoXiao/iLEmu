/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "arm_memory/transfer.hpp"
namespace ilemu::execution::arm_memory {
Completion complete_dual(CpuThreadState&, MemoryAccess&, const Transfer&);
}
