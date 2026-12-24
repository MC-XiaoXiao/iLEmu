// SPDX-License-Identifier: MPL-2.0
#include "../src/foundation/cpu64_memory.hpp"
#include "../src/runtime/arm64_slice_continuation.hpp"
#include "../src/runtime/arm64_execution_round.hpp"
#include "graphics/framebuffer_composition.hpp"
#include "../src/runtime/arm64_wait_index.hpp"
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <cpuid.h>

namespace {
using namespace ilemu;
using namespace Dynarmic::A64;
constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
constexpr auto page = AddressSpace64::page_size;
constexpr auto data = 16 * page;
constexpr auto pc = 32 * page;
constexpr auto serial = Cpu64Memory::Execution::Serial;

template<class T>
auto bytes(const T& value)
{
    return std::as_bytes(std::span { &value, 1 });
}

struct Probe final : UserCallbacks {
    AddressSpace64 space;
    Cpu64Memory memory { space };
    std::array<std::uint32_t, 44> code {};
    unsigned reads {}, writes {};
    Jit* jit {};
    bool abort_read {}, abort_write {};

    Probe()
    {
        assert(space.map(data, page, rw));
        assert(memory.read_table() && memory.write_table());
        // One instruction and a branch per block. Stop on the cycle budget
        // so the reservation survives between independently dispatched blocks.
        code.fill(0x14000001);
        for (unsigned i = 0; i < 10; ++i) {
            const auto order = (i & 1) << 15;
            const auto width = (i / 2) << 30;
            code[i * 4] = (i >= 8 ? 0xc87f0c22 : 0x085f7c22 | width) | order;
            code[i * 4 + 2] = (i >= 8 ? 0xc82418e5 : 0x08047ce5 | width) | order;
        }
        code[40] = 0xd5033f5f; // clrex
        code[42] = 0xc8007c21; // stxr w0, x1, [x1]
    }

