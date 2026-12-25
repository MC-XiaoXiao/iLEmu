// SPDX-License-Identifier: MPL-2.0
#include "multiply_rows64.hpp"
#include "cpu64_memory.hpp"
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/file_page_cache.hpp"
#include "foundation/memory_routine_hle64.hpp"
#include <random>
#include "foundation/userland_hle64.hpp"
#include <cstring>
#include <fstream>
#include "foundation/code_signature.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/arm64_perf_events.hpp"
#include "foundation/vm_purgable.hpp"
#include "foundation/vm_map.hpp"

#include <array>
#include <barrier>
#include <filesystem>
#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <span>
#include <string_view>
#include <thread>

namespace ilemu {
struct AddressSpace64CacheCheck {
    static bool local_mru(const AddressSpace64& space, std::uint64_t base)
    {
        const auto lock = space.lock_mappings();
        return space.mappings_->recent_set(base)[0].base == base;
    }

    static bool cached(const AddressSpace64& space, std::uint64_t base)
    {
        const auto lock = space.lock_mappings();
        const auto shared_lock = space.lock_shared_pages();
        const auto& hit = space.mappings_->recent_shared;
        if (base >= hit.start && base < hit.end)
            return hit.pages->recent_page(base).base == base;
        return space.mappings_->recent_page(base).base == base;
    }
};
} // namespace ilemu

