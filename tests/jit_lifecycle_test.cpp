// SPDX-License-Identifier: MPL-2.0
#include "jit_lifecycle.hpp"
#include <cassert>
#include <future>

using namespace ilemu;
using namespace ilemu::runtime_detail;

int main()
{
    using Class = JitCodeCacheClass;
    using Transition = JitClassTransition;
    constexpr auto mib = JitCodeCacheGovernor::bytes_per_mebibyte;
    JitCodeCacheGovernor governor(16 * mib, 128 * mib,
        { execution::NativeCacheLayout::Storage::Shared, 16 * mib },
        JitCodeCacheGovernor::Sizing::Interactive);
    HostResourceController resources;
    RuntimeReaper reaper;
    ProcessExecutionPolicy policy;
    assert(classify_jit_image(policy, false, false) == Class::Background);
    assert(classify_jit_image(policy, false, true) == Class::Foreground);
    policy.set_role(DarwinProcessRole::FocalUi);
    assert(classify_jit_image(policy, false, false) == Class::Foreground);
    assert(classify_jit_image(policy, true, false) == Class::BootCritical);

    auto parent = std::make_unique<AddressSpace>();
    constexpr auto code = AddressSpace::page_size;
    parent->map(code, code, MemoryPermission::Read | MemoryPermission::Write |
        MemoryPermission::Execute);
    assert(parent->write32(code, 0xe1a00000)); // ARM NOP
    for (const bool forked : { false, true }) {
        Runtime child;
        child.memory = forked ? parent->clone() : std::make_unique<AddressSpace>();
        child.cpus = std::make_unique<CpuCluster>(1, *child.memory);
        child.jit_cache_reservation = governor.reserve(1);
        const auto capacity = [&] { return child.jit_cache_reservation->shared_slab_bytes(); };
        assert(capacity() == 16 * mib);
        child.cpus->set_jit_code_cache_size(capacity());
        auto& cpu = child.cpus->cpu(0);
        const auto translate = [&] {
            cpu.set_cpsr(0x10);
            cpu.registers()[15] = code;
            const auto result = cpu.step();
            assert(!result.fault && cpu.registers()[15] == code + 4);
        };
        const auto apply = [&](Class desired, Transition transition) {
            return apply_jit_class(child, desired, transition, governor, reaper, resources);
        };
        if (forked) {
            translate();
            assert(child.cpus->jit_code_cache_bytes() != 0);
            governor.refresh_actual(*child.jit_cache_reservation, child.cpus->jit_code_cache_bytes());
        } else {
            child.memory->map(code, code, MemoryPermission::Read | MemoryPermission::Write |
                MemoryPermission::Execute);
            assert(child.memory->write32(code, 0xe1a00000));
        }
        const auto install = [&](Class desired, Transition transition) {
            const auto epoch = child.begin_image_transition(resources);
            cpu.reset();
            const bool resized = apply(desired, transition);
            child.activate_image_epoch(epoch);
            return resized;
        };
        const auto previous = child.cpus->native_code_ranges(0).code.storage_generation;
        assert(install(Class::BootCritical, forked ? Transition::ReplacedImage : Transition::FreshImage));
        assert(capacity() == 64 * mib && governor.total_actual() == 0);
        assert(child.cpus->native_code_ranges(0).code.storage_generation > previous);
        assert(child.cpus->jit_code_cache_bytes() == 0);
        translate();
        assert(!apply(Class::Background, Transition::Live));
        assert(child.jit_cache_class == Class::BootCritical);
        assert(!install(Class::BootCritical, Transition::ReplacedImage));
        translate();
        assert(install(Class::Background, Transition::ReplacedImage));
        assert(capacity() == 16 * mib);
        translate();
        std::promise<void> started;
        auto token = resources.submit_cancellable(HostWorkKind::BackgroundCompile, std::nullopt,
            [&](const HostWorkToken& active) {
                started.set_value();
                while (!active.cancelled()) std::this_thread::yield();
            });
        assert(token);
        child.precompile_tasks.push_back({ token, JitPrecompileTarget::NativeCode, {} });
        assert(started.get_future().wait_for(std::chrono::seconds{5}) == std::future_status::ready);
        const auto epoch = child.work_epoch.current();
        assert(apply(Class::Foreground, Transition::Live));
        assert(token->finished() && token->cancelled() && child.work_epoch.current() == epoch);
        assert(capacity() == 64 * mib && cpu.registers()[15] == code + 4);
        translate();
        assert(!apply(Class::Foreground, Transition::Live));
        assert(!apply(Class::Background, Transition::Live));
        assert(capacity() == 64 * mib);
        assert(!install(Class::Foreground, Transition::ReplacedImage));
    }
}
