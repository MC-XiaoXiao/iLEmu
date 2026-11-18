#include "mach/mach_receive_wait_queue.hpp"
#include <cassert>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>

using namespace ilemu;

struct Receive {
    std::optional<std::uint32_t> receive_object;
    std::size_t processor;
    std::uint64_t wait_queue_sequence;
};

int main()
{
    using Queue = MachReceiveWaitQueue<std::uint32_t, Receive>;
    Queue queue;
    std::map<std::uint32_t, Queue::WaitingReceivers> ports;
    ports.try_emplace(7U);
    ports.try_emplace(8U);
    queue.set_queue_resolver([&](std::uint32_t object) {
        const auto it = ports.find(object);
        return it == ports.end() ? nullptr : &it->second;
    });
    auto completions = std::make_shared<HostCompletionQueue>();
    Receive first { 7U, 1U, 1U };
    Receive second { 7U, 2U, 2U };
    Receive other { 8U, 3U, 3U };
    queue.wait(10U, first, completions, { 1U, 11U });
    queue.wait(10U, second, completions, { 2U, 12U });
    queue.wait(20U, other, completions, { 3U, 13U });
    assert(queue.first(7U)->task == 10U);
    assert(queue.first(8U)->receive.processor == 3U);

    auto* selected = queue.first(7U);
    selected->message = 42U;
    queue.complete(*selected, Queue::State::MessageReady);
    assert(completions->pending());
    assert(queue.first(7U)->receive.processor == 2U);
    assert(queue.find(1U)->message == 42U);
    assert(completions->take().size() == 1U);
    queue.retire(1U);
    assert(queue.find(1U) == nullptr);

    queue.changed(7U);
    assert(queue.first(7U) == nullptr);
    assert(queue.find(2U)->state == Queue::State::PortChanged);
    queue.cancel(20U, std::nullopt, [](std::uint32_t&) { assert(false); });
    assert(queue.find(3U) == nullptr);
    assert(!queue.first(8U));
    assert(completions->take().size() == 1U);
}