    std::uint64_t CanUseSharedDomain(VAddr) const override { return 1; }
    std::optional<std::uint32_t> MemoryReadCode(VAddr address) override
    {
        return code.at((address - pc) / 4);
    }
    template<class T> T load(VAddr address)
    {
        ++reads;
        if (abort_read) {
            jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
            return {};
        }
        T result;
        assert(memory.read(address, std::as_writable_bytes(std::span { &result, 1 }), MemoryPermission::Read));
        return result;
    }
#define ACCESS(N, T) \
    T MemoryRead##N(VAddr a) override { return load<T>(a); } \
    void MemoryWrite##N(VAddr, T) override { std::abort(); } \
    bool MemoryWriteExclusive##N(VAddr a, T v, T old) override \
    { \
        ++writes; \
        if (abort_write) { \
            jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort); \
            return false; \
        } \
        return memory.write_exclusive(a, bytes(old), bytes(v)); \
    }
    ACCESS(8, std::uint8_t)
    ACCESS(16, std::uint16_t)
    ACCESS(32, std::uint32_t)
    ACCESS(64, std::uint64_t)
    ACCESS(128, Vector)
#undef ACCESS
    void InterpreterFallback(VAddr, std::size_t) override { std::abort(); }
    void ExceptionRaised(VAddr, Exception) override { std::abort(); }
    void CallSVC(std::uint32_t) override { std::abort(); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 2; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

UserConfig probe_config(Probe& p, std::shared_ptr<SharedImmutableCodeSlab> slab)
{
    UserConfig config {};
    config.callbacks = &p;
    config.shared_slab = slab;
    config.inline_page_table_exclusives = config.absolute_offset_page_table = true;
    config.check_halt_on_memory_access = true;
    config.page_table_address_space_bits = Cpu64Memory::address_bits;
    config.page_table = p.memory.write_table();
    config.read_page_table = p.memory.read_table();
    config.code_cache_size = 16 * 1024 * 1024;
    return config;
}

void monitored(std::shared_ptr<SharedImmutableCodeSlab> slab)
{
    Probe p;
    Dynarmic::ExclusiveMonitor monitor { 2 };
    auto config = probe_config(p, slab);
    config.global_monitor = &monitor;
    Jit jit(config);
    Cpu64Memory::Slice slice(p.memory, serial);
    assert(p.memory.write(data, bytes(3ULL)));
    jit.SetRegister(1, data);
    jit.SetRegister(7, data);
    jit.SetRegister(5, 4);
    jit.SetPC(pc + 24 * 4);
    assert(jit.Run() == Dynarmic::HaltReason {} && p.reads == 1);
    // A successful store by processor 1 invalidates processor 0's
    // reservation even if the bytes compare equal.
    monitor.ReadAndMark<std::uint64_t>(1, data, [] { return 3ULL; });
    assert(monitor.DoExclusiveOperation<std::uint64_t>(1, data, [](auto old) { return old == 3; }));
    jit.SetPC(pc + 26 * 4);
    assert(jit.Run() == Dynarmic::HaltReason {});
    assert(jit.GetRegister(4) == 1 && !p.writes);
}

void single_processor_guards()
{
    Probe p;
    Cpu64Memory::Slice slice(p.memory, serial);
    assert(p.memory.write(data, bytes(3ULL)));
    for (bool resolver : { false, true }) {
        Dynarmic::ExclusiveMonitor monitor { 1 };
        auto config = probe_config(p, {});
        config.global_monitor = &monitor;
        const bool active = false;
        if (resolver)
            monitor.SetAddressResolver([](void*, std::size_t, VAddr addr) noexcept { return addr; }, nullptr);
        else
            config.memory_execution_scope_active = &active;
        Jit jit(config);
        jit.SetRegister(1, data);
        jit.SetPC(pc + 24 * 4);
        p.reads = 0;
        assert(jit.Run() == Dynarmic::HaltReason {} && p.reads == 1);
    }
}

void exclusives(std::shared_ptr<SharedImmutableCodeSlab> slab)
{
    Probe p;
    Jit jit(probe_config(p, slab));
    p.jit = &jit;
    auto run = [&](unsigned word) {
        jit.SetPC(pc + 4 * word);
        const auto reason = jit.Run();
        assert(reason == ((p.abort_read || p.abort_write) ? Dynarmic::HaltReason::MemoryAbort : Dynarmic::HaltReason {}));
    };
#ifdef DYNARMIC_ENABLE_CPU_FEATURE_DETECTION
    unsigned eax, ebx, ecx, edx;
    const bool cx16 = __get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & bit_CMPXCHG16B);
#else
    constexpr bool cx16 = false;
#endif
    constexpr Vector old { 0x123456789abcdef0, 0xfedcba9876543210 };
    constexpr Vector next { 0x102030405060708, 0xaabbccdd11223344 };
    jit.SetRegister(5, next[0]);
    jit.SetRegister(6, next[1]);
    for (unsigned i = 0; i < 10; ++i) {
        const auto size = 1U << (i / 2);
        for (unsigned mode = 0; mode < 4; ++mode) {
            const auto address = data + (mode == 3 ? 1 : 0);
            assert(p.space.write(address, bytes(old)));
            auto child = mode == 1 ? p.space.clone() : nullptr;
            Cpu64Memory::Slice slice(p.memory, serial);
            if (child) {
                assert(p.load<Vector>(address) == old);
                assert(!p.memory.write_table()[data / page]);
            } else {
                assert(p.memory.write(address, bytes(old)));
            }
            if (mode == 2)
                p.memory.read_table()[data / page] = nullptr;
            p.reads = p.writes = 0;
            jit.SetRegister(1, address);
            jit.SetRegister(7, address);
            run(i * 4);
            assert(jit.GetRegister(2) == (old[0] & (~0ULL >> (64 - 8 * std::min(size, 8U)))));
            if (size == 16)
                assert(jit.GetRegister(3) == old[1]);
            run(i * 4 + 2);
            assert(jit.GetRegister(4) == 0);
            const bool unaligned = mode == 3 && size > 1;
            assert(p.reads == (mode == 2 || unaligned));
            assert(p.writes == (mode == 1 || unaligned || (size == 16 && !cx16)));
            const auto result = p.load<Vector>(address);
            assert(std::memcmp(&result, &next, size) == 0);
            if (child) {
                assert(child->read64(address) == old[0]);
                assert(p.memory.write_table()[data / page]);
                p.reads = p.writes = 0;
                run(i * 4);
                run(i * 4 + 2);
                assert(!jit.GetRegister(4) && !p.reads && (!p.writes || size == 16));
            }
        }
    }
    Cpu64Memory::Slice slice(p.memory, serial);
    jit.SetRegister(1, data);
    jit.SetRegister(7, data);
    for (bool slow : { false, true }) {
        assert(p.memory.write(data, bytes(old)));
        run(24);
        if (slow)
            p.memory.write_table()[data / page] = nullptr;
        p.writes = 0;
        run(42);
        assert(jit.GetRegister(0) == 0 && p.writes == slow);
        assert(p.load<std::uint64_t>(data) == data);
    }
    // Both PTEs point one byte into a real page. The guest address is
    // aligned, but CMPXCHG16B on this host address would fault.
    assert(p.memory.write(data + 1, bytes(old)));
    auto& read = p.memory.read_table()[data / page];
    auto& write = p.memory.write_table()[data / page];
    auto* original = write;
    assert(original && original == read);
    read = write = reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(original) + 1);
    p.writes = 0;
    run(32);
    run(34);
    assert(p.writes == 1 && jit.GetRegister(4) == 0);
    read = write = original;
    assert(p.load<Vector>(data + 1) == next);

