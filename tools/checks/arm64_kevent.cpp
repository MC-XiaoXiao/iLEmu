// SPDX-License-Identifier: MPL-2.0
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/kevent_notifications.hpp"
#include "kernel/kevent_wire.hpp"
#include "mach/port/lifecycle.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace ilemu;
using namespace darwin::kqueue;
using xnu::ipc::Right;
using port_mig::Lifecycle;
constexpr auto first = 0x100010000ULL;
constexpr auto output_address = first + 0x3000;
constexpr auto timeout_address = first + 0x5000;
constexpr auto pipe_bytes = first + 0x5010;
constexpr auto filename_bytes = first + 0x5100;
constexpr auto permissions = MemoryPermission::Read | MemoryPermission::Write;

void require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

struct Fixture {
    explicit Fixture(const std::filesystem::path& volume)
        : kernel { memory, output, volume, shared, ProcessContext {},
              *DeviceModel::find("iPhone6,1") }
    {
        require(memory.map(first, 0x7000, permissions), "map fixture buffers");
        cpu.set_counter_source([this] { return ticks; });
    }

    std::uint64_t call(std::uint32_t bsd, std::span<const std::uint64_t> args = {})
    {
        auto& registers = cpu.state().x;
        std::fill_n(registers.begin(), 8, 0);
        std::ranges::copy(args, registers.begin());
        registers[16] = bsd;
        kernel.dispatch(cpu, 0x80);
        if ((cpu.state().pstate & (1U << 29U)) != 0) {
            std::cerr << "BSD syscall " << bsd << " returned error " << registers[0] << '\n';
            std::exit(EXIT_FAILURE);
        }
        return registers[0];
    }

    std::uint64_t queue() { return call(362); }

    std::uint64_t kevent(std::uint64_t queue_fd, std::span<const KeventValue> changes,
        std::uint64_t capacity, bool bounded = true, bool extended = false)
    {
        const KeventWireFormat wire { extended ? WireFormat::Extended64 : WireFormat::Legacy64 };
        for (std::size_t index = 0; index < changes.size(); ++index)
            require(wire.write(memory, first + index * wire.size(), changes[index]), "write registration");
        const auto timeout = bounded ? timeout_address : 0;
        const std::array<std::uint64_t, 7> args { queue_fd, first, changes.size(),
            output_address, capacity, extended ? 0 : timeout, extended ? timeout : 0 };
        return call(extended ? 369 : 363, args);
    }

    void add(std::uint64_t fd, KeventValue note, bool extended = false)
    {
        require(kevent(fd, std::span { &note, 1 }, 0, true, extended) == 0, "add registration");
    }

    KeventValue event(std::uint32_t index = 0, bool extended = false)
    {
        const KeventWireFormat wire { extended ? WireFormat::Extended64 : WireFormat::Legacy64 };
        const auto result = wire.read(memory, output_address + index * wire.size());
        require(result.has_value(), "read returned event");
        return *result;
    }

    void expect_empty(std::uint64_t fd, bool extended = false)
    {
        for (unsigned repeat = 0; repeat < 4; ++repeat)
            require(kevent(fd, {}, 4, true, extended) == 0, "queue must stay empty");
    }

    void wait(std::uint64_t fd, std::uint32_t slot)
    {
        kernel.select_thread(slot);
        require(kevent(fd, {}, 1, false) == 0 && kernel.take_thread_block(), "block a waiter");
    }

    std::uint32_t port(Right right)
    {
        const std::lock_guard lock { shared->mach_mutex };
        const auto port = Lifecycle::allocate_locked(*shared, kernel.pid(),
            static_cast<std::uint32_t>(right));
        require(port.error == 0 && port.name != 0, "allocate Mach name");
        return port.name;
    }

    std::uint32_t object(std::uint32_t name)
    {
        return shared->mach_namespaces.resolve(kernel.pid(), name).value_or(0);
    }

    void post_locked(std::uint32_t object)
    {
        KernelSharedState::MachMessage message;
        message.bytes.resize(24);
        message.destination = object;
        shared->enqueue_mach_message_locked(object, std::move(message));
    }