namespace {
using namespace ilemu;

constexpr auto page_size = AddressSpace64::page_size;
constexpr auto read_only = MemoryPermission::Read;
constexpr auto writable = read_only | MemoryPermission::Write;
constexpr auto verified_executable = read_only | MemoryPermission::Execute;
constexpr std::uint64_t base = 0x1'0020'0000;

void require(bool condition, std::string_view explanation)
{
    if (!condition) {
        std::cerr << explanation << '\n';
        std::exit(EXIT_FAILURE);
    }
}

// LDRH/STRH, LDR/STR W, X and Q, all with [X1] addressing.
constexpr std::array<std::uint32_t, 8> transfers {
    0x79400020, 0x79000020, 0xb9400020, 0xb9000020,
    0xf9400020, 0xf9000020, 0x3dc00020, 0x3d800020
};

#if defined(__x86_64__) || defined(_M_X64)
void check_alignment_callbacks()
{
    using namespace Dynarmic::A64;
    struct Probe final : UserCallbacks {
        unsigned calls {};
        std::optional<std::uint32_t> MemoryReadCode(VAddr pc) override
        {
            constexpr std::array<std::uint32_t, 3> strict {
                0xc8dffc20, 0xc89ffc20, 0xc85f7c20 // LDAR, STLR, LDXR
            };
            const auto index = pc / 4;
            return index < transfers.size() ? transfers[index] : strict.at(index - transfers.size());
        }
        std::uint8_t MemoryRead8(VAddr) override { ++calls; return 0; }
        std::uint16_t MemoryRead16(VAddr) override { ++calls; return 0; }
        std::uint32_t MemoryRead32(VAddr) override { ++calls; return 0; }
        std::uint64_t MemoryRead64(VAddr) override { ++calls; return 0; }
        Vector MemoryRead128(VAddr) override { ++calls; return {}; }
        void MemoryWrite8(VAddr, std::uint8_t) override { ++calls; }
        void MemoryWrite16(VAddr, std::uint16_t) override { ++calls; }
        void MemoryWrite32(VAddr, std::uint32_t) override { ++calls; }
        void MemoryWrite64(VAddr, std::uint64_t) override { ++calls; }
        void MemoryWrite128(VAddr, Vector) override { ++calls; }
        void InterpreterFallback(VAddr, std::size_t) override { std::abort(); }
        void CallSVC(std::uint32_t) override { std::abort(); }
        void ExceptionRaised(VAddr, Exception) override { std::abort(); }
        void AddTicks(std::uint64_t) override {}
        std::uint64_t GetTicksRemaining() override { return 1; }
        std::uint64_t GetCNTPCT() override { return 0; }
    } probe;
    Dynarmic::ExclusiveMonitor monitor { 1 };
    std::array<std::byte, 2 * page_size> data {};
    std::vector<void*> table(1U << 20);
    table[1] = data.data();
    UserConfig config;
    config.callbacks = &probe;
    config.global_monitor = &monitor;
    config.page_table_address_space_bits = 32;
    config.page_table = config.read_page_table = table.data();
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    Jit jit { config };
    const auto check = [&](Jit& engine, unsigned index, std::uint64_t offset, unsigned expected) {
        probe.calls = 0;
        engine.SetPC(index * 4);
        engine.SetRegister(1, page_size + offset);
        static_cast<void>(engine.Step());
        require(probe.calls == expected, "unexpected unaligned PTE callback count");
    };
    for (unsigned i = 0; i < transfers.size(); ++i) {
        const auto width = 2U << (i / 2);
        check(jit, i, page_size - width - 1, 0);
        check(jit, i, page_size - width + 1, 1);
    }
    config.detect_misaligned_access_via_page_table = 0;
    Jit strict_only { config };
    for (unsigned i = 8; i < 11; ++i) {
        check(jit, i, 3, 1);
        check(strict_only, i, 3, 1);
    }
}
#endif

void check_unaligned_transfers()
{
    constexpr auto code = base - page_size;
    constexpr auto second = base + page_size;
    constexpr std::array<std::uint64_t, 2> payload { 0x8877665544332211, 0xffeeddccbbaa0099 };
    const auto bytes = std::as_bytes(std::span { payload });
    AddressSpace64 space;
    require(space.map(code, page_size, verified_executable) &&
            space.map(base, page_size, writable), "map unaligned transfer fixture");
    Cpu64 cpu { space };
    for (unsigned i = 0; i < transfers.size(); ++i) {
        const bool store = i % 2;
        const auto width = 2U << (i / 2);
        const std::array block { 0xd2800023U, transfers[i], 0xd2800043U, 0x14000000U };
        const auto pc = code + i * sizeof(block);
        require(space.copy_in(pc, std::as_bytes(std::span { block })), "install unaligned block");
        const auto run = [&](std::uint64_t address, bool fault) {
            auto& state = cpu.state();
            state.pc = pc;
            state.x[1] = address;
            state.x[0] = store ? payload[0] : UINT64_MAX;
            state.v[0] = store ? payload : std::array<std::uint64_t, 2> { 1, 2 };
            const auto before = state;
            const auto result = cpu.run(4);
            require(!result.exception && state.x[1] == address, "unaligned transfer exception");
            if (fault) {
                require(result.fault && result.fault->address == address &&
                        result.fault->size == width && result.fault->access ==
                            (store ? MemoryPermission::Write : read_only) &&
                        state.pc == pc + 4 && state.x[3] == 1 && state.x[0] == before.x[0] &&
                        state.v[0] == before.v[0], "imprecise unaligned fault");
                return;
            }
            require(!result.fault && state.x[3] == 2, "valid unaligned transfer faulted");
            std::array<std::byte, 16> actual {};
            require(space.copy_out(address, std::span { actual }.first(width)) &&
                    std::equal(actual.begin(), actual.begin() + width, bytes.begin()),
                "unaligned transfer bytes");
            std::uint64_t scalar = 0;
            std::memcpy(&scalar, bytes.data(), std::min<unsigned>(width, 8));
            require(store || (width == 16 ? state.v[0] == payload : state.x[0] == scalar),
                "unaligned load register");
        };
        const auto inside = base + 3;
        const auto cross = second - 1;
        require(space.write(inside, bytes) && space.write8(cross, 0x5a), "seed first page");
        for (unsigned repeat = 0; repeat < 2; ++repeat) {
            if (store)
                require(space.bulk_memset_user(inside, 0, width), "reset in-page store");
            run(inside, false);
        }
        run(cross, true);
        require(space.read8(cross) == 0x5a, "missing page changed prefix");
        require(space.map(second, page_size, writable) && space.write(cross, bytes) &&
                space.protect(second, page_size, read_only), "prepare protected suffix");
        if (store)
            require(space.write8(cross, 0x5a), "seed protected prefix");
        run(cross, store);
        require(!store || space.read8(cross) == 0x5a, "protected suffix changed prefix");
        require(space.protect(second, page_size, writable), "restore suffix");
        run(cross, false);
        if (store)
            require(space.bulk_memset_user(cross, 0x5a, width), "seed COW transfer");
        const auto sibling = space.clone();
        run(cross, false);
        require(!store || (sibling->read8(cross) == 0x5a && sibling->read8(second) == 0x5a),
            "cross-page write escaped COW");
        require(space.unmap(second, page_size), "remove transfer suffix");
    }
}

void check_bulk_frame()
{
    AddressSpace64 space;
    constexpr auto sp = base + page_size - 8;
    constexpr auto dst = base + 2 * page_size + 9;
    constexpr auto src = base + 13 * page_size - 3;
    constexpr auto size = 9 * page_size;
    AddressSpace64::BulkFrame frame { sp, {} };
    std::array<std::byte, 16> saved {};
    saved.fill(std::byte { 0x73 });
    require(space.map(base, 23 * page_size, writable) && space.write(sp, saved) &&
            space.bulk_memset_user(src, 0x31, size, &frame) && frame.bytes == saved &&
            space.bulk_memmove_user(dst, src, size, &frame) && frame.bytes == saved &&
            space.read64(dst) == 0x3131313131313131 && space.read8(dst + size - 1) == 0x31,
        "split frame or overflow bulk preflight");
    require(space.bulk_memset_user(dst, 7, 128, &frame) && frame.bytes == saved &&
            !space.bulk_memset_user(sp - 63, 0, 64, &frame) &&
            space.protect(base + page_size, page_size, MemoryPermission::None) &&
            !space.bulk_memset_user(dst, 0, 128, &frame) && space.read8(dst) == 7,
        "overlapping or unreadable frame changed destination");
}

void check_bulk_memory()
{
    AddressSpace64 memory;
    constexpr auto size = 3 * page_size;
    require(memory.map(base, size, writable), "map bulk test");
    std::array<std::byte, size> initial, expected, actual;
    for (std::size_t i = 0; i < size; ++i)
        initial[i] = std::byte(i * 37U + i / 97U);
    for (const auto count : { 63U, 64U, 127U, 128U, 4099U }) {
        for (const auto delta : { -17, 0, 17 }) {
            constexpr std::size_t dst = page_size - 9;
            const auto src = static_cast<std::size_t>(static_cast<int>(dst) + delta);
            expected = initial;
            std::memmove(expected.data() + dst, expected.data() + src, count);
            require(memory.write(base, initial) &&
                    memory.bulk_memmove_user(base + dst, base + src, count) &&
                    memory.copy_out(base, actual) && actual == expected,
                "bulk move differs at unaligned page boundary");
        }
    }
    require(memory.write(base, initial), "seed COW");
    const auto original = memory.clone();
    require(memory.bulk_memset_pattern16_user(base + 11, 0x0706050403020100,
                0x0f0e0d0c0b0a0908, size - 22) && memory.copy_out(base, actual),
        "cross-page pattern16");
    expected = initial;
    for (std::size_t i = 11; i < size - 11; ++i)
        expected[i] = std::byte((i - 11) % 16);
    require(actual == expected && original->copy_out(base, actual) && actual == initial,
        "pattern phase or COW isolation");
    require(memory.write(base, initial) &&
            memory.bulk_memmove_user(base + 1, base + 2 * page_size, page_size) &&
            memory.copy_out(base, actual), "non-overlap bulk copy");
    expected = initial;
    std::memcpy(expected.data() + 1, initial.data() + 2 * page_size, page_size);
    require(actual == expected && memory.bulk_memset_user(base, 0xaa, size),
        "non-overlap copy changed bytes outside its range");
    for (const auto permissions : { read_only, writable | MemoryPermission::Execute }) {
        require(memory.protect(base + page_size, page_size, permissions) &&
                !memory.bulk_memset_user(base + page_size - 32, 0, 64) &&
                memory.read64(base + page_size - 32) == 0xaaaaaaaaaaaaaaaaULL,
            "bulk protection decline modified prefix");
    }
    require(!memory.bulk_memmove_user(base, base + size - 32, 64) &&
            !memory.bulk_memset_user(base + size - 32, 0, 64) &&
            !memory.bulk_memset_user(UINT64_MAX - 31, 0, 64) &&
            !memory.bulk_memmove_user(base, UINT64_MAX - 31, 64),
        "unmapped or wrapping range accepted");

    AddressSpace64 alias;
    const auto pages = memory.share_pages(base, 2 * page_size);
    require(pages && alias.map_page_backings(base, *pages, writable), "map tracked alias");
    const auto tracker = std::make_shared<GuestSurfaceWriteTracker>(37);
    require(pages->back()->bind_surface_tracker(tracker) &&
            alias.bulk_memset_user(base + page_size, 0x7a, 128) &&
            tracker->generation() == 1 && memory.read32(base + page_size) == 0x7a7a7a7a,
        "shared bulk write invisible to physical tracker");
    auto draw = tracker->publication_gate().try_begin_draw({ 1, 2, 3 }, [] { return true; });
    require(bool(draw), "reserve failed bulk gate");
    draw.accept([](const auto&) { return false; });
    require(!alias.bulk_memset_user(base + page_size - 32, 0, 64) &&
            !alias.bulk_memmove_user(base, base + page_size - 32, 64) &&
            alias.read64(base + page_size - 32) == 0xaaaaaaaaaaaaaaaaULL &&
            alias.read64(base) == 0xaaaaaaaaaaaaaaaaULL,
        "failed destination/source gate changed a prefix");
}

void check_leaf_registry()
{
    AddressSpace64 memory;
    constexpr std::array code { 0xd2800540U, 0xd4000021U }; // mov x0,#42; svc #1
    require(memory.map(base, page_size, verified_executable) &&
            memory.copy_in(base, std::as_bytes(std::span { code })), "map leaf code");
    Cpu64 cpu { memory };
    auto child = memory.clone();
    Cpu64 forked { *child };
    constexpr auto svc = UserlandHleRegistry64::call_svc;
    {
        UserlandHleRegistry64 parent { memory, cpu }, inherited { *child, forked };
        unsigned attempts {};
        require(parent.register_leaf(base, [&](auto&, auto&, auto& state) {
            ++attempts;
            if (!state.x[1])
                return UserlandHleRegistry64::LeafResult::Declined;
            state.x[0] = 99;
            return UserlandHleRegistry64::LeafResult::Completed;
        }), "register leaf");
        inherited.inherit_mappings(parent);
        forked.state().pc = base;
        require(forked.run(8).svc == svc && !inherited.try_dispatch_leaf(svc) &&
                inherited.dispatch(svc, 5, true) && attempts == 1 && forked.state().pc == base,
            "inherited leaf decline");
        inherited.prepare_thread(5);
        require(forked.run(8).svc == 1 && forked.state().x[0] == 42, "leaf bypass");
        forked.state().pc = base;
        forked.state().x[1] = 1;
        require(forked.run(8).svc == svc && inherited.try_dispatch_leaf(svc) &&
                forked.state().x[0] == 99 && attempts == 2, "leaf bypass was not one-shot");
        forked.state().pc = base;
        require(forked.run(8).svc == svc && inherited.dispatch(svc, 4) && attempts == 3,
            "an unprobed SVC still invokes the leaf once");
    }
    for (auto* core : { &cpu, &forked }) {
        core->state().pc = base;
        require(core->run(8).svc == 1 && core->state().x[0] == 42,
            "destroyed leaf retained fetch override");
    }
}

// Keep proprietary instructions outside the test binary. Supply the N51
// 11A470a cache to execute its real prologues, short paths and return tails.
void check_platform_routines(const char* path)
{
    const auto cache = DyldSharedCache::parse(path);
    require(bool(cache), "parse N51 cache");
    const auto functions = resolve_memory_routines64(*cache);
    AddressSpace64 memory;
    std::ifstream file(path, std::ios::binary);
    for (const auto entry : functions) {
        require(entry != 0, "resolve platform symbol");
        const auto start = entry & ~(page_size - 1);
        std::array<std::byte, 2 * page_size> bytes;
        file.seekg(static_cast<std::streamoff>(start - cache->main_cache().mappings.front().address));
        file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        require(file && memory.map(start, bytes.size(), verified_executable,
                    AddressSpace64::MappingMode::Replace) && memory.copy_in(start, bytes),
            "load N51 code pages");
    }
    constexpr auto stack = base + 5 * page_size;
    constexpr auto ret = stack + page_size;
    constexpr std::uint32_t trap = 0xd4000021;
    require(memory.map(base, stack - base, writable) &&
            memory.map(ret, page_size, verified_executable) &&
            memory.copy_in(ret, std::as_bytes(std::span { &trap, 1 })), "firmware call buffers");
    Cpu64 cpu { memory };
    UserlandHleRegistry64 registry { memory, cpu };
    register_memory_routines64(registry, memory, functions, 0);
    require(registry.size() == 6, "verify N51 memory and multiply gates");
    // A separate CPU without fetch overrides executes the firmware itself.
    auto reference = memory.clone();
    Cpu64 real { *reference };
    std::mt19937_64 random(0x11a470a);
    for (unsigned n = 0; n <= 128; ++n) {
        for (unsigned trial = 0; trial < 12; ++trial) {
            std::array<std::uint64_t, 4 * page_size / 8> words, expected, actual;
            for (std::size_t i = 0; i < words.size(); ++i)
                words[i] = trial == 0 ? 0 : trial == 1 ? UINT64_MAX :
                    trial == 3 ? (i % 2 ? UINT64_MAX : 0) : random();
            auto fallback = words;
            auto dispatched = words;
            const auto carry = multiply64::portable(fallback.data(), words.data() + 128, words[256], n);
            require(carry == multiply64::row_function()(dispatched.data(), words.data() + 128,
                        words[256], n) && fallback == dispatched, "multiply row differential");
            const auto bytes = std::as_bytes(std::span(words));
            require(memory.write(base, bytes) && reference->write(base, bytes), "multiply buffers");
            Arm64State initial {};
            for (auto& reg : initial.x)
                reg = random();
            for (auto& reg : initial.v)
                reg = { random(), random() };
            initial.fpcr = 0x00400000;
            initial.fpsr = 0x08000001;
            initial.x[0] = n;
            initial.x[1] = base + page_size - 8;
            initial.x[2] = base + 2 * page_size - 8;
            initial.x[3] = trial % 3 ? base + 3 * page_size - 8 : initial.x[2];
            if (trial >= 9) {
                initial.x[1] += 1;
                initial.x[2] += 3;
                initial.x[3] += 5;
            }
            initial.x[30] = ret;
            initial.sp = stack;
            initial.pc = functions.back();
            initial.pstate = static_cast<std::uint32_t>(random()) & 0xf0000000;
            const bool check_naive = trial == 2 && (n <= 4 || n == 32 || n == 64 || n == 128);
            auto sibling = check_naive ? memory.clone() : nullptr;
            real.state() = cpu.state() = initial;
            require(real.run(1000000).svc == 1 && cpu.run(8).svc == registry.call_svc &&
                    registry.try_dispatch_leaf(registry.call_svc), "execute multiply differential");
            const auto& result = cpu.state();
            const auto& native = real.state();
            require(result.pc == ret && native.pc == ret + 4 && result.x == native.x &&
                    result.sp == native.sp && result.v == native.v && result.pstate == native.pstate &&
                    result.fpcr == native.fpcr && result.fpsr == native.fpsr &&
                    memory.copy_out(base, std::as_writable_bytes(std::span(actual))) &&
                    reference->copy_out(base, std::as_writable_bytes(std::span(expected))) &&
                    expected == actual, "multiply register or memory differential");
            if (sibling) {
                require(sibling->copy_out(base, std::as_writable_bytes(std::span(expected))) &&
                        expected == words, "multiply changed a COW sibling");
                auto regs = initial.x;
                auto flags = initial.pstate;
                if (n) {
                    const auto dst = (regs[1] - base) / 8;
                    const auto a = (regs[2] - base) / 8, b = (regs[3] - base) / 8;
                    std::fill_n(expected.begin() + dst, 2 * n, 0);
                    // Add each partial product separately, propagating carries
                    // through the remaining words before the next pair.
                    for (unsigned j = 0; j < n; ++j) {
                        for (unsigned i = 0; i < n; ++i) {
                            if (i == n - 1 && j == n - 1) {
                                regs[7] = expected[dst + 2 * n - 2];
                                if (n > 1)
                                    regs[13] = expected[dst + 2 * n - 1];
                            }
                            auto add = __uint128_t(words[a + i]) * words[b + j];
                            for (auto k = dst + i + j; add; ++k) {
                                add += expected[k];
                                expected[k] = static_cast<std::uint64_t>(add);
                                add >>= 64;
                            }
                        }
                    }
                    regs[4] = expected[dst + 2 * n - 2];
                    regs[5] = expected[dst + 2 * n - 1];
                    regs[6] = words[b + n - 1];
                    if (n > 1) {
                        regs[11] = regs[1] + 16 * (n - 1);
                        regs[1] += 8 * (n - 1);
                        regs[8] = regs[9] = n;
                        regs[10] = 0;
                        regs[12] = regs[2] + 8 * (n - 1);
                        flags = 0x60000000;
                    }
                }
                require(expected == actual && result.x == regs && result.pstate == flags &&
                        result.pc == ret, "naive multiply or return state mismatch");
            }
        }
    }
    auto& mul = cpu.state();
    const auto same_state = [](const Arm64State& a, const Arm64State& b) {
        return a.x == b.x && a.v == b.v && a.sp == b.sp && a.pc == b.pc &&
            a.pstate == b.pstate && a.fpcr == b.fpcr && a.fpsr == b.fpsr &&
            a.tpidr_el0 == b.tpidr_el0 && a.tpidrro_el0 == b.tpidrro_el0;
    };
    mul.pc = functions.back() + 4;
    mul.x[0] = 4;
    mul.x[1] = base;
    mul.x[2] = base + 128;
    mul.x[3] = base + 256;
    const auto valid = mul;
    using Buffers = std::array<std::byte, stack - base>;
    const auto snapshot = [](AddressSpace64& space) {
        Buffers bytes;
        require(space.copy_out(base, bytes), "snapshot multiply buffers");
        return bytes;
    };
    const auto decline = [&](Arm64State initial, bool replay = false) {
        mul = initial;
        const auto before = snapshot(memory);
        require(!registry.try_dispatch_leaf(registry.call_svc) && same_state(mul, initial) &&
                snapshot(memory) == before, "unsafe multiply changed registers or destination");
        if (!replay)
            return;
        require(snapshot(*reference) == before && registry.dispatch(registry.call_svc, 1, true),
            "prepare multiply replay");
        registry.prepare_thread(1);
        initial.pc -= 4;
        real.state() = initial;
        const auto expected = real.run(10000).fault;
        const auto actual = cpu.run(10000).fault;
        require(expected && actual && expected->address == actual->address &&
                expected->access == actual->access && expected->size == actual->size &&
                same_state(mul, real.state()) && snapshot(memory) == snapshot(*reference),
            "multiply replay lost fault or partial effects");
    };
    for (unsigned operand : { 2U, 3U }) {
        for (int offset : { -24, 0, 8 }) {
            auto test = valid;
            test.x[1] = test.x[operand] + offset;
            decline(test);
        }
    }
    for (unsigned reg : { 0U, 1U, 2U, 3U }) {
        auto test = valid;
        test.x[reg] = UINT64_MAX - 3;
        decline(test);
    }
    auto test = valid;
    test.x[0] = 129;
    decline(test);
    for (auto* space : { &memory, reference.get() })
        require(space->write64(stack - 8, 0x11223344), "populate final multiply page");
    for (unsigned reg : { 1U, 2U, 3U }) {
        test = valid;
        test.x[reg] = stack - 24;
        decline(test, true);
        test.x[reg] = stack;
        decline(test, true);
    }
    for (auto* space : { &memory, reference.get() })
        require(space->protect(base + page_size, page_size, read_only), "protect multiply page");
    for (auto dst : { base + page_size, base + page_size - 24 }) {
        test = valid;
        test.x[1] = dst;
        decline(test, true);
    }
    for (auto* space : { &memory, reference.get() })
        require(space->protect(base + page_size, page_size, writable), "restore multiply page");
    require(memory.protect(base, page_size, writable | MemoryPermission::Execute),
        "executable multiply output");
    decline(valid);
    require(memory.protect(base, page_size, writable), "restore multiply output");
    const auto pages = memory.share_pages(base, page_size);
    AddressSpace64 alias;
    require(pages && alias.map_page_backings(base, *pages, writable), "shared multiply output");
    decline(valid);
    const auto tracker = std::make_shared<GuestSurfaceWriteTracker>(41);
    require(pages->front()->bind_surface_tracker(tracker), "gate multiply output");
    decline(valid);
    const std::unique_ptr<std::FILE, decltype(&std::fclose)> output_file(std::tmpfile(), std::fclose);
    require(output_file && ftruncate(fileno(output_file.get()), page_size) == 0 &&
            memory.map_file(base, page_size, writable, "multiply-output", 0,
                AddressSpace64::MappingMode::Replace, fileno(output_file.get())), "file-backed multiply output");
    decline(valid);
    require(memory.map(base, page_size, writable, AddressSpace64::MappingMode::Replace),
        "restore private multiply output");
    require(memory.copy_in(functions.back() + 240, std::as_bytes(std::span { &trap, 1 })),
        "modify multiply tail");
    decline(valid);
    std::array<std::byte, 3 * page_size> data, actual;
    auto& state = cpu.state();
    constexpr std::size_t dst = page_size - 9;
    for (unsigned op = 0; op < 4; ++op) {
        for (const auto size : { 0U, 1U, 63U, 64U, 127U, 128U, 4099U }) {
            for (const auto src : { dst - 17, dst, dst + 3 }) {
                if (op && src != dst + 3)
                    continue;
                for (std::size_t i = 0; i < data.size(); ++i)
                    data[i] = std::byte(i * 19U + 3U);
                require(memory.write(base, data), "initialize differential data");
                state = {};
                state.pc = functions[op];
                state.sp = stack;
                state.x[29] = 0x123456789abcdef0ULL;
                state.x[30] = ret;
                state.x[0] = base + dst;
                state.x[1] = op == 1 ? size : op == 2 ? 0x1234ab : base + src;
                state.x[2] = size;
                if (op == 0)
                    std::memmove(data.data() + dst, data.data() + src, size);
                else if (op == 3) {
                    const auto pattern = data;
                    for (unsigned i = 0; i < size; ++i)
                        data[dst + i] = pattern[src + i % 16];
                } else
                    std::memset(data.data() + dst, op == 1 ? 0 : 0xab, size);
                const auto run = cpu.run(10000);
                if (size >= (op == 1 ? 128U : 64U) && (op || src != dst)) {
                    require(run.svc == registry.call_svc && registry.try_dispatch_leaf(*run.svc) &&
                            state.pc == ret, "large firmware path failed to dispatch");
                } else {
                    require(run.svc == 1 && state.pc == ret + 4, "short/equal path trapped");
                }
                // The short pattern loop post-increments x0 in firmware.
                const auto returned = base + dst + (op == 3 && size < 64 ? size : 0);
                require(state.x[0] == returned && state.sp == stack && state.x[30] == ret &&
                        state.x[29] == 0x123456789abcdef0ULL &&
                        memory.copy_out(base, actual) && actual == data,
                    "firmware memory differential or ABI mismatch");
            }
        }
    }
    state.pc = functions[2];
    state.x[0] = base;
    state.x[1] = 0;
    state.x[2] = 128;
    require(cpu.run(100).svc == registry.call_svc, "enter memset guard");
    const auto saved = state;
    for (auto address : { stack - 16, ret, ret + page_size }) {
        state.x[0] = address;
        require(!registry.try_dispatch_leaf(registry.call_svc), "unsafe destination accepted");
    }
    // Outer dispatch must replay the original store and report its guest fault.
    for (const auto address : { ret, ret + page_size }) {
        state = saved;
        state.x[0] = address;
        require(registry.dispatch(registry.call_svc, 1), "decline faulting store");
        registry.prepare_thread(1);
        const auto fault = cpu.run(64).fault;
        require(fault && fault->address == address && fault->access == MemoryPermission::Write,
            "leaf bypass suppressed original guest fault");
    }
    state = saved;
    state.sp = ret + page_size;
    require(!registry.try_dispatch_leaf(registry.call_svc), "unreadable frame accepted");
    state.sp = UINT64_MAX - 7;
    require(!registry.try_dispatch_leaf(registry.call_svc), "wrapping frame accepted");
    state = saved;
    constexpr std::uint64_t large = base + 16 * page_size;
    constexpr auto ceiling = 4 * 1024 * 1024;
    require(memory.map(large, ceiling + page_size, writable), "map size boundary test");
    state.x[0] = large;
    state.x[2] = ceiling + 1;
    require(!registry.try_dispatch_leaf(registry.call_svc), "oversized leaf accepted");
    state.x[2] = ceiling;
    state.x[1] = 0x5a;
    require(registry.try_dispatch_leaf(registry.call_svc) &&
            memory.read32(large + ceiling - 4) == 0x5a5a5a5a &&
            memory.read32(large + ceiling) == 0, "4 MiB boundary");
    state = saved;
    const auto patch = functions[2] + 0x40;
    const auto original = *memory.read32(patch);
    require(memory.copy_in(patch, std::as_bytes(std::span { &trap, 1 })) &&
            !registry.try_dispatch_leaf(registry.call_svc) &&
            memory.copy_out(base, actual) && actual == data &&
            memory.copy_in(patch, std::as_bytes(std::span { &original, 1 })) &&
            registry.dispatch(registry.call_svc, 1) && state.pc == ret,
        "changed identity accepted or restored code failed revalidation");
}

void check_file_page_paths()
{
    struct File {
        std::string path = (std::filesystem::temp_directory_path() / "ilemu-pages-XXXXXX").string();
        int fd = mkstemp(path.data());
        ~File() { close(fd); unlink(path.c_str()); }
    } target, sibling;
    constexpr auto size = 4 * page_size;
    require(target.fd >= 0 && sibling.fd >= 0 && !ftruncate(target.fd, size) &&
            !ftruncate(sibling.fd, size), "initialize page cache files");
    FilePageCache cache({ .maximum_pages = 2 });
    const auto other = cache.load_pages(sibling.path, 0, size);
    require(other.has_value(), "populate sibling cache");
    for (unsigned round = 0; round < 12; ++round) {
        const auto mapping = cache.open_mapping(target.path, 0, size);
        require(mapping.has_value(), "open target cache mapping");
        const auto old = cache.load_pages(target.path, 0, size);
        require(old && cache.page_count() == 2, "populate weak and resident pages");
        require(!ftruncate(target.fd, size + round + 1) &&
                cache.open_mapping(target.path, 0, size) && cache.page_count() == 0,
            "generation change left target LRU entries");
        for (unsigned i = 0; i < 4; ++i)
            require(cache.load_page(*mapping, i * page_size, page_size) != (*old)[i],
                "old target generation survived path erasure");
        require(cache.load_pages(sibling.path, 0, size) == other,
            "path erasure removed a live sibling");
    }
}

void check_vm_map_summary_cache()
{
    VmMap64 map;
    constexpr auto span = 16 * page_size;
    for (unsigned i = 0; i < 4; ++i)
        map.map_or(base + i * span, base + (i + 1) * span, i % 2 ? writable : read_only);
    for (unsigned j = 0; j < 16; ++j) {
        for (unsigned i = 0; i < 4; ++i) {
            const auto address = base + i * span + ((j * 7) % 16) * page_size;
            const auto region = map.region_summary_at(address);
            require(region && region->address == base + i * span &&
                    map.accessible(address, address + 1, writable) == bool(i % 2) &&
                    map.overlaps(address, address + 1, MemoryPermission::Write) == bool(i % 2),
                "interleaved VM interval mismatch");
        }
    }
    require(map.accessible(base, base + 4 * span, read_only) &&
            !map.accessible(base, base + 4 * span, writable) &&
            map.overlaps(base, base + 4 * span, MemoryPermission::Write), "multi-region VM access");
    map.clear();
    map.map_or(base, base + 2 * page_size, writable);
    require(map.region_summary_at(base + 8).has_value(), "summary cache initial lookup");
    require(map.accessible(base + 8, base + 32, MemoryPermission::Write), "summary cache accessible");
    require(map.overlaps(base + 8, base + 32, MemoryPermission::Read | MemoryPermission::Write),
        "summary cache combined permission overlap");
    require(map.protect(base, base + page_size, read_only).error == VmMap64::ProtectionError::None,
        "protect the first cached interval");
    require(!map.accessible(base + 8, base + 32, MemoryPermission::Write), "protect invalidates summary cache");
    require(map.overlaps(base + 8, base + 32, MemoryPermission::Read), "partial permission overlap");
    require(map.overlaps(base + page_size - 8, base + page_size + 8, MemoryPermission::Write),
        "overlap crosses into writable region");
    map.unmap(base, base + page_size);
    require(!map.region_summary_at(base + 8), "unmap invalidates summary cache");
    map.clear();
    require(!map.overlaps(base, base + page_size, MemoryPermission::None), "clear invalidates summary cache");
    VmMap64 source;
    source.map_or(base, base + page_size, writable);
    require(source.region_summary_at(base).has_value(), "prime move source");
    VmMap64 moved(std::move(source));
    map.map_or(base, base + page_size, read_only);
    require(map.region_summary_at(base).has_value(), "prime move destination");
    map = std::move(moved);
    require(!source.region_summary_at(base) && !moved.region_summary_at(base) &&
            map.accessible(base, base + 1, MemoryPermission::Write), "move retained stale summary");
    map.clear();
    // Exercise direct-mapped collisions, sparse holes and non-recent hits.
    for (unsigned n = 0; n < 160; ++n) {
        const auto address = base + 2 * n * page_size;
        map.map_or(address, address + page_size, n & 1 ? writable : read_only);
    }
    for (unsigned n = 0; n < 320; ++n) {
        const auto index = n * 43 % 160;
        const auto address = base + 2 * index * page_size;
        const auto region = map.region_summary_at(address + page_size - 1);
        require(region && region->address == address && region->end == address + page_size &&
                region->permissions == (index & 1 ? writable : read_only) &&
                !map.region_summary_at(region->end), "summary collision reused a sparse neighbour");
    }
}

std::uint64_t read_word(Cpu64Memory& memory, std::uint64_t address)
{
    std::uint64_t word {};
    require(memory.read(address, std::as_writable_bytes(std::span { &word, 1 }), read_only),
        "callback read failed");
    return word;
}

void write_word(Cpu64Memory& memory, std::uint64_t address, std::uint64_t word)
{
    require(memory.write(address, std::as_bytes(std::span { &word, 1 })),
        "callback write failed");
}

void check_private_pages()
{
    AddressSpace64 space;
    require(space.map(base, 2 * page_size, writable), "map private pages");
    require(space.write64(base, 15), "populate private page");
    auto sibling = space.clone();

    Cpu64Memory memory { space };
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 15, "read COW page before write");
        const auto index = base / page_size;
        if (memory.write_table())
            require(memory.write_table()[index] == nullptr, "read must not publish write access");
        require(read_word(memory, base) == 15, "read cached COW page");
        write_word(memory, base, 21);
        require(read_word(memory, base) == 21, "cached node must observe COW replacement");
        if (memory.read_table()) {
            const auto* entry = memory.read_table()[index];
            require(entry, "private page must publish read access");
            auto address = reinterpret_cast<std::uintptr_t>(entry);
            if constexpr (Cpu64Memory::absolute_offset_page_table)
                address += static_cast<std::uintptr_t>(base);
            const auto* mapped = reinterpret_cast<const std::byte*>(address);
            require(*mapped == std::byte { 21 },
                "direct read table must also observe COW replacement");
        }
        require(read_word(memory, base + page_size) == 0, "read demand-zero page");
        write_word(memory, base + page_size, 34);
        require(read_word(memory, base + page_size) == 34, "newly allocated page must be visible");
        std::array<std::byte, 8> split {};
        require(memory.read(base + page_size - 4, split, read_only) && split[4] == std::byte { 34 },
            "split read must transfer both pages");
    }
    require(sibling->read64(base) == 15, "local write must preserve sibling backing");
    require(space.protect(base + page_size, page_size, MemoryPermission::None),
        "revoke page permission");
    {
        const Cpu64Memory::Slice slice { memory };
        std::array<std::byte, 8> output {};
        output.fill(std::byte { 0xaa });
        require(!memory.read(base + page_size, output, read_only),
            "cached page must not survive permission change");
        require(!memory.read(base + page_size - 4, output, read_only),
            "split read must check both pages");
        require(output.front() == std::byte { 0xaa }, "failed split read mutated output");
    }
    require(space.unmap(base, 2 * page_size), "unmap cached pages");
    require(space.map(base, page_size, verified_executable), "remap old address");
    require(space.map(base + page_size, page_size, MemoryPermission::Execute),
        "map execute-only page");
    constexpr std::uint32_t instruction = 0xd503201fU;
    require(space.copy_in(base, std::as_bytes(std::span { &instruction, 1 })), "load new instruction");
    require(space.copy_in(base + page_size, std::as_bytes(std::span { &instruction, 1 })),
        "load execute-only instruction");
    space.require_verified_execution(true);
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == instruction, "remap must be visible");
        require(!memory.read_code(base), "cached readable page cannot grant execution");
    }
    require(space.mark_verified_code(base, sizeof(instruction)), "verify new instruction");
    require(space.mark_verified_code(base + page_size, sizeof(instruction)),
        "verify execute-only instruction");
    {
        const Cpu64Memory::Slice slice { memory };
        require(memory.read_code(base) == instruction, "read verified instruction");
        require(!memory.read_code(base + sizeof(instruction)), "verify each instruction range");
        require(memory.read_code(base + page_size) == instruction, "fetch execute-only instruction");
        std::array<std::byte, 4> output {};
        require(!memory.read(base + page_size, output, read_only),
            "instruction fetch must not grant read access");
    }
}

