// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "kernel/syscall_routes.hpp"

namespace ilemu {
class CompatibilityKernel;
class Cpu;
// Immutable per-session bindings; no reference lookup on the trap hot path.
class MachDispatchTable {
public:
    explicit MachDispatchTable(
        DarwinVersion version, std::string_view version_name = { });
    void dispatch(CompatibilityKernel& kernel, Cpu& cpu, std::uint32_t trap) const;
    [[nodiscard]] bool has_handler(std::uint32_t trap) const
    {
        return trap < bindings_.size() && bindings_[trap].adapter;
    }
private:
    using Adapter = void (*)(CompatibilityKernel&, Cpu&, std::uint32_t);
    struct Binding {
        Adapter adapter { };
        std::uint32_t result { 4 }; // kern_invalid
        bool trace_unknown { true };
    };
    static Adapter adapter_for(syscall_routes::Handler handler);
    std::array<Binding, syscall_routes::Table::mach_capacity> bindings_ { };
};
} // namespace ilemu