    AddressSpace64 memory;
    Cpu64 cpu { memory };
    std::ostringstream log;
    Output output { log };
    std::shared_ptr<KernelSharedState> shared = std::make_shared<KernelSharedState>(
        DarwinGeneration::Ios7, "13.0.0", "11A470a");
    Arm64DarwinKernel kernel;
    std::uint64_t ticks {};
};

void check_mixed(Fixture& f)
{
    const auto outer = f.queue();
    const auto nested = f.queue();
    constexpr std::uint64_t note = 765;
    f.add(outer, { 10, filter_user, event_add | event_clear });
    f.add(outer, { nested, filter_read, event_add | event_clear });
    f.add(outer, { 9, filter_signal, event_add });
    f.add(outer, { 0, filter_vm, event_add, vm_note_pressure });
    f.add(outer, { 0, filter_filesystem, event_add, filesystem_note_mount });
    f.add(nested, { note, filter_timer, event_add | event_one_shot, 0, 10 });
    f.expect_empty(outer);
    f.ticks += 10U * f.cpu.counter_frequency() / 1'000;
    require(f.kevent(outer, {}, 4) == 1 && f.event().ident == nested,
        "nested timer invalidates without starving next deadline");
    require(f.kevent(nested, {}, 1) == 1 && f.event().ident == note, "consume child timer");
    f.expect_empty(outer);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        auto& notes = *f.shared->kevent_notifications;
        notes.post_signal(f.kernel.pid(), 9);
        notes.post_filesystem(filesystem_note_mount);
        notes.update_vm_pressure(100, 100, [](auto) { return 5; });
    }
    require(f.kevent(outer, {}, 4) == 3 && f.event().filter == filter_signal &&
        f.event(1).filter == filter_vm && f.event(2).filter == filter_filesystem,
        "posted notifications invalidate mixed cache in registration order");
    f.expect_empty(outer);
    const auto alias = f.call(41, std::array { outer });
    f.wait(outer, 0);
    f.wait(alias, 1);
    f.kernel.select_thread(2);
    f.add(alias, { 10, filter_user, 0, user_note_trigger });
    const auto ready = f.kernel.collect_ready_threads(f.ticks);
    require(ready.size() == 1 && ready.front().slot == 0 && ready.front().x0 == 1,
        "first waiter consumes EV_CLEAR once across descriptor aliases");
    f.add(outer, { 10, filter_user, event_disable, user_note_trigger });
    require(f.kernel.collect_ready_threads(f.ticks).empty(), "disabled trigger does not wake alias");
    f.add(alias, { 10, filter_user, event_enable, 0 });
    const auto second = f.kernel.collect_ready_threads(f.ticks);
    require(second.size() == 1 && second.front().slot == 1 && second.front().x0 == 1,
        "enable exposes retained trigger to remaining waiter");
}

void check_native_fd(Fixture& f, const std::filesystem::path& volume)
{
    const auto path = volume / "watched";
    require(::mkfifo(path.c_str(), 0600) == 0, "make host FIFO");
    constexpr char filename[] = "/watched";
    require(f.memory.copy_in(filename_bytes, std::as_bytes(std::span { filename })),
        "write guest FIFO pathname");
    constexpr std::uint64_t darwin_nonblock = 0x0004;
    const auto fd = f.call(5, std::array<std::uint64_t, 3> { filename_bytes, darwin_nonblock, 0 });
    const auto queue = f.queue();
    f.add(queue, { fd, filter_read, event_add | event_clear });
    f.add(queue, { 1, filter_user, event_add });
    const auto writer = ::open(path.c_str(), O_WRONLY | O_NONBLOCK);
    require(writer >= 0, "connect host FIFO writer");
    f.expect_empty(queue);
    constexpr char incoming = 'x';
    require(::write(writer, &incoming, 1) == 1, "post host FD readiness");
    require(f.kevent(queue, {}, 1) == 1 && f.event().ident == fd,
        "external FD still polled when idle user note skipped");
    require(f.call(3, std::array<std::uint64_t, 3> { fd, pipe_bytes, 1 }) == 1, "drain FIFO");
    f.expect_empty(queue);
    static_cast<void>(f.call(6, std::array { fd }));
    static_cast<void>(::close(writer));
    f.expect_empty(queue);
    std::filesystem::remove(path);
}

