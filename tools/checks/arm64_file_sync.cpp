// SPDX-License-Identifier: MPL-2.0
#include "arm64_thread_contexts.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/arm64_file_sync.hpp"
#include "kernel/arm64_verified_code_cache.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <unistd.h>

namespace {
using namespace ilemu;
using namespace std::chrono_literals;

constexpr std::uint64_t code = 0x100010000;
constexpr std::uint64_t names = code + AddressSpace64::user_page_size;
constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
constexpr std::uint32_t carry = 1U << 29U;
constexpr std::uint64_t other_name = names + sizeof("/private/var/original");
constexpr std::uint64_t shm_name = other_name + sizeof("/private/var/other");
constexpr std::uint64_t disk_name = shm_name + sizeof("/fsync-check");
constexpr std::uint64_t fsevents_name = disk_name + sizeof("/dev/disk0s2");

void require(bool condition, std::string_view message)
{
    if (condition)
        return;
    std::cerr << message << '\n';
    std::exit(1);
}

struct NativeCalls {
    std::mutex mutex;
    std::condition_variable changed;
    unsigned entered { };
    unsigned allowed { };
    ino_t inode { };
    char first_byte { };
    int fail { };
    std::thread::id last_thread;

    void wait_entry(unsigned count)
    {
        std::unique_lock lock { mutex };
        require(changed.wait_for(lock, 3s, [&] { return entered >= count; }),
            "native fsync failed to start");
        require(entered == count, "more than one fsync was issued at a time");
    }

    void release(unsigned count, int error = 0)
    {
        const std::lock_guard lock { mutex };
        allowed = count;
        fail = error;
        changed.notify_all();
    }
} native;

struct TemporaryVolume {
    std::filesystem::path directory;
    std::filesystem::path path;
    TemporaryVolume()
    {
        char pattern[] = "/tmp/ilemu-arm64-fsync-XXXXXX";
        const auto* result = mkdtemp(pattern);
        require(result != nullptr, "create fixture directory");
        directory = result;
        path = directory / "volume";
        std::filesystem::create_directories(path / "private/etc");
        std::filesystem::create_directories(path / "private/var");
        std::ofstream(path / "private/etc/fstab") << "/dev/disk0s2 /private/var hfs rw 0 2\n";
        std::ofstream(path / "private/var/original")
            << std::string(AddressSpace64::user_page_size, 'a');
        std::ofstream(path / "private/var/other") << 'b';
    }
    ~TemporaryVolume() { std::filesystem::remove_all(directory); }
};

struct Result {
    std::uint64_t x0;
    bool failed;
    bool blocked;
};

struct Fixture {
    TemporaryVolume volume;
    AddressSpace64 memory;
    Cpu64 cpu { memory };
    std::ostringstream stream;
    Output output { stream };
    std::shared_ptr<KernelSharedState> shared {
        std::make_shared<KernelSharedState>(DarwinGeneration::Ios7, "13.0.0", "11A470a")
    };
    Arm64DarwinKernel kernel { memory, output, volume.path, shared,
        ProcessContext {}, *DeviceModel::find("iPhone6,1") };
    XnuScheduler scheduler { };
    runtime_detail::Arm64ThreadContexts threads { scheduler, kernel.pid(), { .pc = code } };
    Arm64FileSync sync;

    Fixture()
    {
        require(memory.map(code, AddressSpace64::user_page_size,
                    rw | MemoryPermission::Execute), "map fixture code");
        require(memory.map(names, AddressSpace64::user_page_size, rw), "map fixture names");
        constexpr std::array instructions { 0xd4001001U, 0x91000673U, 0x14000000U };
        require(memory.copy_to_user(code, std::as_bytes(std::span { instructions })),
            "install guest SVC / ADD marker");
        static constexpr char paths[] =
            "/private/var/original\0/private/var/other\0/fsync-check\0/dev/disk0s2\0/dev/fsevents";
        require(memory.copy_to_user(names, std::as_bytes(std::span { paths })),
            "install guest filenames");
        kernel.attach_scheduler(scheduler);
        add_thread(1);
    }

    void add_thread(std::uint32_t slot)
    {
        threads.add({ .slot = slot, .state = { .pc = code } });
    }

    XnuThreadId id(std::uint32_t slot) const { return { kernel.pid(), slot }; }

    void select(std::uint32_t slot)
    {
        const auto next = scheduler.choose_next(id(slot));
        require(next && next->thread == id(slot), "selected real runnable guest context");
        threads.activate(slot, cpu);
        kernel.select_thread(slot);
    }

    Result call(std::uint32_t slot, std::uint32_t syscall,
        std::initializer_list<std::uint64_t> args = {}, bool offload = true)
    {
        select(slot);
        cpu.state().pc = code;
        auto& x = cpu.state().x;
        std::fill_n(x.begin(), 9, 0U);
        std::copy(args.begin(), args.end(), x.begin());
        x[16] = syscall;
        const auto result = cpu.run(8);
        require(result.svc == 0x80 && !result.fault && !result.exception,
            "run actual A64 guest syscall SVC");
        kernel.dispatch(cpu, *result.svc, offload ? &sync : nullptr);
        const bool blocked = kernel.take_thread_block();
        require(scheduler.complete_slice(id(slot), result.ticks_consumed,
                    blocked ? XnuSliceCompletion::Block : XnuSliceCompletion::Continue),
            "record real guest syscall scheduling result");
        return { x[0], (cpu.state().pstate & carry) != 0, blocked };
    }

