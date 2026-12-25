// SPDX-License-Identifier: MPL-2.0
#include "arm64_gles_bridge.hpp"
#include "arm64_host_gles.hpp"
#include "arm64_vertex_packing.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/arm64_perf_events.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "kernel/arm64_shared_region.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/vm_map.hpp"
#include "foundation/vm_purgable.hpp"

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/backend/x64/a64_emit_x64.h>
#include <dynarmic/backend/x64/block_of_code.h>
#include <dynarmic/frontend/A64/translate/a64_translate.h>
#include <dynarmic/ir/basic_block.h>

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <numeric>
#include <semaphore>
#include <thread>
#include <unistd.h>

using namespace ilemu;
using ilemu::runtime_detail::Arm64GlesBridge;

namespace {
constexpr auto page = AddressSpace64::page_size;
constexpr std::uint64_t base = 0x1'8000'0000;
constexpr std::uint64_t data = 0x30000;
constexpr std::uint64_t app = 0x50000;
constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
constexpr auto svc7 = 0xd40000e1U;
constexpr auto svc8 = 0xd4000101U;
constexpr auto svc9 = 0xd4000121U;

void map_code(AddressSpace64& memory, bool different = false)
{
    std::array<std::uint32_t, 2 * page / 4> words {
        0xd53bd043, 0xd53bd064, 0xd51bd045, // mrs x3,tpidr_el0 / mrs x4,tpidrro_el0 / msr tpidr_el0,x5
        0xf90003e3, 0xf94003e6,             // str x3,[sp] / ldr x6,[sp]
        0xc85f7c27, 0x910004e7, 0xc8087c27, // ldxr x7,[x1] / add x7,x7,#1 / stxr w8,x7,[x1]
        0x14000008,                         // b +32
    };
    words[16] = 0xd63f0040; // blr x2 (private)
    words[17] = 0x14000000U | (page / 4 - 17); // b second page
    words[page / 4] = different ? 0xd2800420 : 0xd2800160; // mov x0,#33 or #11
    words[page / 4 + 1] = svc7;
    words[32] = 0xd503201f; // nop, fall through to late override
    words[33] = 0x91000529; // add x9,x9,#1
    words[34] = svc7;
    words[40] = 0x14000004; // b to early override
    words[44] = 0x91000529;
    words[45] = svc7;
    words[48] = 0x17fffff1; // b to late override
    words[52] = 0xd61f0140; // br x10
    words[56] = 0x14000000U | (3 * page / 4 - 56); // b to another domain
    words[60] = 0xc85f7c27; // ldxr x7,[x1]
    words[61] = 0x14000001; // b +4, yield on cycle budget (SVC clears reservations)
    words[62] = 0xc8087c27; // stxr w8,x7,[x1]
    words[63] = svc8;
    // Forty distinct BL sites wrap the A64 return stack. Pause at the
    // innermost call so a test can invalidate a live return descriptor.
    for (unsigned i = 0; i < 40; ++i) {
        auto* code = words.data() + 256 + i * 5;
        code[0] = 0xa9bf7bfd; // stp x29,x30,[sp,#-16]!
        code[1] = 0x94000004; // bl next
        code[2] = 0x91000400; // add x0,x0,#1
        code[3] = 0xa8c17bfd; // ldp x29,x30,[sp],#16
        code[4] = i ? 0xd65f03c0 : svc7;
    }
    words[456] = svc9;
    words[457] = 0xd65f03c0;
    words.back() = 0xd503201f; // fall through to private page

    auto path = (std::filesystem::temp_directory_path() / "ilemu-slab-XXXXXX").string();
    const int fd = mkstemp(path.data());
    assert(fd >= 0);
    const auto bytes = std::as_bytes(std::span { words });
    assert(::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    const auto generation = file_descriptor_generation(fd);
    assert(generation);
    auto view = ImmutableFileView::open(path, *generation, sha256(bytes), bytes.size());
    assert(view);
    auto verified = std::make_shared<const GuestVerifiedCodeFile>(
        GuestVerifiedCodeFile { view, 0, bytes.size() });
    assert(memory.map_file(base, bytes.size(), rx, path, 0,
        AddressSpace64::MappingMode::Exclusive, fd, {}, verified));
    AddressSpace64 partial;
    auto prefix = std::make_shared<const GuestVerifiedCodeFile>(
        GuestVerifiedCodeFile { view, 0, page + 7 });
    assert(partial.map_file(base, bytes.size(), rx, path, 0,
        AddressSpace64::MappingMode::Exclusive, fd, {}, prefix));
    const auto regions = partial.immutable_code_regions();
    assert(regions.size() == 1 && regions.front().end == base + page + 4);
    ::close(fd);
    std::filesystem::remove(path);
    assert(memory.immutable_code_regions().size() == 1);
}

void prepare(AddressSpace64& memory, unsigned id)
{
    assert(memory.map(data, page, rw));
    assert(memory.write64(data, id));
    assert(memory.map(app, page, rw));
    assert(memory.write32(app, id == 1 ? 0xd28009a9 : 0xd2800b09)); // mov x9,#77 or #88
    assert(memory.write32(app + 4, 0xd65f03c0)); // ret
    assert(memory.protect(app, page, rx));
}

void run(Cpu64& cpu, std::uint64_t pc, unsigned svc)
{
    cpu.state().pc = pc;
    const auto result = cpu.run(100);
    assert(!result.fault && !result.exception && result.svc == svc);
}

void check_region_cache()
{
    VmMap64 map;
    for (unsigned i = 0; i < 12; ++i)
        map.map_or(base + i * 32 * page, base + (i * 32 + 16) * page, rw);
    for (unsigned j = 0; j < 16; ++j)
        for (unsigned i = 0; i < 8; ++i)
            assert(map.region_summary_at(base + (i * 32 + j) * page)->permissions == rw);
    const auto mid = base + page;
    assert(map.protect(mid, mid + page, MemoryPermission::Read).error ==
        VmMap64::ProtectionError::None);
    assert(map.region_summary_at(mid)->permissions == MemoryPermission::Read);
    map.map_or(mid, mid + page, MemoryPermission::Write);
    assert(map.region_summary_at(mid)->permissions == rw);
    assert(map.inherit(mid, mid + page, VmInheritance::Share));
    assert(map.region_summary_at(mid)->end == mid + page);
    assert(map.region_at_or_after(mid)->inheritance == VmInheritance::Share);
    map.unmap(mid, mid + page);
    assert(!map.region_summary_at(mid) && map.region_summary_at(base)->end == mid);
    map.map_or(data, data + page, rw, {}, std::make_shared<VmPurgableObject>());
    assert(map.region_summary_at(data)->purgable);
    const auto empty = [](const VmMap64& source) {
        assert(!source.region_count() && !source.has_purgable_regions());
        assert(!source.region_summary_at(data) && !source.region_summary_at(base));
        assert(!source.accessible(base, base + 1, MemoryPermission::Read));
        assert(!source.overlaps(data, data + page));
    };
    VmMap64 moved(std::move(map));
    empty(map);
    assert(moved.has_purgable_regions() && moved.region_summary_at(data)->purgable);
    map.map_or(app, app + page, rx);
    assert(map.region_summary_at(app));
    map = std::move(moved);
    empty(moved);
    assert(!map.region_summary_at(app) && map.region_summary_at(base));
    auto* alias = &map;
    map = std::move(*alias);
    assert(map.has_purgable_regions() && map.region_summary_at(data)->purgable);
    map.clear();
    empty(map);
}

void check_range_reservation()
{
    using Ranges = Dynarmic::Backend::BlockRangeInformation<u64>;
    for (unsigned reserve : { 0U, 49152U }) {
        Ranges ranges(reserve);
        const auto initial = ranges.DescriptorCapacity();
        assert(initial >= reserve);
        for (unsigned i = 0; i < 256; ++i) {
            const auto pc = base + 4 * i;
            ranges.AddRange(boost::icl::discrete_interval<u64>::closed(pc, pc + 3),
                Dynarmic::IR::LocationDescriptor { pc });
        }
        assert(ranges.GetStats().descriptor_count == 256);
        if (!reserve)
            assert(ranges.DescriptorCapacity() > initial);
        ranges.ClearCache();
        assert(!ranges.GetStats().descriptor_count && !ranges.GetStats().range_count);
        assert(ranges.DescriptorCapacity() == initial);
    }
}

void check_wrapped_returns()
{
    AddressSpace64 memory;
    map_code(memory);
    assert(memory.map(data, page, rw));
    auto cache = std::make_shared<SharedA64CodeCache>();
    Cpu64 cpu(memory, arm64_counter_frequency, cache);
    constexpr auto entry = base + 1024;
    constexpr auto target = entry + 35 * 20 + 8;
    for (unsigned pass = 0; pass < 5; ++pass) {
        auto& state = cpu.state();
        state.sp = data + page;
        state.pc = entry;
        state.x[0] = 0;
        assert(cpu.run(1000).svc == 9 && state.sp == data + page - 40 * 16);
        if (pass == 2)
            cpu.clear_cache();
        if (pass == 3) {
            assert(cpu.set_instruction_fetch_override(target, svc8));
            assert(cache->stats().excluded_pcs == 1);
            assert(cpu.run(1000).svc == 8 && state.x[0] == 4 && state.pc == target + 4);
            cpu.remove_instruction_fetch_override(target);
        }
        assert(cpu.run(1000).svc == 7 && state.x[0] == (pass == 3 ? 39 : 40));
        assert(state.sp == data + page);
    }
}

void check_deep_returns_and_fp()
{
    using State = Dynarmic::Backend::X64::A64JitState;
    static_assert(State::RSBSize >= 24);
    State state;
    state.rsb_codeptrs.fill(1);
    state.rsb_location_descriptors.fill(0);
    state.ResetRSB();
    for (unsigned i = 0; i < State::RSBSize; ++i)
        assert(!state.rsb_codeptrs[i] && state.rsb_location_descriptors[i] == UINT64_MAX);

    AddressSpace64 memory;
    assert(memory.map(app, page, rw));
    // Save each distinct link in a separate register, call the next
    // function, count the return and restore the caller's link.
    for (unsigned i = 0; i < 24; ++i) {
        const auto pc = app + i * 20;
        assert(memory.write32(pc, 0xaa1e03e0U | (i + 1))); // mov Xi,x30
        assert(memory.write32(pc + 4, 0x94000004U)); // bl next
        assert(memory.write32(pc + 8, 0x91000400U)); // add x0,x0,#1
        assert(memory.write32(pc + 12, 0xaa0003feU | ((i + 1) << 16)));
        assert(memory.write32(pc + 16, i ? 0xd65f03c0U : svc7));
    }
    assert(memory.write32(app + 480, 0xd65f03c0U));
    assert(memory.write32(app + 484, 0x4e225c20U)); // sqrshl v0.16b,v1.16b,v2.16b
    assert(memory.write32(app + 488, svc8));
    assert(memory.protect(app, page, rx));
    Cpu64 cpu(memory);
    for (unsigned pass = 0; pass < 5; ++pass) {
        if (pass == 3)
            cpu.clear_cache();
        cpu.state().pc = app;
        cpu.state().x[0] = 0;
        const auto result = cpu.run(1000);
        assert(result.svc == 7 && cpu.state().x[0] == 24);
    }
    cpu.state().fpcr = 0x00400000;
    cpu.state().fpsr = 1;
    cpu.state().v[1][0] = 127;
    cpu.state().v[2][0] = 1;
    run(cpu, app + 484, 8);
    assert(cpu.state().fpsr == 0x08000001 && cpu.state().fpcr == 0x00400000);
    const auto saved = cpu.state();
    cpu.state() = {};
    for (unsigned i = 0; i < 3; ++i) {
        run(cpu, app + 488, 8);
        assert(!cpu.state().fpcr && !cpu.state().fpsr);
    }
    cpu.state() = saved;
    run(cpu, app + 488, 8);
    assert(cpu.state().fpsr == saved.fpsr && cpu.state().fpcr == saved.fpcr);
}

void check_vertex_packing()
{
    using namespace ilemu::runtime_detail;
    Arm64VertexPacking packing;
    std::vector<std::uint16_t> indices;
    std::vector<std::uint8_t> elements;
    for (unsigned repeat = 0; repeat < 2; ++repeat) {
        elements.clear();
        for (unsigned n = 0; n < 65536; ++n) {
            const auto index = (n * 71U + repeat) & 65535U;
            elements.push_back(static_cast<std::uint8_t>(index));
            elements.push_back(static_cast<std::uint8_t>(index >> 8));
        }
        elements.insert(elements.end(), { 255, 255, 0, 0 });
        const auto source = packing.decode(elements, true, indices);
        assert(source.size() == 65536 && indices.size() == 65538);
        for (unsigned n = 0; n < source.size(); ++n)
            assert(indices[n] == n && source[n] == ((n * 71U + repeat) & 65535U));
        assert(source[indices[65536]] == 65535 && source[indices.back()] == 0);
    }
    struct Reader {
        AddressSpace64 memory;
        mutable unsigned reads {};
        bool copy_out(std::uint64_t address, std::span<std::byte> out) const
        {
            ++reads;
            return memory.copy_out(address, out);
        }
    } reader;
    assert(reader.memory.map(data, page, rw) && reader.memory.map(data + 2 * page, page, rw));
    for (unsigned i = 0; i < 8; ++i)
        assert(reader.memory.write32(data + 4 * i, 100 + i));
    assert(reader.memory.write32(data + 2 * page, 777));
    elements = { 2, 3, 4, 4, 2, 6, 7, 3 };
    const auto source = packing.decode(elements, false, indices);
    assert((indices == std::vector<std::uint16_t> { 0, 1, 2, 2, 0, 3, 4, 1 }));
    std::array<std::uint32_t, 5> words {};
    auto bytes = std::as_writable_bytes(std::span { words });
    assert(copy_arm64_vertices(reader, data, 4, 0, source, 4, bytes));
    assert(reader.reads == 2 && (words == std::array { 102U, 103U, 104U, 106U, 107U }));
    assert(copy_arm64_vertices(reader, data, 4, 1, {}, 4, bytes));
    assert(reader.reads == 3 && words.front() == 101 && words.back() == 105);
    const std::array<std::uint16_t, 2> sparse { 0, 2 * page / 4 };
    assert(copy_arm64_vertices(reader, data, 4, 0, sparse, 4, bytes.first(8)));
    assert(words[0] == 100 && words[1] == 777);
    assert(copy_arm64_vertices(reader, data, 2 * page, 0, {}, 4, bytes.first(8)));
    assert(words[0] == 100 && words[1] == 777);
    assert(!copy_arm64_vertices(reader, data, page, 0, {}, 4, bytes.first(8)));
    assert(!copy_arm64_vertices(reader, UINT64_MAX - 1, 4, 1, {}, 4, bytes.first(4)));
}

void check_pending_slice_ticks()
{
    AddressSpace64 memory;
    Cpu64 cpu(memory);
    const std::array code { svc7, svc8, svc9 };
    assert(memory.map(app, page, rx) && memory.copy_in(app, std::as_bytes(std::span { code })));
    cpu.state().pc = app;
    std::uint64_t pending = 0;
    for (auto svc : { 7U, 8U, 9U }) {
        const auto stop = cpu.run_at(100, pending, pending);
        assert(stop.svc == svc && stop.ticks_consumed > 0);
        pending += stop.ticks_consumed;
        assert(cpu.last_run_guest_ticks() == stop.ticks_consumed && cpu.pending_slice_ticks() == pending);
    }
    run(cpu, app, 7);
    assert(cpu.pending_slice_ticks() == cpu.last_run_guest_ticks() && cpu.pending_slice_ticks() < pending);
}

void check_gate_translations()
{
    AddressSpace64 memory;
    Cpu64 cpu(memory);
    Arm64PerfEvents events;
    arm64_perf_events = &events;
    assert(memory.map(app, page, rx));
    const auto write = [&](std::uint32_t mov) {
        const std::array code { mov, svc7 };
        assert(memory.copy_in(app, std::as_bytes(std::span { code })));
    };
    // Alternating relocations used to evict the 64-entry journal even
    // though only two disjoint pages changed.
    assert(memory.map(app + page * 3, page, rx));
    const auto alternate = [&](std::uint32_t mov) {
        for (unsigned n = 0; n < 1024; ++n) {
            write(mov);
            assert(memory.copy_in(app + page * 3, std::as_bytes(std::span { &svc7, 1 })));
        }
    };
    alternate(0xd2800160); // mov x0,#11
    assert(cpu.set_instruction_fetch_override(app, svc8));
    run(cpu, app, 8);
    assert(events.initial_code_syncs == 1 && !events.cache_clears && !events.range_invalidations);
    const auto bypass = [&](unsigned expected) {
        cpu.state().x[0] = 0;
        cpu.set_instruction_fetch_bypass(app);
        run(cpu, app, 7);
        assert(cpu.state().x[0] == expected);
        run(cpu, app, 8);
    };
    for (unsigned i = 0; i < 16; ++i)
        bypass(11);
    assert(events.fetch_bypasses == 16 && !events.range_invalidations);
    constexpr auto tag = 0xab00'0000'0000'0000ULL;
    cpu.set_instruction_fetch_bypass(app);
    run(cpu, app + 4, 7); // an unrelated entry must not consume the bypass
    cpu.state().x[0] = 0;
    run(cpu, app | tag, 7);
    assert(cpu.state().x[0] == 11);
    run(cpu, app | tag, 8);
    cpu.set_instruction_fetch_bypass(app | tag);
    cpu.state().x[0] = 0;
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 11 && events.fetch_bypasses == 18);
    run(cpu, app, 8);
    for (auto step_tag : { 0ULL, tag }) {
        cpu.state().pc = app | step_tag;
        assert(cpu.step().svc == 8);
        bypass(11);
    }
    cpu.state().pc = app;
    cpu.set_instruction_fetch_bypass(app);
    const auto step = cpu.step();
    assert(!step.svc && step.ticks_consumed == 1 && cpu.state().pc == app + 4);
    run(cpu, app, 8);
    write(0xd28002c0); // mov x0,#22
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 22 && !events.cache_clears);
    assert(cpu.set_instruction_fetch_override(app, svc8));
    bypass(22);
    // Each CPU observing a run of updates seals its exact generation.
    // The second CPU can skip a run and still invalidate both updates.
    auto borrowed = memory.borrow_for_vfork();
    Cpu64 peer(*borrowed);
    run(peer, app, 7);
    assert(peer.state().x[0] == 22);
    const auto ranges = events.range_invalidations;
    for (unsigned n = 0; n < 80; ++n)
        write(0xd2800420); // mov x0,#33
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 33 && events.range_invalidations == ranges + 1);
    for (unsigned n = 0; n < 80; ++n)
        write(0xd2800580); // mov x0,#44
    run(peer, app, 7);
    run(cpu, app, 7);
    assert(peer.state().x[0] == 44 && cpu.state().x[0] == 44 && !events.cache_clears);
    const auto before = events.range_invalidations;
    alternate(0xd28006e0); // mov x0,#55
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 55 && events.range_invalidations == before + 2);
    // The peer skipped a sealed suffix. It must see both modifications,
    // including the older range extended by an interleaved write.
    const std::array replacement { 0xd2800840U, svc9 }; // mov x0,#66
    assert(memory.copy_in(app + page * 3, std::as_bytes(std::span { replacement })));
    run(peer, app + page * 3, 9);
    assert(peer.state().x[0] == 66);
    run(peer, app, 7);
    assert(peer.state().x[0] == 55 && !events.cache_clears);
    // More than 64 truly disjoint regions still fit. Wrap the ring while
    // observing every batch and verify a rewritten translated instruction.
    for (unsigned pass = 0; pass < 4; ++pass) {
        write(pass & 1U ? 0xd2800160 : 0xd2800420);
        for (unsigned i = 0; i < 192; ++i) {
            const auto pc = base + (pass * 512 + 2 * i) * page;
            assert(memory.map(pc, page, rx));
        }
        run(cpu, app, 7);
        assert(cpu.state().x[0] == (pass & 1U ? 11U : 33U) && !events.generation_clears);
    }
    // The lagging peer really did lose history. A whole-cache eviction
    // must still retire the old translation; the up-to-date CPU is unaffected.
    run(peer, app, 7);
    assert(peer.state().x[0] == 11 && events.cache_clears == 1 &&
        events.generation_clears == 1 && events.journal_overflows == 1);
    write(0xd28009a0); // mov x0,#77 (unlike #22, has no fetch override)
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 77 && events.cache_clears == 1);
    memory.require_verified_execution(true);
    memory.require_verified_execution(false);
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 77 && events.generation_clears == 2 && events.journal_overflows == 1 &&
        events.verification_clears == 1);
    assert(!events.private_capacity_clears);
    arm64_perf_events = nullptr;
}

