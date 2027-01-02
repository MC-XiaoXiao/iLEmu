// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>

namespace ilemu {

struct KernelSharedState;

namespace audit_session {

    [[nodiscard]] std::optional<std::uint32_t> copyout_port_locked(
        KernelSharedState& state, std::uint32_t process_id,
        std::uint32_t session_id);

} // namespace audit_session
} // namespace ilemu