void check_vfork_page_replacement()
{
    AddressSpace64 parent;
    require(parent.map(base, page_size, writable), "map shared vfork address");
    require(parent.write64(base, 11), "populate the original vfork page");
    auto child = parent.borrow_for_vfork();
    Cpu64Memory memory { parent };
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 11, "warm the parent's resident lookup");
    }

    require(child->unmap(base, page_size), "unmap from the vfork child");
    require(child->map(base + page_size, page_size, writable), "map an adjacent page");
    require(child->write64(base + page_size, 19), "populate the adjacent page");
    require(child->map(base, page_size, writable), "replace the original vfork mapping");
    require(child->write64(base, 37), "populate the replacement page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 37, "parent reads the replacement page");
        require(read_word(memory, base + page_size) == 19, "adjacent mapping stays distinct");
    }
}

void check_exclusive_writes()
{
    AddressSpace64 space;
    require(space.map(base, 3 * page_size, writable), "map exclusive pages");
    require(space.write64(base, 15), "populate first exclusive page");
    auto sibling = space.clone();
    Cpu64Memory memory { space };
    const auto exchange = [&](std::uint64_t address, std::uint64_t expected,
                              std::uint64_t desired) {
        return memory.write_exclusive(address, std::as_bytes(std::span { &expected, 1 }),
            std::as_bytes(std::span { &desired, 1 }));
    };
    const auto boundary = base + 2 * page_size - 4;
    const std::array<std::byte, 8> zero {};
    std::array<std::byte, 8> desired {};
    desired.fill(std::byte { 0x72 });

    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 15, "cache exclusive COW page");
        require(!exchange(base, 14, 29), "reject mismatched exclusive write");
        require(read_word(memory, base) == 15, "mismatched exclusive write preserves bytes");
        require(exchange(base, 15, 29), "update exclusive COW page");
        require(read_word(memory, base) == 29, "cached page observes exclusive COW replacement");

        const auto before = space.task_vm_events().snapshot();
        if (memory.write_table()) {
            const auto index = base / page_size;
            require(memory.write_table()[index] &&
                    memory.write_table()[index] == memory.read_table()[index],
                "private exclusive write must publish matching read and write entries");
        }
        {
            const TaskVmEvents::Scope events { &space.task_vm_events() };
            require(!exchange(base, 15, 33), "reject mismatch after exclusive page publication");
            require(read_word(memory, base) == 29, "hot exclusive mismatch must preserve bytes");
            require(exchange(base, 29, 33), "write using a previously published exclusive page");
        }
        require(read_word(memory, base) == 33, "hot exclusive write must update bytes");
        const auto after = space.task_vm_events().snapshot();
        require(before.faults == after.faults && before.pageins == after.pageins &&
                before.cow_faults == after.cow_faults,
            "resident private exclusive writes must not charge VM faults");

        const auto demand_zero = base + page_size;
        require(!exchange(demand_zero, 1, 41), "reject mismatched demand-zero write");
        require(exchange(demand_zero, 0, 41), "allocate a page on a matching demand-zero write");
        require(read_word(memory, demand_zero) == 41, "read allocated exclusive page");

        auto expected = zero;
        expected.back() = std::byte { 1 };
        require(!memory.write_exclusive(boundary, expected, desired),
            "reject a split write when its second page mismatches");
        std::array<std::byte, 8> actual {};
        require(memory.read(boundary, actual, read_only) && actual == zero,
            "rejected split write preserves both pages");
        require(memory.write_exclusive(boundary, zero, desired), "write across a page boundary");
        require(memory.read(boundary, actual, read_only) && actual == desired,
            "matching split write updates both pages");
    }
    require(sibling->read64(base) == 15, "exclusive COW preserves the sibling page");
    if (memory.write_table()) {
        const auto index = base / page_size;
        require(memory.write_table()[index],
            "ending a slice retains private write page entries");
    }
    require(space.protect(base, page_size, read_only),
        "revoke permission on the formerly published exclusive page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!exchange(base, 33, 44), "reject exclusive write after permission revocation");
        require(read_word(memory, base) == 33, "denied exclusive write must preserve bytes");
    }
    require(space.protect(base + 2 * page_size, page_size, read_only),
        "revoke write permission on the second page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!memory.write_exclusive(boundary, desired, zero),
            "reject a split write when its second page is read-only");
        std::array<std::byte, 8> actual {};
        require(memory.read(boundary, actual, read_only) && actual == desired,
            "denied split write preserves both pages");
    }
}

