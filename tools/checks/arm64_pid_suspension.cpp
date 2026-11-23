/* SPDX-License-Identifier: MPL-2.0 */
#include "../../src/kernel/bsd/security/seatbelt_profile.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/xnu_scheduler.hpp"

#include <array>
#include <cassert>
#include <filesystem>
#include <iostream>

using namespace ilemu;

int main()
{
    namespace error = darwin::error;
    namespace syscall = darwin::syscall;
    const std::filesystem::path volume { ILEMU_SUSPENSION_VOLUME };
    std::filesystem::create_directories(volume);
    auto shared = std::make_shared<KernelSharedState>(DarwinGeneration::Ios7, "13.0.0", "11A470a");
    ProcessContext caller;
    caller.uid = 501;
    caller.effective_uid = 0;
    caller.gid = 20;
    caller.effective_gid = 30;
    caller.saved_gid = 40;
    caller.groups.assign(std::array { 30U, 50U, 80U });
    AddressSpace64 memory;
    Cpu64 cpu { memory };
    Output output { std::cout };
    Arm64DarwinKernel kernel { memory, output, volume, shared, caller, *DeviceModel::find("iPhone6,1") };
    XnuScheduler scheduler;
    constexpr auto target_pid = 42U;
    assert(scheduler.register_thread({ target_pid, 1 }));
    assert(scheduler.register_thread({ target_pid, 2 }));
    shared->task_runnable_handler = [&](std::uint32_t pid, bool runnable) {
        if (runnable)
            scheduler.resume_process(pid);
        else
            scheduler.suspend_process(pid);
    };
    const auto expect = [&](std::uint32_t number, std::uint32_t pid, std::uint32_t expected,
                            bool indirect = false) {
        auto& state = cpu.state();
        state.x[16] = indirect ? 0 : number;
        state.x[0] = indirect ? number : pid;
        state.x[1] = pid;
        kernel.dispatch(cpu, 0x80);
        assert(state.x[0] == expected);
        assert(((state.pstate & (1U << 29U)) != 0) == (expected != 0));
    };
    expect(syscall::pid_suspend, 0, error::operation_not_permitted);
    expect(syscall::pid_suspend, UINT32_MAX, error::no_such_process);
    expect(syscall::pid_resume, target_pid, error::no_such_process);

    auto& target = shared->processes[target_pid];
    target.credentials_changed = true;
    expect(syscall::pid_suspend, target_pid, 0);
    expect(syscall::pid_resume, target_pid, 0);
    // A root process with an unprivileged thread identity uses that thread's
    // credentials for the POSIX check.
    expect(syscall::set_thread_identity, 502, 0);
    expect(syscall::pid_suspend, target_pid, error::operation_not_permitted);
    expect(syscall::set_thread_identity, static_cast<std::uint32_t>(-101), 0);
    expect(syscall::set_effective_user_id, 501, 0);
    target.credentials_changed = false;
    target.uid = target.effective_uid = 501;
    target.saved_uid = 501;
    target.gid = 40;
    target.effective_gid = 20;
    target.saved_gid = 30;
    target.groups.assign(std::array { 20U, 50U, 80U });
    expect(syscall::pid_resume, target_pid, error::operation_not_permitted);
    expect(syscall::pid_suspend, target_pid, 0, true);
    expect(syscall::pid_suspend, target_pid, error::operation_not_permitted);
    assert(target.pid_suspended && target.task_user_stop_count == 1);
    assert(scheduler.runnable_count() == 0);
    // A concurrent job-control stop owns a separate scheduler hold.
    scheduler.suspend_process(target_pid);
    expect(syscall::pid_resume, target_pid, 0);
    assert(!target.pid_suspended && target.task_user_stop_count == 0);
    assert(scheduler.runnable_count() == 0);
    scheduler.resume_process(target_pid);
    assert(scheduler.runnable_count() == 2);
    // POSIX_SPAWN_START_SUSPENDED starts with a Mach hold.
    target.task_user_stop_count = target.task_legacy_stop_count = 1;
    scheduler.suspend_process(target_pid);
    expect(syscall::pid_resume, target_pid, error::operation_not_permitted);
    expect(syscall::pid_suspend, target_pid, 0);
    expect(syscall::pid_resume, target_pid, 0);
    assert(!target.pid_suspended && target.task_user_stop_count == 1);
    assert(scheduler.runnable_count() == 0);

    target.saved_uid = 0;
    expect(syscall::pid_suspend, target_pid, error::operation_not_permitted);
    target.saved_uid = 501;
    target.credentials_changed = true;
    expect(syscall::pid_suspend, target_pid, error::operation_not_permitted);
    target.credentials_changed = false;
    target.groups.assign(std::array { 20U, 50U, 60U });
    expect(syscall::pid_suspend, target_pid, error::operation_not_permitted);
    target.groups.assign(std::array { 20U, 50U, 80U });
    target.saved_gid = 60;
    expect(syscall::pid_suspend, target_pid, error::operation_not_permitted);
    target.exited = true;
    expect(syscall::pid_suspend, target_pid, error::no_such_process);
    shared->processes.at(kernel.pid()).credentials_changed = true;
    expect(syscall::pid_suspend, kernel.pid(), 0);
    expect(syscall::pid_resume, kernel.pid(), 0, true);
    // A policy denial precedes lookup and applies even to the caller itself.
    const std::array operations { std::string_view { "default" },
        std::string_view { "system-suspend-resume" } };
    const std::array<std::uint8_t, 24> profile {
        0, 0, 3, 0, 0, 0, 2, 0, 2, 0, 0, 0, 0, 0, 0, 0,
        1, 0, 1, 0, 0, 0, 0, 0,
    };
    auto& policy = shared->processes.at(kernel.pid()).seatbelt_profile;
    policy = bsd::sandbox::SeatbeltProfile::decode_ios7(std::as_bytes(std::span { profile }), operations);
    assert(policy);
    expect(syscall::pid_suspend, kernel.pid(), error::operation_not_permitted);
    expect(syscall::pid_resume, UINT32_MAX, error::operation_not_permitted);
    std::cout << "ARM64 PID suspension preserves credentials and independent scheduler holds\n";
}
