// SPDX-License-Identifier: MPL-2.0
#include "arm64_gles_bridge.hpp"
#include "arm64_host_gles.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "kernel/arm64_shared_region.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/cpu64.hpp"

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/backend/x64/a64_emit_x64.h>
#include <dynarmic/backend/x64/block_of_code.h>
#include <dynarmic/ir/basic_block.h>

#include <array>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <numeric>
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
        std::uint64_t ticks = 100;
        std::uint32_t instruction = svc7;

        std::uint64_t CanUseSharedDomain(VAddr pc) const override
        {
            return pc < base ? 0 : pc >= base + page ? 2 : shared ? 1 : 0;
        }
        std::optional<std::uint32_t> MemoryReadCode(VAddr pc) override
        {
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
    } outer, inner;
    check_fast_terminal(outer);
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
        const auto issue = [&](Gl operation) {
            gles.operations_[0] = operation;
            cpu.x[0] = 1;
            cpu.x[30] = app + 32;
            cpu.pc = app + 4;
            const bool handled = gles.dispatch_slice_local(memory, cpu,
                Arm64HostGles::gateway_svc, 1, display);
            assert(cpu.pc == (handled ? cpu.x[30] : app + 4));
            return handled;
        };
        // A completed draw failure precedes this query's invalid enum.
        auto failed = std::make_shared<GlesWorkResult>();
        failed->publish(false);
        auto target = std::make_shared<Arm64HostGles::Storage>();
        assert(Arm64HostGles::reserve_private_ticket());
        group.pending_private_draws.push_back({ 1, target, failed });
        group.pending_private_target = target.get();
        cpu.x[1] = UINT32_MAX;
        cpu.x[2] = data;
        assert(issue(Gl::GetIntegerv));
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::invalid_operation);
        assert(group.pending_private_draws.empty() && !group.pending_private_target);
        assert(issue(Gl::GetError) && cpu.x[0] == gles_abi::no_error);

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
        assert(issue(Gl::Uniform4fv) && context.error->exchange(0) == gles_abi::invalid_operation);
        assert(stored.back() == 7 && query("colors") == 2 && query("colors[0]") == 2);
        cpu.x[1] = 2;
        cpu.v[0][0] = std::bit_cast<std::uint32_t>(3.0F);
        assert(issue(Gl::Uniform4f) && stored.front() == 3 && stored.back() == 7);
        cpu.x[1] = 1;
        assert(issue(Gl::Uniform4f) && context.error->exchange(0) == gles_abi::invalid_operation);
        assert(!group.programs.link(context.program) && !program.reflection(0));
    }
};
} // namespace ilemu::runtime_detail

int main()
{
    ilemu::runtime_detail::Arm64HostGlesSamplingCheck::check_slice();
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
    // A bypass invalidates a private PC twice. Both the entry block and the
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
    exercise(b, second, 2, 22);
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