void check_shared_code_journal()
{
    AddressSpace64 memory, writer;
    const std::array code { 0xd2800160U, svc7 }; // mov x0,#11
    assert(memory.map(app, 2 * page, rx));
    assert(memory.copy_in(app, std::as_bytes(std::span { code })));
    Cpu64 cpu(memory);
    run(cpu, app, 7);
    Arm64PerfEvents events;
    arm64_perf_events = &events;
    const auto pages = memory.share_pages(app, 2 * page);
    assert(pages && writer.map_page_backings(data, *pages, rw));
    run(cpu, app, 7);
    assert(events.range_invalidations == 1 && !events.generation_clears);
    // Both adjacent pages form one range. Reprotecting a second alias at
    // a disjoint virtual address must add it to the same physical epoch.
    assert(memory.map_page_backings(base, *pages, rw));
    assert(memory.protect(base, 2 * page, rx));
    run(cpu, base, 7);
    assert(cpu.state().x[0] == 11);
    auto borrowed = memory.borrow_for_vfork();
    Cpu64 peer(*borrowed);
    run(peer, base, 7);
    const auto before = events.range_invalidations;
    const auto generation = memory.executable_generation();
    for (unsigned i = 0; i < 100; ++i)
        assert(writer.write32(data, 0xd28002c0U)); // mov x0,#22
    assert(memory.executable_generation() > generation);
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 22 && events.range_invalidations == before + 2 &&
        events.shared_code_syncs == 1);
    run(cpu, base, 7);
    assert(cpu.state().x[0] == 22);
    assert(writer.write32(data, 0xd2800420U)); // mov x0,#33
    run(cpu, base, 7);
    run(peer, base, 7);
    assert(cpu.state().x[0] == 33 && peer.state().x[0] == 33 &&
        events.shared_code_syncs == 2 && events.range_invalidations == before + 6);

    // Fork-shared anonymous memory also changes a global epoch. An unrelated
    // alias must never break this map's private journal chain.
    AddressSpace64 unrelated;
    assert(unrelated.map(app, page, rx) && unrelated.copy_in(app, std::as_bytes(std::span { code })));
    assert(unrelated.inherit(app, page, VmInheritance::Share));
    auto child = unrelated.clone();
    Cpu64 other(unrelated);
    run(other, app, 7);
    assert(child->copy_in(app, std::as_bytes(std::span { &svc9, 1 })));
    run(other, app, 9);
    assert(memory.map(app + 5 * page, page, rx));
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 33 && !events.cache_clears && !events.journal_overflows);

    // An unrepresentable union still fails safe on the next physical
    // change. No code may survive exec, even with a live vfork facade.
    for (unsigned i = 0; i < 17; ++i)
        assert(memory.map_page_backings(base + (4 + 3 * i) * page, *pages, rx));
    run(cpu, base, 7);
    assert(writer.write32(data, 0xd2800580U)); // mov x0,#44
    run(cpu, base, 7);
    assert(cpu.state().x[0] == 44 && events.generation_clears == 1 &&
        events.shared_coverage_clears == 1 && !events.journal_overflows);
    // Recover from actual overflow, then churn disjoint transient aliases.
    // Removed mappings and revoked executable permissions must both leave
    // the next physical epoch with just the two live executable aliases.
    for (unsigned i = 0; i < 17; ++i) {
        const auto alias = base + (4 + 3 * i) * page;
        if (i % 2)
            assert(memory.protect(alias, 2 * page, rw));
        else
            assert(memory.unmap(alias, 2 * page));
    }
    for (unsigned i = 0; i < 40; ++i) {
        const auto alias = base + (100 + 3 * i) * page;
        assert(memory.map_page_backings(alias, *pages, rx));
        assert(memory.unmap(alias, 2 * page));
    }
    run(cpu, base, 7);
    const auto after_churn = events.range_invalidations;
    assert(writer.write32(data, 0xd28006e0U)); // mov x0,#55
    run(cpu, app, 7);
    assert(cpu.state().x[0] == 55 && events.range_invalidations == after_churn + 2 &&
        events.generation_clears == 1 && events.shared_coverage_clears == 1);
    assert(memory.protect(base + 7 * page, 2 * page, rx));
    run(cpu, base + 7 * page, 7);
    assert(cpu.state().x[0] == 55);
    assert(writer.write32(data, 0xd2800580U)); // mov x0,#44
    run(cpu, base + 7 * page, 7);
    assert(cpu.state().x[0] == 44 && events.generation_clears == 1);
    AddressSpace64 replacement;
    assert(replacement.map(base, page, rx) && replacement.copy_in(base, std::as_bytes(std::span { code })));
    memory.replace_contents(replacement);
    run(cpu, base, 7);
    assert(cpu.state().x[0] == 11 && events.image_clears == 1 && events.generation_clears == 2);
    run(peer, base, 7);
    assert(peer.state().x[0] == 44);
    arm64_perf_events = nullptr;
}

