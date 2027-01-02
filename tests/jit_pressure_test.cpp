// SPDX-License-Identifier: GPL-3.0-or-later
#include "foundation/jit_artifact.hpp"

#include <chrono>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace {
using namespace ilemu;

void check(bool ok)
{
    if (!ok)
        throw std::runtime_error("unexpected JIT pressure state");
}

JitArtifactKey key(unsigned id)
{
    JitArtifactKey k;
    k.content_identity.digest[0] = k.layout_identity.digest[0] = std::byte { 1 };
    k.location_descriptor = k.guest_pc = id * 4;
    k.host_isa = JitHostIsa::Arm64;
    return k;
}

JitArtifactData payload()
{
    JitArtifactData data;
    data.normalized_ir.resize(128U * 1024U);
    return data;
}

void trim()
{
    JitArtifactStore store;
    auto pinned = store.publish(key(1), payload());
    for (unsigned i = 2; i <= 24; ++i)
        check(store.publish(key(i), payload()) != nullptr);
    check(store.publish(key(25), payload(), JitArtifactRetention::BootWorkingSet) != nullptr);
    const auto before = store.stats().resident_bytes;
    JitArtifactStore::PressureTrim pass;
    const auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds { 2 };
    while (!pass.target) {
        check(!store.trim_resident_bytes(pass, [] { return true; }));
        if (!pass.target) {
            check(std::chrono::steady_clock::now() < timeout);
            std::this_thread::yield();
        }
    }
    check(pass.reclaimed == 0 && pass.target == before / 2);
    unsigned slices = 0;
    while (!store.trim_resident_bytes(pass, {})) {
        check(++slices < 1000);
    }
    check(slices >= 2 && store.stats().resident_bytes <= *pass.target);
    check(store.find(key(1)) == pinned && store.find(key(25)) != nullptr);
    check(!store.find(key(2)));
    JitArtifactStore::PressureTrim protected_only;
    protected_only.target = 0;
    protected_only.probes_left = store.size();
    while (!store.trim_resident_bytes(protected_only, {}))
        check(++slices < 2000);
    check(store.size() == 2);
}

void native_budget()
{
    constexpr std::size_t mib = 1024U * 1024U;
    JitArtifactLimits limits;
    limits.resident_bytes = limits.native_session_bytes = 128U * mib;
    limits.persistence_bytes = 256U * mib;
    limits.bound_native_residency(0);
    check(limits.resident_bytes == 128U * mib && limits.native_session_bytes == 128U * mib);
    limits.bound_native_residency(450916);
    check(limits.resident_bytes == 16U * mib && limits.native_session_bytes == 0);
    check(limits.persistence_bytes == 256U * mib);
    limits.resident_bytes = 8U * mib;
    limits.bound_native_residency(450916);
    check(limits.resident_bytes == 8U * mib);
}

void throttle()
{
    char path[] = "ilemu-pressure-XXXXXX";
    check(::mkdtemp(path) != nullptr);
    {
        JitArtifactStore store(std::filesystem::path { path } / "artifacts");
        store.set_writeback_pressure(true);
        check(store.publish(key(1), payload()) != nullptr);
        check(store.stats().writeback_enqueued == 0);
        store.set_writeback_pressure(false);
        check(store.publish(key(2), payload()) != nullptr);
        check(store.stats().writeback_enqueued == 1);
        store.cancel_writeback();
        store.set_writeback_pressure(false);
        check(store.publish(key(3), payload()) != nullptr);
        check(store.stats().writeback_enqueued == 1);
    }
    std::filesystem::remove_all(path);
}
}

int main()
{
    native_budget();
    trim();
    throttle();
}