void check_file_backed_pages()
{
    const auto close_file = [](std::FILE* file) { std::fclose(file); };
    const std::unique_ptr<std::FILE, decltype(close_file)> file { std::tmpfile(), close_file };
    require(file != nullptr, "open a temporary file mapping source");
    std::array<std::byte, page_size> contents {};
    contents[0] = std::byte { 42 };
    require(std::fwrite(contents.data(), 1, contents.size(), file.get()) == contents.size() &&
            std::fflush(file.get()) == 0,
        "populate file mapping source");

    AddressSpace64 space;
    AddressSpace64 reader;
    require(reader.map(base, page_size, writable) && reader.read64(base) == 0 &&
            reader.unmap(base, page_size) &&
            reader.map_file(base, page_size, read_only, "arm64-memory-callbacks", 0,
                AddressSpace64::MappingMode::Exclusive, fileno(file.get())) &&
            reader.read64(base) == 42 && reader.unmap(base, page_size) &&
            reader.map(base, page_size, writable) && reader.read64(base) == 0 &&
            reader.unmap(base, page_size), "file interval reused a stale gap or removed mapping");
    require(space.map_file(base, page_size, writable, "arm64-memory-callbacks", 0,
                AddressSpace64::MappingMode::Exclusive, fileno(file.get())),
        "map a demand-paged file");
    require(reader.map_file(base, page_size, read_only, "arm64-memory-callbacks", 0,
                AddressSpace64::MappingMode::Exclusive, fileno(file.get())),
        "map a second view of the file");
    AddressSpace64 bulk;
    require(bulk.map_file(base, page_size, writable, "arm64-memory-callbacks", 0,
                AddressSpace64::MappingMode::Exclusive, fileno(file.get())) &&
            bulk.bulk_memmove_user(base + 64, base, 64) && bulk.read64(base + 64) == 42 &&
            reader.read64(base + 64) == 0, "same-page bulk file detachment");
    Cpu64Memory memory { space };
    const Cpu64Memory::Slice slice { memory };
    require(read_word(memory, base) == 42 && read_word(memory, base) == 42,
        "materialize and reread file data");
    require(reader.read64(base) == 42, "fault the second file view");
    write_word(memory, base, 43);
    require(read_word(memory, base) == 43 && reader.read64(base) == 42,
        "cached file page must observe local detach and preserve other views");
}