    // Out-of-range addresses must reach the callback without indexing
    // the table, and a faulting store must consume the reservation.
    jit.SetRegister(1, data + (1ULL << Cpu64Memory::address_bits));
    p.abort_read = true;
    run(24);
    p.abort_read = false;
    jit.SetRegister(1, data);
    run(24);
    p.memory.write_table()[data / page] = nullptr;
    p.abort_write = true;
    run(26);
    p.abort_write = false;
    run(26);
    assert(jit.GetRegister(4) == 1);
    for (unsigned mode = 0; mode < 5; ++mode) {
        assert(p.memory.write(data, bytes(old)));
        run(24);
        switch (mode) {
        case 0: jit.SetRegister(7, data + 8); break;
        case 1: run(40); break;
        case 2: jit.ClearExclusiveState(); break;
        case 3: assert(p.memory.write(data + 3, bytes(std::byte { 42 }))); break;
        case 4:
            p.memory.read_table()[data / page] = nullptr;
            p.abort_read = true;
            run(24);
            p.abort_read = false;
            break;
        }
        run(26);
        assert(jit.GetRegister(4) == 1);
        jit.SetRegister(7, data);
        run(26);
        assert(jit.GetRegister(4) == 1);
    }
}

void shared_file_growth()
{
    char path[] = "/tmp/ilemu-wave6c-XXXXXX";
    const int fd = ::mkstemp(path);
    assert(fd >= 0 && ::ftruncate(fd, 1) == 0);
    AddressSpace64 space;
    Cpu64Memory mem(space);
    assert(space.map_file(data, AddressSpace64::user_page_size, rw, path, 0,
        AddressSpace64::MappingMode::Exclusive, fd, {}, {},
        std::make_shared<GuestFileGenerationRegistry>()));
    assert(::unlink(path) == 0);
    std::array<std::byte, 1> buffer {};
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(mem.read(data + page, buffer, MemoryPermission::Read));
        assert(buffer[0] == std::byte {} && !mem.read_table()[data / page + 1]);
    }
    assert(::pwrite(fd, "X", 1, page) == 1);
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(mem.read(data + page, buffer, MemoryPermission::Read));
        assert(buffer[0] == std::byte { 'X' });
    }
    assert(::close(fd) == 0);
}

void retention()
{
    AddressSpace64 space;
    Cpu64Memory mem(space);
    assert(space.map(data, 4 * page, rw));
    constexpr auto idx = data / page;
    auto read = [&](std::uint64_t addr) {
        std::uint64_t value;
        assert(mem.read(addr, std::as_writable_bytes(std::span { &value, 1 }), MemoryPermission::Read));
        return value;
    };
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(read(data) == 0 && mem.read_table()[idx] && !mem.write_table()[idx]);
        assert(mem.write(data, bytes(31ULL)) && read(data) == 31);
        assert(read(data + page) == 0 && read(data + page * 2) == 0);
    }
    assert(space.write64(data + page, 44));
    assert(space.unmap(data + page * 2, page));
    auto child = space.clone();
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(mem.read_table()[idx] && !mem.write_table()[idx]);
        assert(!mem.read_table()[idx + 1] && !mem.read_table()[idx + 2]);
        assert(read(data + page) == 44 && read(data) == 31);
    }
    assert(space.write64(data, 55));
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(!mem.read_table()[idx] && mem.read_table()[idx + 1]);
        assert(read(data) == 55);
    }
    assert(child->read64(data) == 31);
    for (unsigned i = 0; i < 70; ++i)
        assert(space.protect(data, page, MemoryPermission::None));
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(!mem.read_table()[idx] && !mem.read_table()[idx + 1]);
        assert(read(data + page) == 44);
    }
    assert(space.protect(data, page, rw));
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(mem.read_table()[idx + 1] && read(data) == 55);
    }
    assert(space.protect(data, page, MemoryPermission::None));
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(!mem.read_table()[idx] && mem.read_table()[idx + 1]);
    }
    auto object = std::make_shared<VmPurgableObject>();
    assert(space.map(data, page, rw, AddressSpace64::MappingMode::Replace, {}, object));
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(read(data) == 0);
        assert(mem.write(data, bytes(77ULL)));
    }
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(mem.read_table()[idx] && mem.write_table()[idx]);
    }
    using namespace vm_purgable;
    assert(object->control(set_state, empty));
    {
        Cpu64Memory::Slice slice(mem, serial);
        assert(!mem.read_table()[idx] && !mem.write_table()[idx]);
        assert(read(data) == 0 && !mem.write_table()[idx]);
        assert(mem.write(data, bytes(99ULL)));
    }
    assert(object->control(set_state, volatile_memory) == empty);
    assert(object->control(get_state, 0) == volatile_memory);
}

