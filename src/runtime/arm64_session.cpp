// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_session.hpp"

#include "arm64_process_image.hpp"
#include "device_state/darwin_configuration.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_commpage.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/xnu_scheduler.hpp"
#include "runtime/boot_options.hpp"
#include "runtime/session_host.hpp"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace ilemu::runtime_detail {
namespace {

    constexpr std::uint64_t run_quantum = 16'384;

    struct SupervisorCall {
        std::int32_t number;
        std::uint32_t immediate;
        std::uint64_t pc;
    };

    std::string_view access_name(MemoryPermission access)
    {
        switch (access) {
        case MemoryPermission::Read:
            return "read";
        case MemoryPermission::Write:
            return "write";
        case MemoryPermission::Execute:
            return "execute";
        case MemoryPermission::None:
            break;
        }
        return "unknown";
    }

    std::string_view exception_name(Cpu64Exception::Kind kind)
    {
        switch (kind) {
        case Cpu64Exception::Kind::UndefinedInstruction:
            return "undefined-instruction";
        case Cpu64Exception::Kind::UnpredictableInstruction:
            return "unpredictable-instruction";
        case Cpu64Exception::Kind::Breakpoint:
            return "breakpoint";
        case Cpu64Exception::Kind::UnsupportedInstruction:
            return "unsupported-instruction";
        }
        return "unknown";
    }

    [[noreturn]] void stop_on_cpu_error(Output& output, const Arm64State& state,
        const Cpu64RunResult& result, const std::optional<SupervisorCall>& svc)
    {
        std::ostringstream diagnostic;
        diagnostic << "arm64 ";
        if (const auto& fault = result.fault) {
            diagnostic << "memory fault pc=0x" << std::hex << state.pc
                       << " address=0x" << fault->address << std::dec
                       << " size=" << fault->size
                       << " access=" << access_name(fault->access);
        } else if (const auto& exception = result.exception) {
            diagnostic << exception_name(exception->kind) << " pc=0x"
                       << std::hex << exception->pc << std::dec;
        } else {
            diagnostic << "stalled pc=0x" << std::hex << state.pc << std::dec
                       << " halt=" << static_cast<std::uint32_t>(result.reason);
        }
        if (svc) {
            diagnostic << " last-syscall=" << svc->number << " svc=0x"
                       << std::hex << svc->immediate << " svc-pc=0x" << svc->pc;
        }
        const auto message = diagnostic.str();
        output.marker("[cpu] fatal " + message);
        throw std::runtime_error { message };
    }

} // namespace

void run_arm64_session(const BootOptions& options,
    const DarwinConfiguration& configuration, SessionHost& host, Output& output)
{
    AddressSpace64 memory;
    const auto process = load_arm64_process(memory, options);
    initialize_arm64_commpage(memory, options.device);
    auto kernel_state = std::make_shared<KernelSharedState>(
        configuration.version, configuration.identity.operating_system_release,
        configuration.version_name);
    kernel_state->darwin_kernel_identity = configuration.identity;
    Arm64DarwinKernel kernel { memory, output, options.rootfs, kernel_state,
        { }, options.device };
    Cpu64 cpu { memory };
    auto& state = cpu.state();
    state.pc = process.pc;
    state.sp = process.sp;

    const auto clock_hz = options.device.processor.frequency_hz();
    XnuScheduler scheduler { clock_hz / xnu::scheduler::default_preemption_rate,
        clock_hz / xnu::scheduler::scheduler_ticks_per_second, 1, clock_hz };
    constexpr XnuThreadId initial_thread { 1U, 0U };
    scheduler.register_thread(initial_thread);

    std::ostringstream startup;
    startup << "[boot] architecture=arm64 product="
            << options.device.identity.product_type
            << " binary=" << options.binary << " pc=0x" << std::hex << state.pc
            << " sp=0x" << state.sp << " mh=0x" << process.main_header;
    output.marker(startup.str());

    std::uint64_t ticks = 0;
    std::optional<SupervisorCall> last_svc;
    while ((!options.ticks || ticks < *options.ticks) &&
           !host.stop_requested() && !kernel.exited()) {
        const auto slice = scheduler.choose_next();
        if (!slice)
            throw std::runtime_error {
                "ARM64 scheduler has no runnable thread"
            };
        const auto slice_limit = std::min(run_quantum, slice->tick_budget);
        const auto quantum = options.ticks
                                 ? std::min(slice_limit, *options.ticks - ticks)
                                 : slice_limit;
        const auto result = cpu.run(quantum);
        ticks += result.ticks_consumed;
        if (result.fault || result.exception ||
            (!result.svc && result.ticks_consumed == 0)) {
            stop_on_cpu_error(output, state, result, last_svc);
        }
        if (result.svc) {
            last_svc = SupervisorCall {
                .number = static_cast<std::int32_t>(state.x[16]),
                .immediate = *result.svc,
                .pc = state.pc - 4U,
            };
            kernel.dispatch(cpu, *result.svc);
        }
        scheduler.complete_slice(slice->thread, result.ticks_consumed,
            kernel.exited() ? XnuSliceCompletion::Terminate
                            : XnuSliceCompletion::Continue);
    }

    std::ostringstream stopped;
    stopped << "[process] arm64 stop="
            << (kernel.exited()                               ? "exit"
                   : options.ticks && ticks >= *options.ticks ? "tick-limit"
                                                              : "host-request")
            << " ticks=" << ticks << " pc=0x" << std::hex << state.pc
            << std::dec;
    if (kernel.exited())
        stopped << " status=" << kernel.exit_status();
    output.marker(stopped.str());
}

} // namespace ilemu::runtime_detail