// A64 guest branches currently translate to LinkBlock. Exercise the fast
// terminal directly so it cannot silently regress to a C++ lookup per jump.
void check_fast_terminal(Dynarmic::A64::UserCallbacks& callbacks)
{
    using namespace Dynarmic;
    using namespace Dynarmic::Backend::X64;
    struct Lookup {
        CodePtr exit {};
        unsigned calls {};
    } lookup;
    A64JitState state {};
    RunCodeCallbacks hooks {
        std::make_unique<ArgCallback>(+[](Lookup* l) {
            ++l->calls;
            return l->exit;
        }, reinterpret_cast<std::uintptr_t>(&lookup)),
        std::make_unique<SimpleCallback>(+[](std::uint64_t) {}),
        std::make_unique<SimpleCallback>(+[]() -> std::uint64_t { return 100; }), true
    };
    BlockOfCode code(std::move(hooks), JitStateInfo { state }, 16 * 1024 * 1024,
        [](BlockOfCode&) {});
    A64::UserConfig config {};
    config.callbacks = &callbacks;
    A64::Jit owner(config);
    auto emitter = std::make_unique<A64EmitX64>(code, config, &owner);
    assert(emitter->FastDispatchTable());
    emitter->can_link = [](std::uint64_t) { return false; };
    lookup.exit = code.GetForceReturnFromRunCodeAddress();
    IR::Block block { IR::LocationDescriptor { app } };
    block.SetEndLocation(IR::LocationDescriptor { app + 4 });
    block.SetTerminal(IR::Term::LinkBlockFast { IR::LocationDescriptor { base } });
    const auto entry = emitter->Emit(block).entrypoint;
    for (unsigned i = 0; i < 8; ++i) {
        state.pc = app;
        static_cast<void>(code.RunCode(&state, entry));
        assert(state.pc == base && lookup.calls == 1);
    }
    // Prove hits above depth eight enter the saved target directly. A miss
    // would call the lookup hook because every descriptor is distinct.
    IR::Block pop { IR::LocationDescriptor { app + 8 } };
    pop.SetEndLocation(IR::LocationDescriptor { app + 12 });
    pop.SetTerminal(IR::Term::PopRSBHint {});
    const auto pop_entry = emitter->Emit(pop).entrypoint;
    state.rsb_ptr = 24;
    for (unsigned i = 0; i < 24; ++i) {
        state.rsb_location_descriptors[i] = base + 4 * (i + 1);
        state.rsb_codeptrs[i] = reinterpret_cast<std::uintptr_t>(lookup.exit);
    }
    for (unsigned i = 24; i; --i) {
        state.pc = base + 4 * i;
        static_cast<void>(code.RunCode(&state, pop_entry));
        assert(state.rsb_ptr == i - 1 && lookup.calls == 1);
    }
    state.ResetRSB();
    // These descriptor deltas collide in bits 4..19 but not 4..23.
    // CRC32C(0, 0x310f0 as u64) = 0x0f900007.
    const auto delta = code.HasHostFeature(HostFeature::SSE42) ? 0x310f0U : 0x100000U;
    assert(emitter->LookupOrPopulateFastDispatch(IR::LocationDescriptor { base ^ delta },
        [&] { return lookup.exit; }) == lookup.exit);
    state.pc = app;
    static_cast<void>(code.RunCode(&state, entry));
    assert(lookup.calls == 2);
    // The C++ lookup helper and emitted terminal must address the same slot.
    assert(emitter->LookupOrPopulateFastDispatch(IR::LocationDescriptor { base },
        []() -> CodePtr { std::abort(); }) == lookup.exit);
    emitter->ClearFastDispatchTable();
    state.pc = app;
    static_cast<void>(code.RunCode(&state, entry));
    assert(lookup.calls == 3);
    auto branch = A64::Translate({ app + 4, {} }, [](std::uint64_t pc) {
        assert(pc == app + 4);
        return 0xd61f0140U; // br x10
    }, {});
    const auto indirect = emitter->Emit(branch).entrypoint;
    // Verify the generated terminal and C++ key agree after FPCR changes.
    // Trap enables don't change a translation, but rounding, FZ and FZ16 do.
    for (const auto fpcr : { 0x00400000U, 0x01480000U, 0x07c89f00U, 0U }) {
        state.SetFpcr(fpcr);
        state.pc = app + 4;
        state.reg[10] = base | 0xab00'0000'0000'0000ULL;
        const A64::LocationDescriptor key { base, FP::FPCR { fpcr } };
        emitter->ClearFastDispatchTable();
        const auto calls = lookup.calls;
        static_cast<void>(code.RunCode(&state, indirect));
        assert(state.pc == state.reg[10] && state.GetUniqueHash() == key.UniqueHash());
        assert(lookup.calls == calls + 1);
        assert(emitter->LookupOrPopulateFastDispatch(key,
            []() -> CodePtr { std::abort(); }) == lookup.exit);
        state.SetFpcr(fpcr ^ 0x9f00U);
        state.pc = app + 4;
        static_cast<void>(code.RunCode(&state, indirect));
        assert(lookup.calls == calls + 1);
    }
}