    void marker(std::uint32_t slot)
    {
        select(slot);
        cpu.state().pc = code + 4;
        const auto before = cpu.state().x[19];
        const auto result = cpu.step();
        require(cpu.state().x[19] == before + 1, "another guest executes an instruction");
        require(scheduler.complete_slice(id(slot), result.ticks_consumed,
                    XnuSliceCompletion::Continue), "charge peer instruction");
    }

    auto pop_completion()
    {
        const auto wake = sync.take_completion();
        require(wake.has_value(), "missing terminal file sync result");
        require(wake->pid == kernel.pid(), "file completion PID");
        threads.complete_wait(wake->slot, cpu, wake->error, wake->error != 0);
        require(static_cast<bool>(scheduler.wake_thread(id(wake->slot))), "resume exact issuer");
        return *wake;
    }

    void expect_registers(std::uint32_t slot, std::uint32_t error)
    {
        threads.activate(slot, cpu);
        require(cpu.state().x[0] == error && cpu.state().x[1] == 0
            && ((cpu.state().pstate & carry) != 0U) == (error != 0U),
            "completed syscall x0/x1/carry");
    }

    unsigned release_and_wait(unsigned operation, int error = 0)
    {
        const auto before = sync.generation();
        native.release(operation, error);
        sync.wait(before, 3s);
        require(sync.generation() == before + 1, "exactly one worker publication");
        return operation + 1;
    }
};
} // namespace

extern "C" int __real_fsync(int fd);

extern "C" int __wrap_fsync(int fd)
{
    if (fd < 0)
        return __real_fsync(fd);
    std::unique_lock lock { native.mutex };
    const auto call = ++native.entered;
    native.last_thread = std::this_thread::get_id();
    native.changed.notify_all();
    require(native.changed.wait_for(lock, 3s, [&] { return native.allowed >= call; }),
        "fixture failed to release native fsync");
    struct stat metadata { };
    require(fstat(fd, &metadata) == 0, "issued host file description survives close");
    native.inode = metadata.st_ino;
    native.first_byte = '\0';
    static_cast<void>(pread(fd, &native.first_byte, 1, 0));
    if (native.fail) {
        const auto error = std::exchange(native.fail, 0);
        errno = error;
        return -1;
    }
    lock.unlock();
    return __real_fsync(fd);
}