void check_process(Fixture& f)
{
    AddressSpace64 child_memory;
    AddressSpace64 grandchild_memory;
    auto child = f.kernel.fork_process(child_memory, 120, Arm64ForkKind::Fork);
    require(child.kernel != nullptr, "create watched process");
    const auto queue = f.queue();
    f.add(queue, { 120, filter_process, event_add,
        process_note_exec | process_note_fork | process_note_exit | process_note_exit_status });
    f.expect_empty(queue);
    auto grandchild = child.kernel->fork_process(grandchild_memory, 121, Arm64ForkKind::Fork);
    require(grandchild.kernel != nullptr, "fork watched child");
    require(f.kevent(queue, {}, 1) == 1 && f.event().filter_flags == process_note_fork,
        "tracked fork invalidates empty snapshot");
    f.expect_empty(queue);
    Arm64ProcessRequest exec {};
    exec.image.path = "/synthetic";
    exec.replace = true;
    require(child.kernel->prepare_exec(exec) == 0, "prepare synthetic exec bookkeeping");
    child.kernel->finish_exec(exec);
    require(f.kevent(queue, {}, 1) == 1 && f.event().filter_flags == process_note_exec,
        "tracked exec invalidates empty snapshot");
    f.expect_empty(queue);
    child.kernel->terminate_process(17);
    child.kernel->finalize_exit({});
    require(f.kevent(queue, {}, 1) == 1 && (f.event().filter_flags & process_note_exit) != 0 &&
        f.event().data == 17 << 8, "tracked exit publishes status");
    f.expect_empty(queue);
}

void check_mach(Fixture& f)
{
    const auto fd = f.queue();
    const auto set = f.port(Right::PortSet);
    const auto active = f.port(Right::Receive);
    const auto other = f.port(Right::Receive);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        require(f.shared->insert_mach_port_set_member_locked(f.object(set), f.object(active)),
            "watch a member through its set");
    }
    f.add(fd, { set, filter_mach_port, event_add | event_clear }, true);
    f.expect_empty(fd, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(other));
    }
    f.expect_empty(fd, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        require(f.shared->insert_mach_port_set_member_locked(f.object(set), f.object(other)),
            "add populated member");
    }
    require(f.kevent(fd, {}, 2, true, true) == 1 && f.event(0, true).data == other,
        "membership invalidates an empty set watch");
    f.expect_empty(fd, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        auto& messages = f.shared->mach_queues.at(f.object(other));
        messages.pop_front();
        f.shared->note_mach_message_dequeued_locked(f.object(other));
    }
    f.expect_empty(fd, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(active));
    }
    require(f.kevent(fd, {}, 2, true, true) == 1 && f.event(0, true).data == active,
        "enqueue reactivates EV_CLEAR");
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.shared->mach_queues.at(f.object(active)).pop_front();
        f.shared->note_mach_message_dequeued_locked(f.object(active));
    }
    f.expect_empty(fd, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        using namespace ilemu::port_mig;
        KernelSharedState::MachMessage request;
        request.bytes.resize(40);
        const auto write = [&](unsigned offset, std::uint32_t word) {
            for (unsigned byte = 0; byte < 4; ++byte)
                request.bytes[offset + byte] = static_cast<std::byte>(word >> (8 * byte));
        };
        const auto new_name = set + 0x200000U;
        write(20, static_cast<std::uint32_t>(xnu::mig::mach_port::Routine::mach_port_rename));
        write(32, set);
        write(36, new_name);
        const auto task = std::ranges::find_if(f.shared->task_port_pids,
            [&](const auto& item) { return item.second == f.kernel.pid(); });
        require(task != f.shared->task_port_pids.end(), "resolve task MIG object");
        static_cast<void>(Lifecycle::dispatch_locked(*f.shared, task->first, request));
        require(f.object(set) == 0 && f.object(new_name) != 0, "rename the watched port set");
    }
    require(f.kevent(fd, {}, 2, true, true) == 1 && (f.event(0, true).flags & event_end_of_file),
        "cached empty name must report EOF after receive right is renamed");
}

} // namespace

int main()
{
    const std::filesystem::path volume { ILEMU_KEVENT_VOLUME };
    std::filesystem::create_directories(volume);
    Fixture fixture { volume };
    check_mixed(fixture);
    check_native_fd(fixture, volume);
    check_process(fixture);
    check_mach(fixture);
    std::cout << "ARM64 kqueue negative cache checks passed\n";
}
