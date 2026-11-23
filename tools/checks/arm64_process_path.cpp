/* SPDX-License-Identifier: MPL-2.0 */
// Exercise the LP64 libproc syscall entry without loading firmware.
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/darwin_proc_info_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <cassert>
#include <filesystem>
#include <iostream>
#include <string_view>

using namespace ilemu;
using namespace darwin::proc_info;

int main()
{
    const std::filesystem::path volume { ILEMU_PROCESS_PATH_VOLUME };
    std::filesystem::create_directories(volume);

    AddressSpace64 memory;
    Cpu64 cpu { memory };
    Output output { std::cout };
    auto shared = std::make_shared<KernelSharedState>(
        DarwinGeneration::Ios7, "13.0.0", "11A470a");
    ProcessContext caller;
    caller.effective_uid = 501;
    Arm64DarwinKernel kernel { memory, output, volume, shared, caller,
        *DeviceModel::find("iPhone6,1") };

    constexpr std::uint32_t target_pid = 14;
    constexpr std::string_view path =
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard";
    auto& target = shared->processes[target_pid];
    target.effective_uid = 0;
    target.executable_path = path;

    constexpr std::uint64_t buffer = 0x100001000;
    constexpr std::uint32_t carry = 1U << 29;
    assert(memory.map(buffer, AddressSpace64::page_size,
        MemoryPermission::Read | MemoryPermission::Write));

    const auto expect = [&](std::uint32_t pid, std::uint64_t address,
                            std::uint32_t size, std::uint32_t result) {
        auto& registers = cpu.state().x;
        registers[0] = call_pid_info;
        registers[1] = pid;
        registers[2] = flavor_pid_path_info;
        registers[3] = 0;
        registers[4] = address;
        registers[5] = size;
        registers[16] = syscall_number;
        kernel.dispatch(cpu, 0x80);
        assert(registers[0] == result);
        assert(((cpu.state().pstate & carry) != 0) == (result != 0));
    };

    assert(memory.write8(buffer + path.size(), 0x5a));
    assert(memory.write8(buffer + path.size() + 1, 0x5a));
    expect(target_pid, buffer, path_info_max_size, 0);
    assert(memory.read_c_string(buffer, path_info_size) == path);
    assert(memory.read8(buffer + path.size()) == 0);
    assert(memory.read8(buffer + path.size() + 1) == 0x5a);

    expect(target_pid, buffer, path_info_size, 0);
    expect(target_pid, buffer, path_info_size - 1, darwin::error::no_memory);
    expect(target_pid, buffer, path_info_max_size + 1, darwin::error::value_too_large);
    expect(target_pid, 0, path_info_max_size, darwin::error::bad_address);
    expect(0, buffer, path_info_max_size, darwin::error::no_such_process);
    expect(42, buffer, path_info_max_size, darwin::error::no_such_process);

    target.executable_path.assign(path_info_size, 'a');
    expect(target_pid, buffer, path_info_size, darwin::error::no_space_on_device);
    target.executable_path.clear();
    expect(target_pid, buffer, path_info_max_size, darwin::error::no_such_process);
    target.executable_path = path;
    target.exited = true;
    expect(target_pid, buffer, path_info_max_size, darwin::error::no_such_process);

    std::cout << "ARM64 PROC_PIDPATHINFO returns the guest executable path and expected errors\n";
}