void check_dispatch_and_reentry()
{
    using namespace Dynarmic::A64;
    constexpr auto target = base + 16;
    struct Probe final : UserCallbacks {
        std::shared_ptr<SharedImmutableCodeSlab> slab;
        Jit* jit {};
        Jit* nested {};
        bool shared = true;
        unsigned last_svc {};
        bool halt_translation {};
        unsigned reads {}, halt_read {};
        unsigned capacity_clears {};
        std::binary_semaphore evicting { 0 }, invalidated { 0 };
        bool synchronize_eviction {};
        std::uint64_t ticks = 100;
        std::uint32_t instruction = svc7;

        std::uint64_t CanUseSharedDomain(VAddr pc) const override
        {
            return pc < base ? 0 : pc >= base + page ? 2 : shared ? 1 : 0;
        }
        std::optional<std::uint32_t> MemoryReadCode(VAddr pc) override
        {
            if (pc >= app && pc < app + 0x100000)
                return svc7;
            if (pc == base + 0x100)
                return 0x94000004; // bl +16
            if (pc == base + 0x104)
                return svc7;
            if (pc == base + 0x110)
                return 0xb9400001; // ldr w1, [x0]
            if (pc == base + 0x114)
                return 0xd65f03c0; // ret
            if (pc == base - 16)
                return 0xb9400001; // ldr w1, [x0]
            if (pc == base - 12)
                return 0x14000017; // b base + 80
            if (pc == base + 80) {
                if (halt_translation)
                    jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
                return 0x17ffffe8; // b base - 16
            }
            if (pc == base - 4)
                return 0x94000011; // bl base + 64, returning to shared code at base
            if (pc == base + 64)
                return 0xd65f03c0; // ret
            if (pc == base)
                return 0xd61f0140; // br x10
            if (pc == target)
                return 0xd503201f; // nop
            if (pc == target + 4)
                return instruction;
            if (pc == base + page)
                return svc9;
            std::abort();
        }
        void CallSVC(std::uint32_t svc) override
        {
            last_svc = svc;
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            if (nested) {
                // A reader on another thread must not wait for this Run.
                const auto count = slab->GetStats().blocks_emitted;
                std::thread reader([&] { assert(slab->GetStats().blocks_emitted == count); });
                reader.join();
                assert(slab->RegisterDomain(2, base + page, base + 2 * page));
                nested->SetPC(base + page);
                static_cast<void>(nested->Run());
                nested = nullptr;
            } else if (svc == 9) {
                slab->ExcludeAddress(base + page);
            }
        }
        std::uint8_t MemoryRead8(VAddr) override { std::abort(); }
        std::uint16_t MemoryRead16(VAddr) override { std::abort(); }
        std::uint32_t MemoryRead32(VAddr) override
        {
            if (++reads == halt_read)
                jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
            return 0;
        }
        std::uint64_t MemoryRead64(VAddr) override { std::abort(); }
        Vector MemoryRead128(VAddr) override { std::abort(); }
        void MemoryWrite8(VAddr, std::uint8_t) override { std::abort(); }
        void MemoryWrite16(VAddr, std::uint16_t) override { std::abort(); }
        void MemoryWrite32(VAddr, std::uint32_t) override { std::abort(); }
        void MemoryWrite64(VAddr, std::uint64_t) override { std::abort(); }
        void MemoryWrite128(VAddr, Vector) override { std::abort(); }
        void InterpreterFallback(VAddr, std::size_t) override { std::abort(); }
        void ExceptionRaised(VAddr, Exception) override { std::abort(); }
        void AddTicks(std::uint64_t) override {}
        std::uint64_t GetTicksRemaining() override { return ticks; }
        std::uint64_t GetCNTPCT() override { return 0; }
        void OnPrivateCodeCacheFull() noexcept override
        {
            ++capacity_clears;
            if (synchronize_eviction) {
                evicting.release();
                assert(invalidated.try_acquire_for(std::chrono::seconds { 5 }));
            }
        }
    } outer, inner;
    check_fast_terminal(outer);
    {
        // A small private code cache must report capacity separately from
        // a requested flush, and resume at the triggering guest instruction.
        Probe probe;
        UserConfig options {};
        options.callbacks = &probe;
        options.code_cache_size = 8 * 1024 * 1024;
        Jit machine(options);
        probe.jit = &machine;
        const auto enter = [&](VAddr pc) {
            machine.SetPC(pc);
            probe.last_svc = 0;
            assert(machine.Run() == Dynarmic::HaltReason::UserDefined1);
            assert(probe.last_svc == 7 && machine.GetPC() == pc + 4);
        };
        enter(app);
        assert(probe.capacity_clears == 0);
        machine.ClearCache();
        enter(app);
        assert(probe.capacity_clears == 0);
        // A concurrent invalidator must be able to acquire the mutex during
        // the diagnostic callback. Its requests join the same full eviction.
        probe.synchronize_eviction = true;
        std::thread invalidator([&] {
            probe.evicting.acquire();
            machine.InvalidateCacheRange(app, 4);
            machine.ClearCache();
            probe.invalidated.release();
        });
        for (VAddr pc = app + 4; pc < app + 0x100000 && !probe.capacity_clears; pc += 4)
            enter(pc);
        assert(probe.capacity_clears == 1);
        invalidator.join();
        probe.synchronize_eviction = false;
        enter(app);
        assert(probe.capacity_clears == 1);
    }
    for (bool cycles : { true, false }) {
        Probe probe;
        UserConfig options {};
        options.callbacks = &probe;
        options.enable_cycle_counting = cycles;
        // Leave the halt pending until the warmed RET terminal itself.
        options.check_halt_on_memory_access = false;
        Jit machine(options);
        probe.jit = &machine;
        machine.SetRegister(10, target);
        const auto enter = [&](VAddr pc, unsigned budget) {
            probe.ticks = budget;
            probe.last_svc = 0;
            machine.SetPC(pc);
            return machine.Run();
        };
        assert(enter(base - 4, 100) == Dynarmic::HaltReason::UserDefined1 && probe.last_svc == 7);
        if (cycles) {
            assert(enter(base, 1) == Dynarmic::HaltReason{} && !probe.last_svc && machine.GetPC() == target);
            assert(enter(base - 4, 2) == Dynarmic::HaltReason{} && !probe.last_svc && machine.GetPC() == base);
        }
        // Compile the return target before the call so the saved RSB
        // pointer is a direct native entry, never a dispatcher fallback.
        assert(enter(base + 0x104, 100) == Dynarmic::HaltReason::UserDefined1);
        assert(enter(base + 0x100, 100) == Dynarmic::HaltReason::UserDefined1 && probe.reads == 1);
        probe.halt_read = 2;
        assert(enter(base + 0x100, 100) == Dynarmic::HaltReason::UserDefined2);
        assert(!probe.last_svc && probe.reads == 2 && machine.GetPC() == base + 0x104);
        assert(machine.Run() == Dynarmic::HaltReason::UserDefined1 && probe.last_svc == 7);
    }
    {
        Probe probe;
        probe.slab = std::make_shared<SharedImmutableCodeSlab>();
        assert(probe.slab->RegisterDomain(1, base, base + page));
        UserConfig options {};
        options.callbacks = &probe;
        options.shared_slab = probe.slab;
        Jit machine(options);
        probe.jit = &machine;
        probe.halt_translation = true;
        machine.SetPC(base - 16);
        assert(machine.Run() == Dynarmic::HaltReason::UserDefined2);
        assert(machine.GetPC() == base + 80 && probe.reads == 1);
        // Warm both edges, then halt inside the private block while its
        // cycle budget is still positive. The shared branch must not run.
        probe.halt_translation = false;
        probe.halt_read = 5;
        assert(machine.Run() == Dynarmic::HaltReason::UserDefined2);
        assert(machine.GetPC() == base + 80 && probe.reads == 5);
    }
    for (bool cycles : { true, false }) {
        Probe probe;
        probe.slab = std::make_shared<SharedImmutableCodeSlab>();
        assert(probe.slab->RegisterDomain(1, base, base + page));
        UserConfig options {};
        options.callbacks = &probe;
        options.shared_slab = probe.slab;
        options.enable_cycle_counting = cycles;
        Jit machine(options);
        probe.jit = &machine;
        machine.SetRegister(10, target);
        const auto enter = [&](VAddr start, unsigned expected) {
            machine.SetPC(start);
            probe.last_svc = 0;
            static_cast<void>(machine.Run());
            assert(probe.last_svc == expected);
        };
        if (cycles) {
            probe.ticks = 1;
            enter(base - 4, 0);
            assert(machine.GetPC() == base + 64 && probe.slab->GetStats().blocks_emitted == 0);
            probe.ticks = 100;
        }
        enter(target, 7);   // cold Run entry populates fast dispatch (e.g. post-SVC)
        const auto warm_target = probe.slab->GetStats();
        for (unsigned i = 0; i < 64; ++i)
            enter(target, 7);
        assert(probe.slab->GetStats().hits == warm_target.hits);
        enter(base - 4, 7);
        const auto warm = probe.slab->GetStats();
        assert(warm.blocks_emitted == 3);
        for (unsigned i = 0; i < 64; ++i) {
            enter(base - 4, 7); // private BL, shared RET, cross-domain RSB
            enter(target, 7);   // Run entry after an RSB miss
        }
        assert(probe.slab->GetStats().hits == warm.hits);
        probe.instruction = svc8;
        if (cycles) {
            probe.slab->ExcludeAddress(target + 4);
        } else {
            probe.shared = false;
            machine.InvalidateCacheRange(target + 4, 4);
        }
        enter(target, 8);
        probe.shared = false;
        probe.instruction = svc7;
        machine.InvalidateCacheRange(target + 4, 4);
        enter(base - 4, 7);
    }
    auto slab = std::make_shared<SharedImmutableCodeSlab>();
    assert(slab->RegisterDomain(1, base, base + page));
    outer.slab = inner.slab = slab;
    UserConfig config {};
    config.shared_slab = slab;
    config.callbacks = &outer;
    std::atomic<std::uint64_t> linked {};
    config.fast_dispatch_table_link = &linked;
    Jit jit(config);
    config.callbacks = &inner;
    Jit nested(config);
    outer.jit = &jit;
    outer.nested = &nested;
    inner.jit = &nested;
    const auto dispatch = [&](unsigned expected) {
        outer.last_svc = 0;
        jit.SetPC(base);
        jit.SetRegister(10, target);
        static_cast<void>(jit.Run());
        assert(outer.last_svc == expected);
    };
    const auto epoch = slab->Epoch();
    dispatch(7);
    assert(inner.last_svc == 9 && slab->Epoch() > epoch);
    assert(slab->GetStats().domains_registered == 2);
    dispatch(7); // repopulate the indirect target after the nested exclusion
    // Simulate detaching a domain. The old shared block remains valid for
    // peers, but this Jit must look up the new private instruction.
    outer.shared = false;
    outer.instruction = svc8;
    jit.InvalidateCacheRange(target + 4, 4);
    dispatch(8);
    // Exercise private Unpatch without a slab query masking a missing
    // lookup helper. Reset must also restore the direct table pointer.
    config.shared_slab.reset();
    config.callbacks = &outer;
    Jit standalone(config);
    outer.jit = &standalone;
    standalone.Reset();
    for (const auto instruction : { svc8, svc7 }) {
        outer.instruction = instruction;
        standalone.SetPC(base);
        standalone.SetRegister(10, target);
        static_cast<void>(standalone.Run());
        assert(outer.last_svc == (instruction == svc8 ? 8U : 7U));
        standalone.InvalidateCacheRange(target + 4, 4);
    }
}

