#include "mach/mach_namespace.hpp"
#include <cassert>
#include <cstdint>

using namespace ilemu::xnu::ipc;

int main()
{
    MachNamespaceTable names;
    constexpr auto send = type_mask(Right::Send);
    constexpr auto receive = type_mask(Right::Receive);
    constexpr auto once = type_mask(Right::SendOnce);
    names.create_task(1U);
    names.create_task(2U);
    assert(!names.install(1U, 3U, 8U, send));
    assert(names.install(1U, 0x603U, 8U, send));
    assert(!names.install(1U, 0x613U, 9U, send));
    assert(!names.lookup(1U, 0x613U));
    assert(names.install(2U, 0x603U, 9U, receive));
    assert(names.resolve(1U, 0x603U) == 8U);
    assert(names.resolve(2U, 0x603U) == 9U);
    const auto first = *names.allocate(1U, 10U, send | receive);
    assert(first == first_dynamic_name);
    assert(names.copyout(1U, 10U, send) == first);
    assert(names.user_references(1U, first, Right::Send) == 2U);
    const auto send_once1 = *names.copyout(1U, 10U, once);
    const auto send_once2 = *names.copyout(1U, 10U, once);
    assert(send_once1 != send_once2);
    assert(names.destroy_name(1U, first));
    auto current = *names.allocate(1U, 11U, send);
    assert((current >> 8U) == (first >> 8U));
    assert((current & 0xffU) == 7U);
    assert(!names.lookup(1U, first));
    assert(!names.rename(1U, current, 0x607U));
    assert(names.rename(1U, current, 0x90003U));
    assert(!names.lookup(1U, current));
    assert(names.resolve(1U, 0x90003U) == 11U);
    current = *names.allocate(1U, 12U, send);
    for (std::uint32_t i = 0; i < 128U; ++i) {
        const auto stale = current;
        assert(names.deallocate(1U, stale));
        current = *names.allocate(1U, 12U, send);
        assert((current >> 8U) == (stale >> 8U));
        assert((current & 3U) == 3U);
        assert(!names.lookup(1U, stale));
    }
    const auto dead = names.mark_object_dead(10U);
    assert(dead.size() == 2U);
    assert(names.type(1U, send_once1) == type_mask(Right::DeadName));
    assert(names.type(1U, send_once2) == type_mask(Right::DeadName));
    const auto entries = names.entries(1U);
    for (std::size_t i = 1; i < entries.size(); ++i)
        assert(entries[i - 1U].name < entries[i].name);
    names.destroy_task(1U);
    assert(!names.lookup(1U, current));
    assert(names.resolve(2U, 0x603U) == 9U);
}
