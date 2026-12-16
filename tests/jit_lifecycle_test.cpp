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
        { execution::NativeCacheLayout::Storage::Shared, 32 * mib },
        JitCodeCacheGovernor::Sizing::Interactive);
    HostResourceController resources;
    RuntimeReaper reaper;
    ProcessExecutionPolicy policy;
    using Size = JitSlabSize;
    policy.set_spawn_policy(DarwinProcessType::InteractiveDaemon, XnuQosTier::Unspecified, {});
    const auto ordinary = classify_jit_image(policy, {});
    const auto boot = classify_jit_image(policy, { .boot = true });
    const auto scanout = classify_jit_image(policy, { .scanout = true });
    const auto foreground = classify_jit_image(policy, { .foreground = true });
    assert(ordinary.retention == Class::Background && ordinary.slab == Size::Standard);
    assert(boot.retention == Class::BootCritical && boot.slab == Size::Standard);
    assert(scanout.retention == Class::BootCritical && scanout.slab == Size::Large);
    assert(foreground.retention == Class::Foreground && foreground.slab == Size::Large);
    assert(classify_jit_image(policy, { .input = true }).slab == Size::Large);
    ProcessExecutionPolicy daemon;
    daemon.set_spawn_policy(DarwinProcessType::AdaptiveDaemon, XnuQosTier::Unspecified, {});
    const auto boost = xnu::ipc::ImportanceAssertion::create(daemon.importance(), {}, true);
    assert(boost && daemon.importance()->boosted());
    assert(classify_jit_image(daemon, {}).slab == Size::Standard);
    for (const auto role : { DarwinProcessRole::FocalUi, DarwinProcessRole::Ui }) {
        policy.set_role(role);
        assert(classify_jit_image(policy, {}).slab == Size::Large);
    }
    policy.set_role(DarwinProcessRole::NonFocalUi);
    assert(classify_jit_image(policy, {}).slab == Size::Standard);
    assert(governor.reserve(1, boot.retention)->shared_slab_bytes() == 32 * mib);
    assert(governor.shared_capacity(Size::Large) == 64 * mib);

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
        assert(capacity() == 32 * mib);
        child.cpus->set_jit_code_cache_size(capacity());
        auto& cpu = child.cpus->cpu(0);
        const auto translate = [&] {
            cpu.set_cpsr(0x10);
            cpu.registers()[15] = code;
            const auto result = cpu.step();
            assert(!result.fault && cpu.registers()[15] == code + 4);
        };
        auto now = std::chrono::steady_clock::now();
        const auto apply = [&](JitImagePolicy desired, Transition transition, bool eviction = false) {
            return apply_jit_class(child, desired, transition, governor, reaper, resources, now, eviction);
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
        const auto install = [&](JitImagePolicy desired, Transition transition) {
            const auto epoch = child.begin_image_transition(resources);
            cpu.reset();
            const bool resized = apply(desired, transition);
            child.activate_image_epoch(epoch);
            return resized;
        };
        const auto previous = child.cpus->native_code_ranges(0).code.storage_generation;
        assert(install(scanout, forked ? Transition::ReplacedImage : Transition::FreshImage));
        assert(capacity() == 64 * mib && governor.total_actual() == 0);
        assert(child.cpus->native_code_ranges(0).code.storage_generation > previous);
        assert(child.cpus->jit_code_cache_bytes() == 0);
        translate();
        assert(!apply(ordinary, Transition::Live));
        assert(child.jit_cache_class == Class::BootCritical);
        assert(!install(scanout, Transition::ReplacedImage));
        translate();
        assert(install(ordinary, Transition::ReplacedImage));
        assert(capacity() == 32 * mib);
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
        assert(!apply(foreground, Transition::Live));
        assert(!apply(ordinary, Transition::Live));
        now += std::chrono::seconds{1};
        assert(!apply(foreground, Transition::Live));
        assert(capacity() == 32 * mib && !token->cancelled());
        now += std::chrono::milliseconds{250};
        assert(apply(foreground, Transition::Live));
        assert(token->finished() && token->cancelled() && child.work_epoch.current() == epoch);
        assert(capacity() == 64 * mib && cpu.registers()[15] == code + 4);
        translate();
        assert(!apply(foreground, Transition::Live));
        assert(!apply(ordinary, Transition::Live));
        assert(capacity() == 64 * mib);
        assert(!install(foreground, Transition::ReplacedImage));
        assert(install(boot, Transition::ReplacedImage));
        assert(capacity() == 32 * mib && child.jit_cache_class == Class::BootCritical);
        assert(!install(ordinary, Transition::ReplacedImage));
        assert(!observe_jit_eviction(child, 0, true));
        assert(!observe_jit_eviction(child, 1024, false));
        assert(!observe_jit_eviction(child, 1024, true));
        assert(apply(ordinary, Transition::Live, observe_jit_eviction(child, 2048, true)));
        assert(capacity() == 64 * mib && child.jit_cache_class == Class::Background);
        assert(install(ordinary, Transition::ReplacedImage));
        assert(install(foreground, Transition::ReplacedImage));
        assert(capacity() == 64 * mib);
    }
}
