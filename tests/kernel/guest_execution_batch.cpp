// SPDX-License-Identifier: MPL-2.0
#include "foundation/guest_execution_coordinator.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <semaphore>
#include <thread>

int main()
{
    using namespace ilemu;
    using namespace std::chrono_literals;

    constexpr std::uint32_t entry = 0x1000U;
    constexpr std::uint32_t watched = 0x2000U;
    constexpr std::uint32_t service = 7U;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
    AddressSpace memory;
    assert(memory.map(entry, AddressSpace::page_size, rw));
    assert(memory.map(watched, AddressSpace::page_size, rw));
    assert(memory.write32(entry, 0xef000000U | service)); // svc #7
    assert(memory.write32(entry + 4U, 0xe5801000U)); // str r1, [r0]
    assert(memory.write32(entry + 8U, 0xef000000U | service));
    assert(memory.protect(entry, AddressSpace::page_size, rx));

    CpuCluster cpus { 2U, memory };
    GuestExecutionCoordinator coordinator { 2U };
    std::array<GuestExecutionRequest, 2> requests;
    std::array batch { &requests[0], &requests[1] };
    for (std::size_t lane = 0; lane < requests.size(); ++lane) {
        auto& cpu = cpus.cpu(lane);
        cpu.set_cpsr(0x10U); // ARM user mode
        cpu.registers()[15] = entry;
        cpu.set_svc_dispatch_mode(SvcDispatchMode::Deferred);
        auto& request = requests[lane];
        request.cpu = &cpu;
        request.execution_slot = lane;
        request.tick_budget = 32;
        request.host_slice_budget = 2s;
        request.measure_wall_time = true;
    }
    auto& peer = cpus.cpu(1);
    peer.registers()[0] = watched;
    peer.registers()[1] = 42U;
    peer.registers()[15] = entry + 4U;
    std::atomic<bool> in_watchpoint {};
    std::binary_semaphore release_peer { 0 };
    peer.set_memory_write_watchpoint(watched,
        [&](Cpu&, std::uint32_t, std::size_t, std::uint64_t) {
            in_watchpoint.store(true, std::memory_order_release);
            assert(release_peer.try_acquire_for(2s));
            // Keep this lane executing while the control callback unwinds.
            std::this_thread::sleep_for(5ms);
        });

    struct HostPollFailure {};
    try {
        coordinator.run(batch, [&] {
            assert(!GuestExecutionCoordinator::in_execution_channel());
            if (in_watchpoint.load(std::memory_order_acquire)) {
                release_peer.release();
                throw HostPollFailure {};
            }
        });
        assert(false);
    } catch (const HostPollFailure&) {
        // Both results must be published even though the host callback failed.
        for (const auto& request : requests) {
            assert(!request.error && request.result.svc == service);
            assert(request.deferred_kernel_dispatch);
            assert(request.wall_finished != std::chrono::steady_clock::time_point {});
        }
        assert(memory.read32(watched) == 42U);
    }

    for (auto& request : requests) {
        request.result.svc.reset();
        request.cpu->clear_halt();
        request.cpu->registers()[15] = entry;
    }
    coordinator.run(batch);
    for (const auto& request : requests)
        assert(!request.error && request.result.svc == service);

    auto& cpu = cpus.cpu(0);
    cpu.clear_halt();
    cpu.registers()[15] = entry;
    cpu.set_svc_dispatch_mode(SvcDispatchMode::Immediate);
    bool dispatched = false;
    cpu.set_svc_handler([&](Cpu& owner, std::uint32_t number) {
        assert(GuestExecutionCoordinator::in_execution_channel());
        assert(number == service);
        dispatched = true;
        owner.halt();
    });
    std::array single { &requests[0] };
    coordinator.run(single);
    assert(dispatched && !requests[0].deferred_kernel_dispatch && !requests[0].error);
}
