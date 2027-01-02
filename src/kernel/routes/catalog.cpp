// SPDX-License-Identifier: GPL-3.0-or-later
#include "catalog_internal.hpp"
#include <stdexcept>

namespace ilemu::syscall_routes {
Table build(DarwinVersion version)
{
    if (!version.known())
        throw std::invalid_argument("unsupported Darwin generation");
    Table table;
    bind_bsd_entries(table, version);
    bind_pthread_entries(table, version);
    bind_mach_entries(table, version);
    bind_alias_entries(table);
    table.validate();
    return table;
}
} // namespace ilemu::syscall_routes
