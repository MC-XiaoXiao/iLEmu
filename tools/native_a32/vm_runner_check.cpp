// SPDX-License-Identifier: MPL-2.0
// Android arm64, link runner_client.cpp and build with -fno-access-control.
#include "runner_session.hpp"
#include "exchange_scope.hpp"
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
    assert(runner.try_map_and_push(base, ILEMU_A32_READ, bytes));
    for (unsigned i = 0; i < 8; ++i)
        assert(runner.pull(base + i * page)[0] == std::byte(i + 1));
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
    // Refuse speculative continuation into a private load. Both pipelined
    // replies must be drained before falling back to the demand page.
    bool retried = false;
    for (unsigned i = 0; i < layout.count; ++i) {
        const auto first = layout.loads[i].first_page * page;
        if (first <= low_address_limit ||
            !session.find_anywhere_range(first - page, page, first))
            continue;
        assert(!runner.try_map_and_push(first - page, ILEMU_A32_READ,
            std::span(bytes).first(2 * page)));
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
    const int fd = static_cast<int>(syscall(SYS_memfd_create, "vm-check",
        MFD_CLOEXEC | MFD_ALLOW_SEALING));
    assert(fd >= 0 && ftruncate(fd, ILEMU_A32_CANONICAL_BYTES) == 0);
    assert(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0);
    RunnerClient::Repair range { ILEMU_A32_RUN_AFTER_CANONICAL, data, 0, nullptr,
        false, fd, 2 * page, 2 };
    const unsigned store[] { 0xe5801000, svc }; // str r1, [r0]
    std::memcpy(code.data(), store, sizeof(store));
    runner.push(base, code);
    state.registers[0] = data + page;
    state.registers[1] = 0x456789ab;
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
    for (unsigned i = 0; i < 10; ++i)
        assert(runner.run(state, 1).result.reason == ILEMU_A32_TIMEOUT);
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
    assert(session.reset_for_exec() && session.clear_ranges_.empty());
    std::puts("PASS range MAP/PUSH, EEXIST eviction, FIND fallback, SMP new/reused slots, reset");
}
