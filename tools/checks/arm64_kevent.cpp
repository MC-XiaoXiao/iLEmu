// SPDX-License-Identifier: MPL-2.0
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/arm64_wait_sources.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kernel_control_abi.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/kevent_notifications.hpp"
#include "kernel/kevent_wire.hpp"
#include "mach/port/lifecycle.hpp"
#include "mach/support.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_socket_abi.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
constexpr auto message_bytes = first + 0x5200;
constexpr auto control_bytes = first + 0x5300;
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

void check_wire(Fixture& f)
{
    struct ScalarMemory {
        unsigned fail {};
        mutable unsigned reads {};
        bool accessible(std::uint64_t, unsigned, MemoryPermission) const { return true; }
        std::optional<std::uint16_t> read16(std::uint64_t) const
        {
            if (++reads == fail) return std::nullopt;
            return UINT16_MAX;
        }
        std::optional<std::uint32_t> read32(std::uint64_t) const
        {
            if (++reads == fail) return std::nullopt;
            return UINT32_MAX;
        }
        std::optional<std::uint64_t> read64(std::uint64_t) const
        {
            if (++reads == fail) return std::nullopt;
            return UINT64_MAX;
        }
    };
    for (const auto format : { WireFormat::Legacy32, WireFormat::Legacy64,
             WireFormat::Extended64, WireFormat::QualityOfService }) {
        const KeventWireFormat wire { format };
        ScalarMemory scalar;
        const auto value = wire.read(scalar, first);
        require(value && value->filter == -1 && value->data == -1, "signed scalar decoding");
        for (unsigned fail = 1; fail <= scalar.reads; ++fail)
            require(!wire.read(ScalarMemory { fail }, first), "reject each failed scalar transfer");
    }
    constexpr auto address = first + 0x2000 - 13;
    const KeventValue record { 0x8877665544332211ULL, -7, 0x1234, 0x65432109, -17,
        0xabcdef1234567890ULL, { 0x123456789abcdef0ULL, 0x8899aabbccddeeffULL }, 0x55 };
    for (auto format : { WireFormat::Legacy64, WireFormat::Extended64 }) {
        const KeventWireFormat wire { format };
        const bool extended = format == WireFormat::Extended64;
        require(f.memory.write64(address + wire.size(), UINT64_MAX) &&
            wire.write(f.memory, address, record), "write unaligned LP64 record across pages");
        require(f.memory.read64(address) == record.ident &&
            f.memory.read32(address + 8) == 0x1234fff9 &&
            f.memory.read32(address + 12) == record.filter_flags &&
            f.memory.read64(address + 16) == UINT64_MAX - 16 &&
            f.memory.read64(address + 24) == record.user_data &&
            (!extended || (f.memory.read64(address + 32) == record.extension[0] &&
                f.memory.read64(address + 40) == record.extension[1])) &&
            f.memory.read64(address + wire.size()) == UINT64_MAX, "LP64 offsets and record extent");
        require(f.memory.write32(address + 8, 0x1000fff0), "change raw guest flags");
        const auto read = wire.read(f.memory, address);
        require(read && read->filter == -16 && read->flags == 0x1000 &&
            read->data == -17 && read->qos == 0 &&
            read->extension == (extended ? record.extension : decltype(record.extension) {}),
            "decode only the guest fields present");
        require(f.memory.write64(address, 42) &&
            f.memory.protect(first + 0x2000, 0x1000, MemoryPermission::None) &&
            !wire.write(f.memory, address, record) && !wire.read(f.memory, address) &&
            f.memory.read64(address) == 42 &&
            f.memory.protect(first + 0x2000, 0x1000, permissions),
            "reject inaccessible suffix before writing any record bytes");
    }
}

