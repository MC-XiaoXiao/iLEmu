#include "mach/mach_namespace.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <cassert>
#include <cstdint>
#include <semaphore>
#include <thread>
#include <vector>

using namespace ilemu::xnu::ipc;

static void name_semantics()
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

static void independent_spaces()
{
    MachNamespaceTable names;
    constexpr auto send = type_mask(Right::Send);
    names.create_task(1U);
    names.create_task(2U);
    auto first = names.lock(1U);
    const auto name = *first.allocate(10U, send);
    std::thread writer([&] {
        const auto other = *names.copyout(2U, 20U, send);
        assert(names.rename(2U, other, 0x603U));
        assert(names.resolve(2U, 0x603U) == 20U);
        names.create_task(3U);
        assert(names.install(3U, 0x603U, 30U, send));
        names.destroy_task(3U);
    });
    writer.join();
    assert(first.resolve(name) == 10U);
    assert(first.copyout(10U, send) == name);
    assert(first.user_references(name, Right::Send) == 2U);
}

static void concurrent_copyout()
{
    MachNamespaceTable names;
    constexpr auto send = type_mask(Right::Send);
    constexpr unsigned writers = 8U, copies = 256U;
    names.create_task(1U);
    const auto name = *names.copyout(1U, 10U, send);
    std::barrier start { writers };
    std::vector<std::thread> threads;
    for (unsigned writer = 0U; writer < writers; ++writer) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            for (unsigned copy = 0U; copy < copies; ++copy)
                assert(names.copyout(1U, 10U, send) == name);
        });
    }
    for (auto& thread : threads)
        thread.join();
    assert(names.entries(1U).size() == 1U);
    assert(names.user_references(1U, name, Right::Send) == 1U + writers * copies);
    assert(names.right_reference_count(10U, Right::Send) == 1U + writers * copies);
}

static void ordered_transactions()
{
    MachNamespaceTable names;
    constexpr auto send = type_mask(Right::Send);
    constexpr unsigned transfers = 256U;
    names.create_task(1U);
    names.create_task(2U);
    assert(names.install(1U, 0x603U, 10U, send, transfers + 1U));
    assert(names.install(2U, 0x603U, 10U, send, transfers + 1U));
    std::barrier start { 2 };
    const auto transfer = [&](bool reverse) {
        const std::array<TaskId, 3> tasks = reverse
            ? std::array<TaskId, 3> { 2U, 1U, 2U }
            : std::array<TaskId, 3> { 1U, 2U, 1U };
        start.arrive_and_wait();
        for (unsigned i = 0U; i < transfers; ++i) {
            auto spaces = names.lock(tasks);
            assert(spaces.size() == 2U);
            assert(spaces[0] && spaces[0].task() == 1U);
            assert(spaces[1] && spaces[1].task() == 2U);
            auto& source = spaces[reverse ? 1U : 0U];
            auto& target = spaces[reverse ? 0U : 1U];
            assert(source.modify_references(0x603U, Right::Send, -1));
            assert(target.copyout(10U, send) == 0x603U);
        }
    };
    std::thread forward { transfer, false }, reverse { transfer, true };
    forward.join();
    reverse.join();
    assert(names.user_references(1U, 0x603U, Right::Send) == transfers + 1U);
    assert(names.user_references(2U, 0x603U, Right::Send) == transfers + 1U);
    assert(names.right_reference_count(10U, Right::Send) == 2U * (transfers + 1U));
    const auto dead = names.mark_object_dead(10U);
    assert(dead.size() == 2U && dead[0].task == 1U && dead[1].task == 2U);
    assert(names.right_reference_count(10U, Right::Send) == 0U);
    assert(names.right_reference_count(10U, Right::DeadName) == 2U * (transfers + 1U));
}

static void namespace_lifetime()
{
    MachNamespaceTable names;
    constexpr auto send = type_mask(Right::Send);
    assert(!names.allocate(1U, 10U, send));
    assert(!names.contains_task(1U));
    names.create_task(1U);
    names.create_task(2U);
    std::binary_semaphore destroying { 0 };
    std::atomic_bool destroyed { false };
    std::thread destroyer;
    {
        auto space = names.lock(1U);
        assert(space && space.install(0x603U, 10U, send));
        destroyer = std::thread([&] {
            destroying.release();
            names.destroy_task(1U);
            destroyed.store(true, std::memory_order_release);
        });
        destroying.acquire();
        assert(names.copyout(2U, 20U, send));
        assert(!destroyed.load(std::memory_order_acquire));
        assert(space.resolve(0x603U) == 10U);
        assert(space.copyout(10U, send) == 0x603U);
    }
    destroyer.join();
    assert(destroyed.load(std::memory_order_acquire));
    assert(!names.contains_task(1U));
    assert(!names.install(1U, 0x603U, 10U, send));
    assert(!names.allocate(1U, 10U, send));
    assert(!names.copyout(1U, 10U, send));
    assert(!names.copyout_at_name(1U, 10U, send, 0x603U));
    assert(names.entries(1U).empty());
    {
        const std::array<TaskId, 3> tasks { 2U, 1U, 2U };
        auto spaces = names.lock(tasks);
        assert(spaces.size() == 2U);
        assert(!spaces[0] && spaces[0].task() == 1U);
        assert(spaces[1] && spaces[1].task() == 2U);
        assert(!spaces[0].copyout(10U, send));
        assert(spaces[1].resolve(*spaces[1].name_for(20U)) == 20U);
    }
    names.create_task(1U);
    assert(names.contains_task(1U));
    assert(names.entries(1U).empty());
    assert(names.copyout(1U, 30U, send) == first_dynamic_name);
}

static void concurrent_retirement()
{
    MachNamespaceTable names;
    constexpr auto send = type_mask(Right::Send);
    names.create_task(2U);
    const auto survivor = *names.copyout(2U, 20U, send);
    for (unsigned iteration = 0U; iteration < 128U; ++iteration) {
        names.create_task(1U);
        std::barrier start { 2 };
        std::thread writer([&] {
            start.arrive_and_wait();
            for (unsigned copy = 0U; copy < 64U; ++copy) {
                const auto name = names.copyout(1U, 10U, send);
                if (name)
                    assert(*name == first_dynamic_name);
            }
        });
        start.arrive_and_wait();
        names.destroy_task(1U);
        writer.join();
        assert(!names.contains_task(1U));
        assert(names.entries(1U).empty());
        assert(names.resolve(2U, survivor) == 20U);
    }
}

int main()
{
    name_semantics();
    independent_spaces();
    concurrent_copyout();
    ordered_transactions();
    namespace_lifetime();
    concurrent_retirement();
}