void check_gles(bool host)
{
    AddressSpace64 memory;
    std::array<std::uint32_t, 20> code {};
    for (unsigned i = 0; i < code.size(); i += 2) {
        code[i] = 0xa9bf7bfd; // stp x29,x30,[sp,#-16]!
        code[i + 1] = svc7;
    }
    assert(memory.map(base, page, rx));
    assert(memory.copy_in(base, std::as_bytes(std::span { code })));
    assert(memory.mark_verified_code(base, sizeof(code), 0));
    assert(memory.map(data, page, rw));
    auto cache = std::make_shared<SharedA64CodeCache>();
    Cpu64 cpu(memory, arm64_counter_frequency, cache);
    Arm64GlesBridge::Functions functions {};
    functions.create_context_with_shared = base;
    // Put one entry on a separate page to force partial reinstall failure.
    assert(memory.map(base + page, page, rx));
    assert(memory.copy_in(base + page, std::as_bytes(std::span { code }.first(2))));
    functions.destroy_context = base + page;
    functions.set_integer = base + 16;
    functions.get_integer = base + 24;
    functions.slots.resize(14);
    functions.host = Arm64GlesBridge::Functions::HostEntries {};
    auto& entries = *functions.host;
    entries.choose_pixel_format = base + 32;
    entries.destroy_pixel_format = base + 40;
    entries.create_context = base + 48;
    entries.create_shared = base + 56;
    entries.retain_shared = base + 64;
    entries.release_shared = base + 72;
    entries.slots.resize(34);
    std::iota(entries.slots.begin(), entries.slots.end(), 0U);

    Arm64GlesBridge bridge;
    bridge.install(memory, functions, 0, host, nullptr, &cpu);
    const auto count = host ? 10U : 3U;
    const auto svc = host ? 0xa8U : 0xa7U;
    assert(memory.immutable_code_regions().size() == 1);
    assert(cache->stats().excluded_pcs == count);
    auto child = memory.clone();
    Cpu64 child_cpu(*child, arm64_counter_frequency, cache);
    auto inherited = bridge;
    inherited.inherit_call(0, &child_cpu, child.get());
    for (unsigned i = 0; i < count; ++i) {
        const auto pc = i == 1 ? functions.destroy_context : base + 8 * i;
        assert(memory.read32(pc) == code[0] && child->read32(pc) == code[0]);
        run(cpu, pc, svc);
        run(child_cpu, pc, svc);
    }
    // A failed fork discards only the child's gateway and must undo traps
    // installed before reaching the missing destroy_context entry.
    const auto gateway = memory.region_at_or_after(data + page);
    assert(gateway && gateway->address < base);
    auto failed = memory.clone();
    assert(failed->unmap(base + page, page));
    Cpu64 failed_cpu(*failed, arm64_counter_frequency, cache);
    auto discarded = bridge;
    discarded.inherit_call(0, &failed_cpu, failed.get());
    assert(!failed->accessible(gateway->address, 4, MemoryPermission::Execute));
    assert(memory.accessible(gateway->address, 4, MemoryPermission::Execute));
    failed_cpu.state().sp = data + page;
    run(failed_cpu, base, 7);

    inherited.reset(child_cpu);
    child_cpu.state().sp = data + page;
    run(child_cpu, base, 7);
    run(cpu, base, svc);
    bridge.reset(cpu);
    cpu.state().sp = data + page;
    run(cpu, base, 7);
}