int main()
{
    Fixture f;
    // Simulate signature churn with the largest image first in vnode order.
    const KernelSharedState::VerifiedCodeKey cache { { .inode = 1, .file_size = 1U << 28 }, {} };
    retain_verified_code(*f.shared, cache, {});
    for (unsigned i = 2; i < 130; ++i)
        retain_verified_code(*f.shared, { { .inode = i, .file_size = 4096 }, {} }, {});
    require(f.shared->verified_code_files.size() == 64 &&
        f.shared->verified_code_files.contains(cache), "F_ADDFILESIGS retains large shared image");
    auto changed = cache;
    ++changed.first.changed_nanoseconds;
    require(!f.shared->verified_code_files.contains(changed), "changed vnode requires revalidation");
    f.shared->verified_code_files.clear();
    unsigned operation = 1;
    const auto op95 = std::array<std::uint32_t, 3> { 95, 92, 406 };
    std::atomic_uint wake_events { };
    f.sync.set_wake([&] { wake_events.fetch_add(1, std::memory_order_relaxed); });
    for (auto syscall : op95) {
        const auto res = f.call(0, syscall, { 9000, 51 });
        require(res.failed && !res.blocked && res.x0 == darwin::error::bad_file_descriptor,
            "invalid descriptor rejected immediately");
    }

    const auto memory_object = f.call(1, 266, { shm_name, 0x202, 0600 });
    require(!memory_object.failed, "open guest POSIX shared memory");
    const auto disk = f.call(1, 5, { disk_name, 0 });
    require(!disk.failed, "open virtual HFS disk");
    const auto fsevents = f.call(1, 5, { fsevents_name, 0 });
    require(!fsevents.failed, "open virtual fsevents device");
    for (const auto offload : { false, true }) {
        const auto shm_sync = f.call(1, 95, { memory_object.x0 }, offload);
        require(shm_sync.failed && !shm_sync.blocked &&
            shm_sync.x0 == darwin::error::invalid_argument, "shm fsync remains EINVAL");
        const auto disk_sync = f.call(1, 92, { disk.x0, 51 }, offload);
        require(!disk_sync.failed && !disk_sync.blocked, "virtual HFS sync remains a no-op");
        const auto events_sync = f.call(1, 95, { fsevents.x0 }, offload);
        require(events_sync.failed && !events_sync.blocked &&
            events_sync.x0 == darwin::error::bad_file_descriptor, "fsevents keeps native EBADF");
    }

    const auto opened = f.call(0, 5, { names, 2 });
    require(!opened.failed, "open original native file");
    const auto fd = opened.x0;
    constexpr auto flock = darwin::syscall::flock;
    constexpr auto exclusive_nonblocking = 2U | 4U;
    require(!f.call(0, flock, { fd, exclusive_nonblocking }).failed,
        "lock original open description");
    const auto mapping = f.call(0, 197,
        { 0, AddressSpace64::user_page_size, 3, 1, fd, 0 });
    require(!mapping.failed, "map original file shared");
    constexpr std::array mapped_change { std::byte { 'X' } };
    require(f.memory.copy_to_user(mapping.x0, mapped_change), "dirty guest mmap");
    struct stat original { };
    require(stat((f.volume.path / "private/var/original").c_str(), &original) == 0,
        "find native original inode");

    require(f.call(0, 95, { fd }).blocked, "fsync parks issuer");
    native.wait_entry(operation);
    require(native.last_thread != std::this_thread::get_id(), "actual fsync on worker");
    require(f.scheduler.info(f.id(0))->state == XnuThreadState::Waiting &&
        !f.sync.take_completion() && !wake_events.load(std::memory_order_relaxed),
        "issuer stays parked and no frontend wake precedes native completion");
    f.marker(1);
    require(!f.call(1, 6, { fd }).failed, "close old guest descriptor during fsync");
    const auto replacement = f.call(1, 5, { other_name, 2 });
    require(!replacement.failed && replacement.x0 == fd, "reuse same guest descriptor");
    const auto competing = f.call(1, 5, { names, 2 });
    require(!competing.failed, "open a second description for the original inode");
    const auto held = f.call(1, flock, { competing.x0, exclusive_nonblocking });
    require(held.failed && held.x0 == darwin::error::would_block,
        "issued fsync retains original fileglob's lock through fd reuse");
    operation = f.release_and_wait(operation);
    require(f.pop_completion().slot == 0, "only original fsync caller is woken");
    require(native.inode == original.st_ino && native.first_byte == 'X',
        "original fd pinned and dirty MAP_SHARED page reached the host before fsync");
    f.expect_registers(0, 0);
    require(!f.call(1, flock, { competing.x0, exclusive_nonblocking }).failed,
        "serial completion releases the last reference to the original lock");

    require(f.call(0, 92, { fd, 51, 0 }).blocked, "F_FULLFSYNC parks through fcntl");
    native.wait_entry(operation);
    require(native.last_thread != std::this_thread::get_id() && !f.sync.take_completion(),
        "F_FULLFSYNC is still pending on worker");
    f.marker(1);
    operation = f.release_and_wait(operation, EIO);
    require(f.pop_completion().error == darwin::error::io, "native EIO translated");
    f.expect_registers(0, darwin::error::io);
    require(f.call(0, 406, { fd, 51, 0 }).blocked, "fcntl_nocancel F_FULLFSYNC parks");
    native.wait_entry(operation);
    operation = f.release_and_wait(operation, EINTR);
    require(f.pop_completion().error == darwin::error::interrupted, "EINTR is not retried");
    f.expect_registers(0, darwin::error::interrupted);
    require(wake_events.load(std::memory_order_relaxed) + 1 == operation,
        "frontend gets one wake per real result");

    require(f.call(0, 92, { fd, 85 }).blocked, "F_BARRIERFSYNC parks issuer");
    native.wait_entry(operation);
    f.marker(1);
    operation = f.release_and_wait(operation);
    require(f.pop_completion().slot == 0, "barrier wakes issuer");
    f.expect_registers(0, 0);
    const auto epoch = f.sync.generation();
    require(f.call(0, 187, { fd }).blocked, "fdatasync parks issuer");
    f.sync.wait(epoch, 3s);
    require(f.pop_completion().slot == 0, "fdatasync wakes issuer");
    f.expect_registers(0, 0);

    // The synchronous control calls the same native ABI on the caller.
    native.release(operation);
    const auto control = f.call(1, 0, { 95, fd }, false);
    require(!control.blocked && !control.failed &&
        native.last_thread == std::this_thread::get_id(), "synchronous indirect control");
    native.wait_entry(operation++);

    f.add_thread(2);
    require(f.call(2, 95, { fd }).blocked, "old thread has an issued request");
    native.wait_entry(operation);
    f.sync.abandon_thread(f.kernel.pid(), 2);
    require(f.scheduler.remove_thread(f.id(2)), "remove old scheduler identity");
    f.threads.retire(2, f.cpu);
    f.add_thread(2);
    require(f.call(2, 95, { fd }).blocked, "reused slot has its own request");
    operation = f.release_and_wait(operation);
    require(!f.sync.take_completion(), "retired thread completion cannot target reused slot");
    native.wait_entry(operation);
    operation = f.release_and_wait(operation);
    require(f.pop_completion().slot == 2, "only the replacement thread's result is delivered");

    require(!f.sync.take_completion() && !f.sync.pending(), "no duplicate completions");
    f.sync.set_wake({ });
    std::cout << "ARM64 fsync regression passed\n";
}