void check_wait_buffers(Fixture& f)
{
    const auto failure = [&](std::uint32_t selector, std::span<const std::uint64_t> args,
                             std::uint32_t error) {
        auto& state = f.cpu.state();
        std::fill_n(state.x.begin(), 8, 0);
        std::ranges::copy(args, state.x.begin());
        state.x[16] = selector;
        f.kernel.dispatch(f.cpu, 0x80);
        require((state.pstate & (1U << 29U)) && state.x[0] == error &&
            !f.kernel.take_thread_block(), "wait buffer validation");
    };
    constexpr auto time = first + 0x1ff9;
    constexpr auto masks = first + 0x2ffd;
    const auto legacy = f.queue();
    const auto extended = f.queue();
    std::array<std::uint64_t, 6> args { legacy, 0, 0, output_address, 1, time };
    const std::array<std::uint64_t, 7> wide { extended, 0, 0, output_address, 1, 0, time };
    std::array<std::uint64_t, 5> select { 33, masks, 0, 0, time };
    require(f.memory.write64(time, 0) && f.memory.write64(time + 8, 999) &&
            f.call(369, wide) == 0 && !f.kernel.take_thread_block(),
        "kevent64 truncates sub-microsecond timeout");
    const auto due = f.ticks + (999ULL * f.cpu.counter_frequency() + 999'999'999) / 1'000'000'000;
    require(f.call(363, args) == 0 && f.kernel.take_thread_block() &&
            f.kernel.next_thread_deadline() == due && f.kernel.collect_ready_threads(due - 1).empty() &&
            f.kernel.collect_ready_threads(due).size() == 1,
        "unaligned legacy timeout rounds up to a counter tick");
    require(f.memory.write64(time + 8, 1'000'000'000), "invalid nanoseconds");
    failure(363, args, darwin::error::invalid_argument);
    failure(93, select, darwin::error::invalid_argument);
    require(f.memory.write64(time, 100'000'001) && f.memory.write64(time + 8, 0), "long timeout");
    failure(369, wide, darwin::error::invalid_argument);
    args[5] = first + 0x7000 - 15;
    failure(363, args, darwin::error::bad_address);
    require(f.memory.write64(time, 0) && f.memory.write64(time + 8, 0xffff'ffff'0000'0000ULL) &&
            f.memory.write64(masks, 0xffff'fffe'0000'0000ULL) && f.memory.write32(masks + 8, 0x1234) &&
            f.call(93, select) == 0 && !f.kernel.take_thread_block() &&
            f.memory.read64(masks) == 0 && f.memory.read32(masks + 8) == 0x1234,
        "select ignores padding and high fd bits and writes only the active words");
    select[0] = 32;
    select[1] = 0;
    select[2] = masks;
    require(f.memory.write64(masks, 0xface'feed'0000'0002ULL) &&
            f.call(93, select) == 1 && f.memory.read64(masks) == 0xface'feed'0000'0002ULL,
        "full-word select retains writable console and leaves next word untouched");
    select[4] = first + 0x7000 - 12;
    failure(93, select, darwin::error::bad_address);
    f.call(6, std::array { legacy });
    f.call(6, std::array { extended });
}

void check_bulk_waits(Fixture& f)
{
    const auto fd = f.queue();
    const auto ms = f.cpu.counter_frequency() / 1'000U;
    const auto initial = f.kernel.wait_summary_revision();
    for (unsigned slot = 256; slot; --slot) {
        f.kernel.select_thread(slot);
        require(f.memory.write64(timeout_address + 8, (1 + slot % 2) * 1'000'000U) &&
            f.kevent(fd, {}, 1) == 0 && f.kernel.take_thread_block(), "park bulk kevent");
    }
    require(f.kernel.wait_summary_revision() > initial, "wait insertion changed no revision");
    std::vector<Arm64ThreadWake> ready;
    for (unsigned batch = 0; batch < 2; ++batch) {
        const auto due = f.ticks + (batch + 1) * ms;
        require(f.kernel.next_thread_deadline() == due, "retain the next kevent deadline");
        const auto revision = f.kernel.wait_summary_revision();
        f.kernel.collect_ready_threads(due, Arm64WakeMask::Deadline, ready);
        require(f.kernel.wait_summary_revision() > revision, "deadline retirement changed no revision");
        require(ready.size() == 128, "retire exactly the due kevent slots");
        for (unsigned i = 0; i < ready.size(); ++i)
            require(ready[i].slot == 2 * (i + 1) - batch && !ready[i].x0,
                "stable kevent compaction");
    }
    const auto capacity = ready.capacity();
    f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::All, ready);
    require(ready.empty() && ready.capacity() == capacity, "empty probe did not reuse cleared output");
    require(!f.kernel.next_thread_deadline() && !f.kernel.wait_sources() &&
        f.memory.write64(timeout_address + 8, 0), "all kevent waits retired");
    f.kernel.select_thread(0);
    f.call(6, std::array { fd });
}

void check_wait_deadlines(Fixture& f)
{
    require(!f.kernel.wait_sources() && !f.kernel.next_thread_deadline(),
        "prime empty waiter summaries");
    const auto parent = f.queue();
    const auto child = f.queue();
    const auto millisecond = f.cpu.counter_frequency() / 1'000;
    f.add(parent, { child, filter_read, event_add });
    f.wait(parent, 0);
    require(f.kernel.wait_sources().host, "nested event source indexed while parked");
    f.kernel.select_thread(1);
    require(!f.kernel.next_thread_deadline(), "empty child has no deadline");

    std::uint32_t target {};
    f.shared->task_wait_handler = [&](std::uint32_t pid) { target = pid; };
    f.add(child, { 1, filter_timer, event_add | event_one_shot, 0, 20 });
    f.shared->task_wait_handler = {};
    require(target == f.kernel.pid(), "child timer change targets parked parent");
    f.add(child, { 2, filter_timer, event_add | event_one_shot, 0, 10 });
    f.expect_empty(child);
    require(f.kernel.next_thread_deadline() == 10 * millisecond,
        "parent wait uses the earliest child timer after an empty scan");
    f.add(child, { 2, filter_timer, event_disable });
    require(f.kernel.next_thread_deadline() == 20 * millisecond,
        "disabling the earliest timer invalidates its deadline");
    f.expect_empty(child);
    f.add(child, { 2, filter_timer, event_enable });
    f.expect_empty(child);
    f.ticks = 10 * millisecond;
    require(f.kernel.next_thread_deadline() == f.ticks, "cached timer is due");
    require(f.kevent(child, {}, 1) == 1 && f.event().ident == 2, "consume first timer");
    require(f.kernel.next_thread_deadline() == 20 * millisecond,
        "one-shot delivery exposes the next deadline");
    f.ticks = 20 * millisecond;
    const auto ready = f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Deadline);
    require(ready.size() == 1 && ready.front().slot == 0, "due child wakes parent");
    require(!f.kernel.wait_sources() && !f.kernel.next_thread_deadline(),
        "unindex last ready event waiter");
    require(f.kevent(child, {}, 1) == 1 && f.event().ident == 1, "consume final timer");

    const auto closed = f.queue();
    f.add(closed, { 3, filter_timer, event_add | event_one_shot, 0, 15 });
    f.wait(closed, 0);
    f.kernel.select_thread(1);
    for (unsigned i = 0; i < 3; ++i)
        require(!f.kernel.wait_sources().host &&
                f.kernel.next_thread_deadline() == f.ticks + 15 * millisecond,
            "cached timer wait changed without a mutation");
    f.call(6, std::array { closed });
    require(f.kernel.wait_sources().host && !f.kernel.next_thread_deadline(),
        "closed queue retained its timer dependency");
    const auto canceled = f.kernel.collect_ready_threads(f.ticks);
    require(canceled.size() == 1 && canceled.front().slot == 0 &&
            !f.kernel.wait_sources() && !f.kernel.next_thread_deadline(),
        "closed descriptor did not retire its waiter");

    const auto watched = f.queue();
    require(watched < 32 && f.memory.write32(pipe_bytes, 1U << watched), "select mask");
    f.kernel.select_thread(0);
    require(f.call(93, std::array<std::uint64_t, 5> { watched + 1, pipe_bytes }) == 0 &&
            f.kernel.take_thread_block() && f.kernel.wait_sources().host,
        "park select on a dynamic queue");
    f.kernel.select_thread(1);
    const auto before_close = f.kernel.wait_summary_revision();
    f.call(6, std::array { watched });
    const auto closed_revision = f.kernel.wait_summary_revision();
    require(closed_revision > before_close && !f.kernel.wait_sources().host && !f.kernel.next_thread_deadline(),
        "select kept closed descriptor dependencies");
    require(f.queue() == watched && f.kernel.wait_summary_revision() > closed_revision &&
            f.kernel.wait_sources().host,
        "select ignored a reused descriptor");
    f.add(watched, { 4, filter_timer, event_add | event_one_shot, 0, 5 });
    require(f.kernel.next_thread_deadline() == f.ticks + 5 * millisecond,
        "select ignored a replacement timer");
    f.call(6, std::array { watched });
    require(f.kernel.collect_ready_threads(f.ticks).size() == 1 &&
            !f.kernel.wait_sources() && !f.kernel.next_thread_deadline(),
        "select cancellation retained a stale summary");
}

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
    f.add(nested, { 8, filter_signal, event_add });
    f.expect_empty(outer);
    // An unrelated notification forces a rescan without aging out the timer.
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.shared->kevent_notifications->post_signal(f.kernel.pid(), 9);
    }
    f.expect_empty(nested);
    require(f.kevent(outer, {}, 1) == 1 && f.event().filter == filter_signal,
        "pending signal while the timer is in the future");
    f.expect_empty(outer);
    f.ticks += 10U * f.cpu.counter_frequency() / 1'000 - 1;
    f.expect_empty(outer);
    ++f.ticks;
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

void check_nested_empty_probes(Fixture& f)
{
    // Two branches share a child, including when it has a fresh empty
    // stamp. Peeking through either branch must not consume its events.
    const auto leaf = f.queue(), left = f.queue(), right = f.queue(), root = f.queue();
    f.add(leaf, { 31, filter_user, event_add | event_clear });
    for (const auto parent : { left, right }) {
        f.add(parent, { leaf, filter_read, event_add });
        f.add(root, { parent, filter_read, event_add | event_clear });
    }
    f.expect_empty(root);
    for (unsigned pass = 0; pass < 3; ++pass) {
        f.add(leaf, { 31, filter_user, 0, user_note_trigger });
        require(f.kevent(root, {}, 4) == 2 && f.event(0).ident == left && f.event(1).ident == right &&
                f.event(0).data == 1 && f.event(1).data == 1, "shared child activation lost a branch");
        f.expect_empty(root);
        require(f.kevent(leaf, {}, 1) == 1 && f.event().ident == 31, "nested peek consumed EV_CLEAR");
        f.expect_empty(root);
    }
    f.add(leaf, { 32, filter_timer, event_add | event_one_shot, 0, 10 });
    f.expect_empty(root);
    f.ticks += f.cpu.counter_frequency() / 100;
    require(f.kevent(root, {}, 4) == 2 && f.kevent(leaf, {}, 1) == 1 && f.event().ident == 32,
        "cached nested timer did not expire on both branches");
    f.expect_empty(root);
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

void check_vnode(Fixture& f, const std::filesystem::path& volume)
{
    constexpr char filename[] = "/vnode";
    const auto path = volume / "vnode";
    std::ofstream { path } << "initial";
    require(f.memory.copy_in(filename_bytes, std::as_bytes(std::span { filename })),
        "write vnode pathname");
    const auto fd = f.call(5, std::array<std::uint64_t, 3> { filename_bytes, 0, 0 });
    const auto queue = f.queue();
    // A level-triggered predecessor prevents reuse of the whole empty scan.
    f.add(queue, { 1, filter_user, event_add, user_note_trigger });
    f.add(queue, { fd, filter_vnode, event_add | event_clear, vnode_note_write | vnode_note_extend });
    for (unsigned i = 0; i < 2; ++i) {
        for (unsigned repeat = 0; repeat < 4; ++repeat)
            require(f.kevent(queue, {}, 2) == 1 && f.event().filter == filter_user,
                "idle vnode in non-empty scan");
        std::ofstream { path, std::ios::app } << "x";
        static_cast<void>(f.shared->guest_file_generation_registry->publish(
            path, GuestFileMutationKind::Write));
        require(f.kevent(queue, {}, 2) == 2 && f.event(1).ident == fd &&
            (f.event(1).filter_flags & vnode_note_extend), "vnode growth invalidates clean note");
    }
    f.call(6, std::array { fd });
    f.call(6, std::array { queue });
    std::filesystem::remove(path);
}

void check_local_socket(Fixture& f)
{
    namespace socket = darwin::socket;
    f.call(darwin::syscall::socket_pair, std::array<std::uint64_t, 4> {
        socket::local, socket::stream, 0, pipe_bytes });
    const auto sender = f.memory.read32(pipe_bytes).value();
    const auto receiver = f.memory.read32(pipe_bytes + 4).value();
    const auto queue = f.queue();
    f.add(queue, { receiver, filter_read, event_add | event_clear });
    f.expect_empty(queue);

    // Traffic on a second pair changes the global generation and keeps the
    // scan non-empty while the first registration remains idle.
    f.call(darwin::syscall::socket_pair, std::array<std::uint64_t, 4> {
        socket::local, socket::stream, 0, pipe_bytes });
    const auto other_sender = f.memory.read32(pipe_bytes).value();
    const auto other_receiver = f.memory.read32(pipe_bytes + 4).value();
    f.add(queue, { other_receiver, filter_read, event_add });
    // Register the empty peer after the ready one so observe is already false.
    f.add(queue, { receiver, filter_read, event_delete });
    f.add(queue, { receiver, filter_read, event_add | event_clear });
    for (unsigned i = 0; i < 3; ++i) {
        require(f.call(4, std::array<std::uint64_t, 3> { other_sender, pipe_bytes, 1 }) == 1,
            "write to unrelated socket");
        require(f.kevent(queue, {}, 4) == 1 && f.event().ident == other_receiver,
            "only the unrelated socket should be ready");
    }
    require(f.call(4, std::array<std::uint64_t, 3> { sender, pipe_bytes, 1 }) == 1,
        "write to cached empty local socket");
    require(f.kevent(queue, {}, 4) == 2 && f.event(1).ident == receiver,
        "peer write invalidates a cached non-empty scan");
    f.call(6, std::array<std::uint64_t, 1> { other_receiver });
    f.call(6, std::array<std::uint64_t, 1> { other_sender });
    require(f.call(3, std::array<std::uint64_t, 3> { receiver, pipe_bytes, 1 }) == 1,
        "drain first peer write");
    f.expect_empty(queue);
    require(f.call(4, std::array<std::uint64_t, 3> { sender, pipe_bytes, 1 }) == 1,
        "write to cached empty local socket");
    require(f.kevent(queue, {}, 1) == 1 && f.event().data == 1,
        "local stream data invalidates an empty scan");
    f.expect_empty(queue);
    require(f.call(3, std::array<std::uint64_t, 3> { receiver, pipe_bytes, 1 }) == 1,
        "drain local stream data");
    f.expect_empty(queue);

    const std::array<std::byte, socket::arm64_message::size> header {};
    require(f.memory.copy_in(message_bytes, header) &&
        f.memory.write64(message_bytes + socket::arm64_message::control_offset, control_bytes) &&
        f.memory.write32(message_bytes + socket::arm64_message::control_length_offset, 16) &&
        f.memory.write32(control_bytes, 16) &&
        f.memory.write32(control_bytes + 4, socket::option_level) &&
        f.memory.write32(control_bytes + 8, 1) &&
        f.memory.write32(control_bytes + 12, 1), "write a control-only SCM_RIGHTS message");
    require(f.call(28, std::array<std::uint64_t, 3> { sender, message_bytes, 0 }) == 0,
        "send the control-only message");
    require(f.kevent(queue, {}, 1) == 1 && f.event().data == 0 &&
        (f.event().flags & event_end_of_file) == 0,
        "control-only data invalidates an empty scan");
    f.call(6, std::array<std::uint64_t, 1> { receiver });
    f.call(6, std::array<std::uint64_t, 1> { sender });
    f.expect_empty(queue);

    const auto reader = f.call(42);
    const auto writer = f.cpu.state().x[1];
    f.add(queue, { reader, filter_read, event_add | event_clear });
    AddressSpace64 child_memory;
    auto child = f.kernel.fork_process(child_memory, 122, Arm64ForkKind::Fork);
    require(child.kernel != nullptr, "inherit the pipe descriptors");
    f.call(6, std::array { writer });
    f.expect_empty(queue);
    child.kernel.reset();
    require(f.kevent(queue, {}, 1) == 1 && (f.event().flags & event_end_of_file) != 0,
        "releasing the final writer without close publishes EOF");
    f.call(6, std::array { reader });
}

void check_local_listener(Fixture& f)
{
    namespace socket = darwin::socket;
    constexpr char path[] = "/private/var/kevent-check.sock";
    constexpr auto address_size = 2 + sizeof(path);
    std::array<std::byte, address_size> address {
        static_cast<std::byte>(address_size), static_cast<std::byte>(socket::local)
    };
    std::ranges::copy(std::as_bytes(std::span { path }), address.begin() + 2);
    require(f.memory.copy_in(filename_bytes, address), "write local socket pathname");
    const auto listener = f.call(97, std::array<std::uint64_t, 3> {
        socket::local, socket::stream, 0 });
    const auto queue = f.queue();
    f.add(queue, { listener, filter_read, event_add | event_clear });
    f.expect_empty(queue);
    f.call(104, std::array<std::uint64_t, 3> { listener, filename_bytes, address.size() });
    f.call(darwin::syscall::listen, std::array<std::uint64_t, 2> { listener, 4 });
    f.expect_empty(queue);

    const auto client = f.call(97, std::array<std::uint64_t, 3> {
        socket::local, socket::stream, 0 });
    f.call(98, std::array<std::uint64_t, 3> { client, filename_bytes, address.size() });
    require(f.kevent(queue, {}, 1) == 1 && f.event().data == 1,
        "local connection invalidates an empty listener scan");
    const auto accepted = f.call(30, std::array<std::uint64_t, 3> { listener, 0, 0 });
    f.call(6, std::array { accepted });
    f.expect_empty(queue);
    f.call(6, std::array { client });
    f.call(6, std::array { listener });
}

void check_system_events(Fixture& f)
{
    namespace control = darwin::kernel_control;
    namespace net = darwin::network;
    namespace socket = darwin::socket;
    constexpr auto set_event_filter = 0x800c6502U;
    constexpr auto event_code_offset = 20U;
    const auto open = [&] {
        return f.call(97, std::array<std::uint64_t, 3> {
            control::protocol_family_system, socket::raw, control::protocol_event });
    };
    auto fd = open();
    const auto queue = f.queue();
    f.add(queue, { fd, filter_read, event_add | event_clear });
    f.expect_empty(queue);

    const auto set_filter = [&](std::uint32_t subclass) {
        const std::array filter { net::kernel_event_vendor_apple,
            net::kernel_event_network_class, subclass };
        require(f.memory.copy_in(control_bytes, std::as_bytes(std::span { filter })),
            "write system event filter");
        f.call(darwin::syscall::ioctl,
            std::array<std::uint64_t, 3> { fd, set_event_filter, control_bytes });
    };
    const auto post = [&](std::uint32_t code) {
        const std::lock_guard lock { f.shared->socket_mutex };
        kernel_network::post_kernel_event_locked(*f.shared,
            net::kernel_event_network_class, net::kernel_event_data_link_subclass,
            code, {});
    };
    set_filter(net::kernel_event_inet_subclass);
    post(net::kernel_event_link_off);
    f.expect_empty(queue);
    set_filter(net::kernel_event_data_link_subclass);
    f.expect_empty(queue);

    post(net::kernel_event_link_on);
    require(f.kevent(queue, {}, 1) == 1 && f.event().ident == fd &&
        f.event().data == static_cast<std::int64_t>(net::kernel_event_header_size),
        "publishing a matching system event invalidates an empty scan");
    f.expect_empty(queue);
    const auto receive = [&](std::uint32_t flags, std::uint32_t code) {
        require(f.call(darwin::syscall::receive_from, std::array<std::uint64_t, 6> {
                fd, message_bytes, net::kernel_event_header_size,
                flags | socket::message_dont_wait, 0, 0 }) == net::kernel_event_header_size &&
            f.memory.read32(message_bytes + event_code_offset) == code,
            "receive the first eligible system event");
    };
    receive(socket::message_peek, net::kernel_event_link_on);
    receive(0, net::kernel_event_link_on);
    f.expect_empty(queue);
    post(net::kernel_event_link_off);
    require(f.kevent(queue, {}, 1) == 1,
        "an event arrives after catching up to the retained history");
    receive(0, net::kernel_event_link_off);
    f.call(6, std::array { fd });

    {
        const std::lock_guard lock { f.shared->socket_mutex };
        f.shared->kernel_events.clear();
        f.shared->next_kernel_event_identifier = UINT32_MAX - 2U;
    }
    post(net::kernel_event_link_off);
    fd = open();
    post(net::kernel_event_link_on);
    post(net::kernel_event_link_off);
    post(net::kernel_event_link_off);
    receive(0, net::kernel_event_link_on);
    f.call(6, std::array { fd });
}

void check_process(Fixture& f)
{
    AddressSpace64 child_memory;
    AddressSpace64 grandchild_memory;
    auto child = f.kernel.fork_process(child_memory, 120, Arm64ForkKind::Fork);
    require(child.kernel != nullptr, "create watched process");
    const auto queue = f.queue();
    const KeventValue watch { 120, filter_process, event_add,
        process_note_exec | process_note_fork | process_note_exit | process_note_exit_status };
    f.add(queue, watch);
    const auto busy = f.queue();
    f.add(busy, { 1, filter_user, event_add, user_note_trigger });
    f.add(busy, watch);
    const auto idle = [&] {
        f.expect_empty(queue);
        for (unsigned i = 0; i < 4; ++i)
            require(f.kevent(busy, {}, 2) == 1 && f.event().filter == filter_user,
                "clean process note in non-empty scan");
    };
    idle();
    auto generation = f.shared->process_kevent_generation.load();
    const auto changed = [&](std::uint32_t expected) {
        const auto next = f.shared->process_kevent_generation.load();
        require(next != generation, "process transition must invalidate clean notes");
        generation = next;
        require(f.kevent(busy, {}, 2) == 2 && f.event(1).ident == 120 &&
            (f.event(1).filter_flags & expected), "process change in non-empty scan");
    };
    auto grandchild = child.kernel->fork_process(grandchild_memory, 121, Arm64ForkKind::Fork);
    require(grandchild.kernel != nullptr, "fork watched child");
    changed(process_note_fork);
    require(f.kevent(queue, {}, 1) == 1 && f.event().filter_flags == process_note_fork,
        "tracked fork invalidates empty snapshot");
    idle();
    Arm64ProcessRequest exec {};
    exec.image.path = "/synthetic";
    exec.replace = true;
    require(child.kernel->prepare_exec(exec) == 0, "prepare synthetic exec bookkeeping");
    child.kernel->finish_exec(exec);
    changed(process_note_exec);
    require(f.kevent(queue, {}, 1) == 1 && f.event().filter_flags == process_note_exec,
        "tracked exec invalidates empty snapshot");
    idle();
    child.kernel->terminate_process(17);
    child.kernel->finalize_exit({});
    changed(process_note_exit);
    require(f.kevent(queue, {}, 1) == 1 && (f.event().filter_flags & process_note_exit) != 0 &&
        f.event().data == 17 << 8, "tracked exit publishes status");
    idle();
}

void check_namespace_aliases()
{
    xnu::ipc::MachNamespaceTable table;
    constexpr auto send = type_mask(Right::Send);
    table.create_task(7);
    require(table.install(7, 90, 51, send, 3) && table.install(7, 20, 51, send) &&
            table.install(7, 40, 51, type_mask(Right::SendOnce)) &&
            table.name_for(7, 51) == 20 && table.name_for(7, 51, Right::SendOnce) == 40 &&
            table.destroy_name(7, 20) && table.name_for(7, 51) == 40 &&
            table.rename(7, 90, 10) && table.name_for(7, 51) == 10, "sorted namespace aliases");
    require(table.install(0, 11, 51, send) && table.install(4096, 12, 51, send),
        "index low and high task IDs");
    for (unsigned i = 100; i < 1200; ++i)
        table.create_task(i);
    table.destroy_task(0);
    require(!table.lookup(0, 11) && table.install(0, 11, 52, send), "reuse task slot");
    require(table.rename(0, 11, 17) && !table.lookup(0, 11) && table.name_for(0, 52) == 17 &&
            table.rename(7, 10, 80) && table.name_for(7, 51) == 40 &&
            !table.rename(7, 80, 40) && table.rename(7, 80, 10),
        "singleton or alias rename changed an unrelated index");
    const auto dead = table.mark_object_dead(51);
    require(dead.size() == 3 && dead[0].task == 7 && dead[0].name == 10 &&
            dead[1].name == 40 && dead[2].task == 4096 &&
            table.user_references(7, 10, Right::DeadName) == 3 &&
            !table.has_send_rights(51) && table.has_send_rights(52) &&
            table.mark_object_dead(51).empty(), "dead-name conversion crossed task boundaries");
    table.destroy_task(7);
    table.destroy_task(4096);
    require(table.mark_object_dead(51).empty(), "destroy left a stale reverse index");
}

void check_incremental_batch(Fixture& f)
{
    const auto fd = f.queue();
    for (unsigned id = 1; id <= 24; ++id)
        f.add(fd, { id, filter_user, event_add | event_clear });
    f.expect_empty(fd);
    const auto port = f.port(Right::Receive);
    const std::array batch {
        KeventValue { 25, filter_user, event_add | event_clear, user_note_trigger },
        KeventValue { 22, filter_user, event_add | event_clear, user_note_trigger },
        KeventValue { 2, filter_user, 0, user_note_trigger },
        KeventValue { 22, filter_user, 0, user_note_trigger },
        KeventValue { port, filter_mach_port, event_add | event_dispatch },
        KeventValue { 30, filter_timer, event_add | event_one_shot, 0, 10 }
    };
    require(f.kevent(fd, batch, 8) == 3 && f.event().ident == 2 &&
            f.event(1).ident == 22 && f.event(2).ident == 25, "batch order or duplicate trigger");
    f.expect_empty(fd);
    f.add(fd, { 3, filter_user, event_delete });
    f.expect_empty(fd);
    const std::array shots {
        KeventValue { 4, filter_user, event_add | event_one_shot, user_note_trigger },
        KeventValue { 5, filter_user, event_add | event_one_shot, user_note_trigger }
    };
    require(f.kevent(fd, shots, 2) == 2 && f.event().ident == 4 && f.event(1).ident == 5,
        "consecutive one-shot erasures skipped a shifted note");
    const std::array trigger { KeventValue { 24, filter_user, 0, user_note_trigger } };
    require(f.kevent(fd, trigger, 1) == 1 && f.event().ident == 24, "shifted registration index");
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(port));
    }
    require(f.kevent(fd, {}, 1) == 1 && f.event().ident == port, "appended Mach dependency");
    f.ticks += f.cpu.counter_frequency() / 100;
    require(f.kevent(fd, {}, 1) == 1 && f.event().ident == 30, "appended timer deadline");
}

void check_clean_receive(Fixture& f)
{
    const auto fd = f.queue();
    const auto port = f.port(Right::Receive), sibling = f.port(Right::Receive);
    const auto input = f.port(Right::PortSet), other = f.port(Right::PortSet);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        require(f.shared->insert_mach_port_set_member_locked(f.object(input), f.object(port)) &&
                f.shared->insert_mach_port_set_member_locked(f.object(other), f.object(sibling)),
            "attach clean receive members");
    }
    f.add(fd, { other, filter_mach_port, event_add | event_dispatch }, true);
    f.expect_empty(fd, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(port));
        f.shared->mach_queues.at(f.object(port)).front().bytes[4] = std::byte { 24 };
    }
    const auto before = f.shared->mach_queue_generation_snapshot();
    const std::array receive { KeventValue { input, filter_mach_port, event_add | event_dispatch,
        darwin::mach_message::option_receive, 0, 0, { message_bytes, 128 } } };
    require(f.kevent(fd, receive, 1, true, true) == 1 && f.event(0, true).ident == input &&
            !f.event(0, true).filter_flags && before == f.shared->mach_queue_generation_snapshot(),
        "clean dispatch receive changed queue stamps");
    f.expect_empty(fd, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(port));
        f.post_locked(f.object(sibling));
    }
    require(f.kevent(fd, {}, 2, true, true) == 1 && f.event(0, true).ident == other,
        "dispatch reactivated or cached sibling was lost");
}

