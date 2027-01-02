// SPDX-License-Identifier: GPL-3.0-or-later
// Android arm64, link runner_client.cpp and build with -fno-access-control.
#include "runner_session.hpp"
#include "exchange_scope.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

using ilemu::CpuThreadState;
using namespace ilemu::execution;
using namespace ilemu::execution::native_a32;

int main(int argc, char** argv)
{
    assert(argc == 2);
    auto scope = ExchangeScope::enter(1);
    RunnerSession session(argv[1]);
    auto& runner = session.runner;
    static_assert(sizeof(RunnerClient) < ILEMU_A32_SLOT_BYTES);
    assert(!runner.inline_pages_ && !runner.inline_capacity_);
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
    if (runner.supports_immutable()) {
        char path[] = "immutable-XXXXXX";
        const int writer = mkstemp(path);
        assert(writer >= 0 && write(writer, bytes.data(), page) == page &&
            write(writer, code.data(), page) == page && !fchmod(writer, 0400));
        const int reader = open(path, O_RDONLY | O_CLOEXEC);
        assert(reader >= 0 && !unlink(path));
        NativeMemoryLease::ImmutableExtent extent { {}, writer, base, page,
            ILEMU_A32_READ | ILEMU_A32_EXEC, 1 };
        assert(!runner.map_immutable(extent));
        close(writer);
        extent.descriptor = reader;
        assert(runner.map_immutable(extent));
        assert(!runner.map_immutable(extent));
        CpuThreadState entry {};
        entry.cpsr = 0x10;
        entry.registers[15] = base;
        assert(runner.run(entry, 100, {}).result.reason == ILEMU_A32_SVC);
        try {
            runner.protect(base, ILEMU_A32_READ | ILEMU_A32_WRITE);
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == EPERM);
        }
        runner.unmap(base);
        extent.permissions = ILEMU_A32_READ;
        extent.offset_pages = 0;
        extent.size = 2 * page;
        assert(runner.map_immutable(extent));
        // First COW store replaces only its page, leaving the adjacent
        // immutable mapping in place and the source bytes unchanged.
        runner.unmap(base);
        runner.map_and_push(base, ILEMU_A32_READ | ILEMU_A32_WRITE, code);
        std::byte original {};
        assert(pread(reader, &original, 1, 0) == 1 && original == bytes.front());
        assert(runner.pull(base) == code);
        try {
            runner.protect(base + page, ILEMU_A32_READ | ILEMU_A32_WRITE);
            assert(false);
        } catch (const RunnerResponseError& error) {
            assert(error.code().value() == EPERM);
        }
        runner.unmap(base);
        runner.unmap(base + page);
        close(reader);
        std::puts("PASS immutable COW replacement preserves neighbour and file");
        std::puts("PASS immutable RX execution, RO, FD checks, collision and write denial");
    }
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
        const auto first = runner.run(caller, 100, publish, nullptr, &batch);
        assert(first.result.exception_pc == base + 12 && first.result.state.regs[0] == 42);
        assert(batch.completed == 1 && first.dirty_count == 1 && first.inline_pages.size() == 1);
        if (runner.exchange_active_ && runner.reply_futex_) {
            assert(&first.result != &runner.stream_result_);
            assert(first.inline_pages.data() != runner.inline_pages_.get());
        } else if (&first.result == &runner.stream_result_) {
            assert(first.inline_pages.data() == runner.inline_pages_.get());
        }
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
    if (runner.register_calls_supported_) {
        // Snapshot a vector in a sealed canonical arena, then stop on the
        // next ordinary SVC. A subsequent guest write cannot change the copy.
        const unsigned pair[] { 0xef123401, svc };
        std::memcpy(code.data(), pair, sizeof(pair));
        runner.push(base, code);
        auto caller = state;
        caller.registers[1] = 1;
        caller.registers[2] = data + page;
        caller.registers[14] = base + 4;
        RegisterCallBatch calls;
        calls.entries[0] = { base, pair[0] };
        calls.stack_words[0] = 7;
        const auto end = runner.run(caller, 100, {}, nullptr, nullptr, &calls);
        assert(end.result.exception_pc == base + 4 && calls.completed == 1);
        assert(pwrite(fd, &svc, sizeof(svc), 3 * page) == sizeof(svc));
        assert(calls.calls[0].arguments[4] == value);
        std::puts("PASS canonical uniform snapshot before ordinary SVC");

        unsigned matrix[16];
        for (unsigned i = 0; i < 16; ++i)
            matrix[i] = 0x3f800000U + i;
        assert(pwrite(fd, matrix, sizeof(matrix), 3 * page - 32) == sizeof(matrix));
        calls.stack_words[0] = 8;
        caller.registers[2] = 0; // transpose
        caller.registers[3] = data + page - 32;
        const auto split = runner.run(caller, 100, {}, nullptr, nullptr, &calls).result;
        assert(split.reason == ILEMU_A32_SVC && split.exception_pc == base + 4);
        assert(calls.completed == 1);
        assert(std::equal(std::begin(matrix), std::end(matrix), calls.calls[0].arguments + 4));
        caller.registers[3] = data + 2 * page - 32;
        const auto absent = runner.run(caller, 100, {}, nullptr, nullptr, &calls).result;
        assert(absent.reason == ILEMU_A32_SVC && absent.exception_pc == base);
        assert(calls.completed == 0);
        std::puts("PASS two-page canonical mat4 snapshot and unmapped fallback");
    }
    if (runner.timeofday_copyout_supported_ && runner.svc_clock_supported_) {
        const unsigned queries[] { svc, 0xe3e0c01e, svc };
        std::memcpy(code.data(), queries, sizeof(queries));
        runner.push(base, code);
        IlemuKernelView view {};
        view.register_timeofday = ILEMU_TIMEOFDAY_COPYOUT;
        view.wall_offset_ns = 1000000000000ULL;
        runner.set_thread_slot(0, false, &view);
        auto caller = state;
        caller.registers[12] = 116;
        caller.registers[0] = data;
        caller.registers[1] = data + 8;
        caller.registers[2] = data + 16;
        const auto end = runner.run(caller, 100).result;
        assert(end.unix_calls == 1 && end.state.regs[0] == 0 && end.state.regs[1] == 0);
        unsigned words[6];
        assert(pread(fd, words, sizeof(words), 2 * page) == sizeof(words));
        const auto stamp = words[4] | (uint64_t(words[5]) << 32);
        assert(stamp && words[0] == stamp / 1000000000 + 1000);
        assert(words[1] == stamp % 1000000000 / 1000 && !words[2] && !words[3]);
        for (auto invalid : { base, data + 1, data + page - 4, data + 2 * page }) {
            caller.registers[2] = invalid;
            assert(pwrite(fd, &svc, 4, 2 * page) == 4);
            const auto fallback = runner.run(caller, 100).result;
            assert(!fallback.unix_calls && fallback.exception_pc == base);
            assert(pread(fd, words, 4, 2 * page) == 4 && words[0] == svc);
        }
        runner.set_thread_slot(0, false);
        std::puts("PASS iOS 10 clock copyout, read-only, split, misaligned and absent fallback");
    }
    runner.unmap(data, 2 * page);
    close(fd);
    const unsigned loop = 0xeafffffe;
    std::memcpy(code.data(), &loop, sizeof(loop));
    runner.push(base, code);
    bool parked = false;
    for (unsigned i = 0; i < 10; ++i) {
        const auto timeout = runner.run(state, 1);
        assert(timeout.result.reason == ILEMU_A32_TIMEOUT);
        if (runner.exchange_active_ && runner.reply_futex_) {
            assert(&timeout.result != &runner.stream_result_);
            parked |= runner.last_reply_parked_;
        }
    }
    assert(!runner.exchange_active_ || !runner.reply_futex_ || parked);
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
    if (runner.kernel_entry_supported_ && runner.svc_clock_supported_) {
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
        // The first stop shortens the other timer. Allow a peer timeout,
        // but never an unretired clock trap. Exercise both slot positions.
        std::array<bool, 2> sampled {};
        for (unsigned i = 0; i < 8; ++i) {
            assert(runner.run_threads(states, background, std::array { 0U, 5U }, 100, result));
            for (unsigned j = 0; j < result.size(); ++j) {
                const auto& run = result[j];
                assert(run.reason == ILEMU_A32_TIMEOUT ||
                    (run.reason == ILEMU_A32_SVC && run.fast_traps == 128 &&
                        run.state.regs[12] == 0U - 31U));
                if (run.fast_traps) {
                    assert(run.state.regs[0] || run.state.regs[1]);
                    sampled[j] = true;
                }
            }
        }
        assert(sampled[0] && sampled[1]);

        state.registers[2] = 1;
        state.registers[12] = 116;
        view.register_timeofday = 1;
        view.wall_offset_ns = 1000000000000ULL;
        runner.set_thread_slot(0, false, &view);
        const auto wall = runner.run(state, 100).result;
        assert(wall.unix_calls == 1 && wall.state.regs[0] >= 1000 && wall.state.regs[1] < 1000000);
        state.registers[12] = 0x80000000U;
        state.registers[3] = 3;
        state.cthread_self = 0x12345000U;
        const auto tls = runner.run(state, 100).result;
        assert(tls.fast_traps == 1 && tls.state.regs[0] == *state.cthread_self);
        runner.set_thread_slot(0, false);
        const auto ordinary = runner.run(state, 100).result;
        assert(ordinary.exception_pc == base && !ordinary.fast_traps);
        std::puts("PASS identity, 255-call limit, per-carrier clocks, gettimeofday and TLS");
    }
    assert(session.reset_for_exec() && session.clear_ranges_.empty());
    std::puts("PASS range MAP/PUSH, EEXIST eviction, FIND fallback, SMP new/reused slots, reset");
    if (runner.register_calls_supported_) {
        // Two different bridges, separated by a softfp argument change.
        // add lr,pc,#0 returns past the second SVC to the draw boundary.
        constexpr unsigned first = 0xef123401, second = 0xef123402, draw = 0xef123403;
        unsigned sequence[] { first, 0xe3a01007, 0xe28fe000, second, draw };
        std::memcpy(code.data(), sequence, sizeof(sequence));
        runner.map_and_push(base, ILEMU_A32_READ | ILEMU_A32_EXEC, code);
        const unsigned stack[] { 1, 44, 0xdeadbeec };
        NativePageBytes args {};
        std::memcpy(args.data(), stack, sizeof(stack));
        runner.map_and_push(data, ILEMU_A32_READ | ILEMU_A32_WRITE, args);
        CpuThreadState caller {};
        caller.cpsr = 0x60000010;
        caller.registers[0] = 19;
        caller.registers[1] = 0x3f800000;
        caller.registers[2] = 0x40000000;
        caller.registers[3] = 0x40400000;
        caller.registers[13] = data;
        caller.registers[14] = base + 4;
        caller.registers[15] = base;
        caller.extension_registers[0] = 0x11223344;
        RegisterCallBatch calls;
        calls.required_r0 = 19;
        calls.entries[3] = { base, first };
        calls.entries[1] = { base + 12, second };
        calls.stack_words[1] = 3;
        const auto run = [&] {
            return runner.run(caller, 100, {}, nullptr, nullptr, &calls).result;
        };
        for (const auto stop : { draw, svc }) {
            sequence[4] = stop;
            std::memcpy(code.data(), sequence, sizeof(sequence));
            runner.push(base, code);
            const auto end = run();
            assert(end.reason == ILEMU_A32_SVC && end.exception_pc == base + 16);
            assert(end.state.cpsr == caller.cpsr && end.state.regs[14] == base + 16);
            assert(end.state.d[0] == 0x11223344);
            assert(calls.completed == 2 && calls.calls[0].index == 3 && calls.calls[1].index == 1);
            assert(std::equal(caller.registers.begin(), caller.registers.begin() + 4,
                calls.calls[0].arguments));
            assert(calls.calls[1].arguments[1] == 7);
            assert(std::equal(std::begin(stack), std::end(stack), calls.calls[1].arguments + 4));
        }
        // Reordering a hot setter must carry its stack ABI into the next RUN.
        std::swap(calls.entries[1], calls.entries[3]);
        std::swap(calls.stack_words[1], calls.stack_words[3]);
        assert(run().exception_pc == base + 16 && calls.completed == 2);
        assert(calls.calls[0].index == 1 && calls.calls[1].index == 3);
        assert(std::equal(std::begin(stack), std::end(stack), calls.calls[1].arguments + 4));
        std::swap(calls.entries[1], calls.entries[3]);
        std::swap(calls.stack_words[1], calls.stack_words[3]);
        calls.stack_words[3] = 7;
        caller.registers[2] = 1;
        caller.registers[3] = data;
        assert(run().exception_pc == base + 16 && calls.completed == 2);
        assert(calls.calls[0].arguments[6] == stack[2]);
        caller.registers[2] = 2;
        assert(run().exception_pc == base && !calls.completed);
        caller.registers[2] = 1;
        caller.registers[3] = data + page - 4;
        assert(run().exception_pc == base && !calls.completed);
        caller.registers[3] = data + page;
        assert(run().exception_pc == base && !calls.completed);
        for (unsigned width = 1; width <= 4; ++width) {
            calls.stack_words[3] = 8 + width;
            caller.registers[3] = data;
            for (unsigned count = 0; count <= 5; ++count) {
                caller.registers[2] = count;
                if (!count || count > 4) {
                    assert(run().exception_pc == base && !calls.completed);
                    continue;
                }
                assert(run().exception_pc == base + 16 && calls.completed == 2);
                assert(!std::memcmp(calls.calls[0].arguments + 4, args.data(), width * count * 4));
            }
            caller.registers[2] = 4;
            caller.registers[3] = data + page - 4;
            assert(run().exception_pc == base && !calls.completed);
        }
        caller.registers[2] = 1;
        calls.stack_words[3] = 8;
        caller.registers[3] = 0;
        std::memcpy(args.data(), &data, 4);
        runner.push(data, args);
        assert(run().exception_pc == base + 16 && calls.completed == 2);
        assert(calls.calls[0].arguments[4] == data && calls.calls[0].arguments[6] == stack[2]);
        calls.stack_words[3] = 0;
        caller.registers[13] = data + page - 4;
        assert(run().exception_pc == base + 12 && calls.completed == 1);
        caller.registers[13] = data + page;
        assert(run().exception_pc == base + 12 && calls.completed == 1);
        caller.registers[14] = data + page;
        assert(run().reason == ILEMU_A32_FAULT && calls.completed == 1);
        caller.registers[14] = base;
        const auto full = run();
        assert(full.reason == ILEMU_A32_JOURNAL_FULL && full.state.regs[15] == base);
        assert(calls.completed == calls.capacity);
        static_assert(RegisterCallBatch::capacity == 32);
        caller.registers[13] = data;
        calls.entries[30] = std::exchange(calls.entries[3], {});
        calls.stack_words[30] = 3;
        assert(run().reason == ILEMU_A32_JOURNAL_FULL && calls.completed == 32);
        for (const auto& call : calls.calls)
            assert(call.index == 30 && call.arguments[6] == stack[2]);
        calls.stack_words[30] = 8;
        assert(run().reason == ILEMU_A32_JOURNAL_FULL && calls.completed == 32);
        for (const auto& call : calls.calls)
            assert(call.index == 30 && call.arguments[4] == data);
        calls.stack_words[30] = 0;
        std::puts("PASS 32 compact stack records and oversized matrix journal");
        // A journal preceding an infinite branch must accompany the timeout.
        sequence[1] = 0xeafffffe;
        std::memcpy(code.data(), sequence, sizeof(sequence));
        runner.push(base, code);
        caller.registers[14] = base + 4;
        assert(run().reason == ILEMU_A32_TIMEOUT && calls.completed == 1);
        // Interworking through an odd LR must resume in Thumb state.
        sequence[1] = 0x0000df80;
        std::memcpy(code.data(), sequence, sizeof(sequence));
        runner.push(base, code);
        caller.registers[14] = base + 5;
        const auto thumb = run();
        assert(thumb.exception_pc == base + 4 && (thumb.state.cpsr & 0x20) && calls.completed == 1);
        caller.registers[0] = 20;
        assert(run().exception_pc == base && calls.completed == 0);
        caller.registers[0] = 19;
        assert(session.reset_for_exec());
        runner.map_and_push(base, ILEMU_A32_READ | ILEMU_A32_EXEC, code);
        assert(runner.run(caller, 100).result.exception_pc == base);
        std::puts("PASS ordered ARM bridges, stack fallback, draw/syscall/fault/full stops and exec");
    }
}
