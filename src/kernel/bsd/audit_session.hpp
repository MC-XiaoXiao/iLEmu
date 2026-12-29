// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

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