void check_external_aliases()
{
    AddressSpace64 space;
    AddressSpace64 alias;
    require(space.map(base, page_size, writable), "map external page");
    require(space.write64(base, 17), "populate external page");
    const auto backings = space.share_pages(base, page_size);
    require(backings && alias.map_page_backings(base, *backings, writable),
        "map external writer");
    Cpu64Memory memory { space };
    const Cpu64Memory::Slice slice { memory };
    require(read_word(memory, base) == 17, "read exported page");
    if (memory.read_table())
        require(memory.read_table()[base / page_size] == nullptr,
            "exported page must stay on synchronized callbacks");

    std::thread writer { [&] { require(alias.write64(base, 29), "write through external alias"); } };
    writer.join();
    require(read_word(memory, base) == 29, "cached page must observe external writes");
    const std::uint64_t expected = 29;
    const std::uint64_t desired = 31;
    require(memory.write_exclusive(base, std::as_bytes(std::span { &expected, 1 }),
                std::as_bytes(std::span { &desired, 1 })) && alias.read64(base) == desired,
        "exclusive write updates the externally writable backing");
}

void check_fork_shared_pages()
{
    AddressSpace64 space;
    require(space.map(base, page_size, writable), "map inheritable page");
    require(space.write64(base, 81), "populate inheritable page");
    require(space.inherit(base, page_size, VmInheritance::Share), "enable shared inheritance");
    const auto sibling = space.clone();
    Cpu64Memory memory { space };
    const Cpu64Memory::Slice slice { memory };
    require(read_word(memory, base) == 81, "read fork-shared page");
    if (memory.read_table())
        require(memory.read_table()[base / page_size] == nullptr,
            "fork-family resident page must stay on synchronized callbacks");
    const bool updated = sibling->write64(base, 82);
    require(updated && read_word(memory, base) == 82, "read updated fork-family page");
    std::uint64_t value {};
    require(sibling->copy_resident(base, std::as_writable_bytes(std::span { &value, 1 })) &&
            value == 82 && AddressSpace64CacheCheck::cached(*sibling, base) &&
            sibling->unmap(base, page_size) && !AddressSpace64CacheCheck::cached(*sibling, base) &&
            sibling->map(base, page_size, writable) && sibling->write64(base, 83) &&
            read_word(memory, base) == 82, "shared interval survived private remap");
    const auto copy = sibling->clone();
    require(copy->write64(base, 84) && sibling->read64(base) == 83 &&
            read_word(memory, base) == 82, "shared cache confused remap and COW");
}