void check_incremental_dispatch(Fixture& f)
{
    const auto child = f.queue(), parent = f.queue();
    const auto port = f.port(Right::Receive);
    f.add(child, { port, filter_mach_port, event_add | event_dispatch | event_disable });
    f.add(child, { 21, filter_user, event_add | event_clear });
    f.add(child, { 22, filter_timer, event_add | event_one_shot, 0, 10 });
    f.add(parent, { child, filter_read, event_add | event_clear });
    f.expect_empty(parent);
    const std::array enable { KeventValue { port, filter_mach_port, event_enable } };
    require(!f.kevent(child, enable, 1), "re-enable empty Mach port");
    const std::array trigger { KeventValue { 21, filter_user, 0, user_note_trigger } };
    require(f.kevent(child, trigger, 1) == 1 && f.event().ident == 21, "incremental user trigger");
    f.expect_empty(parent);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(port));
    }
    require(f.kevent(parent, {}, 1) == 1 && f.event().ident == child, "nested dispatch peek");
    require(f.kevent(child, {}, 4) == 1 && f.event().ident == port, "dispatch Mach port");
    f.expect_empty(parent);
    require(f.kevent(child, enable, 1) == 1 && f.event().ident == port, "re-enable pending port");
    f.expect_empty(child);
    f.ticks += f.cpu.counter_frequency() / 100;
    require(f.kevent(child, trigger, 1) == 1 && f.event().ident == 21, "ordered trigger at deadline");
    require(f.kevent(child, {}, 1) == 1 && f.event().ident == 22, "capacity hid timer");
}

