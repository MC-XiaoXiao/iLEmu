// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "kernel/syscall_routes.hpp"
namespace ilemu::syscall_routes {
void bind_bsd_contract_entries(Table& table, DarwinVersion version);
void bind_bsd_entries(Table& table, DarwinVersion version);
void bind_pthread_entries(Table& table, DarwinVersion version);
void bind_mach_entries(Table& table, DarwinVersion version);
void bind_alias_entries(Table& table);
}