void check_retained_pte_invalidation()
{
    AddressSpace64 space;
    require(space.map(base, 2 * page_size, writable), "map two private pages");
    require(space.write64(base, 7), "materialize guest page");
    Cpu64Memory memory { space };
    if (!memory.read_table())
        return;
    const auto index = base / page_size;
    auto retained = [&] { return memory.read_table()[index]; };
    auto direct = [&](std::uint64_t offset = 0) {
        const auto pointer = reinterpret_cast<std::uintptr_t>(retained());
        const auto address = Cpu64Memory::absolute_offset_page_table
            ? pointer + base + offset : pointer + offset;
        return *reinterpret_cast<const std::byte*>(address);
    };
    auto read = [&](std::uint64_t value) {
        require(read_word(memory, base) == value, "read current guest backing");
        require(retained() && direct() == std::byte { static_cast<unsigned char>(value) },
            "direct PTE is current");
    };
    {
        const Cpu64Memory::Slice slice { memory };
        read(7);
    }
    {
        const Cpu64Memory::Slice slice { memory };
        require(retained() && direct() == std::byte { 7 },
            "second slice uses the same valid PTE before any callback");
    }
    require(space.protect(base, page_size, MemoryPermission::None),
        "revoke read permission without executable change");
    {
        const Cpu64Memory::Slice slice { memory };
        std::array<std::byte, 1> output {};
        require(!retained(), "permission revocation must invalidate old PTE");
        require(!memory.read(base, output, read_only), "revoked read must fail");
    }
    require(space.protect(base, page_size, writable), "restore permission");
    {
        const Cpu64Memory::Slice slice { memory };
        read(7);
    }
    auto sibling = space.clone();
    require(space.write64(base, 9), "detach a COW backing outside the CPU");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!retained(), "host COW must invalidate old PTE");
        read(9);
    }
    require(sibling->read64(base) == 7, "sibling retains original private contents");
    auto child = space.borrow_for_vfork();
    require(child->unmap(base, page_size), "unmap through a second facade");
    require(child->map(base, page_size, writable), "remap same address through second facade");
    require(child->write64(base, 16), "materialize replacement");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!retained(), "vfork facade must invalidate parent PTE");
        read(16);
    }
    auto backings = child->share_pages(base, page_size);
    AddressSpace64 alias;
    require(backings && alias.map_page_backings(base, *backings, writable),
        "export page and map it writable elsewhere");
    require(alias.write64(base, 22), "write exported physical page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!retained(), "alias export must invalidate old PTE");
        require(read_word(memory, base) == 22, "callback sees alias update");
        require(!retained(), "writable alias stays on synchronized callbacks");
    }
    AddressSpace64 prepared;
    require(prepared.map(base, page_size, writable) && prepared.write64(base, 26),
        "prepare another image");
    space.replace_contents(prepared);
    {
        const Cpu64Memory::Slice slice { memory };
        read(26);
    }
}

void check_retained_pte_native_read()
{
    constexpr auto code_address = base - page_size;
    constexpr std::array<std::uint32_t, 2> instruction {
        0xf9400020, // LDR X0, [X1]
        0x14000000, // B .
    };
    AddressSpace64 space;
    require(space.map(code_address, page_size, verified_executable),
        "map executable instruction");
    require(space.copy_in(code_address, std::as_bytes(std::span { instruction })),
        "write executable instruction");
    require(space.map(base, page_size, writable) && space.write64(base, 91),
        "prepare resident data page");
    Cpu64 cpu { space };
    const auto run = [&] {
        cpu.state().pc = code_address;
        cpu.state().x[0] = 0;
        cpu.state().x[1] = base;
        return cpu.run(2);
    };
    require(!run().fault && cpu.state().x[0] == 91, "populate PTE using native JIT");
    require(!run().fault && cpu.state().x[0] == 91, "native JIT reads retained page");
    require(space.protect(base, page_size, MemoryPermission::None),
        "revoke permission while the native block remains compiled");
    const auto fault = run().fault;
    require(fault && fault->address == base && fault->access == read_only &&
        cpu.state().pc == code_address && cpu.state().x[0] == 0,
        "native JIT honors a revoked data PTE and precise fault");
}

void check_retained_file_and_purgable_pages()
{
    auto path = (std::filesystem::temp_directory_path() / "ilemu-pte-XXXXXX").string();
    const int fd = mkstemp(path.data());
    require(fd >= 0, "open file for retained PTE checks");
    struct FileCleanup {
        std::string_view path;
        int fd;
        ~FileCleanup()
        {
            close(fd);
            unlink(path.data());
        }
    } cleanup { path, fd };

    std::array<std::byte, page_size> content {};
    content[0] = std::byte { 42 };
    require(::write(fd, content.data(), content.size()) ==
        static_cast<ssize_t>(content.size()), "initialize file");
    const auto generation = file_descriptor_generation(fd);
    require(generation.has_value(), "identify source generation");
    const auto view = ImmutableFileView::open(path, *generation, sha256(content), content.size());
    require(bool(view), "create immutable data snapshot");

    AddressSpace64 space, second;
    const auto data = std::make_shared<const GuestVerifiedCodeFile>(
        GuestVerifiedCodeFile { view, 0, 0 });
    for (auto* mapping : { &space, &second }) {
        require(mapping->map_file(base, page_size, writable, path, 0,
                    AddressSpace64::MappingMode::Exclusive, fd, {}, data),
            "map private snapshot");
    }
    constexpr auto live_address = base + page_size;
    require(space.map_file(live_address, page_size, writable, path, 0,
                AddressSpace64::MappingMode::Exclusive, fd),
        "map a live file view");
    constexpr auto purgable_address = live_address + page_size;
    const auto purgable = std::make_shared<VmPurgableObject>();
    require(space.map(purgable_address, page_size, writable,
                AddressSpace64::MappingMode::Exclusive, {}, purgable) &&
            space.write64(purgable_address, 17), "populate purgeable page");
    Cpu64Memory memory { space };
    const auto pte = [&](std::uint64_t address) {
        return memory.read_table() ? memory.read_table()[address / page_size] : nullptr;
    };
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 42 && read_word(memory, live_address) == 42,
            "page in snapshot and live view");
        require(read_word(memory, purgable_address) == 17, "read purgeable page");
        if (memory.read_table())
            require(pte(base) && !pte(live_address) && !pte(purgable_address),
                "publish only the immutable file PTE");
    }

    // Above the JIT table, repeated reads necessarily exercise read_pages_.
    constexpr auto high = std::uint64_t { 1 } << Cpu64Memory::address_bits;
    require(space.map(high, page_size, writable, AddressSpace64::MappingMode::Exclusive,
                {}, purgable) && space.write64(high, 71), "populate high purgeable page");
    {
        const Cpu64Memory::Slice slice { memory, Cpu64Memory::Execution::Serial };
        require(read_word(memory, high) == 71 && read_word(memory, high) == 71,
            "serial purgeable cache hit");
        write_word(memory, high, 72);
        require(read_word(memory, high) == 72, "serial purgeable write invalidation");
    }
    const std::array replacement {std::byte { 56 }};
    require(pwrite(fd, replacement.data(), replacement.size(), 0) ==
        static_cast<ssize_t>(replacement.size()), "update live file");
    AddressSpace64::reflect_file_descriptor_write(fd, 0, replacement);
    require(purgable->control(vm_purgable::set_state, vm_purgable::volatile_memory)
            .has_value(), "make page volatile");
    space.purge_volatile_objects();
    {
        const Cpu64Memory::Slice slice { memory };
        if (memory.read_table())
            require(pte(base) && !pte(live_address) && !pte(purgable_address),
                "external file updates and purge preserve only the snapshot PTE");
        require(read_word(memory, base) == 42, "snapshot ignores file modification");
        require(read_word(memory, live_address) == 56, "live file sees current bytes");
        require(read_word(memory, purgable_address) == 0 && read_word(memory, high) == 0,
            "purge is visible");
    }
    require(second.read64(base) == 42 && space.write64(base, 73),
        "copy on write from a cached immutable page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!pte(base), "host-side file COW clears its old immutable PTE");
        require(read_word(memory, base) == 73 && second.read64(base) == 42,
            "file COW stays local to the writer");
    }
}