// Optional 11A470a regression using the actual profiled indirect branch.
void check_n51(const char* path)
{
    auto cache = DyldSharedCache::parse(path);
    assert(cache);
    const auto functions = Arm64GlesBridge::resolve(*cache, true);
    assert(functions && functions->host);
    const auto view = cache->immutable_file_view_at(0);
    assert(view);
    const auto bytes = view->bytes();
    std::uint64_t signature_offset;
    std::memcpy(&signature_offset, bytes.data() + 40, sizeof(signature_offset));
    assert(signature_offset < bytes.size());
    const auto signature = CodeSignature::inspect(bytes, bytes.subspan(signature_offset), true);
    assert(signature);
    const auto verified = std::make_shared<const GuestVerifiedCodeFile>(
        GuestVerifiedCodeFile { view, 0, signature->covered_bytes });
    const auto text = cache->main_cache().mappings.front();
    assert(text.address == base && verified->contains(text.file_offset, text.size));
    const std::array<std::uint64_t, 4> record {
        text.address, text.size, text.file_offset, 5ULL | (5ULL << 32)
    };
    const auto fd = ::open(path, O_RDONLY);
    assert(fd >= 0);
    auto slab = std::make_shared<SharedA64CodeCache>();
    for (unsigned i = 0; i < 2; ++i) {
        AddressSpace64 memory;
        assert(memory.map(data, page, rw));
        assert(memory.write(data, std::as_bytes(std::span { record })));
        Arm64SharedRegion region(memory);
        assert(region.map(path, 1, data, 0, 0, 0, fd, verified) == 0);
        Cpu64 cpu(memory, arm64_counter_frequency, slab);
        Arm64GlesBridge bridge;
        bridge.install(memory, *functions, 0, true, nullptr, &cpu);
        const auto regions = memory.immutable_code_regions();
        assert(regions.size() == 1 && regions.front().end == base + text.size);
        assert(slab->stats().excluded_pcs == 10);
        assert(memory.map(app, page, rx));
        assert(memory.copy_in(app, std::as_bytes(std::span { &svc7, 1 })));
        assert(memory.write64(data, data) && memory.write64(data + 8, app));
        cpu.state().x[0] = data;
        run(cpu, 0x1'8dd0'8510, 7);
        assert(slab->stats().misses == 1 && slab->stats().hits == i);
    }
    ::close(fd);
}

void exercise(Cpu64& cpu, AddressSpace64& memory, unsigned id, unsigned expected)
{
    auto& s = cpu.state();
    s.x[1] = data;
    s.x[2] = app;
    s.sp = data + 32;
    s.tpidr_el0 = id + 100;
    s.tpidrro_el0 = id + 200;
    s.x[5] = id + 300;
    const auto before = memory.read64(data);
    assert(before);
    run(cpu, base, 7);
    assert(s.x[3] == id + 100 && s.x[4] == id + 200 && s.tpidr_el0 == id + 300);
    assert(s.x[6] == id + 100 && memory.read64(s.sp) == id + 100);
    assert(s.x[8] == 0 && memory.read64(data) == *before + 1);
    assert(s.x[9] == (id == 1 ? 77 : 88) && s.x[0] == expected);
}
} // namespace

