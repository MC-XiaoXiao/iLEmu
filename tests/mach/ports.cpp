#include "mach/mach_port_object.hpp"

#include <atomic>
#include <barrier>
#include <cassert>
#include <thread>
#include <vector>

using namespace ilemu;
using namespace ilemu::xnu::ipc;

struct Ports {
    Ports()
    {
        table.set_queue_factory([](std::uint32_t object, bool set) {
            return std::make_shared<PortMqueue>(object, set,
                [](const MachMessage& message, const PendingMachReceive&) {
                    return static_cast<std::uint32_t>(message.bytes.size());
                },
                [](std::uint32_t) { });
        });
    }
    PortObjectTable table;
};

static void independent_ports()
{
    Ports ports;
    assert(ports.table.create(1U, 10U));
    assert(ports.table.create(2U, 20U));
    const auto held = ports.table.lock(1U);
    assert(held);
    std::thread other([&] {
        assert(ports.table.set_guard(2U, 0x1234U, true));
        assert(ports.table.increment_make_send_count(2U));
        const auto snapshot = ports.table.lookup(2U);
        assert(snapshot && snapshot->guard == 0x1234U);
        assert(snapshot->strict_guard && snapshot->make_send_count == 1U);
        assert(ports.table.create(3U, 30U));
        ports.table.queue(3U)->deactivate(0U);
        assert(ports.table.erase(3U));
    });
    other.join();
    assert(held->receive_owner == 10U && ports.table.size() == 2U);
}

static void retained_lifetime()
{
    Ports ports;
    assert(ports.table.create(1U, 10U));
    assert(ports.table.create(2U, 20U));
    auto retained = ports.table.find(1U);
    const std::weak_ptr<PortObject> lifetime = retained;
    auto queue = ports.table.queue(1U);
    std::atomic_bool retired { };
    std::thread destroyer;
    std::barrier start { 2 };
    {
        const auto held = ports.table.lock(1U);
        assert(held);
        destroyer = std::thread([&] {
            start.arrive_and_wait();
            queue->deactivate(0U);
            assert(ports.table.erase(1U));
            retired.store(true, std::memory_order_release);
        });
        start.arrive_and_wait();
        assert(!retired.load(std::memory_order_acquire));
        assert(ports.table.lookup(2U)->receive_owner == 20U);
    }
    destroyer.join();
    assert(retired.load(std::memory_order_acquire));
    assert(!lifetime.expired() && !ports.table.find(1U));
    assert(!ports.table.lock(1U) && !ports.table.lookup(1U));
    assert(!PortObjectTable::LockedPort { retained });
    assert(!ports.table.queue(1U));
    assert(!ports.table.set_receive_owner(1U, 30U));
    assert(!ports.table.clear_receiver(1U));
    assert(!ports.table.set_guard(1U, 0x4321U));
    assert(!ports.table.increment_make_send_count(1U));
    assert(!ports.table.set_sequence_number(1U, 1U));
    assert(!ports.table.set_queue_limit(1U, 16U));
    ports.table.make_send_once(1U);
    ports.table.release_send_once(1U);
    MachMessage message;
    assert(!queue->reserve(message) && !queue->post(message, 0U));
    assert(ports.table.size() == 1U);
    retained.reset();
    assert(lifetime.expired());
    assert(queue.use_count() == 1U);
}

static void concurrent_metadata()
{
    Ports ports;
    assert(ports.table.create(1U, 10U));
    constexpr std::uint32_t workers = 8U, increments = 512U;
    std::vector<std::thread> writers;
    std::barrier start { static_cast<std::ptrdiff_t>(workers + 1U) };
    for (std::uint32_t worker = 0; worker < workers; ++worker) {
        writers.emplace_back([&] {
            start.arrive_and_wait();
            for (std::uint32_t index = 0; index < increments; ++index) {
                assert(ports.table.increment_make_send_count(1U));
                ports.table.make_send_once(1U);
            }
        });
    }
    start.arrive_and_wait();
    for (auto& writer : writers)
        writer.join();
    const auto snapshot = ports.table.lookup(1U);
    assert(snapshot && snapshot->make_send_count == workers * increments);
    assert(snapshot->send_once_rights == workers * increments);
    writers.clear();
    for (std::uint32_t worker = 0; worker < workers; ++worker) {
        writers.emplace_back([&] {
            for (std::uint32_t index = 0; index < increments; ++index)
                ports.table.release_send_once(1U);
        });
    }
    for (auto& writer : writers)
        writer.join();
    assert(ports.table.lookup(1U)->send_once_rights == 0U);
}

static void concurrent_requests()
{
    Ports ports;
    assert(ports.table.create(1U, 10U));
    constexpr std::uint32_t workers = 8U, requests = 64U;
    std::vector<std::thread> writers;
    std::barrier start { static_cast<std::ptrdiff_t>(workers + 1U) };
    for (std::uint32_t worker = 0; worker < workers; ++worker) {
        writers.emplace_back([&] {
            start.arrive_and_wait();
            for (std::uint32_t index = 0; index < requests; ++index) {
                const auto port = ports.table.lock(1U);
                assert(port->requests.allocate() == PortRequestTable::Result::Success);
            }
        });
    }
    start.arrive_and_wait();
    for (auto& writer : writers)
        writer.join();
    const auto capacity = ports.table.lookup(1U)->requests.capacity();
    assert(capacity > workers * requests);
    writers.clear();
    for (std::uint32_t worker = 0; worker < workers; ++worker) {
        writers.emplace_back([&] {
            for (std::uint32_t index = 0; index < requests; ++index) {
                const auto port = ports.table.lock(1U);
                port->requests.release();
            }
        });
    }
    for (auto& writer : writers)
        writer.join();
    const auto port = ports.table.lock(1U);
    for (std::uint32_t index = 0; index < capacity - 1U; ++index) {
        assert(port->requests.allocate() == PortRequestTable::Result::Success);
        assert(port->requests.capacity() == capacity);
    }
    assert(port->requests.allocate() == PortRequestTable::Result::Success);
    assert(port->requests.capacity() > capacity);
}

static void receive_transit()
{
    Ports ports;
    assert(ports.table.create(1U, 10U));
    assert(ports.table.create(2U, 20U));
    assert(ports.table.clear_receiver(1U));
    assert(!ports.table.check_circularity(1U, 2U));
    assert(ports.table.lookup(1U)->transit_destination == 2U);
    assert(ports.table.clear_receiver(2U));
    assert(ports.table.check_circularity(2U, 1U));
    assert(ports.table.lookup(2U)->transit_destination == 0U);
    assert(ports.table.set_receive_owner(1U, 30U));
    const auto owner = ports.table.lookup(1U);
    assert(owner->receive_owner == 30U && owner->transit_destination == 0U);
}

int main()
{
    independent_ports();
    retained_lifetime();
    concurrent_metadata();
    concurrent_requests();
    receive_transit();
}