void check_mach_journal(Fixture& f)
{
    using Generation = xnu::ipc::ReceiveQueueGeneration;
    std::array<std::uint32_t, Generation::bucket_count> seen {};
    std::uint32_t a = 0, b = 0;
    while (!a) {
        b = f.port(Right::Receive);
        auto& previous = seen[Generation::bucket(f.object(b))];
        a = previous;
        previous = b;
    }
    const auto fd = f.queue();
    const auto other = f.port(Right::Receive);
    const auto last = f.port(Right::Receive);
    f.add(fd, { a, filter_mach_port, event_add | event_dispatch });
    for (unsigned i = 0; i < 20; ++i)
        f.add(fd, { f.port(Right::Receive), filter_mach_port, event_add | event_dispatch });
    f.add(fd, { b, filter_mach_port, event_add | event_dispatch });
    f.add(fd, { last, filter_mach_port, event_add | event_dispatch });
    f.wait(fd, 3);
    const auto post = [&](auto port) {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(port));
    };
    post(other);
    require(f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Mach).empty(),
        "unrelated journal entry woke a Mach waiter");
    post(last);
    post(b);
    post(a);
    const auto wake = f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Mach);
    require(wake.size() == 1 && wake.front().slot == 3 && f.event().ident == a,
        "journal wake lost registration order");
    f.kernel.select_thread(0);
    require(f.kevent(fd, {}, 4) == 2 && f.event().ident == b && f.event(1).ident == last,
        "truncated dispatch lost colliding or later note");
    f.expect_empty(fd);

    // EV_DISPATCH left both messages queued. Drain them before taking an
    // independent empty observation of the two colliding receive rights.
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        for (auto port : { a, b }) {
            f.shared->mach_queues.at(f.object(port)).pop_front();
            f.shared->note_mach_message_dequeued_locked(f.object(port));
        }
    }
    const auto collision = f.queue();
    f.add(collision, { a, filter_mach_port, event_add | event_dispatch });
    f.add(collision, { b, filter_mach_port, event_add | event_dispatch });
    f.expect_empty(collision);
    post(b);
    post(a);
    require(f.kevent(collision, {}, 4) == 2 && f.event().ident == a && f.event(1).ident == b,
        "same-bucket journal entries lost a dispatch or changed its order");
    f.expect_empty(collision);

    const auto set = f.port(Right::PortSet);
    const auto topology = f.queue();
    f.add(topology, { set, filter_mach_port, event_add | event_dispatch }, true);
    f.expect_empty(topology, true);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        require(f.shared->insert_mach_port_set_member_locked(f.object(set), f.object(other)),
            "attach already populated member");
        f.shared->mach_queue_generation.note_topology_change();
    }
    require(f.kevent(topology, {}, 1, true, true) == 1 && f.event(0, true).data == other,
        "topology change reused the empty Mach index");
}

