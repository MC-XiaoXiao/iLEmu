#include "mach/ipc_mqueue.hpp"
#include "mach/mach_receive_wait_queue.hpp"
#include "mach/receive_queue_generation.hpp"
#include <barrier>
#include <cassert>
#include <thread>
#include <vector>

using namespace ilemu;
struct Message {
    std::vector<std::byte> bytes;
    struct { unsigned override_tier { }; } qos;
    bool queue_reserved { };
    unsigned identity { };
};
struct Receive {
    std::optional<std::uint32_t> receive_object;
    std::size_t processor { };
    std::uint64_t wait_queue_sequence { };
    std::uint32_t receive_size { 4096U }, options { };
    std::optional<std::uint64_t> deadline;
};
using Queue = IpcMqueue<Message, Receive>;
using State = Queue::ReceiveState;
using SendState = Queue::SendState;
using Registry = MachReceiveWaitQueue<Message, Receive>;

static Queue::Handle make_queue(unsigned object, bool set = false)
{
    return std::make_shared<Queue>(object, set,
        [](const Message& message, const Receive&) { return message.bytes.size() + 8U; },
        [](unsigned) { });
}
static Message message(unsigned identity)
{
    Message result;
    result.identity = identity;
    result.bytes.resize(64U);
    return result;
}
static Queue::ReceiverHandle receiver(const Queue::Handle& queue,
    std::uint64_t sequence, const std::shared_ptr<HostCompletionQueue>& completions,
    unsigned size = 4096U, unsigned options = 0U)
{
    auto ticket = std::make_shared<Queue::Receiver>();
    ticket->task = 10U;
    ticket->receive = { queue->object, sequence, sequence, size, options, { } };
    ticket->queue = queue;
    ticket->completions = completions;
    ticket->completion = { sequence, sequence };
    queue->add_receiver(ticket, 0U);
    return ticket;
}
static Queue::SenderHandle sender(const Queue::Handle& queue,
    unsigned identity, const std::shared_ptr<HostCompletionQueue>& completions)
{
    auto ticket = std::make_shared<Queue::Sender>();
    ticket->message = message(identity);
    ticket->task = 10U;
    ticket->processor = identity;
    ticket->destination = queue->object;
    ticket->queue = queue;
    ticket->completions = completions;
    ticket->completion = { identity, identity };
    queue->add_sender(ticket, 0U);
    return ticket;
}
static void fifo_and_sets()
{
    auto port = make_queue(1U), set = make_queue(2U, true), other_set = make_queue(3U, true);
    auto completions = std::make_shared<HostCompletionQueue>();
    port->link(set, 2U);
    port->link(other_set, 4U);
    auto direct = receiver(port, 3U, completions);
    auto set_first = receiver(set, 100U, completions);
    auto set_second = receiver(other_set, 5U, completions);
    auto first = message(1U), second = message(2U), third = message(3U);
    assert(port->post(first, 0U));
    assert(set_first->state == State::MessageReady && set_first->message->identity == 1U);
    assert(direct->state == State::Waiting && set_second->state == State::Waiting);
    assert(port->post(second, 0U));
    assert(direct->message->identity == 2U);
    assert(port->post(third, 0U));
    assert(set_second->message->identity == 3U);
    assert(port->sequence_number == 3U && port->message_count == 0U);
    assert(completions->take().size() == 3U);

    auto other = make_queue(4U);
    other->link(set, 6U);
    auto a = message(4U), b = message(5U), c = message(6U);
    assert(port->post(a, 0U));
    assert(port->post(b, 0U));
    assert(other->post(c, 0U));
    Receive receive;
    assert(set->select(receive, 0U)->message->identity == 4U);
    assert(set->select(receive, 0U)->message->identity == 6U);
    assert(set->select(receive, 0U)->message->identity == 5U);
    assert(!set->select(receive, 0U));
    assert(set->ready_members().empty() && other_set->ready_members().empty());
    port->unlink(set);
    port->unlink(other_set);
    other->unlink(set);
}
static void large_and_completion_precedence()
{
    auto port = make_queue(1U);
    auto completions = std::make_shared<HostCompletionQueue>();
    auto small = receiver(port, 1U, completions, 68U, 4U);
    auto enough = receiver(port, 2U, completions);
    auto value = message(1U);
    assert(port->post(value, 0U));
    assert(small->state == State::TooLarge && !small->message);
    assert(enough->state == State::MessageReady && enough->sequence_number == 0U);
    assert(port->sequence_number == 1U && port->message_count == 0U);
    assert(!port->finish_receiver(*enough, State::TimedOut));
    port->deactivate(0U);
    assert(enough->state == State::MessageReady && enough->message->identity == 1U);
    assert(completions->take().size() == 2U);

    port = make_queue(2U);
    auto queued = message(2U);
    assert(port->post(queued, 0U));
    Receive receive;
    receive.receive_size = 68U;
    receive.options = 4U;
    auto large = port->select(receive, 0U);
    assert(large->state == State::TooLarge && port->message_count == 1U);
    assert(port->sequence_number == 0U);
    receive.options = 0U;
    assert(port->select(receive, 0U)->message->identity == 2U);
    assert(port->message_count == 0U && port->sequence_number == 1U);
}
static void sender_reservations()
{
    auto port = make_queue(1U);
    port->queue_limit = 1U;
    auto completions = std::make_shared<HostCompletionQueue>();
    auto initial = message(1U);
    assert(port->reserve(initial) && port->post(initial, 0U));
    auto first = sender(port, 2U, completions), second = sender(port, 3U, completions);
    assert(first->state == SendState::Waiting && second->state == SendState::Waiting);
    Receive receive;
    assert(port->select(receive, 0U)->message->identity == 1U);
    assert(first->state == SendState::Granted && second->state == SendState::Waiting);
    assert(first->message.queue_reserved && port->message_count == 1U);
    auto younger = message(4U);
    assert(!port->reserve(younger));
    assert(!port->interrupt_sender(*first, SendState::TimedOut, 0U));
    port->cancel_sender(*first, SendState::Cancelled, 0U);
    assert(!first->message.queue_reserved && second->state == SendState::Granted);
    assert(port->message_count == 1U && !port->reserve(younger));
    assert(port->post(second->message, 0U));
    assert(port->select(receive, 0U)->message->identity == 3U);
    assert(port->message_count == 0U);
    assert(completions->take().size() == 2U);
}
static void concurrent_ticket_ownership()
{
    for (unsigned iteration = 0U; iteration < 128U; ++iteration) {
        auto port = make_queue(1U);
        auto completions = std::make_shared<HostCompletionQueue>();
        auto ticket = receiver(port, 1U, completions);
        std::barrier start { 3 };
        std::thread producer([&] { auto value = message(1U); start.arrive_and_wait(); assert(port->post(value, 0U)); });
        std::thread timeout([&] { start.arrive_and_wait(); port->finish_receiver(*ticket, State::TimedOut); });
        start.arrive_and_wait();
        producer.join(); timeout.join();
        assert(completions->take().size() == 1U);
        assert(ticket->state == State::TimedOut || ticket->state == State::MessageReady);
        if (ticket->state == State::MessageReady)
            assert(ticket->message && port->message_count == 0U);
        else {
            assert(!ticket->message && port->message_count == 1U);
            assert(port->select(Receive { }, 0U)->message->identity == 1U);
        }
    }
    // Registry cancellation drops its last ticket reference while a producer
    // has only port-local handles. The retained ticket remains inspectable and
    // the message has exactly one owner after either winner.
    for (unsigned iteration = 0U; iteration < 128U; ++iteration) {
        auto port = make_queue(1U);
        auto completions = std::make_shared<HostCompletionQueue>();
        Registry registry;
        registry.set_queue_resolver([&](unsigned) { return port; });
        Receive receive { 1U, 1U, 1U };
        registry.wait(10U, receive, completions, { 1U, 1U }, 0U);
        auto retained = registry.handle(1U);
        std::barrier start { 2 };
        std::thread producer([&] { auto value = message(1U); start.arrive_and_wait(); assert(port->post(value, 0U)); });
        start.arrive_and_wait();
        unsigned discarded = 0U;
        registry.cancel(10U, { }, [&](Message&) { ++discarded; });
        producer.join();
        assert(!registry.find(1U));
        assert(retained->state == State::Interrupted || retained->state == State::MessageReady);
        assert(discarded + port->message_count == 1U);
        assert(!retained->message);
    }
}
static void independent_queues_and_generation()
{
    xnu::ipc::ReceiveQueueGeneration generation;
    auto port = make_queue(1U), other = make_queue(2U);
    std::unique_lock held { port->mutex };
    std::thread producer([&] { auto value = message(1U); assert(other->post(value, 0U)); });
    producer.join(); // No global or unrelated mqueue mutex in ordinary post.
    held.unlock();
    const auto before = generation.snapshot();
    constexpr unsigned writers = 4U, changes = 1000U;
    std::vector<std::thread> threads;
    for (unsigned writer = 0U; writer < writers; ++writer)
        threads.emplace_back([&, writer] {
            auto observed = generation.snapshot();
            for (unsigned i = 0U; i < changes; ++i) {
                generation.note_enqueue(writer + 1U);
                const auto current = generation.snapshot();
                assert(current >= observed);
                observed = current;
            }
        });
    for (auto& thread : threads) thread.join();
    assert(generation.snapshot() == before + writers * changes);
    for (unsigned object = 1U; object <= writers; ++object) {
        assert(generation.snapshot(object) > before);
        xnu::ipc::ReceiveQueueGeneration::DependencyMask mask;
        generation.add_dependency(mask, object);
        assert(generation.changed_since(before, mask, 256U));
    }
}
static void exact_transitions_and_validation()
{
    unsigned changes = 0U;
    auto port = std::make_shared<Queue>(1U, false,
        [](const Message& value, const Receive&) { return value.bytes.size(); },
        [&](unsigned) { ++changes; });
    port->service(0U);
    port->grant(0U);
    assert(port->take_messages(0U).empty());
    assert(port->remove_messages([](const auto&) { return true; }, 0U).empty());
    assert(changes == 0U);
    Registry registry;
    registry.set_queue_resolver([&](unsigned) { return port; });
    auto completions = std::make_shared<HostCompletionQueue>();
    registry.wait(10U, Receive { 1U, 1U, 1U }, completions, { 1U, 1U }, 0U);
    registry.visit_receivers(1U, [&](auto& ticket) {
        // Validation acquires namespace before completing the port ticket.
        // Reentering the port here must be possible after its snapshot.
        assert(!port->full());
        assert(registry.complete(ticket, State::PortChanged));
    });
    assert(changes == 1U);
    auto value = message(1U);
    assert(port->post(value, 0U));
    assert(changes == 2U);
    assert(port->remove_messages([](const auto&) { return false; }, 0U).empty());
    assert(changes == 2U);
    assert(port->take_messages(0U).size() == 1U);
    assert(changes == 3U);
    port->deactivate(0U);
    assert(changes == 4U);
    port->deactivate(0U);
    assert(port->take_messages(0U, true).empty());
    assert(changes == 4U);
}
int main()
{
    fifo_and_sets();
    large_and_completion_precedence();
    sender_reservations();
    concurrent_ticket_ownership();
    independent_queues_and_generation();
    exact_transitions_and_validation();
}