void wakes()
{
    using Index = runtime_detail::Arm64WaitIndex;
    using M = Arm64WakeMask;
    Arm64WaitSources::Generation queues;
    Index index;
    Arm64WaitSources a, b;
    a.guest_io = a.host = true;
    queues.add_dependency(a.ports, 1);
    queues.add_dependency(b.ports, 2);
    std::vector<Index::Wake> batch;
    auto collect = [&](std::uint64_t io = 1, bool host = false) {
        batch.clear();
        index.collect({ io, queues.snapshot() }, queues, host, batch);
    };
    const auto before = queues.snapshot();
    for (unsigned i = 0; i < 256; ++i)
        queues.note_enqueue(i % 128);
    std::array<std::uint16_t, 256> buckets;
    std::size_t count;
    assert(queues.collect_changed_buckets_since(before, buckets, count) && count == 128);
    for (unsigned i = 0; i < count; ++i)
        assert(buckets[i] == i);
    index.update(11, a, {});
    index.update(22, b, {});
    collect();
    assert(batch.size() == 2);
    queues.note_enqueue(1);
    collect(2, true);
    assert(batch.size() == 1 && batch[0].pid == 11 && batch[0].mask == (M::Mach | M::Io | M::Host));
    index.update(11, {}, {});
    queues.note_enqueue(1);
    collect(2);
    assert(batch.empty());
    index.update(11, b, {});
    collect(2);
    queues.note_enqueue(1);
    collect(2);
    assert(batch.empty());
    queues.note_enqueue(2);
    collect(2);
    assert(batch.size() == 2);
    queues.note_topology_change();
    collect(2);
    assert(batch.size() == 2);
    for (int i = 0; i < 257; ++i)
        queues.note_enqueue(1);
    collect(2);
    assert(batch.empty());
    // A matching event at the overwritten end and a topology invalidation
    // must both survive wrap. Send waiters are global on every change.
    index.update(33, { .mach_send = true }, {});
    collect(2);
    for (const unsigned change : { 1U, 2U, 0U }) {
        if (change)
            queues.note_enqueue(change);
        else
            queues.note_topology_change();
        for (int i = 0; i < 257; ++i)
            queues.note_enqueue(1);
        collect(2);
        assert(batch.size() == (change == 1 ? 1U : 3U));
        assert(batch.front().pid == 33);
        for (const auto& wake : batch)
            assert(wake.mask == M::Mach);
    }
    index.update(33, {}, {});

    // Reuse scratch slots across a large batch, a smaller batch, and a
    // differently ordered batch with overlapping categories.
    for (unsigned pid = 100; pid < 356; ++pid)
        index.update(pid, a, {});
    collect(2);
    assert(batch.size() == 256);
    queues.note_enqueue(2);
    collect(2);
    assert(batch.size() == 2);
    queues.note_enqueue(1);
    collect(3, true);
    assert(batch.size() == 256);
    for (unsigned i = 0; i < batch.size(); ++i)
        assert(batch[i].pid == 100 + i && batch[i].mask == (M::Mach | M::Io | M::Host));
}
} // namespace

static void check_vm_summary()
{
    AddressSpace64 space;
    assert(space.map(data, 2 * page, rw | MemoryPermission::Execute));
    assert(space.protect(data, page, rw));
    const auto edge = data + page - 4;
    assert(space.bulk_memset_user(edge, 0x55, 4));
    assert(space.accessible(edge, 8, rw));
    assert(!space.bulk_memset_user(edge, 0xaa, 8));
    assert(space.read32(edge) == 0x55555555);
    assert(space.protect(data + page, page, MemoryPermission::Read));
    assert(!space.accessible(edge, 8, rw));
    assert(space.accessible(edge, 8, MemoryPermission::Read));
    assert(!space.accessible(UINT64_MAX - 1, 4, MemoryPermission::Read));
    VmMap64 map;
    map.map_or(data, data + 2 * page, rw);
    assert(!map.accessible(data, data, rw));
    assert(map.accessible(data, data + 2 * page, rw));
    assert(map.accessible(data + 8, data + page + 8, MemoryPermission::Write));
    assert(map.protect(data + page, data + 2 * page, MemoryPermission::Read).error ==
        VmMap64::ProtectionError::None);
    assert(!map.accessible(data + page, data + page + 8, MemoryPermission::Write));
    assert(map.accessible(data, data + 2 * page, MemoryPermission::Read));
    assert(!map.accessible(data, data + 2 * page, MemoryPermission::Write));
    assert(map.accessible(data, data + page, rw));
    map.unmap(data, data + page);
    assert(!map.accessible(data, data + 8, MemoryPermission::Read));
    assert(map.accessible(data + page, data + 2 * page, MemoryPermission::Read));

    // More mappings than slots, including two different sub-page spans
    // with the same index. Neither collisions nor the MRU may bridge a hole.
    for (unsigned i = 0; i < 128; ++i) {
        const auto start = pc + i * 64 * page;
        map.map_or(start, start + 64, rw);
        map.map_or(start + 128, start + 3 * page, MemoryPermission::Read);
    }
    for (unsigned i = 0; i < 256; ++i) {
        const auto start = pc + (i * 71 % 128) * 64 * page;
        assert(map.region_summary_at(start)->permissions == rw);
        assert(!map.region_summary_at(start + 64));
        assert(map.region_summary_at(start + 128)->permissions == MemoryPermission::Read);
        assert(!map.accessible(start + page, start + 2 * page, MemoryPermission::Write));
        assert(map.region_summary_at(start)->end == start + 64);
    }
    auto copy = map;
    map.clear();
    assert(!map.region_summary_at(pc) && copy.region_summary_at(pc)->permissions == rw);
}

