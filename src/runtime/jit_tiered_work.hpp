// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <memory>
#include <optional>
#include <span>
#include "foundation/host_resource_controller.hpp"
#include "foundation/jit_work_policy.hpp"
#include "foundation/jit_work_signal.hpp"

namespace ilemu {
class Output;
namespace runtime_detail {
struct Runtime;

class JitTieredWorkScheduler final {
public:
    void schedule(std::span<const std::unique_ptr<Runtime>> runtimes,
        HostResourceController& host, const JitWorkObservation& observation,
        std::optional<HostResourceController::Clock::time_point> deadline,
        const std::shared_ptr<JitWorkObservationSignal>& signal);
    static void report(Output& output, const Runtime& runtime);
    static void report(Output& output,
        std::span<const std::unique_ptr<Runtime>> runtimes);
private:
    std::size_t cursor_ { };
};
} // namespace runtime_detail
} // namespace ilemu
