// SPDX-License-Identifier: MPL-2.0
#include "foundation/host_completion.hpp"
#include "foundation/io_event.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

namespace {
void test_io_deadlines()
{
    using ilemu::IoEventQueue;
    IoEventQueue events;
    unsigned wakes = 0;
    events.set_wake([&] { ++wakes; });
    assert(!events.pending() && !events.next_deadline() && events.take().empty());

    const auto future = IoEventQueue::Clock::time_point::max();
    const auto past = IoEventQueue::Clock::time_point::min();
    events.schedule(1, future);
    events.schedule(1, future);
    events.schedule(2, future);
    assert(!events.pending() && events.next_deadline() == future);
    assert(events.take().empty() && wakes == 1);

    events.publish(3);
    events.publish(3);
    events.schedule(4, past);
    events.schedule(3, past);
    assert(events.pending() && events.next_deadline() == past && wakes == 3);
    assert((events.take() == std::vector<std::uint64_t> { 3, 4 }));
    assert(!events.pending() && events.next_deadline() == future && wakes == 3);

    events.schedule(1, std::nullopt);
    assert(events.next_deadline() == future && wakes == 3);
    events.schedule(2, std::nullopt);
    assert(!events.pending() && !events.next_deadline() && wakes == 4);
    assert(events.take().empty());

    events.schedule(5, past);
    assert(!events.pending());
    assert((events.take() == std::vector<std::uint64_t> { 5 }));
    assert(!events.pending() && !events.next_deadline() && events.take().empty());
    assert(wakes == 5);
}

void test_concurrent_publication()
{
    ilemu::HostCompletionQueue completions;
    ilemu::IoEventQueue events;
    std::atomic_bool done { false };
    constexpr std::uint64_t event_count = 4096;
    const auto past = ilemu::IoEventQueue::Clock::time_point::min();
    assert(completions.take().empty() && events.take().empty());

    std::thread producer { [&] {
        for (std::uint64_t i = 0; i < event_count; ++i) {
            completions.publish({ 7, i });
            if (i % 2 == 0)
                events.publish(i);
            else
                events.schedule(i, past);
        }
        done.store(true, std::memory_order_release);
    } };

    std::uint64_t next_completion = 0;
    std::uint64_t received_events = 0;
    std::vector<bool> received(event_count);
    const auto drain = [&] {
        for (const auto token : completions.take()) {
            assert(token.processor == 7 && token.generation == next_completion);
            ++next_completion;
        }
        for (const auto object : events.take()) {
            assert(object < event_count && !received[object]);
            received[object] = true;
            ++received_events;
        }
    };
    while (!done.load(std::memory_order_acquire))
        drain();
    drain();
    producer.join();
    assert(next_completion == event_count && received_events == event_count);
    assert(!completions.pending() && !events.pending() && !events.next_deadline());
}
} // namespace

int main()
{
    test_io_deadlines();
    test_concurrent_publication();
}
