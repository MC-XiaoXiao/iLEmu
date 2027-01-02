/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/code_memory.hpp"
namespace ilemu::host {
// The current implementation supports Linux/Android W^X publication.
std::unique_ptr<execution::CodeAllocator> make_code_allocator();
}