void check_retained_pte_shared_map_concurrency()
{
    AddressSpace64 space;
    require(space.map(base, page_size, writable) && space.write64(base, 37),
        "initialize a private backing");
    Cpu64Memory memory { space };
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 37, "publish a private read PTE");
    }
    auto sibling = space.clone();
    std::barrier rendezvous { 2 };
    std::thread copy_writer { [&] {
        rendezvous.arrive_and_wait();
        require(sibling->write64(base, 53), "concurrent sibling write detaches");
    } };
    {
        const Cpu64Memory::Slice slice { memory };
        rendezvous.arrive_and_wait();
        require(read_word(memory, base) == 37, "concurrent COW preserves source bytes");
        if (memory.read_table()) {
            const auto raw = reinterpret_cast<std::uintptr_t>(memory.read_table()[base / page_size]);
            require(raw != 0, "unrelated COW preserves the source PTE");
            const auto address = Cpu64Memory::absolute_offset_page_table ? raw + base : raw;
            require(*reinterpret_cast<const std::byte*>(address) == std::byte { 37 },
                "direct read still uses the original private backing");
        }
    }
    copy_writer.join();

    auto facade = space.borrow_for_vfork();
    Cpu64Memory second { *facade };
    {
        const Cpu64Memory::Slice slice { second };
        require(read_word(second, base) == 37, "second facade caches same map");
    }
    require(facade->map(base, page_size, writable, AddressSpace64::MappingMode::Replace)
            && facade->write64(base, 61), "replace backing through the second facade");
    for (auto* cpu : { &memory, &second }) {
        const Cpu64Memory::Slice slice { *cpu };
        if (cpu->read_table())
            require(!cpu->read_table()[base / page_size],
                "both CPUs see shared mapping invalidation");
        require(read_word(*cpu, base) == 61, "facade reads replacement bytes");
    }

    require(space.inherit(base, page_size, VmInheritance::Share),
        "set shared fork inheritance");
    auto shared = space.clone();
    require(shared->write64(base, 99), "write to fork family's shared resident tree");
    const Cpu64Memory::Slice slice { memory };
    if (memory.read_table())
        require(!memory.read_table()[base / page_size],
            "moving a retained local page into the shared tree invalidates the PTE");
    require(read_word(memory, base) == 99, "parent observes shared fork write");
    if (memory.read_table())
        require(!memory.read_table()[base / page_size],
            "fork shared page continues to use synchronized access");
}


void check_retained_write_invalidation()
{
    AddressSpace64 space;
    require(space.map(base, 2 * page_size, writable), "map retained-write pages");
    require(space.write64(base, 0x11), "materialize retained-write page");
    Cpu64Memory memory { space };
    const auto index = base / page_size;
    {
        const Cpu64Memory::Slice slice { memory };
        write_word(memory, base, 0x22);
    }
    if (memory.write_table())
        require(memory.write_table()[index], "private write PTE survives slice clear");
    auto child = space.clone();
    {
        const Cpu64Memory::Slice slice { memory };
        require(memory.write_table() && !memory.write_table()[index],
            "fork invalidates retained write PTE");
        write_word(memory, base, 0x33);
    }
    require(child->read64(base) == 0x22, "fork COW preserves child bytes");
    require(space.protect(base, page_size, read_only), "protect retained-write page read-only");
    {
        const Cpu64Memory::Slice slice { memory };
        std::uint64_t value = 0x44;
        require(!memory.write(base, std::as_bytes(std::span { &value, 1 })),
            "read-only protection rejects retained write");
        if (memory.write_table())
            require(!memory.write_table()[index], "read-only protection clears write PTE");
    }
    require(space.protect(base, page_size, writable), "restore retained-write page");
    require(space.unmap(base, page_size), "unmap retained-write page");
    {
        const Cpu64Memory::Slice slice { memory };
        std::uint64_t value = 0x55;
        require(!memory.write(base, std::as_bytes(std::span { &value, 1 })),
            "unmap rejects retained write");
    }
}

void check_fault_safe_state_flush()
{
    constexpr auto code_address = base - 2 * page_size;
    constexpr std::array<std::uint32_t, 6> code {
        0xd2822220, // MOV X0, #0x1111
        0x910007ff, // ADD SP, SP, #1
        0xf100001f, // CMP X0, #0
        0xf9400041, // LDR X1, [X2] (fault)
        0xd2844440, // MOV X0, #0x2222
        0xf100041f, // CMP X0, #1
    };
    AddressSpace64 space;
    require(space.map(code_address, page_size, verified_executable), "map fault-state code");
    require(space.copy_in(code_address, std::as_bytes(std::span { code })),
        "write fault-state code");
    Cpu64 cpu { space };
    cpu.state().pc = code_address;
    cpu.state().sp = 0;
    cpu.state().x[2] = base + 8 * page_size;
    const auto result = cpu.run(code.size());
    require(result.fault && result.fault->address == cpu.state().x[2],
        "fault-state load must fault at the unmapped address");
    require(cpu.state().x[0] == 0x1111 && cpu.state().sp == 1,
        "fault-safe elimination preserves prior register and SP values");
    require(cpu.state().pstate == 0x20000000,
        "fault-safe elimination preserves prior NZCV values");
}

void check_nzcv_raw_roundtrip()
{
    constexpr std::array code {
        0xd51b4200U, // MSR NZCV, X0
        0xd53b4201U, // MRS X1, NZCV
        0x14000000U, // B .
    };
    AddressSpace64 space;
    require(space.map(base, page_size, verified_executable) &&
            space.copy_in(base, std::as_bytes(std::span { code })), "install NZCV round trip");
    Cpu64 cpu { space };
    cpu.state().pc = base;
    cpu.state().x[0] = 0x12345678;
    const auto result = cpu.run(code.size());
    require(!result.fault && !result.exception && cpu.state().x[1] == 0x10000000,
        "MRS must clear the low 28 bits after MSR NZCV");
}

void check_mixed_executable_write()
{
    AddressSpace64 writer;
    require(writer.map(base, page_size, writable) &&
            writer.inherit(base, page_size, VmInheritance::Share), "map shared data");
    auto peer = writer.clone();
    require(peer->protect(base, page_size, verified_executable), "execute shared data in peer only");
    // Only the peer tracks shared execution. End the private block at the boundary.
    constexpr auto pc = base - 8;
    constexpr std::array initial { 0xd2800020U, 0x14000000U }; // MOV X0, #1; B .
    require(writer.map(base - page_size, page_size, verified_executable) &&
            writer.copy_in(pc, std::as_bytes(std::span { initial })), "install private code");
    Cpu64 cpu { writer };
    const auto execute = [&] {
        cpu.state().pc = pc;
        cpu.state().x[0] = 0;
        const auto result = cpu.run(2);
        require(!result.fault && !result.exception, "execute private block");
        return cpu.state().x[0];
    };
    require(execute() == 1, "prime private translation");
    const auto before = peer->executable_generation();
    constexpr std::array replacement { 0xd2800040U, 0x14000000U, 0xd503201fU };
    require(writer.copy_in(pc, std::as_bytes(std::span { replacement })), "write across code boundary");
    require(peer->executable_generation() != before, "shared code update missed peer");
    require(execute() == 2, "mixed write retained stale private translation");
}

void check_multi_range_executable_invalidation()
{
    constexpr auto page1 = base - 4 * page_size;
    constexpr auto page2 = base - 3 * page_size;
    constexpr std::uint32_t mov0 = 0xd2800000;
    constexpr std::uint32_t ret = 0xd65f03c0;
    AddressSpace64 space;
    require(space.map(page1, page_size, verified_executable), "map code page one");
    const std::array initial_code { mov0 | (1U << 5), ret };
    require(space.copy_in(page1, std::as_bytes(std::span { initial_code })),
        "write code page one");
    Cpu64 cpu { space };
    cpu.state().pc = page1;
    require(space.read32(page1).value_or(0) == (mov0 | (1U << 5)), "read initial code");
    Arm64PerfEvents events;
    arm64_perf_events = &events;
    require(space.protect(page1, page_size, writable), "make code writable");
    const std::array modified_code { mov0 | (2U << 5), ret };
    require(space.copy_in(page1, std::as_bytes(std::span { modified_code })),
        "rewrite code page one");
    require(space.protect(page1, page_size, verified_executable), "restore code execute");
    require(space.map(page2, page_size, verified_executable), "map code page two");
    require(space.unmap(page2, page_size), "unmap code page two");
    cpu.state().pc = page1;
    const auto result = cpu.run(1);
    arm64_perf_events = nullptr;
    require(space.read32(page1).value_or(0) == (mov0 | (2U << 5)), "execute modified code");
    require(events.cache_clears == 0, "range invalidation avoids full cache clear");
}

void check_shared_executable_isolation()
{
    AddressSpace64 a, unrelated;
    require(a.map(base, page_size, verified_executable), "map shared code");
    const std::array ret_code { std::uint32_t { 0xd65f03c0 } };
    require(a.copy_in(base, std::as_bytes(std::span { ret_code })),
        "initialize shared code");
    require(a.inherit(base, page_size, VmInheritance::Share), "share code inheritance");
    auto b = a.clone();
    const auto b_before = b->executable_generation();
    const auto c_before = unrelated.executable_generation();
    const std::array nop_code { std::uint32_t { 0xd503201f } };
    require(a.copy_in(base, std::as_bytes(std::span { nop_code })),
        "write shared executable code");
    require(b->executable_generation() != b_before, "shared peer sees executable update");
    require(unrelated.executable_generation() == c_before, "unrelated space is isolated");
}