namespace ilemu::runtime_detail {
struct Arm64HostGlesSamplingCheck {
    static void check_slice()
    {
        using Gl = Arm64HostGles::Gl;
        Arm64HostGles gles;
        Arm64DisplayResources display { { 2, 2 } };
        AddressSpace64 memory;
        assert(memory.map(data, page, rw));
        auto& context = gles.contexts_[1];
        auto& group = gles.sharegroups_[context.sharegroup];
        gles.gateway_ = app;
        Arm64State cpu {};
        const auto issue = [&](Gl operation, bool denied = false) {
            gles.operations_[0] = operation;
            cpu.x[0] = 1;
            cpu.x[30] = app + 32;
            cpu.pc = app + 4;
            const bool handled = gles.dispatch_slice_local(memory, cpu,
                Arm64HostGles::gateway_svc, 1, display, denied) ==
                Arm64HostGles::SliceLocalResult::Completed;
            assert(cpu.pc == (handled ? cpu.x[30] : app + 4));
            return handled;
        };
        {
            Arm64PerfWindow perf { "dispatch" };
            cpu.x[1] = gles_abi::framebuffer;
            cpu.x[2] = 0;
            assert(issue(Gl::BindFramebuffer));
            assert(!issue(Gl::DrawArrays, true));
            // No renderer is needed for full dispatch of a state-only call.
            gles.operations_[0] = Gl::BindFramebuffer;
            assert(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, display));
            gles.wait_for_program(1, context, [] { return true; });
            arm64_perf_detail->syscall(0, 39, 0, true);
            arm64_perf_detail->syscall(39, 0, 0, false);
            arm64_perf_detail->syscall(-31, 0, 0, false);
            arm64_perf_detail->syscall(INT32_MIN, 0, 2, true);
            arm64_perf_detail->syscall(0, UINT64_MAX, 0, false);
            arm64_perf_detail->hle_call(app, true);
            arm64_perf_events->private_capacity_clears = 2;
            arm64_perf_events->cache_clears = 1;
            arm64_perf_events->generation_clears = 1;
            arm64_perf_events->shared_code_syncs = 3;
            arm64_perf_events->image_clears = 1;
            ++arm64_perf->faults;
            perf.frame();
            arm64_perf_detail->hle_call(app, false);
            const auto report = perf.finish();
            assert(report.find("gl_op=_glBindFramebuffer local=1 declined=0 dispatch=1 continuation=0") != std::string::npos);
            assert(report.find("gl_op=_glDrawArrays local=0 declined=1 dispatch=0") != std::string::npos);
            assert(report.find("bsd=39 local=1 exits=1") != std::string::npos);
            assert(report.find("mach_trap=31 local=0 exits=1") != std::string::npos);
            assert(report.find("platform=2 local=1 exits=0") != std::string::npos);
            assert(report.find("other_trap=0 local=0 exits=1") != std::string::npos);
            assert(report.find("hle_pc=" + std::to_string(app) + " local=1 exits=1") != std::string::npos);
            assert(report.find("jit_cache_clears_or_faults=2 jit_clear_requests=1 jit_generation_clears=1") != std::string::npos);
            assert(report.find("jit_private_capacity=2") != std::string::npos);
            assert(report.find("jit_shared_code_syncs=3 jit_shared_coverage_clears=0 jit_image_clears=1") != std::string::npos);
        }
        assert(!arm64_perf && !arm64_perf_detail && !arm64_perf_events);
        {
            Arm64PerfWindow perf { "completion" };
            assert(gles.complete_host_calls() == std::vector<std::uint32_t> { 1 });
            assert(perf.finish().find("gl_op=_glBindFramebuffer local=0 declined=0 dispatch=0 continuation=1") != std::string::npos);
        }
        for (auto op : { Gl::Flush, Gl::Clear, Gl::DrawArrays, Gl::DrawElements }) {
            // No framebuffer. Compare both immediate validation and policy
            // rejection with a normal gateway invocation.
            cpu.x[1] = gles_abi::color_buffer_bit;
            assert(!issue(op, true) && cpu.x[0] == 1 && !context.error->load());
            assert(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, display, true));
            assert(cpu.pc == cpu.x[30] && !cpu.x[0] && context.error->take() == gles_abi::invalid_operation);
            assert(issue(op));
            const auto error = context.error->take();
            const auto local = cpu;
            cpu.pc = app + 4;
            cpu.x[0] = 1;
            assert(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, display));
            assert(cpu.pc == local.pc && cpu.x == local.x && context.error->take() == error);
        }
        // A completed draw failure precedes this query's invalid enum.
        auto failed = std::make_shared<GlesWorkResult>();
        failed->publish(false);
        auto target = std::make_shared<Arm64HostGles::Storage>();
        const auto submit = [&](const std::shared_ptr<GlesWorkResult>& result) {
            assert(Arm64HostGles::reserve_private_ticket());
            group.pending_private_draws.push_back({ 1, target, result, context.next_error_sequence++ });
            assert(group.writing(target.get()));
        };
        submit(failed);
        cpu.x[1] = UINT32_MAX;
        cpu.x[2] = data;
        assert(issue(Gl::GetIntegerv));
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::invalid_operation);
        assert(group.pending_private_draws.empty() && !group.writing(target.get()));
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::no_error);

        // The later invalid enum completes immediately. A query must leave
        // the error pending until the older in-flight draw has settled.
        auto pending = std::make_shared<GlesWorkResult>();
        submit(pending);
        assert(issue(Gl::GetIntegerv) && context.error->load() == gles_abi::invalid_enum);
        assert(!issue(Gl::GetError) && context.error->load() == gles_abi::invalid_enum);
        pending->publish(false);
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::invalid_operation);
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::no_error);
        // Reverse the order. A later failure cannot replace an older error.
        assert(issue(Gl::GetIntegerv));
        submit(failed);
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::invalid_enum);
        // Deferred settlement can run on a memory observer, independently
        // of the session's synchronous error. Either arrival order is valid.
        const auto order = context.next_error_sequence++;
        std::thread observer([slot = context.error, order] {
            slot->record(order, gles_abi::invalid_operation);
        });
        assert(issue(Gl::GetIntegerv));
        observer.join();
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::invalid_operation);
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::no_error);

        // Park a read barrier without profiling or a renderer. Completion
        // in the next window must still be attributed to glReadPixels.
        pending = std::make_shared<GlesWorkResult>();
        submit(pending);
        context.framebuffers[0].color = std::make_shared<Arm64HostGles::Renderbuffer>();
        context.framebuffers[0].color->storage = target;
        assert(!issue(Gl::ReadPixels));
        assert(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, display));
        assert(gles.host_call_ && gles.host_call_->phase == Arm64Phase::Readback &&
            gles.host_call_->operation == static_cast<unsigned>(Gl::ReadPixels));
        assert(!gles.host_call_may_progress() && gles.complete_host_calls().empty());
        pending->publish(true);
        assert(gles.host_call_may_progress());
        {
            Arm64PerfWindow perf { "late-start" };
            assert(gles.complete_host_calls() == std::vector<std::uint32_t> { 1 });
            assert(perf.finish().find("gl_op=_glReadPixels local=0 declined=0 dispatch=0 continuation=1") != std::string::npos);
        }
        context.framebuffers.erase(0);
        // A resident read is an input hazard even when no private target is
        // awaiting publication (the consumer can be a deferred IOSurface).
        auto texture = std::make_shared<Arm64HostGles::Texture>();
        texture->storage = target;
        context.bindings()[0] = texture;
        pending = std::make_shared<GlesWorkResult>();
        target->last_sample = pending->completion();
        cpu.x[1] = gles_abi::texture_2d;
        cpu.x[2] = 0;
        assert(!issue(Gl::TexSubImage2D));
        assert(gles.dispatch(memory, cpu, Arm64HostGles::gateway_svc, 1, 1, display));
        assert(cpu.pc == app && gles.waiting_for_host(1) && gles.complete_host_calls().empty());
        pending->publish(true);
        assert(gles.complete_host_calls() == std::vector<std::uint32_t> { 1 });
        context.bindings()[0].reset();

        // Validation and client-side timeouts require no device or queue.
        const auto sync = [&](Gl operation) {
            return gles.sync_gles(memory, cpu, context, operation, 1);
        };
        cpu.x[1] = 0;
        assert(!sync(Gl::FenceSync) && !cpu.x[0] && context.error->take() == gles_abi::invalid_enum);
        cpu.x[1] = 0x9117;
        cpu.x[2] = 1;
        assert(!sync(Gl::FenceSync) && !cpu.x[0] && context.error->take() == gles_abi::invalid_value);
        pending = std::make_shared<GlesWorkResult>();
        group.syncs.emplace(27, pending->completion());
        cpu.x[1] = 27;
        cpu.x[2] = 2;
        cpu.x[3] = 0;
        assert(!sync(Gl::ClientWaitSync) && cpu.x[0] == 0x911d && context.error->take() == gles_abi::invalid_value);
        cpu.x[2] = 0;
        assert(!sync(Gl::WaitSync) && context.error->take() == gles_abi::invalid_value);
        assert(!sync(Gl::ClientWaitSync) && cpu.x[0] == 0x911b && !gles.has_pending_host_call());
        using Clock = std::chrono::steady_clock;
        cpu.x[3] = 100'000;
        const auto start = Clock::now();
        assert(sync(Gl::ClientWaitSync) && gles.host_call_may_progress());
        const auto deadline = gles.host_wait_deadline();
        assert(deadline >= start + std::chrono::nanoseconds(cpu.x[3]) && deadline != Clock::time_point::max());
        while (gles.has_pending_host_call())
            static_cast<void>(gles.complete_host_calls());
        assert(Clock::now() >= deadline && gles.host_wait_deadline() == Clock::time_point::max());
        assert(!sync(Gl::ClientWaitSync) && cpu.x[0] == 0x911b && !pending->ready());
        cpu.x[3] = UINT64_MAX;
        assert(sync(Gl::ClientWaitSync) && !gles.host_call_may_progress() &&
            gles.complete_host_calls().empty());
        assert(gles.host_wait_deadline() == Clock::time_point::max());
        // The waiter keeps the exact completion, independently of its name.
        assert(!sync(Gl::DeleteSync) && group.syncs.empty());
        pending->publish(false);
        assert(gles.host_call_may_progress());
        assert(gles.complete_host_calls() == std::vector<std::uint32_t> { 1 });
        assert(!sync(Gl::ClientWaitSync) && cpu.x[0] == 0x911d &&
            context.error->take() == gles_abi::invalid_operation);
        assert(!sync(Gl::ClientWaitSync) && cpu.x[0] == 0x911d &&
            context.error->take() == gles_abi::invalid_value);
        cpu.x[1] = gles_abi::color_buffer_bit;
        gles.gl(memory, cpu, context, Gl::Clear, 1, display);
        assert(context.error->take() == 0x0506 && !gles.has_pending_host_call());
        cpu.x[1] = gles_abi::maximum_texture_image_units;
        cpu.x[2] = data;
        assert(!issue(Gl::GetIntegerv));
        cpu.x[1] = gles_abi::pack_alignment;
        assert(issue(Gl::GetIntegerv) && memory.read32(data) == context.pack_alignment);
        cpu.x[1] = 2;
        assert(!issue(Gl::GenTextures) && group.textures.empty());
        cpu.x[1] = 1;
        assert(issue(Gl::GenTextures) && memory.read32(data) == 1);
        assert(issue(Gl::GenFramebuffers) && context.framebuffers.contains(1));
        assert(issue(Gl::GenRenderbuffers) && group.renderbuffers.contains(1));
        cpu.x[1] = gles_abi::framebuffer;
        cpu.x[2] = 7;
        assert(issue(Gl::BindFramebuffer) && context.framebuffer == 7);
        auto& fb = context.framebuffers.at(7);
        cpu.x[1] = gles_abi::renderbuffer;
        assert(issue(Gl::BindRenderbuffer) && group.renderbuffers.contains(7));
        cpu.x[1] = gles_abi::texture_2d;
        cpu.x[2] = 1;
        assert(issue(Gl::BindTexture) && context.bindings()[0] == group.textures.at(1));
        const auto attach = [&](Gl op, std::uint32_t point, unsigned name) {
            cpu.x[1] = gles_abi::framebuffer;
            cpu.x[2] = point;
            cpu.x[3] = op == Gl::FramebufferTexture ? gles_abi::texture_2d : gles_abi::renderbuffer;
            cpu.x[4] = name;
            cpu.x[5] = 0;
            return issue(op);
        };
        assert(attach(Gl::FramebufferRenderbuffer, gles_abi::color_attachment0, 7));
        assert(fb.color == group.renderbuffers.at(7));
        assert(attach(Gl::FramebufferTexture, gles_abi::color_attachment0, 1));
        assert(!fb.color && fb.color_texture == group.textures.at(1));
        assert(attach(Gl::FramebufferTexture, gles_abi::color_attachment0, 9));
        assert(context.error->take() == gles_abi::invalid_operation && fb.color_texture);
        assert(attach(Gl::FramebufferRenderbuffer, gles_abi::depth_attachment, 7));
        assert(attach(Gl::FramebufferRenderbuffer, gles_abi::stencil_attachment, 7));
        group.renderbuffers[7] = std::make_shared<Arm64HostGles::Renderbuffer>();
        assert(attach(Gl::FramebufferRenderbuffer, gles_abi::depth_attachment, 0));
        assert(!attach(Gl::FramebufferRenderbuffer, gles_abi::stencil_attachment, 0));
        assert(fb.stencil && fb.stencil != group.renderbuffers.at(7));
        context.bindings()[0].reset();
        group.textures.at(1).reset();
        assert(!attach(Gl::FramebufferTexture, gles_abi::color_attachment0, 0));
        assert(!attach(Gl::FramebufferRenderbuffer, gles_abi::color_attachment0, 7));
        assert(fb.color_texture && !fb.color && !context.error->load());
        submit(failed);
        assert(attach(Gl::FramebufferTexture, UINT32_MAX, 0));
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::invalid_operation);
        assert(attach(Gl::FramebufferTexture, UINT32_MAX, 0));
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::invalid_enum);
        assert(issue(Gl::IsSync) && !cpu.x[0]);
        assert(!issue(Gl::GetString));
        cpu.x[1] = 0x1f00;
        gles.string_addresses_[0][0] = data;
        assert(issue(Gl::GetString) && cpu.x[0] == data);
        assert(!issue(Gl::GetProgramIv));
        group.probed_programs = true;
        group.limits.emplace();
        context.program = group.programs.create_program();
        auto& program = *group.programs.program(context.program);
        program.linked = true;
        cpu.x[1] = context.program;
        cpu.x[2] = gles_abi::link_status;
        cpu.x[3] = data;
        assert(issue(Gl::GetProgramIv) && memory.read32(data) == 1);
        program.active_uniforms = { { "colors[0]", 0x8b52, 6 }, { "unit", 0x8b5e, 1 } };
        const auto query = [&](const char* name) {
            assert(memory.write(data, std::as_bytes(std::span { name, std::strlen(name) + 1 })));
            cpu.x[1] = context.program;
            cpu.x[2] = data;
            assert(issue(Gl::GetUniformLocation));
            return cpu.x[0];
        };
        assert(query("colors[01]") == 0 && query("colors[1]") == 0);
        assert(query("unit") == 1 && query("colors[6]") == UINT32_MAX);
        assert(program.uniforms.at(1).integers.capacity() >= 1);
        cpu.x[1] = 1;
        cpu.x[2] = 2;
        assert(issue(Gl::Uniform1i) && program.uniforms.at(1).integer == 2);
        std::array<float, 20> values {};
        values.back() = 7;
        assert(memory.write(data, std::as_bytes(std::span { values })));
        cpu.x[1] = 0;
        cpu.x[2] = 6;
        cpu.x[3] = data;
        assert(issue(Gl::Uniform4fv) && !context.error->load());
        auto& stored = program.uniforms.at(2).values;
        assert(stored.size() == 24 && stored.front() == 0 && stored.back() == 7);
        const auto* original = stored.data();
        assert(issue(Gl::Uniform4fv) && original == stored.data());
        cpu.x[3] = data + page - 4;
        assert(issue(Gl::Uniform4fv) && context.error->take() == gles_abi::invalid_operation);
        assert(stored.back() == 7 && query("colors") == 2 && query("colors[0]") == 2);
        cpu.x[1] = 2;
        cpu.v[0][0] = std::bit_cast<std::uint32_t>(3.0F);
        assert(issue(Gl::Uniform4f) && stored.front() == 3 && stored.back() == 7);
        cpu.x[1] = 1;
        assert(issue(Gl::Uniform4f) && context.error->take() == gles_abi::invalid_operation);
        assert(!group.programs.link(context.program) && !program.reflection(0));
    }
};
} // namespace ilemu::runtime_detail