void check_mach_timer(Fixture& f)
{
    const auto fd = f.queue();
    const auto watched = f.port(Right::Receive);
    const auto other = f.port(Right::Receive);
    const auto due = f.ticks + f.cpu.counter_frequency() / 100;
    // Keep the first right empty through a sibling delivery and a cache
    // rebuild. Its own enqueue must still invalidate the negative scan.
    const auto sibling = f.port(Right::Receive);
    f.add(fd, { sibling, filter_mach_port, event_add | event_clear });
    f.add(fd, { watched, filter_mach_port, event_add | event_clear });
    f.add(fd, { 17, filter_timer, event_add | event_one_shot, 0, 10 });
    f.wait(fd, 3);
    const auto wrap = [&] {
        const std::lock_guard lock { f.shared->mach_mutex };
        for (int i = 0; i < 300; ++i)
            f.shared->mach_queue_generation.note_enqueue(f.object(other));
    };
    wrap();
    f.ticks = due - 1;
    require(f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Io).empty() &&
        f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Mach).empty() &&
        f.kernel.next_thread_deadline() == due, "journal wrap preserves exact future deadline");
    ++f.ticks;
    const auto timer = f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Deadline);
    require(timer.size() == 1 && timer[0].slot == 3 && f.event().ident == 17,
        "mixed queue timer fires on its first due tick");
    f.wait(fd, 3);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(watched));
    }
    wrap();
    const auto ready = f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Mach);
    require(ready.size() == 1 && ready[0].slot == 3 && f.event().ident == watched,
        "matching enqueue survives journal overwrite");
    f.expect_empty(fd);
    f.wait(fd, 3);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.post_locked(f.object(sibling));
    }
    const auto second = f.kernel.collect_ready_threads(f.ticks, Arm64WakeMask::Mach);
    require(second.size() == 1 && second[0].slot == 3 && f.event().ident == sibling,
        "cached empty sibling lost its Mach dependency");
    f.kernel.select_thread(0);
}