void check_code_page_cache_permission_revocation()
{
    constexpr auto page1 = base - 6 * page_size;
    constexpr auto page2 = base - 5 * page_size;
    AddressSpace64 space;
    require(space.map(page1, 2 * page_size, verified_executable), "map cached code pages");
    const std::array code { std::uint32_t { 0xd503201f }, std::uint32_t { 0xd65f03c0 } };
    require(space.copy_in(page1, std::as_bytes(std::span { code })) &&
            space.copy_in(page2, std::as_bytes(std::span { code })), "write cached code pages");
    Cpu64Memory memory { space };
    { const Cpu64Memory::Slice slice { memory };
      require(bool(memory.read_code(page1)) && bool(memory.read_code(page2)), "populate code cache"); }
    require(space.protect(page1, page_size, read_only), "strip execute permission");
    { const Cpu64Memory::Slice slice { memory };
      require(!memory.read_code(page1), "revoked code page is rejected");
      require(bool(memory.read_code(page2)), "unmodified code page remains executable"); }
    require(space.protect(page1, page_size, verified_executable), "restore execute access");
    auto shared = space.share_pages(page1, page_size);
    AddressSpace64 writer;
    require(shared && writer.map_page_backings(base, *shared, writable), "create code alias");
    {
        const Cpu64Memory::Slice slice { memory };
        require(memory.read_code(page1) == code[0] && !memory.read_code(page1 + 1) &&
                memory.read_code(page1 + page_size - 4) == 0, "single-page instruction boundaries");
        require(writer.write32(base, code[1]) && memory.read_code(page1) == code[1],
            "single-page fetch cached an externally writable backing");
    }
    space.require_verified_execution(true);
    { const Cpu64Memory::Slice slice { memory };
      require(!memory.read_code(page1), "aliased code bypassed verification"); }
}

void check_recent_page_promotion()
{
    AddressSpace64 space;
    constexpr auto second = base ^ (4097ULL * page_size);
    constexpr auto third = base ^ (8194ULL * page_size);
    require(space.map(base, page_size, writable) && space.map(second, page_size, writable) &&
            space.map(third, page_size, writable) && space.write64(base, 11) &&
            space.write64(second, 22) && space.read64(base) == 11, "promote first colliding page");
    require(AddressSpace64CacheCheck::local_mru(space, base) &&
            !AddressSpace64CacheCheck::cached(space, third) &&
            AddressSpace64CacheCheck::local_mru(space, base), "miss reordered the colliding pages");
    require(space.write64(third, 33) && AddressSpace64CacheCheck::local_mru(space, third) &&
            AddressSpace64CacheCheck::cached(space, base) &&
            !AddressSpace64CacheCheck::cached(space, second) &&
            AddressSpace64CacheCheck::cached(space, third) && space.read64(second) == 22,
        "cache miss displaced the hot way or evicted resident data");
}

void check_recent_pages_outside_slice()
{
    AddressSpace64 space;
    // Toggle corresponding bits of the page and its folded high part.
    constexpr auto collision = base ^ (4097ULL * page_size);
    require(space.map(collision, page_size, writable) && space.write64(collision, 77) &&
            space.map(base, 256 * page_size, writable), "map colliding pages");
    for (unsigned i = 0; i < 256; ++i)
        require(space.write64(base + i * page_size, i + 1), "populate medium mapping");
    require(AddressSpace64CacheCheck::cached(space, base) &&
            AddressSpace64CacheCheck::cached(space, collision) &&
            space.unmap(base, 256 * page_size) &&
            !AddressSpace64CacheCheck::cached(space, base) &&
            AddressSpace64CacheCheck::cached(space, collision) &&
            space.read64(collision) == 77, "two-way eviction dropped or retained the wrong page");
    require(space.map(base, 2 * page_size, writable), "map recent pages");
    require(space.write64(base, 11) && space.read64(base) == 11, "initial direct access");
    require(space.write64(base + page_size, 33) && space.unmap(base, page_size) &&
            !AddressSpace64CacheCheck::cached(space, base) &&
            AddressSpace64CacheCheck::cached(space, base + page_size) &&
            space.read64(base + page_size) == 33, "small unmap flushed unrelated resident page");
    require(space.map(base, page_size, writable) && space.write64(base, 22) &&
            space.read64(base) == 22, "remap recent page");
    require(space.protect(base, page_size, read_only) && space.read64(base) == 22,
        "protect recent page");
    space.clear();
    require(!space.read64(base).has_value(), "clear invalidates recent page cache");
}

void check_copy_resident_rejects_lower_bound_miss()
{
    AddressSpace64 space;
    require(space.map(base, 2 * page_size, writable), "map resident lower-bound regression pages");
    std::array<std::byte, 16> expected {};
    expected.fill(std::byte { 0x5a });
    require(space.copy_in(base + page_size, expected), "materialize only the second regression page");

    std::array<std::byte, 16> output {};
    require(!space.copy_resident(base, output),
        "copy_resident must reject a non-resident page before a higher resident page");
    require(space.copy_resident(base + page_size, output) && output == expected,
        "copy_resident must read the resident higher page");
}

void run_benchmark()
{
    constexpr std::size_t resident_pages = 8192;
    constexpr std::size_t hot_pages = 32;
    constexpr std::size_t slices = 6000;
    AddressSpace64 reader;
    AddressSpace64 writer;
    require(reader.map(base, resident_pages * page_size, writable), "map benchmark range");
    for (std::size_t page = 0; page < resident_pages; ++page)
        require(reader.write64(base + page * page_size, page + 1), "populate benchmark page");

    Cpu64Memory memory { reader };
    const auto measure_reads = [&](std::string_view kind, unsigned repetitions) {
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t checksum = 0;
        for (std::size_t slice_index = 0; slice_index < slices; ++slice_index) {
            const Cpu64Memory::Slice slice { memory };
            for (std::size_t visit = 0; visit < hot_pages * repetitions; ++visit) {
                const auto hot = (visit * 13 + slice_index * 5) % hot_pages;
                checksum += read_word(memory, base + hot * 257 * page_size);
            }
        }
        const auto reads = slices * hot_pages * repetitions;
        const auto elapsed = std::chrono::duration<double, std::nano>(
            std::chrono::steady_clock::now() - start).count();
        const auto expected = (hot_pages * (hot_pages - 1) / 2 * 257 + hot_pages) *
            slices * repetitions;
        require(checksum == expected, "benchmark checksum");
        std::cout << kind << ", " << repetitions << " reads/page/slice, "
                  << elapsed / static_cast<double>(reads) << " ns/read, "
                  << reads << " reads\n";
    };

    // Direct reads normally leave the callback once their PTE is installed.
    measure_reads("private first callback", 1);
    for (std::size_t hot = 0; hot < hot_pages; ++hot) {
        const auto address = base + hot * 257 * page_size;
        const auto backing = reader.share_pages(address, page_size);
        require(backing && writer.map_page_backings(address, *backing, writable),
            "set up benchmark callback-only backing");
    }
    for (const auto repetitions : { 1U, 4U, 16U })
        measure_reads("external callback", repetitions);

    AddressSpace64 cow;
    require(cow.map(base, resident_pages * page_size, writable), "map benchmark COW pages");
    for (std::size_t page = 0; page < resident_pages; ++page)
        require(cow.write64(base + page * page_size, page), "populate COW benchmark page");
    const auto original = cow.clone();
    Cpu64Memory cow_memory { cow };
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t first = 0; first < resident_pages; first += hot_pages) {
        const Cpu64Memory::Slice slice { cow_memory };
        for (std::size_t page = first; page < first + hot_pages; ++page) {
            const auto address = base + page * page_size;
            require(read_word(cow_memory, address) == page, "read shared COW backing");
            write_word(cow_memory, address, page + 1);
            require(read_word(cow_memory, address) == page + 1, "read detached backing");
        }
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(
        std::chrono::steady_clock::now() - start).count();
    require(original->read64(base) == 0, "COW benchmark source changed");
    std::cout << "local COW read/write/read, " << elapsed / resident_pages
              << " ns/page, " << resident_pages << " pages\n";
}

} // namespace

int main(int argc, char** argv)
{
#if defined(__x86_64__) || defined(_M_X64)
    check_alignment_callbacks();
#endif
    check_unaligned_transfers();
    check_bulk_frame();
    check_bulk_memory();
    check_leaf_registry();
    if (const auto* cache = std::getenv("ILEMU_N51_DYLD_CACHE")) {
        check_platform_routines(cache);
        std::cout << "N51 platform memory routine differentials passed\n";
    }
    check_file_page_paths();
    check_vm_map_summary_cache();
    check_retained_pte_invalidation();
    check_retained_pte_native_read();
    check_retained_file_and_purgable_pages();
    check_retained_pte_shared_map_concurrency();
    check_private_pages();
    check_vfork_page_replacement();
    check_exclusive_writes();
    check_file_backed_pages();
    check_external_aliases();
    check_fork_shared_pages();
    check_retained_write_invalidation();
    check_fault_safe_state_flush();
    check_nzcv_raw_roundtrip();
    check_mixed_executable_write();
    check_multi_range_executable_invalidation();
    check_shared_executable_isolation();
    check_code_page_cache_permission_revocation();
    check_recent_page_promotion();
    check_recent_pages_outside_slice();
    check_copy_resident_rejects_lower_bound_miss();
    std::cout << "ARM64 memory callback checks passed\n";
    if (argc > 1 && std::string_view { argv[1] } == "--benchmark")
        run_benchmark();
}