int main()
{
    ilemu::runtime_detail::Arm64HostGlesSamplingCheck::check_slice();
    check_region_cache();
    check_range_reservation();
    check_wrapped_returns();
    check_deep_returns_and_fp();
    check_vertex_packing();
    check_pending_slice_ticks();
    check_gate_translations();
    check_shared_code_journal();
    check_dispatch_and_reentry();
    check_gles(false);
    check_gles(true);
    if (const auto* path = std::getenv("ILEMU_N51_DYLD_CACHE"))
        check_n51(path);
    auto cache = std::make_shared<SharedA64CodeCache>();
    AddressSpace64 first, second, third;
    map_code(first);
    map_code(second);
    map_code(third, true);
    prepare(first, 1);
    prepare(second, 2);
    prepare(third, 3);
    Cpu64 a(first, arm64_counter_frequency, cache);
    Cpu64 b(second, arm64_counter_frequency, cache);
    Cpu64 c(third, arm64_counter_frequency, cache);

    exercise(a, first, 1, 11);
    const auto cold = cache->stats();
    assert(cold.misses >= 4 && cold.blocks_emitted == cold.misses && cold.bytes_emitted);
    exercise(b, second, 2, 11);
    assert(cache->stats().hits > cold.hits && cache->stats().misses == cold.misses);
    assert(first.read64(data) == 2 && a.state().tpidr_el0 == 301);
    // Re-enter the same shared indirect branch on each CPU with distinct
    // TLS and private call targets, including the warm dispatch-table path.
    for (unsigned repeat = 0; repeat < 2; ++repeat) {
        exercise(a, first, 1, 11);
        exercise(b, second, 2, 11);
        assert(a.state().tpidr_el0 == 301 && b.state().tpidr_el0 == 302);
        assert(a.state().tpidrro_el0 == 201 && b.state().tpidrro_el0 == 202);
    }
    const auto warm = cache->stats();
    exercise(c, third, 3, 33);
    assert(cache->stats().hits == warm.hits && cache->stats().misses == warm.misses);
    a.clear_cache();
    exercise(a, first, 1, 11);
    exercise(b, second, 2, 11);
    assert(cache->stats().misses == cold.misses && cache->stats().clears == 0);

    // Hold both reservations simultaneously. The same VA has different
    // backing and expected values, so sharing the first monitor would fail.
    for (auto* cpu : { &a, &b }) {
        cpu->state().pc = base + 60 * 4;
        const auto result = cpu->run(2);
        assert(!result.fault && !result.exception && cpu->state().pc == base + 62 * 4);
    }
    run(a, base + 62 * 4, 8);
    run(b, base + 62 * 4, 8);
    assert(a.state().x[8] == 0 && b.state().x[8] == 0);

    assert(b.set_instruction_fetch_override(base + 44 * 4, svc8));
    run(b, base + 40 * 4, 8);
    run(a, base + 40 * 4, 7);
    run(a, base + 32 * 4, 7);
    run(a, base + 48 * 4, 7);
    b.state().x[10] = base + 33 * 4;
    a.state().x[10] = base + 33 * 4;
    run(a, base + 52 * 4, 7);
    run(b, base + 52 * 4, 7); // prime indirect dispatch
    // A bypass executes the original through Step. Both the entry block and the
    // unrelated indirect target stay hot in fast dispatch; invalidating only
    // the indirect target should trigger a single slab lookup.
    b.set_instruction_fetch_bypass(base + 44 * 4);
    run(b, base + 44 * 4, 7);
    const auto hits = cache->stats().hits;
    run(b, base + 52 * 4, 7);
    assert(cache->stats().hits == hits);
    b.invalidate_cache_range(base + 33 * 4, 4);
    run(b, base + 52 * 4, 7);
    assert(cache->stats().hits == hits + 1);
    assert(b.set_instruction_fetch_override(base + 33 * 4, svc9));
    run(b, base + 52 * 4, 9);
    run(b, base + 32 * 4, 9);
    run(b, base + 48 * 4, 9);
    const auto old = b.state().x[9];
    b.set_instruction_fetch_bypass(base + 33 * 4);
    run(b, base + 33 * 4, 7);
    assert(b.state().x[9] == old + 1);
    run(b, base + 33 * 4, 9);
    run(a, base + 52 * 4, 7);
    run(a, base + 32 * 4, 7);
    run(a, base + 48 * 4, 7);
    b.remove_instruction_fetch_override(base + 33 * 4);
    run(b, base + 33 * 4, 7);
    assert(cache->stats().excluded_pcs == 2);

    assert(first.map(base + 2 * page, page, rw));
    assert(first.write32(base + 2 * page, svc8));
    assert(first.protect(base + 2 * page, page, rx));
    run(a, base + 2 * page - 4, 8);
    auto child = first.clone();
    assert(child->immutable_code_regions().size() == 1);
    assert(child->unmap(base + page, page));
    assert(child->immutable_code_regions().empty());
    assert(first.immutable_code_regions().size() == 1);

    std::thread other([&] { exercise(b, second, 2, 11); });
    exercise(a, first, 1, 11);
    other.join();
    assert(second.protect(base + page, page, rw));
    assert(second.immutable_code_regions().empty());
    assert(second.write32(base + page, 0xd28002c0)); // mov x0,#22
    assert(second.protect(base + page, page, rx));
    const auto detached = cache->stats();
    Arm64PerfEvents events;
    arm64_perf_events = &events;
    exercise(b, second, 2, 22);
    arm64_perf_events = nullptr;
    assert(events.cache_clears == 0); // detached both pages without a private reset
    assert(cache->stats().hits == detached.hits);
    exercise(a, first, 1, 11);
    assert(cache->stats().hits == detached.hits);
    a.invalidate_cache_range(base, 4);
    exercise(a, first, 1, 11);
    assert(cache->stats().hits > detached.hits && cache->stats().misses == detached.misses &&
        cache->stats().domains_registered == 1);

    // A direct branch across registered domains must recheck the caller's
    // mappings. Use the copied, verified Mach-O segment path for the target.
    constexpr auto target = base + 3 * page;
    auto sibling = first.clone();
    auto install = [&](AddressSpace64& space, std::uint32_t word) {
        assert(space.map(target, page, rx));
        assert(space.copy_in(target, std::as_bytes(std::span { &word, 1 })));
        assert(space.mark_verified_code(target, 4, 0));
    };
    install(first, svc8);
    install(*sibling, svc9);
    Cpu64 d(*sibling, arm64_counter_frequency, cache);
    run(a, base + 56 * 4, 8);
    run(d, base + 56 * 4, 9);
    assert(cache->stats().domains_registered == 2);
    const auto before = cache->stats();
    Cpu64 incompatible(first, arm64_counter_frequency + 1, cache);
    run(incompatible, base + 56 * 4, 8);
    assert(cache->stats().hits == before.hits && cache->stats().misses == before.misses);
    assert(first.protect(target, page, rx));
    assert(first.immutable_code_regions().size() == 1);
}