void check_receive_drains_nested_watch(Fixture& f)
{
    const auto parent = f.queue(), left = f.queue(), right = f.queue(), leaf = f.queue();
    const auto set = f.port(Right::PortSet), port = f.port(Right::Receive);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        require(f.shared->insert_mach_port_set_member_locked(f.object(set), f.object(port)),
            "attach shared leaf member");
        f.post_locked(f.object(port));
        f.shared->mach_queues.at(f.object(port)).front().bytes[4] = std::byte { 24 };
    }
    f.add(leaf, { set, filter_mach_port, event_add }, true);
    f.add(left, { leaf, filter_read, event_add });
    f.add(right, { leaf, filter_read, event_add });
    f.add(parent, { left, filter_read, event_add }, true);
    f.add(parent, { set, filter_mach_port, event_add | event_dispatch,
        darwin::mach_message::option_receive, 0, 0, { message_bytes, 128 } }, true);
    f.add(parent, { right, filter_read, event_add }, true);

    // Left memoizes a readable leaf. The intervening receive drains the
    // only message, so Right must probe the same leaf again in this scan.
    const auto before = f.shared->mach_queue_generation_snapshot();
    require(f.kevent(parent, {}, 3, true, true) == 2 &&
            f.event(0, true).ident == left && f.event(0, true).data == 1 &&
            f.event(1, true).ident == set && !f.event(1, true).filter_flags &&
            f.shared->mach_queue_generation_snapshot() == before,
        "clean dequeue left stale readability in the right branch");
    f.expect_empty(parent, true);
}

