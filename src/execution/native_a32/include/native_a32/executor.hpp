/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "native_a32/assist_monitor.hpp"

#include <filesystem>

namespace ilemu::execution {

class ArmInterpreter;
class ExecutorFactory;
namespace native_a32 {
class RunnerPool;
}

class NativeA32Executor final : public native_a32::AssistMonitor {
public:
    explicit NativeA32Executor(std::filesystem::path runner);
    ~NativeA32Executor() override;

    static bool available() noexcept;
    static void validate_runner_path(const std::filesystem::path&);
    static ExecutorFactory make_factory(std::filesystem::path);
    void prepare(InstructionSource&, const std::function<bool()>&) override;
    RunResult run(CpuThreadState&, InstructionSource&, const RunRequest&) override;
    void request_stop(StopReason reason) noexcept override { stop_.request(reason); }
    void clear_stop() noexcept override { static_cast<void>(stop_.consume()); }
    bool has_code_cache() const noexcept override { return false; }
    void clear_exclusive_state() override;

private:
    NativeA32Executor(std::filesystem::path,
        std::shared_ptr<native_a32::RunnerPool>);

    template<class Timing>
    RunResult run_turn(CpuThreadState&, InstructionSource&, const RunRequest&, Timing);
    ArmInterpreter& begin_assist();

    std::filesystem::path runner_;
    std::shared_ptr<native_a32::RunnerPool> runner_pool_;
    StopRequests stop_;
    std::unique_ptr<ArmInterpreter> low_address_assist_;
};

}
