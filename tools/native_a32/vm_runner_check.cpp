// SPDX-License-Identifier: MPL-2.0
// Android arm64, link runner_client.cpp and build with -fno-access-control.
#include "runner_session.hpp"
#include "exchange_scope.hpp"
#include "execution/native_dispatch.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include <unistd.h>

using ilemu::CpuThreadState;
using namespace ilemu::execution;
using namespace ilemu::execution::native_a32;

int main(int argc, char** argv)
{
    assert(argc == 2);
    auto scope = ExchangeScope::enter(1);
    RunnerSession session(argv[1]);
    auto& runner = session.runner;
    constexpr unsigned page = ILEMU_A32_PAGE_SIZE;
    const auto base = session.find_anywhere_range(low_address_limit, 9 * page, 0xfffff000).value();
    assert(session.clear_ranges_.size() == 1);
    std::array<std::byte, 8 * page> bytes {};
    for (unsigned i = 0; i < 8; ++i)
        bytes[i * page] = std::byte(i + 1);
    const auto expect_map_error = [&](unsigned address, int expected) {
        try {
            runner.map_and_push(address, ILEMU_A32_READ, NativePageBytes {});
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == expected);
        }
    };
    if (runner.supports_range_repair()) {
        expect_map_error(0, EINVAL);
        expect_map_error(page, EINVAL);
        std::puts("PASS MAP_DATA rejects zero and low pages with EINVAL");
    }

    assert(runner.try_map_and_push(base, ILEMU_A32_READ, bytes));
    const auto check_contents = [&] {
        for (unsigned i = 0; i < 8; ++i)
            assert(std::memcmp(runner.pull(base + i * page).data(),
                bytes.data() + i * page, page) == 0);
    };
    check_contents();
    expect_map_error(base, EALREADY);
    check_contents();
    const std::array<std::byte, 2 * page> zeros {};
    assert(!runner.try_map_and_push(base, ILEMU_A32_READ, zeros));
    check_contents();
    assert(!runner.try_map_and_push(base + 7 * page, ILEMU_A32_READ, zeros));
    check_contents();
    std::puts("PASS single-page EALREADY and full/partial range overlap preserve bytes");
    runner.unmap(base, bytes.size());

    const auto layout = runner.query_host_load_layout();
    assert(layout.count);
    const auto occupied = layout.loads[0].first_page * page;
    const auto generation = runner.layout_generation();
    try {
        runner.map(occupied, ILEMU_A32_READ);
        assert(false);
    } catch (const RunnerResponseError& e) {
        assert(e.code().value() == EEXIST);
    }
    assert(generation != runner.layout_generation());
    session.sync_layout();
    assert(session.clear_ranges_.empty());
    assert(!session.find_anywhere_range(occupied, page, occupied + page));
    // Refuse speculative continuation into a private load, then retry the demand page.
    bool retried = false;
    for (unsigned i = 0; i < layout.count; ++i) {
        const auto first = layout.loads[i].first_page * page;
        if (first <= low_address_limit ||
            !session.find_anywhere_range(first - page, page, first))
            continue;
        const auto before = runner.layout_generation();
        assert(!runner.try_map_and_push(first - page, ILEMU_A32_READ,
            std::span(bytes).first(2 * page)));
        assert(runner.layout_generation() != before);
        runner.map_and_push(first - page, ILEMU_A32_READ, NativePageBytes {});
        runner.unmap(first - page);
        retried = true;
        break;
    }
    assert(retried);
    assert(session.find_anywhere_range(base, page, base + page) == base);
    NativePageBytes code {};
    const unsigned svc = 0xef000080;
    std::memcpy(code.data(), &svc, sizeof(svc));
    runner.map_and_push(base, ILEMU_A32_READ | ILEMU_A32_EXEC, code);
    CpuThreadState state {};
    state.cpsr = 0x10;
    state.registers[15] = base;
    const auto data = base + page;
    if (runner.supports_range_repair()) {
        RunnerClient::Repair mirrors { ILEMU_A32_REPAIR_MAP_RANGE, data, ILEMU_A32_READ, bytes };
        mirrors.count = 8;
        runner.map(data + 7 * page, ILEMU_A32_READ);
        assert(!runner.try_map_and_push(data, ILEMU_A32_READ, bytes));
        try {
            runner.run(state, 100, {}, &mirrors);
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == EALREADY && !mirrors.applied);
        }
        assert(runner.pull(data + 7 * page)[0] == std::byte{});
        runner.unmap(data + 7 * page);
        assert(runner.run(state, 100, {}, &mirrors).result.reason == ILEMU_A32_SVC);
        assert(mirrors.applied);
        for (unsigned i = 0; i < 8; ++i)
            assert(runner.pull(data + i * page)[0] == std::byte(i + 1));
        runner.unmap(data, bytes.size());
        mirrors.count = 2;
        mirrors.applied = false;
        try {
            runner.run(state, 100, {}, &mirrors);
            assert(false);
        } catch (const std::invalid_argument&) {
            assert(!mirrors.applied);
        }
        mirrors.data = std::span(bytes).first(2 * page);
        try {
            runner.run(state, 0, {}, &mirrors);
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == EINVAL && mirrors.applied);
        }
        assert(runner.pull(data + page)[0] == std::byte{2});
        runner.unmap(data, 2 * page);
        std::puts("PASS range repair, partial overlap, size validation and applied RUN error");
    } else {
        std::puts("PASS legacy MAP/PUSH negotiation");
    }
    const int fd = static_cast<int>(syscall(SYS_memfd_create, "vm-check",
        MFD_CLOEXEC | MFD_ALLOW_SEALING));
    assert(fd >= 0 && ftruncate(fd, ILEMU_A32_CANONICAL_BYTES) == 0);
    assert(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0);
    RunnerClient::Repair range { ILEMU_A32_RUN_AFTER_CANONICAL, data, 0, {},
        false, fd, 2 * page, 2 };
    const unsigned store[] { 0xe5801000, svc }; // str r1, [r0]
    std::memcpy(code.data(), store, sizeof(store));
    runner.push(base, code);
    state.registers[0] = data + page;
    state.registers[1] = 0x456789ab;
    if (runner.supports_range_repair()) {
        RunnerClient::Repair ro { ILEMU_A32_REPAIR_MAP_RANGE, data, ILEMU_A32_READ,
            std::span(bytes).first(2 * page) };
        ro.count = 2;
        const auto fault = runner.run(state, 100, {}, &ro);
        assert(ro.applied && fault.result.reason == ILEMU_A32_FAULT);
        assert(fault.result.fault_address == data + page && !fault.dirty_count);
        assert(runner.pull(data + page)[0] == std::byte{2});
        runner.unmap(data, 2 * page);
        ro.applied = false;
        ro.permissions |= ILEMU_A32_WRITE;
        try {
            runner.run(state, 100, {}, &ro);
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == EINVAL && !ro.applied);
        }
        // Fetch from the second page of a fused RX repair. The mirror
        // may execute but must never keep the staging write permission.
        const auto pc = state.registers[15];
        std::memcpy(bytes.data() + page, &svc, sizeof(svc));
        ro.permissions = ILEMU_A32_READ | ILEMU_A32_EXEC;
        state.registers[15] = data + page;
        const auto fetch = runner.run(state, 100, {}, &ro);
        assert(ro.applied && fetch.result.reason == ILEMU_A32_SVC);
        assert(fetch.result.exception_pc == data + page);
        state.registers[15] = pc;
        const auto denied = runner.run(state, 100);
        assert(denied.result.reason == ILEMU_A32_FAULT && !denied.dirty_count);
        assert(denied.result.fault_address == data + page);
        runner.unmap(data, 2 * page);
        std::puts("PASS read-only range store fault, RX fetch and permission rejection");
    }
    RunnerClient::Repair guarded { ILEMU_A32_REPAIR_MAP_DATA, data + page,
        ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD, std::span(bytes).first(page) };
    const auto written = runner.run(state, 100, {}, &guarded);
    assert(guarded.applied && written.result.reason == ILEMU_A32_SVC);
    assert(written.dirty_count == 1 && written.dirty_pages[0] == data + page);
    assert(runner.pull(data + page)[0] == std::byte{0xab});
    runner.unmap(data + page);
    if (runner.call_inline_supported_) {
        // str r1, [r0]; svc; mov ip, #0; svc. First complete a fixed
        // syscall, then return via lr from an authorized register bridge.
        const unsigned sequence[] { store[0], svc, 0xe3a0c000, svc };
        std::memcpy(code.data(), sequence, sizeof(sequence));
        runner.push(base, code);
        runner.map(data + page, ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD);
        auto caller = state;
        caller.registers[12] = 20;
        caller.registers[14] = base + 8;
        SvcBatch::Results fixed {};
        fixed.fixed[0] = { 20, 42 };
        SvcBatch batch { fixed };
        const RunnerClient::InlineRequest publish {};
        NativeTurnTiming timing;
        NativeDispatch lane;
        lane.timing = &timing;
        NativeDispatchScope measured { lane };
        runner.set_thread_slot(0, false, nullptr, true);
        const auto first = runner.run(caller, 100, publish, nullptr, &batch);
        if (runner.entry_time_supported_)
            assert(first.entered_ns);
        assert(first.result.exception_pc == base + 12 && first.result.state.regs[0] == 42);
        assert(batch.completed == 1 && first.dirty_count == 1 && first.inline_pages.size() == 1);
        assert(first.inline_pages[0].bytes[0] == std::byte{0xab});
        RegisterCallBatch calls;
        calls.entries[2] = { base + 4, svc };
        calls.required_r0 = data + page;
        caller.registers[1] = 0x56;
        const auto second = runner.run(caller, 100, publish, nullptr, nullptr, &calls);
        assert(second.result.exception_pc == base + 12 && calls.completed == 1);
        assert(calls.calls[0].index == 2 && calls.calls[0].arguments[1] == 0x56);
        assert(second.dirty_count == 1 && second.inline_pages.size() == 1);
        assert(second.inline_pages[0].bytes[0] == std::byte{0x56});
        assert(timing.call_batches == 2 && timing.inline_call_batches == 2);
        runner.set_thread_slot(0, false);
        runner.unmap(data + page);
        std::memcpy(code.data(), store, sizeof(store));
        runner.push(base, code);
        std::puts("PASS SVC and register records with inline writes and rearm");
    }
    if (runner.supports_canonical_run()) {
        assert(is_run_frame(ILEMU_A32_RUN_AFTER_CANONICAL));
        assert(runner.run(state, 100, {}, &range).result.reason == ILEMU_A32_SVC);
        assert(range.applied);
        range.applied = false;
        try {
            runner.run(state, 100, {}, &range);
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == EEXIST && !range.applied);
        }
        runner.unmap(data, 2 * page);
        // A rejected inner RUN still owns the installed range.
        try {
            runner.run(state, 0, {}, &range);
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == EINVAL && range.applied);
        }
        std::puts("PASS canonical RUN, MAP rejection and applied RUN error");
    } else {
        runner.map_canonical_page(data, fd, 2 * page, RunnerClient::CanonicalTarget::Empty, 2);
        assert(runner.run(state, 100).result.reason == ILEMU_A32_SVC);
        std::puts("PASS legacy standalone canonical range");
    }
    unsigned value = 0;
    assert(pread(fd, &value, sizeof(value), 3 * page) == sizeof(value));
    assert(value == state.registers[1]);
    runner.unmap(data, 2 * page);
    close(fd);
    const unsigned loop = 0xeafffffe;
    std::memcpy(code.data(), &loop, sizeof(loop));
    runner.push(base, code);
    runner.set_thread_slot(0, false, nullptr, true);
    for (unsigned i = 0; i < 10; ++i) {
        const auto stopped = runner.run(state, 1).result;
        assert(stopped.reason == ILEMU_A32_TIMEOUT);
        if (runner.measure_run_supported_)
            assert(stopped.elapsed_us > 0);
    }
    runner.set_thread_slot(0, false);
    std::puts("PASS ten 1-ms watchdog stops");
    std::memcpy(code.data(), &svc, sizeof(svc));
    runner.push(base, code);
    std::array<const CpuThreadState*, 2> states { &state, &state };
    std::array<bool, 2> background {};
    std::array<IlemuA32RunResult, 2> result {};
    for (auto slot : { 1U, 1U, 3U }) {
        const bool fresh = !runner.active_slots_[slot];
        const auto before = runner.layout_generation();
        assert(runner.run_threads(states, background, std::array { 0U, slot }, 100, result));
        assert((runner.layout_generation() != before) == fresh);
        session.sync_layout();
        assert(session.clear_ranges_.empty() == fresh);
        session.remember_clear(base, page);
    }
    runner.set_thread_slot(5, false);
    const auto before = runner.layout_generation();
    assert(runner.run(state, 100).result.reason == ILEMU_A32_SVC);
    assert(runner.layout_generation() != before);
    session.sync_layout();
    assert(session.clear_ranges_.empty());
    session.remember_clear(base, page);
    if (runner.epoch_supported_ && runner.svc_clock_supported_) {
        // svc #0x80; subs r2, #1; bne start; mvn ip, #30; svc #0x80
        const unsigned queries[] { svc, 0xe2522001, 0x1afffffc, 0xe3e0c01e, svc };
        std::memcpy(code.data(), queries, sizeof(queries));
        runner.push(base, code);
        IlemuKernelView view {};
        view.pid = 42;
        runner.set_thread_slot(5, false, &view);
        state.registers[12] = 20;
        state.registers[2] = 256;
        const auto limit = runner.run(state, 100).result;
        assert(limit.reason == ILEMU_A32_SVC && limit.state.regs[15] == base + 4);
        assert(limit.state.regs[0] == view.pid && limit.state.regs[2] == 1);
        assert(limit.unix_calls == 255 && limit.fast_traps == 0);
        state.registers[12] = 0U - 3U;
        state.registers[2] = 128;
        const auto time = runner.run(state, 100).result;
        assert(time.reason == ILEMU_A32_SVC && time.state.regs[12] == 0U - 31U);
        assert(time.fast_traps == 128 && time.unix_calls == 0);
        assert(time.state.regs[0] || time.state.regs[1]);
        std::puts("PASS immutable identity and clock bursts, exact counter limit");
        if (runner.port_call_supported_ && runner.exchange_active_) {
            KernelEntry entry;
            KernelEntryScope bind { &entry };
            unsigned requests = 0;
            entry.port_service = [&](const IlemuPortCall& call) -> std::optional<std::uint32_t> {
                assert(call.trap == 22 && call.member == 17 && call.set == 3 - requests);
                assert(call.task == 9 + requests);
                if (++requests == 3)
                    return std::nullopt;
                return call.task + 1;
            };
            state.registers[12] = 0U - 22U;
            state.registers[0] = 9;
            state.registers[1] = 17;
            state.registers[2] = 3;
            // A missed speculative offer has no effects. Resume at the
            // unhandled SVC until the callback explicitly declines it.
            for (unsigned i = 0; i < 8 && requests < 3; ++i) {
                const auto reply = runner.run(state, 100).result;
                assert(reply.reason == ILEMU_A32_SVC && reply.exception_pc == base);
                assert(reply.state.regs[0] == 9 + entry.port_calls);
                state.registers[0] = reply.state.regs[0];
                state.registers[2] = reply.state.regs[2];
            }
            assert(entry.port_calls == std::min(requests, 2U));
            assert(state.registers[2] == 3 - entry.port_calls);
            std::puts(requests == 3 ? "PASS scalar port replies, single commit and explicit decline"
                                    : "SKIP scalar port exchange (no timely reply offer)");
        }
    }
    if (runner.epoch_supported_) {
        // One slot parks at mach_msg. A sibling finishes a counted loop and
        // faults in a guarded store before reaching its own message boundary.
        const unsigned mixed[] { svc, 0xe2522001, 0x1afffffd, 0xe5801000, svc,
            0xe7f000f0, loop };
        std::memcpy(code.data(), mixed, sizeof(mixed));
        runner.push(base, code);
        runner.map(data, ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD);
        state.registers[12] = 0U - 31U;
        auto peer = state;
        peer.registers[15] = base + 4;
        peer.registers[0] = data;
        peer.registers[1] = 0x12345678;
        peer.registers[2] = 100000;
        states[1] = &peer;
        assert(!runner.run_threads(states, background, std::array { 5U, 5U }, 100, result));
        const std::array slots { 5U, 3U };
        const auto group = runner.run_threads(states, background, slots, 100, result);
        assert(group && group->windows.size() == 2 && group->dirty_count == 1);
        assert(group->dirty_pages[0] == data && runner.pull(data)[0] == std::byte{0x78});
        for (unsigned i = 0; i < 2; ++i) {
            const auto& window = group->windows[i];
            assert(window.entered_ns && window.stopped_ns >= window.entered_ns);
            assert(window.stop == ILEMU_A32_SLOT_PARKED && result[i].reason == ILEMU_A32_SVC);
        }
        assert(result[1].state.regs[2] == 0 && result[1].state.regs[15] == base + 20);
        if (runner.epoch_inline_supported_) {
            assert(group->inline_pages.size() == 1 && group->inline_pages[0].address == data);
            assert(group->inline_pages[0].bytes[0] == std::byte{0x78});
            assert(!group->inline_pages[0].rearm_status);
            // A second first-write fault must be journaled after the join.
            peer.registers[1] = 0xabcdef01;
            const auto next = runner.run_threads(states, background, slots, 100, result);
            assert(next && next->dirty_count == 1 && next->inline_pages.size() == 1);
            assert(next->inline_pages[0].bytes[0] == std::byte{1});
            std::puts("PASS epoch inline writeback and rearm between independent writers");
        }
        state.registers[15] = base + 20;
        peer.registers[15] = base + 24;
        const auto trap = runner.run_threads(states, background, slots, 100, result);
        assert(trap && result[0].reason == ILEMU_A32_FAULT && result[1].reason == ILEMU_A32_TIMEOUT);
        assert(trap->windows[0].stop == ILEMU_A32_SLOT_BARRIER);
        assert(trap->windows[1].stop == ILEMU_A32_SLOT_INTERRUPTED);
        runner.unmap(data);
        std::puts("PASS independent IPC stops, guarded write, fault barrier and duplicate slots");
    }
    assert(session.reset_for_exec() && session.clear_ranges_.empty());
    std::puts("PASS range MAP/PUSH, EEXIST eviction, FIND fallback, SMP new/reused slots, reset");
}