void check_receive_activates_sibling(Fixture& f)
{
    const auto fd = f.queue(), leaf = f.queue(), left = f.queue(), right = f.queue();
    const auto a = f.port(Right::PortSet), b = f.port(Right::PortSet);
    const auto input = f.port(Right::Receive), notify = f.port(Right::Receive);
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        const auto source = f.object(input);
        const auto target = f.object(notify);
        require(f.shared->insert_mach_port_set_member_locked(f.object(a), source) &&
            f.shared->insert_mach_port_set_member_locked(f.object(b), target), "attach port sets");
        // The queued message holds the last send right to its destination.
        f.shared->mach_notifications[{ source, mach_support::mach_notify_no_senders }] =
            { target, 0 };
        f.shared->mach_inflight_send_rights[source] = 1;
        KernelSharedState::MachMessage message;
        message.destination = source;
        message.destination_send_object = source;
        message.bytes.resize(24);
        message.bytes[4] = std::byte { 24 };
        f.shared->enqueue_mach_message_locked(source, std::move(message));
    }
    // Both branches peek the same leaf. The first sees an empty set before
    // the receive, the second must see the new notification in this scan.
    f.add(leaf, { b, filter_mach_port, event_add }, true);
    f.add(left, { leaf, filter_read, event_add });
    f.add(right, { leaf, filter_read, event_add });
    f.add(fd, { left, filter_read, event_add }, true);
    f.add(fd, { a, filter_mach_port, event_add | event_disable | event_dispatch }, true);
    f.add(fd, { b, filter_mach_port, event_add }, true);
    f.add(fd, { right, filter_read, event_add }, true);
    f.expect_empty(fd, true);
    const std::array enable { KeventValue { a, filter_mach_port, event_enable,
        darwin::mach_message::option_receive, 0, 0, { message_bytes, 1 } } };
    const auto count = f.kevent(fd, enable, 4, true, true);
    require(count == 3 && f.event(0, true).ident == a &&
            f.event(0, true).filter_flags == darwin::mach_message::receive_too_large &&
            f.event(1, true).ident == b && f.event(1, true).data == notify &&
            f.event(2, true).ident == right && f.event(2, true).data == 1,
        "discarding a send right must wake sibling and nested port sets in the same scan");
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
    require(f.kevent(fd, {}, 1, false, true) == 0 && f.kernel.take_thread_block(),
        "park on an empty port set");
    const auto sources = f.kernel.wait_sources();
    const auto before = f.shared->mach_queue_generation_snapshot();
    require(!sources.ports.none() && !sources.changed(true, true, true,
        f.shared->mach_queue_generation, before), "skip unchanged Mach-only waiter");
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
    require(sources.changed(false, false, false, f.shared->mach_queue_generation, before),
        "port-set membership targets the cached waiter");
    require(f.kernel.collect_ready_threads(f.ticks, true).size() == 1 && f.event(0, true).data == other,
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
    std::filesystem::create_directories(volume / "private/etc");
    std::filesystem::create_directories(volume / "private/var");
    std::ofstream { volume / "private/etc/fstab" }
        << "/dev/disk0s1s2 /private/var hfs rw 0 2\n";
    Fixture fixture { volume };
    fixture.shared->mounts.push_back({ "hfs", "/private/var", "/dev/disk0s1s2", 0 });
    check_wire(fixture);
    check_wait_buffers(fixture);
    check_bulk_waits(fixture);
    check_wait_deadlines(fixture);
    check_mixed(fixture);
    check_nested_empty_probes(fixture);
    check_native_fd(fixture, volume);
    check_vnode(fixture, volume);
    check_local_socket(fixture);
    check_local_listener(fixture);
    check_system_events(fixture);
    check_process(fixture);
    check_mach(fixture);
    check_receive_drains_nested_watch(fixture);
    check_receive_activates_sibling(fixture);
    check_namespace_aliases();
    check_incremental_batch(fixture);
    check_clean_receive(fixture);
    check_incremental_dispatch(fixture);
    check_mach_timer(fixture);
    check_mach_journal(fixture);
    std::cout << "ARM64 kqueue negative cache checks passed\n";
}