static void check_round_preemption()
{
    using namespace ilemu::runtime_detail;
    XnuScheduler scheduler { 100000, 10000, 2 };
    const XnuThreadId leader { 1, 0 }, running { 2, 0 }, peer { 3, 0 };
    assert(scheduler.register_thread(leader, 50) && scheduler.register_thread(running, 40));
    Arm64ExecutionRound round { scheduler };
    const auto lanes = round.select({}, 200000, arm64_run_quantum(true));
    assert(lanes.size() == 2 && lanes[0].thread == leader && lanes[1].thread == running);
    assert(!scheduler.should_yield(running));
    assert(scheduler.complete_slice(leader, 100, XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred));
    assert(scheduler.info(leader)->remaining_quantum == 99900);
    assert(scheduler.preemption_for(running, 1) == XnuPreemption::Preempt);
    bool equal = true;
    const auto poll = [&] { return scheduler.preemption_for(running, 1, lanes.first(1), &equal); };
    assert(poll() == XnuPreemption::None && !equal);
    assert(scheduler.register_thread(peer, 30));
    assert(scheduler.should_yield(running)); // Explicit guest yield still sees queued work.
    const auto run = [&] {
        return run_arm64_slice(arm64_run_quantum(true), 0, [](auto ticks, auto) {
            return Cpu64RunResult { Dynarmic::HaltReason {}, ticks, {}, {}, {} };
        }, [](auto) { return false; }, [&] { return poll() == XnuPreemption::None && !equal; });
    };
    assert(run().ticks == 4 * arm64_poll_quantum);
    assert(scheduler.set_base_priority(peer, 40));
    assert(poll() == XnuPreemption::None && equal);
    assert(run().ticks == arm64_poll_quantum);
    assert(scheduler.set_base_priority(peer, 45));
    assert(poll() == XnuPreemption::Preempt);
    assert(scheduler.bind_thread(peer, 0) && poll() == XnuPreemption::None && !equal);
    assert(scheduler.bind_thread(peer, 1) && poll() == XnuPreemption::Preempt);
    assert(scheduler.set_realtime(peer, 1300000, 130000, 650000, false));
    assert(poll() == XnuPreemption::Urgent);
    assert(scheduler.remove_thread(peer));
    // A second dispatch is a different runnable generation.
    assert(scheduler.choose_next(0)->thread == leader);
    assert(scheduler.complete_slice(leader, 1, XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred));
    assert(poll() == XnuPreemption::Preempt);
}

static void check_realtime_and_rotation()
{
    using namespace ilemu::runtime_detail;
    const XnuThreadId leader { 1, 0 }, follower { 2, 0 };
    // Force the first lane even when its deadline is later. An ordinary
    // continuation may be filtered, but realtime deadlines must still win.
    for (const auto deadline : { 0U, 400000U, 800000U }) {
        XnuScheduler scheduler { 100000, 10000, 2 };
        assert(scheduler.register_thread(leader) && scheduler.register_thread(follower));
        assert(scheduler.set_realtime(leader, 1300000, 130000, 650000, false));
        if (deadline)
            assert(scheduler.set_realtime(follower, 1300000, 130000, deadline, false));
        Arm64ExecutionRound round { scheduler };
        const auto lanes = round.select(leader, 200000, arm64_run_quantum(true));
        assert(lanes.size() == 2 && lanes[0].thread == leader && lanes[1].thread == follower);
        assert(scheduler.complete_slice(leader, 100, XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred));
        const auto expected = deadline == 400000 ? XnuPreemption::None : XnuPreemption::Urgent;
        assert(scheduler.preemption_for(follower, 1, lanes.first(1)) == expected);
    }

    // Internal budget stops preserve the remaining quantum. Expiry rotates
    // the FIFO even though neither thread issued an explicit guest yield.
    XnuScheduler scheduler { 2 * arm64_poll_quantum, 100000, 1 };
    assert(scheduler.register_thread(leader) && scheduler.register_thread(follower));
    // Fixed priorities isolate FIFO rotation from usage-based demotion.
    assert(scheduler.set_timeshare(leader, false) && scheduler.set_timeshare(follower, false));
    Arm64ExecutionRound round { scheduler };
    for (unsigned i = 0; i < 4; ++i) {
        const auto lanes = round.select({}, 100000, arm64_run_quantum(true));
        assert(lanes.size() == 1 && lanes.front().thread == (i < 2 ? leader : follower));
        const auto& lane = lanes.front();
        assert(lane.tick_budget == (2 - i % 2) * arm64_poll_quantum);
        bool equal = false;
        assert(scheduler.preemption_for(lane.thread, 0, {}, &equal) == XnuPreemption::None && equal);
        assert(scheduler.complete_slice(lane.thread, arm64_poll_quantum,
            XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred));
    }
    assert(round.select({}, 100000, arm64_run_quantum(true)).front().thread == leader);
}

static void check_blend()
{
    constexpr DisplayGeometry size { 256, 5 };
    const FramebufferRectangle full { 0, 0, 256, 5 };
    std::vector<std::uint32_t> input(size.pixel_count()), initial(input.size());
    for (unsigned i = 0; i < input.size(); ++i) {
        initial[i] = 0x9e3779b9U * (i + 7);
        input[i] = i < 256 ? 0 : i < 512 ? 0xff000000U | i :
            ((i & 255U) << 24) | ((i * 0x123457U) & 0xffffffU);
    }
    for (const auto dst : { full, FramebufferRectangle { -11, 0, 256, 5 },
             FramebufferRectangle { 3.25F, 0, 127.5F, 5 },
             FramebufferRectangle { 0.5F, 0.5F, 254, 3 },
             FramebufferRectangle { -0.5F, -0.5F, 256, 5 },
             FramebufferRectangle { 255.5F, 4.5F, 1, 1 },
             FramebufferRectangle { -17.51F, 1.49F, 270.01F, 3.01F } }) {
        auto src = input, actual = initial, expected = initial;
        blend_framebuffer_layer(actual, size, src, size, full, dst);
        // Independent scalar reference. Rounded destination edges decide
        // coverage, even when a final pixel center maps exactly to 1.0.
        const auto edge = [](double v) { return std::floor(v + 0.5); };
        for (unsigned y = 0; y < size.height; ++y) {
            for (unsigned x = 0; x < size.width; ++x) {
                if (x < edge(dst.x) || x >= edge(double(dst.x) + dst.width) ||
                    y < edge(dst.y) || y >= edge(double(dst.y) + dst.height))
                    continue;
                const auto u = (static_cast<float>(x) + 0.5F - dst.x) / dst.width;
                const auto v = (static_cast<float>(y) + 0.5F - dst.y) / dst.height;
                const auto sx = std::min(size.width - 1, static_cast<unsigned>(u * size.width));
                const auto sy = std::min(size.height - 1, static_cast<unsigned>(v * size.height));
                const auto fg = input[sy * size.width + sx];
                auto& out = expected[y * size.width + x];
                const auto bg = out;
                out = 0;
                for (unsigned shift = 0; shift < 32; shift += 8)
                    out |= std::min(255U, ((fg >> shift) & 255U) +
                        (((bg >> shift) & 255U) * (255U - (fg >> 24)) + 127U) / 255U) << shift;
            }
        }
        assert(actual == expected);
    }
    for (bool opaque : { true, false }) {
        auto alias = input;
        if (opaque)
            for (auto& pixel : alias)
                pixel |= 0xff000000U;
        auto expected = alias, independent = alias;
        blend_framebuffer_layer(expected, size, independent, size, full, full);
        blend_framebuffer_layer(alias, size, alias, size, full, full);
        assert(alias == expected);
    }
    for (auto empty : { DisplayGeometry { 0, 5 }, DisplayGeometry { 256, 0 } }) {
        std::vector<std::uint32_t> src;
        auto actual = initial;
        blend_framebuffer_layer(actual, size, src, empty, full, full);
        assert(actual == initial);
    }
}

static void check_page_predecessor()
{
    AddressSpace64 space;
    // Force a direct-map collision with the middle page, then alternate
    // between a resident successor, a hole and a replacement mapping.
    constexpr auto middle = data + page;
    constexpr auto alias = ((middle / page) ^ 8193U) * page;
    assert(space.map(data, 3 * page, rw) && space.map(alias, page, rw));
    assert(space.write32(data, 1) && space.write32(middle, 2) &&
        space.write32(middle + page, 3) && space.write32(alias, 4));
    assert(space.read32(data) == 1 && space.read32(middle) == 2);
    assert(space.unmap(middle, page) && space.map(middle, page, rw));
    assert(space.read32(middle) == 0 && space.read32(middle + page) == 3);
    assert(space.write32(middle, 5) && space.read32(alias) == 4);
    assert(space.unmap(data, page) && space.read32(middle) == 5);
}

static void check_slice_boundaries()
{
    using namespace ilemu::runtime_detail;
    Arm64State state {};
    for (const auto number : { 20U, 24U, 25U, 39U, 43U, 47U, 116U, 180U, 372U }) {
        state.x[16] = number;
        assert(arm64_slice_local_syscall(state));
        state.x[16] = 0;
        state.x[0] = number;
        assert(arm64_slice_local_syscall(state));
    }
    for (const auto number : { -31, -32, -3, 3, 93, 363, 368, 369 }) {
        state.x[16] = static_cast<std::uint64_t>(number);
        assert(arm64_slice_local_syscall(state) == (number == -3));
        state.x[0] = state.x[16];
        state.x[16] = 0;
        assert(!arm64_slice_local_syscall(state));
    }
    state.x[16] = 0x80000000U;
    for (unsigned op = 0; op <= 4; ++op) {
        state.x[3] = op;
        assert(arm64_slice_local_syscall(state) == (op >= 1 && op <= 3));
    }
    unsigned runs {}, calls {};
    using Halt = Dynarmic::HaltReason;
    const auto result = run_arm64_slice(6, UINT64_MAX - 1,
        [&](std::uint64_t budget, std::uint64_t origin) {
            assert(budget == 6 - runs * 3 && origin == UINT64_MAX - (runs == 0));
            ++runs;
            return Cpu64RunResult { Halt::UserDefined1, 3, 0x80, {}, {} };
        }, [&](unsigned svc) { ++calls; return svc == 0x80; });
    assert(result.ticks == 6 && runs == 2 && calls == 1);
    static_assert(arm64_run_quantum(false) == 16'384);
    static_assert(arm64_run_quantum(true) > arm64_poll_quantum);
    using Guard = Arm64GuardExit;
    const auto test_guard = [](bool wake, bool stop, bool waiter, bool changed, bool preempt, bool expired) {
        return arm64_slice_guard(wake, stop, waiter, [&] { return changed; },
            [&] { return preempt; }, [&] { return expired; });
    };
    assert(test_guard(true, true, true, true, true, true) == Guard::Wake);
    assert(test_guard(false, true, true, true, true, true) == Guard::Stop);
    assert(test_guard(false, false, true, true, true, true) == Guard::Graphics);
    assert(test_guard(false, false, false, true, true, true) == Guard::Preemption);
    assert(test_guard(false, false, true, false, false, true) == Guard::Deadline);
    assert(test_guard(false, false, false, true, false, false) == Guard::None);
    {
        std::uint64_t observed = 7, epoch = 8;
        unsigned probes = 0;
        std::array<bool, 3> ready {};
        const auto graphics = [&] {
            return arm64_graphics_may_progress(observed, epoch, std::array { 0U, 1U, 2U },
                [&](unsigned task) { ++probes; return ready[task]; });
        };
        const auto guard = [&](bool stop, bool waiter, bool preempt) {
            return arm64_slice_guard(false, stop, waiter, graphics,
                [&] { return preempt; }, [] { return true; });
        };
        assert(guard(true, true, true) == Guard::Stop && !probes);
        assert(guard(false, false, true) == Guard::Preemption && !probes);
        assert(guard(false, true, true) == Guard::Preemption && probes == 3 && observed == 8);
        assert(guard(false, true, false) == Guard::Deadline && probes == 3);
        ++epoch;
        ready[1] = true;
        assert(guard(false, true, true) == Guard::Graphics && probes == 5 && observed == 8);
    }
    for (const auto limit : { arm64_run_quantum(false), arm64_run_quantum(true),
             2 * arm64_poll_quantum + 7 }) {
        std::uint64_t consumed = 0;
        unsigned polls = 0;
        const auto batched = run_arm64_slice(limit, 17,
            [&](auto budget, auto origin) {
                assert(origin == 17 + consumed && budget <= arm64_poll_quantum);
                consumed += budget;
                return Cpu64RunResult { Halt {}, budget, {}, {}, {} };
            }, [](auto) { std::abort(); return false; }, [&] { ++polls; return true; });
        assert(batched.ticks == limit && consumed == limit && polls == (limit - 1) / arm64_poll_quantum);
    }
    {
        unsigned polls = 0;
        const auto overshoot = run_arm64_slice(3 * arm64_poll_quantum, 0,
            [&](auto budget, auto) {
                assert(budget == arm64_poll_quantum - (polls ? 7 : 0));
                return Cpu64RunResult { Halt {}, budget + (polls ? 0U : 7U), {}, {}, {} };
            }, [](auto) { return false; }, [&] { return ++polls < 2; });
        assert(polls == 2 && overshoot.ticks == 2 * arm64_poll_quantum);
    }
    for (bool trap_on_boundary : { false, true }) {
        unsigned polls = 0, handled = 0;
        std::uint64_t consumed = 0;
        const auto mixed = run_arm64_slice(arm64_run_quantum(true), 9,
            [&](auto budget, auto origin) {
                assert(origin == consumed + 9);
                assert(budget == arm64_poll_quantum - consumed % arm64_poll_quantum);
                const bool trap = budget > 4096 || trap_on_boundary;
                const auto cost = std::min<std::uint64_t>(4096, budget);
                consumed += cost;
                return trap ? Cpu64RunResult { Halt::UserDefined1, cost, 0x80, {}, {} }
                            : Cpu64RunResult { Halt {}, cost, {}, {}, {} };
            }, [&](auto) { ++handled; return true; }, [&] {
                assert(consumed == arm64_poll_quantum * ++polls);
                return polls < 2;
            });
        assert(polls == 2 && mixed.ticks == 2 * arm64_poll_quantum);
        assert(mixed.stop.svc.has_value() == trap_on_boundary);
        assert(handled == (trap_on_boundary ? 7U : 6U));
    }
    for (unsigned i = 0; i < 5; ++i) {
        Cpu64RunResult stop { Halt {}, arm64_poll_quantum, {}, {}, {} };
        if (i == 0) stop.reason = Halt::UserDefined2;
        if (i == 1) --stop.ticks_consumed;
        if (i == 2) stop.fault.emplace();
        if (i == 3) stop.exception.emplace();
        unsigned checks = 0;
        const auto stopped = run_arm64_slice(arm64_run_quantum(true), 0, [&](auto, auto) { return stop; },
            [](auto) { return false; }, [&] { ++checks; return false; });
        assert(stopped.ticks == stop.ticks_consumed && checks == (i == 4));
    }
    calls = 0;
    const auto leaves = run_arm64_slice(arm64_run_quantum(true), 0, [](auto, auto) {
        return Cpu64RunResult { Halt::UserDefined1, 1, 0x80, {}, {} };
    }, [&](auto) { return calls++ < maximum_slice_local_calls; });
    assert(leaves.ticks == maximum_slice_local_calls + 1 && calls == leaves.ticks && calls > 32);
    for (unsigned i = 0; i < 5; ++i) {
        Cpu64RunResult stop { Halt::UserDefined1, 1, 0x80, {}, {} };
        if (i == 0) stop.reason |= Halt::MemoryAbort;
        if (i == 1) stop.ticks_consumed = 0;
        if (i == 2) stop.fault.emplace();
        if (i == 3) stop.exception.emplace();
        const auto stopped = run_arm64_slice(3, 0, [&](auto, auto) { return stop; },
            [&](auto) { assert(i == 4); return false; });
        assert(stopped.ticks == stop.ticks_consumed && stopped.stop.svc == 0x80);
    }
}

static void check_resident_reads()
{
    AddressSpace64 space;
    const auto object = std::make_shared<VmPurgableObject>();
    assert(space.map(data, 2 * page, rw));
    assert(space.map(pc, 2 * page, rw, AddressSpace64::MappingMode::Exclusive, {}, object));
    const std::array text { 'a', 'b', 'c', '\0' };
    for (auto base : { data, pc }) {
        assert(space.write(base + page - 2, bytes(text)));
        for (unsigned i = 0; i < 3; ++i) {
            assert(space.read_c_string(base + page - 2, 4) == "abc");
            assert(!space.read_c_string(base + page - 2, 3));
            assert(space.read32(base + page - 2) == 0x00636261U);
        }
    }
    using namespace vm_purgable;
    assert(space.task_memory_usage().footprint_bytes == 4 * page);
    assert(object->control(set_state, volatile_memory) == nonvolatile);
    const std::array<const AddressSpace64*, 2> spaces { &space, &space };
    auto categories = AddressSpace64::resident_page_categories(spaces);
    assert(categories.total == 4 && categories.purgeable == 2);
    assert(space.task_memory_usage().footprint_bytes == 2 * page);
    assert(object->control(set_state, nonvolatile) == volatile_memory);
    assert(space.task_memory_usage().footprint_bytes == 4 * page);
    assert(space.unmap(data + page, page));
    assert(!space.read_c_string(data + page - 2, 4));
    assert(space.map(data + page, page, rw));
    assert(space.read_c_string(data + page - 2, 4) == "ab");
}

int main()
{
    check_vm_summary();
    check_slice_boundaries();
    check_round_preemption();
    check_realtime_and_rotation();
    check_blend();
    check_page_predecessor();
    check_resident_reads();
    wakes();
    retention();
    shared_file_growth();
    monitored({});
    single_processor_guards();
    exclusives({});
    auto slab = std::make_shared<SharedImmutableCodeSlab>();
    assert(slab->RegisterDomain(1, pc, pc + page));
    exclusives(slab);
    const auto cold = slab->GetStats();
    assert(cold.blocks_emitted >= 21);
    exclusives(slab);
    assert(slab->GetStats().hits > cold.hits);
    monitored(slab); // Must reject the warmed inline code shape.
    auto filtered = std::make_shared<SharedImmutableCodeSlab>();
    assert(filtered->RegisterDomain(1, pc, pc + page));
    monitored(filtered);
    assert(filtered->GetStats().blocks_emitted >= 2);
}
