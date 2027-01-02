// SPDX-License-Identifier: GPL-3.0-or-later
// Host transport double. Build with -fno-access-control, assertions enabled,
// and the foundation libraries (omit the production runner_client object).
#include "foundation/address_space.hpp"
#include "foundation/arm_cpu_model.hpp"
#include "foundation/execution_memory.hpp"
#include "foundation/native_canonical_storage.hpp"
#include "foundation/prepared_file_pages.hpp"
#include "runner_session.hpp"
#include "foundation/file_page_transform.hpp"
#include "../../src/kernel/bsd/vm/shared_region_slide_v2.hpp"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <future>
#include <iostream>
#include <thread>

// Standalone Android executables must satisfy Bionic's ARM64 TLS alignment.
#if defined(__ANDROID__) && defined(__aarch64__)
alignas(64) thread_local volatile int tls_alignment;
#endif

using namespace ilemu;
using namespace ilemu::execution;

namespace ilemu::execution::native_a32 {
static unsigned unmaps, finds, maps, retries, retirements, pushes, protects;
static std::vector<unsigned> unmapped;
enum class Reply { Success, Reject, AppliedError, Lost };
static Reply reply;
static std::size_t pushed;
static std::weak_ptr<void> pin;
static constexpr unsigned page = native_page_size;
RunnerClient::RunnerClient(const std::filesystem::path&, const std::atomic_bool*,
    const RunnerStartupControl*, std::shared_ptr<RunnerReaper>)
{
    canonical_range_supported_ = canonical_page_supported_ = true;
    alias_channel_ = 1;
}
RunnerClient::~RunnerClient() = default;
void RunnerClient::stop() noexcept { ++retirements; }
RunnerClient::RunOutcome RunnerClient::run(const CpuThreadState&, std::uint32_t,
    const std::optional<InlineRequest>&, Repair* repair, SvcBatch*, RegisterCallBatch*, Clock::time_point)
{
    if (!repair) {
        ++retries;
        return {};
    }
    assert(!repair->applied);
    if (repair->operation == ILEMU_A32_REPAIR_MAP_RANGE) {
        assert(repair->count == 3 && (repair->permissions == ILEMU_A32_READ ||
            repair->permissions == (ILEMU_A32_READ | ILEMU_A32_EXEC)));
        assert(repair->data.size() == 3 * page && repair->data[page] == std::byte{42});
    } else if (repair->operation == ILEMU_A32_REPAIR_MAP_DATA) {
        assert(reply == Reply::Reject && repair->data.size() == page);
        assert(repair->data.front() == std::byte{42});
        ++retries;
        repair->applied = true;
        return {};
    } else {
        assert(repair->operation == ILEMU_A32_RUN_AFTER_CANONICAL);
        assert(repair->count == 4 && repair->canonical_fd >= 0);
    }
    if (reply == Reply::Lost)
        throw std::runtime_error("lost reply");
    repair->applied = reply != Reply::Reject;
    if (reply != Reply::Success)
        throw RunnerResponseError(EINVAL, std::generic_category());
    return {};
}
void RunnerClient::unmap(unsigned address, unsigned bytes)
{
    // Canonical slots and ordinary mirrors use distinct revocation passes.
    constexpr auto first_slot = low_address_limit * 32 + page;
    ++unmaps;
    assert(bytes && bytes <= ILEMU_A32_MAX_RANGE && !(bytes % page));
    for (unsigned offset = 0; offset < bytes; offset += page) {
        if (address + offset == first_slot)
            assert(!pin.expired());
        unmapped.push_back(address + offset);
    }
}
bool RunnerClient::try_map_and_push(unsigned, unsigned permissions, std::span<const std::byte> data)
{
    // First store after a shared COW read installs a single private RW/NX page.
    assert(!(permissions & ILEMU_A32_WRITE) ||
        (data.size() == page && permissions == (ILEMU_A32_READ | ILEMU_A32_WRITE)));
    pushed = data.size();
    return true;
}
bool RunnerClient::permits_anywhere_range(unsigned, unsigned) { std::abort(); }
std::optional<unsigned> RunnerClient::find_anywhere_range(unsigned base, unsigned, unsigned)
{
    ++finds;
    return base;
}
bool RunnerClient::reset_image() { return true; }
void RunnerClient::map(unsigned, unsigned) {}
bool RunnerClient::map_immutable(const NativeMemoryLease::ImmutableExtent& extent)
{
    assert(extent.descriptor >= 0 && extent.size && !(extent.permissions & ILEMU_A32_WRITE));
    return true;
}
void RunnerClient::map_data_alias(unsigned, int) { std::abort(); }
void RunnerClient::map_canonical_page(unsigned, int, std::size_t, CanonicalTarget, unsigned count)
{
    assert(count == 4);
    ++maps;
}
void RunnerClient::protect(unsigned, unsigned) { ++protects; }
NativePageBytes RunnerClient::pull(unsigned) { std::abort(); }
void RunnerClient::push(unsigned, const NativePageBytes&) { ++pushes; }
std::exception_ptr RunnerClient::pull_and_protect_pages(std::span<const PageRearm>, const PageCommit&)
{
    std::abort();
}
RunnerClient::PulledPage RunnerClient::pull_and_protect(unsigned, unsigned) { std::abort(); }
}

using namespace ilemu::execution::native_a32;
int main()
{
#if defined(__ANDROID__) && defined(__aarch64__)
    tls_alignment = 1;
#endif
    // Fill the complete canonical arena budget with interleaved keys. Exercise
    // relocation, wrapped probe chains, pin lifetime and dense resume positions.
    {
        RunnerSession::CanonicalPages table;
        constexpr auto limit = RunnerSession::canonical_page_limit;
        const auto address = [](std::size_t i) {
            return static_cast<std::uint32_t>(((i * 257U + 127U) & 0xfffffU) * page);
        };
        const auto fill = [&](std::size_t i) {
            auto owner = std::make_shared<unsigned>(static_cast<unsigned>(i));
            NativeMemoryLease::CanonicalPage mapping {
                owner, i + 1, -1, 0, address(i), true, i + 3 };
            assert(table.insert(std::move(mapping)).storage == i + 1);
            assert(owner.use_count() == 2);
        };
        for (std::size_t i = 0; i < limit; ++i)
            fill(i);
        assert(table.size() == limit && table.dense().size() == limit);
        assert(!table.find(address(limit)));
        for (std::size_t i = 0; i < limit; i += 3) {
            const std::weak_ptr<void> owner = table.at(address(i)).pin;
            table.erase(address(i));
            assert(owner.expired() && !table.contains(address(i)));
        }
        for (std::size_t i = 0; i < limit; ++i) {
            assert(table.contains(address(i)) == (i % 3 != 0));
            if (i % 3 == 0)
                fill(i);
            assert(table.at(address(i)).file_copy_revision == i + 3);
        }
        RunnerSession::CanonicalPages retained;
        table.swap(retained);
        assert(table.empty() && retained.size() == limit);
        assert(retained.dense().size() == limit);
        for (std::size_t i = limit; i-- > 0;) {
            assert(retained.at(address(i)).storage == i + 1);
            retained.erase(address(i));
        }
        assert(retained.dense().empty() && retained.empty());
    }
    // Different task gates may overlap only for two private leases. Release
    // on the acquiring thread, including the software-assist path.
    for (unsigned mask = 0; mask < 4; ++mask) {
        auto left = std::make_unique<AddressSpace>();
        auto right = std::make_unique<AddressSpace>();
        left->set_parallel_access(true);
        right->set_parallel_access(true);
        left->native_has_writable_aliases_ = (mask & 1) != 0;
        right->native_has_writable_aliases_ = (mask & 2) != 0;
        ExecutionMemory source(*left, default_arm_cpu_model());
        auto lease = source.acquire_native_memory();
        std::atomic_bool entered { false };
        std::promise<void> started;
        auto work = std::async(std::launch::async, [&] {
            started.set_value();
            auto assist = right->acquire_native_software_assist();
            assert(assist);
            entered.store(true, std::memory_order_release);
        });
        started.get_future().wait();
        using namespace std::chrono_literals;
        if (mask) {
            assert(work.wait_for(30ms) == std::future_status::timeout);
            assert(!entered.load(std::memory_order_acquire));
        } else {
            assert(work.wait_for(2s) == std::future_status::ready);
            assert(entered.load(std::memory_order_acquire));
        }
        lease.reset();
        assert(work.wait_for(2s) == std::future_status::ready);
        work.get();
        assert(entered.load(std::memory_order_acquire));
    }
#if defined(__ANDROID__)
    {
        const auto wait_sleeping = [](pid_t tid) {
            using namespace std::chrono_literals;
            const auto path = "/proc/self/task/" + std::to_string(tid) + "/stat";
            const auto limit = std::chrono::steady_clock::now() + 2s;
            while (std::chrono::steady_clock::now() < limit) {
                char buf[256] {};
                if (const int fd = open(path.c_str(), O_RDONLY); fd >= 0) {
                    const auto n = read(fd, buf, sizeof(buf) - 1);
                    close(fd);
                    if (n > 0) {
                        const std::string_view view(buf, static_cast<std::size_t>(n));
                        const auto close_paren = view.rfind(')');
                        if (close_paren != std::string_view::npos && close_paren + 2 < view.size() &&
                            view[close_paren + 2] == 'S')
                            return true;
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
            return false;
        };
        auto reader_a = std::make_unique<AddressSpace>();
        auto writer = std::make_unique<AddressSpace>();
        auto reader_b = std::make_unique<AddressSpace>();
        reader_a->set_parallel_access(true);
        writer->set_parallel_access(true);
        reader_b->set_parallel_access(true);
        writer->native_has_writable_aliases_ = true;
        ExecutionMemory source_a(*reader_a, default_arm_cpu_model());
        auto first = source_a.acquire_native_memory();
        std::atomic_int order { 0 };
        std::atomic_int writer_order { 0 };
        std::atomic_int reader_order { 0 };
        std::promise<pid_t> writer_tid, reader_tid;
        auto writer_task = std::async(std::launch::async, [&] {
            writer_tid.set_value(gettid());
            auto assist = writer->acquire_native_software_assist();
            assert(assist);
            writer_order.store(order.fetch_add(1, std::memory_order_acq_rel) + 1,
                std::memory_order_release);
        });
        assert(wait_sleeping(writer_tid.get_future().get()));
        auto reader_task = std::async(std::launch::async, [&] {
            reader_tid.set_value(gettid());
            auto assist = reader_b->acquire_native_software_assist();
            assert(assist);
            reader_order.store(order.fetch_add(1, std::memory_order_acq_rel) + 1,
                std::memory_order_release);
        });
        assert(wait_sleeping(reader_tid.get_future().get()));
        first.reset();
        using namespace std::chrono_literals;
        assert(writer_task.wait_for(2s) == std::future_status::ready);
        assert(reader_task.wait_for(2s) == std::future_status::ready);
        writer_task.get();
        reader_task.get();
        assert(writer_order.load(std::memory_order_acquire) == 1 &&
            reader_order.load(std::memory_order_acquire) == 2);
    }
#endif
    std::cout << "PASS private reader overlap and exclusive alias admission\n";
    constexpr auto base = low_address_limit * 32;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto anywhere = AddressSpace::AnonymousMappingMode::Anywhere;
    const auto proceed = [] { return StopReason::None; };
    {
        AddressSpace x, y;
        constexpr auto size = AddressSpace::page_permission_chunk_size * page;
        x.set_page_permissions_locked(size, 2 * size, rw);
        y.set_page_permissions_locked(size, 2 * size, rw);
        assert(x.page_permissions_[1] == y.page_permissions_[1]);
        x.clear_page_permissions_locked(size, size + page);
        assert(x.page_permissions_[1] != y.page_permissions_[1]);
        assert(!x.page_permission_locked(size / page) && y.page_permission_locked(size / page));
        y.clear_page_permissions_locked(size, 2 * size);
        assert(!y.page_permissions_[1] && x.page_permission_locked(size / page + 1));
    }
    RunnerSession session("test");
    auto find = [&](unsigned address, unsigned size) {
        assert(session.find_anywhere_range(address, size, address + size) == address);
    };
    find(base, page);
    find(base + page, page);
    find(base, 2 * page);
    assert(finds == 2);
    ++session.runner.layout_generation_;
    find(base, page);
    assert(finds == 3 && session.reset_for_exec());
    find(base, page);
    assert(finds == 4);
    auto vm = std::make_unique<AddressSpace>();
    vm->set_parallel_access(true);
    vm->set_task_vm_events(std::make_shared<TaskVmEvents>());
    ExecutionMemory bridge(*vm, default_arm_cpu_model());
    {
        RunnerSession test("extent");
        auto lease = bridge.acquire_native_memory();
        constexpr auto start = base + 32 * page;
        constexpr auto count = ILEMU_A32_MAX_RANGE / page + 2;
        for (unsigned i = 0; i < count; ++i) {
            const auto address = start + i * page;
            auto& extent = test.extents_.emplace_back();
            extent.base = address;
            extent.size = page;
        }
        for (unsigned i : { 0U, 1U, 1U, 3U })
            test.record_changed_page(start + i * page);
        const auto stop = [] { return StopReason::HostDeadline; };
        assert(test.refresh(*lease, stop) == StopReason::HostDeadline);
        assert(unmaps == 1 && unmapped.size() == 2);
        assert(test.refresh(*lease, proceed) == StopReason::None);
        assert(unmaps == 2 && unmapped.back() == start + 3 * page);
        assert(test.extent_at(start + 2 * page));
        for (unsigned i = 4; i < count; ++i)
            test.record_changed_page(start + i * page);
        assert(test.refresh(*lease, proceed) == StopReason::None);
        assert(unmaps == 3 && test.extents_.size() == 1);
        test.invalidate_mirrors();
        assert(test.refresh(*lease, proceed) == StopReason::None);
        assert(unmaps == 4 && test.extents_.empty() && unmapped.size() == count);
        unmapped.clear();
    }
    {
        // Dense order differs from VA order. Revoke a mix of pages from
        // three chunks and yield after each one, including after swaps.
        constexpr unsigned count = 43;
        const auto start = base + 256 * page;
        RunnerSession test("chunked");
        assert(vm->map_anonymous(start, count * page, rw, anywhere));
        for (unsigned i = 0; i < count; ++i)
            assert(vm->write8(start + i * page, 42));
        {
            auto lease = bridge.acquire_native_memory();
            assert(test.refresh(*lease, proceed) == StopReason::None);
            for (unsigned i = 0; i < count; ++i) {
                const auto address = start + (i * 13 % count) * page;
                assert(lease->snapshot_page(address, NativeAccess::Write).page);
                auto offer = lease->offer_unobserved_canonical_page(address);
                assert(offer);
                test.canonical_pages_.insert(std::move(*offer));
            }
        }
        for (unsigned i = 0; i < count; i += 2)
            assert(vm->unmap(start + i * page, page));
        unsigned turns = 0;
        unmapped.clear();
        for (;;) {
            auto lease = bridge.acquire_native_memory();
            assert(++turns <= 4);
            if (test.refresh(*lease, [] { return StopReason::HostDeadline; }) == StopReason::None)
                break;
        }
        assert(turns == 3 && unmapped.size() == 22 && test.canonical_pages_.size() == 21);
        for (unsigned i = 0; i < count; ++i)
            assert(test.has_canonical_page(start + i * page) == bool(i % 2));
        assert(vm->unmap(start, count * page));
        unmapped.clear();
    }
    {
        const auto address = base + 512 * page;
        assert(vm->map_anonymous(address, page, rw, anywhere) && vm->write8(address, 17));
        auto child = vm->clone();
        RunnerSession test("cow");
        test.runner.write_guards_ = true;
        {
            auto lease = bridge.acquire_native_memory();
            assert(!test.load(*lease, address, NativeAccess::Read));
            auto& mirror = test.pages_.at(address);
            assert(mirror.permissions == ILEMU_A32_READ);
            RunnerSession::FaultRepair repair;
            protects = pushes = 0;
            assert(!test.load(*lease, address, NativeAccess::Write, &repair));
            assert(protects == 1 && !pushes && mirror.dirty && mirror.private_write_safe);
            mirror.exclusive_store = true;
            RunnerClient::InlinePage update { address, 0, {} };
            update.bytes[0] = std::byte { 51 };
            test.publish_inline_pages(*lease, { &update, 1 });
            assert(!pushes && !mirror.dirty && !mirror.exclusive_store);
            assert(lease->is_page_current(address, mirror));
        }
        assert(vm->read8(address) == 51 && child->read8(address) == 17);
        assert(vm->unmap(address, page));
    }
    assert(vm->map_anonymous(base, 6 * page, rw, anywhere));
    session.anonymous_allocation(base + page, base + 5 * page);
    {
        auto lease = bridge.acquire_native_memory();
        assert(!session.load(*lease, base, NativeAccess::Read));
        assert(!session.load(*lease, base + 5 * page, NativeAccess::Read));
        session.runner.canonical_run_supported_ = session.runner.run_repair_supported_ = true;
        RunnerSession::FaultRepair repair;
        assert(!session.load(*lease, base + page, NativeAccess::Write, &repair));
        assert(repair.range && session.canonical_pages_.empty() && !maps);
        session.run({}, 1, repair);
        assert(!repair.range && !repair.command.operation && session.dirty_pages_.empty());
        assert(session.canonical_pages_.size() == 4);
        auto& first = session.canonical_pages_.at(base + page);
        pin = first.pin;
        std::static_pointer_cast<NativeCanonicalSlot>(first.pin)->bytes()[0] = std::byte{42};
    }
    assert(vm->unmap(base, 6 * page));
    {
        auto lease = bridge.acquire_native_memory();
        assert(session.refresh(*lease, proceed) == StopReason::None);
        std::ranges::sort(unmapped);
        assert(unmapped.size() == 6 && pin.expired() && !session.pages_.size());
        for (unsigned i = 0; i < unmapped.size(); ++i)
            assert(unmapped[i] == base + i * page);
    }
    for (auto mode : { Reply::Success, Reply::Reject, Reply::AppliedError, Reply::Lost }) {
        assert(vm->map_anonymous(base, 4 * page, rw, anywhere));
        RunnerSession test("range");
        test.anonymous_allocation(base, base + 4 * page);
        test.runner.run_repair_supported_ = true;
        test.runner.canonical_run_supported_ = mode != Reply::Success; // legacy peer
        auto lease = bridge.acquire_native_memory();
        RunnerSession::FaultRepair repair;
        assert(!test.load(*lease, base, NativeAccess::Write, &repair));
        const auto before = retirements;
        reply = mode;
        if (mode == Reply::Success) {
            assert(maps == 1 && !repair.range && test.canonical_pages_.size() == 4);
        } else {
            assert(repair.range && test.canonical_pages_.empty());
            try {
                test.run({}, 1, repair);
                assert(mode == Reply::Reject && retries == 1 && !repair.range);
                assert(test.canonical_pages_.empty() && test.pages_.size() == 1);
            } catch (const RunnerResponseError&) {
                assert(mode == Reply::AppliedError && test.canonical_pages_.size() == 4);
                assert(!repair.range && !repair.command.operation &&
                    test.last_private_store_ == base + 3 * page);
            } catch (const std::runtime_error&) {
                assert(mode == Reply::Lost && retirements == before + 1);
                assert(test.canonical_pages_.size() == 4);
            }
        }
        lease.reset();
        assert(vm->unmap(base, 4 * page));
    }
    for (bool observed : { false, true }) {
        assert(vm->map_anonymous(base, 4 * page, rw, anywhere));
        if (observed)
            vm->set_exclusive_write_observer([] {});
        RunnerSession test("cancel");
        test.runner.canonical_run_supported_ = test.runner.run_repair_supported_ = true;
        test.anonymous_allocation(base, base + 4 * page);
        {
            auto lease = bridge.acquire_native_memory();
            RunnerSession::FaultRepair repair;
            assert(!test.load(*lease, base, NativeAccess::Write, &repair));
            assert(repair.range.has_value() == !observed);
            // Simulate a stop at the retry checkpoint.
        }
        assert(test.canonical_pages_.empty());
        vm->set_exclusive_write_observer({});
        assert(vm->unmap(base, 4 * page));
    }
    assert(vm->map_anonymous(base, 4 * page, MemoryPermission::Read, anywhere));
    {
        auto lease = bridge.acquire_native_memory();
        RunnerSession::FaultRepair repair;
        assert(session.load(*lease, base, NativeAccess::Write, &repair));
        assert(!repair.range && !repair.command.operation);
    }
    assert(vm->unmap(base, 4 * page));
    std::cout << "PASS fused range, legacy, cancellation, rejection, applied error, lost reply, observer and protection\n";
    // An exhausted inline budget still permits canonical stores. They
    // must neither consume a journal slot nor be accepted as promotions.
    {
        assert(vm->map_anonymous(base, 6 * page, rw, anywhere));
        RunnerSession test("journal");
        auto lease = bridge.acquire_native_memory();
        for (auto addr : { base, base + page })
            assert(!test.load(*lease, addr, NativeAccess::Write));
        assert(test.dirty_pages_.size() == 2 && !test.inline_request());
        const auto start = base + 2 * page;
        test.anonymous_allocation(start, base + 6 * page);
        test.runner.canonical_run_supported_ = test.runner.run_repair_supported_ = true;
        RunnerSession::FaultRepair repair;
        assert(!test.load(*lease, start, NativeAccess::Write, &repair));
        assert(repair.range);
        reply = Reply::Success;
        test.run({}, 1, repair);
        try {
            test.accept_promoted_pages({ &start, 1 });
            assert(false);
        } catch (const std::runtime_error&) {
            assert(test.dirty_pages_.size() == 2);
        }
        lease.reset();
        assert(vm->unmap(base, 6 * page));
    }
    {
        constexpr auto chunk = AddressSpace::page_lookup_chunk_size * page;
        const auto boundary = (base + chunk) & ~(chunk - 1U);
        assert(vm->map_anonymous(boundary - page, 2 * page, rw, anywhere));
        assert(vm->write8(boundary - 1, 23) && vm->write8(boundary, 42));
        auto forked = vm->clone();
        assert(vm->unmap(boundary - page, page));
        assert(!vm->read8(boundary - 1) && vm->read8(boundary) == 42);
        assert(vm->write8(boundary, 57));
        assert(forked->read8(boundary - 1) == 23 && forked->read8(boundary) == 42);
        assert(vm->unmap(boundary, page));
        std::cout << "PASS sparse lookup boundary, unmap and fork\n";
    }
    constexpr unsigned sparse = 16 * 1024 * 1024;
    for (unsigned i = 0; i < 32; ++i) {
        assert(vm->map_anonymous(base, sparse, rw, anywhere));
        RunnerSession fresh("test");
        fresh.anonymous_allocation(base, base + sparse);
        {
            auto lease = bridge.acquire_native_memory();
            for (auto address : { base, base + page }) {
                assert(!fresh.load(*lease, address, NativeAccess::Write));
                assert(!fresh.pages_.at(address).bytes.retained());
                auto update = lease->refresh_page(address)->bytes;
                assert(update.front() == std::byte{});
                update.front() = std::byte { 73 };
                fresh.commit_page(*lease, address, update);
                assert(!fresh.pages_.at(address).dirty);
                assert(lease->refresh_page(address)->bytes == update);
            }
            assert(fresh.canonical_pages_.empty());
        }
        assert(vm->resident_page_count() == 2);
        assert(vm->unmap(base, sparse));
    }
    std::cout << "PASS FIND reuse/reset, mixed unmap and pins, sparse churn and zero reuse\n";

    char file[] = "vm-check-XXXXXX";
    const int fd = mkstemp(file);
    constexpr unsigned file_size = 2 * page + 17;
    std::vector<std::byte> data(file_size, std::byte{42});
    assert(fd >= 0 && write(fd, data.data(), data.size()) == ssize_t(data.size()));
    {
        constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
        constexpr auto code = base + 0x800000;
        constexpr auto ro = code + 0x100000;
        auto generation = file_descriptor_generation(fd);
        assert(generation);
        {
            AddressSpace mapped;
            auto snapshot = std::make_shared<const std::vector<std::byte>>(data);
            assert(mapped.map_file(code, file_size, rw, file, 0, *generation, sha256(data), snapshot));
            assert(mapped.read8(code) == 42);
            assert(mapped.find_page_locked(code)->backing->bytes().data() == snapshot->data());
            assert(mapped.read8(code + file_size - 1) == 42);
            const auto tail = mapped.find_page_locked(code + 2 * page)->backing->bytes();
            assert(tail[16] == std::byte { 42 } && tail[17] == std::byte {});
            auto forked = mapped.clone();
            const std::byte changed { 18 };
            assert(mapped.copy_in(code, { &changed, 1 }));
            assert(mapped.read8(code) == 18 && forked->read8(code) == 42);
            assert(snapshot->front() == std::byte { 42 });
            assert(mapped.read8(code + page) == 42);
            assert(pwrite(fd, &changed, 1, page) == 1);
            assert(mapped.file_page_cache()->reflect_descriptor_write(fd, page, { &changed, 1 }) == 0);
            assert(mapped.read8(code + page) == 42 && forked->read8(code + page) == 42);
            assert(pwrite(fd, data.data(), 1, page) == 1);
            generation = file_descriptor_generation(fd);
            assert(generation);
            std::cout << "PASS immutable snapshot borrowing, short tail, descriptor mutation and fork COW\n";
        }
        {
            const auto identity = sha256(data);
            auto view = ImmutableFileView::snapshot(*generation, identity, data);
            assert(view && !view->acquire_read_only_descriptor());
            assert(ImmutableFileView::snapshot(*generation, identity) == view);
            AddressSpace mapped;
            assert(mapped.map_file(code, file_size, rw, file, 0, *generation, identity, {}, view));
            ExecutionMemory mapped_bridge(mapped, default_arm_cpu_model());
            {
                auto lease = mapped_bridge.acquire_native_memory();
                assert(!lease->immutable_extent(code, NativeAccess::Read, page));
            }
            assert(sha256(view->bytes()) == identity);
            assert(ftruncate(fd, 0) == 0);
#if defined(__linux__)
            assert(::madvise(const_cast<std::byte*>(view->bytes().data()),
                view->bytes().size(), MADV_DONTNEED) == 0);
            assert(sha256(view->bytes()) == identity);
#endif
            const auto truncated = file_descriptor_generation(fd);
            assert(truncated && !ImmutableFileView::snapshot(*truncated, identity));
            assert(!mapped.map_file(ro, file_size, rw, file, 0, *generation, identity, {}, view));
            assert(mapped.read8(code + page) == 42 && view->bytes().back() == std::byte { 42 });
            auto forked = mapped.clone();
            assert(mapped.write8(code + page, 12));
            assert(forked->read8(code + page) == 42 && mapped.read8(code + page) == 12);
            assert(pwrite(fd, data.data(), data.size(), 0) == ssize_t(data.size()));
            generation = file_descriptor_generation(fd);
            assert(generation);
            std::cout << "PASS descriptorless mmap, refault, truncation, generation, fork and no runner export\n";
        }
        auto view = ImmutableFileView::open(file, *generation, sha256(data), file_size);
        assert(view);
        AddressSpace first, second;
        ExecutionMemory first_bridge(first, default_arm_cpu_model());
        ExecutionMemory second_bridge(second, default_arm_cpu_model());
        const auto setup = [&](AddressSpace& space) -> RunnerSession& {
            space.native_memory_session_ = std::make_unique<RunnerSession>("immutable");
            auto& session = static_cast<RunnerSession&>(*space.native_memory_session_);
            session.runner.immutable_supported_ = true;
            assert(space.map_file(code, file_size, rx, file, 0, {}, {}, {}, view));
            assert(space.map_file(ro, 2 * page, MemoryPermission::Read, file, 0, {}, {}, {}, view));
            return session;
        };
        constexpr auto slid = ro + 0x100000;
        constexpr auto meta = slid + 0x100000;
        assert(first.map_anonymous(meta, page, rw, anywhere));
        assert(first.write32(meta, 2) && first.write32(meta + 4, page) &&
            first.write32(meta + 8, 40) && first.write32(meta + 12, 2) &&
            first.write32(meta + 16, 44) && first.write32(meta + 24, 0xc0000000) &&
            first.write32(meta + 40, 0x40000000));
        auto transform = prepare_shared_region_slide_v2(first, 2 * page, 0,
            0x1000, meta, 44, view);
        assert(transform);
        for (auto* space : { &first, &second }) {
            assert(space->map_file(slid, 2 * page, rw, file, 0, {}, {}, {}, view));
            assert(space->transform_file_mapping(slid, transform));
        }
        auto& a = setup(first);
        auto& b = setup(second);
        const std::byte patch { 77 };
        assert(first.copy_in(code + page, { &patch, 1 }));
        {
            auto lease = first_bridge.acquire_native_memory();
            assert(a.refresh(*lease, proceed) == StopReason::None);
            assert(!a.load(*lease, code, NativeAccess::Execute));
            assert(!a.load(*lease, ro, NativeAccess::Read));
            assert(!a.mirror_count() && a.extents_.size() == 2);
            assert(a.permits(ro + page, NativeAccess::Read) && !a.permits(ro, NativeAccess::Execute));
            assert(!a.permits(code + page, NativeAccess::Execute));
            assert(!a.permits(code + 2 * page, NativeAccess::Read));
            assert(!a.load(*lease, code + page, NativeAccess::Execute));
            assert(a.mirror_count() == 1 && a.pages_.at(code + page).bytes.front() == patch);
            assert(a.load(*lease, code, NativeAccess::Write));
        }
        {
            auto lease = second_bridge.acquire_native_memory();
            assert(b.refresh(*lease, proceed) == StopReason::None);
            assert(!b.load(*lease, code, NativeAccess::Execute));
            assert(b.permits(code + page, NativeAccess::Execute));
            assert(b.arm_instruction_at(code + page) == 0x2a2a2a2aU);
            assert(!b.mirror_count() && !second.resident_page_count());
        }
        {
            auto lease = first_bridge.acquire_native_memory();
            assert(!a.load(*lease, slid, NativeAccess::Read));
            const auto* extent = a.extent_at(slid);
            assert(extent && extent->size == 2 * page && extent->permissions == 1);
            assert(extent->bytes.get()[1] == std::byte { 0x3a });
            assert(extent->bytes.get()[page + 1] == std::byte { 0x2a });
            assert((fcntl(extent->descriptor, F_GETFL) & O_ACCMODE) == O_RDONLY);
            struct stat status {};
            assert(!fstat(extent->descriptor, &status) && !status.st_nlink &&
                !(status.st_mode & 0222));
            assert(!a.permits(slid, NativeAccess::Write));
            assert(!a.load(*lease, slid, NativeAccess::Write));
            assert(!a.extent_at(slid) && a.permits(slid, NativeAccess::Write));
            assert(a.pages_.at(slid).dirty);
            assert(a.extent_at(slid + page) && a.extent_at(slid + page)->offset_pages == 1);
            assert(a.extent_at(slid + page)->bytes.get()[1] == std::byte { 0x2a });
            auto bytes = lease->refresh_page(slid)->bytes;
            bytes[1] = std::byte { 17 };
            a.commit_page(*lease, slid, bytes);
            a.dirty_pages_.clear();
        }
        assert(first.read8(slid + 1) == 17 && second.read8(slid + 1) == 0x3a);
        {
            auto lease = second_bridge.acquire_native_memory();
            assert(!b.load(*lease, slid, NativeAccess::Read));
            assert(b.extent_at(slid) && b.extent_at(slid)->bytes.get()[1] == std::byte { 0x3a });
        }
        assert(first.unmap(slid + page, page));
        assert(second.unmap(slid, 2 * page));
        std::cout << "PASS read-only slide v2 windows, first write and cross-VM isolation\n";
        assert(first.protect(ro, page, rw));
        assert(first.copy_in(code, { &patch, 1 }));
        {
            auto lease = first_bridge.acquire_native_memory();
            assert(a.refresh(*lease, proceed) == StopReason::None);
            assert(a.extents_.empty());
            assert(!a.load(*lease, ro, NativeAccess::Read));
            assert(!a.permits(ro, NativeAccess::Write));
            assert(!a.load(*lease, ro, NativeAccess::Write));
            assert(a.permits(ro, NativeAccess::Write));
            assert(a.permit_write(ro, WriteGuard::Writable));
            auto update = lease->refresh_page(ro)->bytes;
            update.front() = std::byte { 99 };
            a.commit_page(*lease, ro, update);
            a.dirty_pages_.clear();
            assert(!a.load(*lease, code, NativeAccess::Execute));
            assert(a.pages_.at(code).bytes.front() == patch);
        }
        assert(first.read8(ro) == 99 && second.read8(ro) == 42);
        assert(second.unmap(code, 3 * page));
        assert(second.map_anonymous(code, page, rw, anywhere));
        {
            auto lease = second_bridge.acquire_native_memory();
            assert(b.refresh(*lease, proceed) == StopReason::None);
            assert(!b.permits(code, NativeAccess::Execute) && b.extents_.empty());
            assert(!b.load(*lease, code, NativeAccess::Read));
            assert(lease->refresh_page(code)->bytes.front() == std::byte {});
            assert(!b.load(*lease, ro, NativeAccess::Read));
            assert(b.reset_for_exec() && b.extents_.empty());
        }
        std::cout << "PASS immutable RX/RO extents, private patches, COW upgrade, remap, exec and isolation\n";
    }
    auto cache = vm->file_page_cache();
    auto file_mapping = cache->open_mapping(file, 0, file_size).value();
    auto backing = cache->load_page(file_mapping, page, page);
    assert(cache->needs_file_read(file_mapping, page, page, false));
    assert(!cache->try_resident_private_page(*file_mapping, page, page));
    // Exercise the real pager publication path with one lazy placeholder
    // and one previously absent, short final page.
    auto prepared = PreparedFilePages::read(*cache, file_mapping, page, file_size - page, false);
    assert(prepared);
    prepared->commit(*cache, false);
    auto last = cache->try_resident_private_page(*file_mapping, 2 * page, 17);
    assert(last);
    assert(!cache->needs_file_read(file_mapping, page, page, false));
    assert(vm->map_file_backing(base, file_size, rw, file_mapping, cache,
        AddressSpace::PageMappingMode::CopyOnWrite));
    assert(vm->map_anonymous(base + 3 * page, page, MemoryPermission::Read, anywhere));
    {
        auto lease = bridge.acquire_native_memory();
        for (unsigned i = 0; i < 3; ++i)
            assert(!vm->find_page_locked(base + i * page));
        assert(lease->snapshot_page(base, NativeAccess::Read).page);
        assert(!vm->vm_translation_locked(base / page + 1));
        const auto faults = vm->task_vm_events()->snapshot().faults;
        std::promise<void> locked, done;
        std::thread writer([&] {
            auto lock = backing->lock_instruction_write();
            locked.set_value();
            done.get_future().wait();
        });
        locked.get_future().wait();
        assert(!lease->read_ahead_page(base, base + page, ILEMU_A32_READ, true));
        assert(!vm->find_page_locked(base + page));
        assert(!vm->vm_translation_locked(base / page + 1));
        done.set_value();
        writer.join();
        {
            RunnerSession legacy("test");
            RunnerSession::FaultRepair pending;
            assert(!legacy.load(*lease, base, NativeAccess::Read, &pending));
            assert(pushed == 3 * page && legacy.pages_.size() == 3 && !pending.command.operation);
        }
        for (auto mode : { Reply::Reject, Reply::AppliedError, Reply::Lost, Reply::Success }) {
            RunnerSession scratch("test");
            auto& test = mode == Reply::Success ? session : scratch;
            test.runner.map_data_supported_ = test.runner.run_repair_supported_ = true;
            {
                RunnerSession::TurnBuffers turn { test };
                RunnerSession::FaultRepair cancelled;
                assert(!test.load(*lease, base, NativeAccess::Read, &cancelled));
                assert(cancelled.command.operation == ILEMU_A32_REPAIR_MAP_RANGE);
            }
            assert(test.pages_.size() == 0 && test.read_ahead_.empty());
            RunnerSession::TurnBuffers turn { test };
            RunnerSession::FaultRepair pending;
            assert(!test.load(*lease, base, NativeAccess::Read, &pending));
            assert(pending.command.operation == ILEMU_A32_REPAIR_MAP_RANGE && test.pages_.size() == 0);
            reply = mode;
            const auto before = retirements;
            retries = 0;
            try {
                test.run({}, 1, pending);
                assert(mode == Reply::Success || mode == Reply::Reject);
            } catch (const RunnerResponseError&) {
                assert(mode == Reply::AppliedError);
            } catch (const std::runtime_error&) {
                assert(mode == Reply::Lost && retirements == before + 1);
                continue;
            }
            assert(!pending.command.operation && test.dirty_pages_.empty());
            assert(retries == (mode == Reply::Reject ? 1U : 0U));
            assert(test.pages_.size() == (mode == Reply::Reject ? 1U : 3U));
            assert(test.pages_.at(base).bytes.front() == std::byte{42});
        }
        {
            RunnerSession a("a"), b("b");
            std::byte* staged;
            {
                RunnerSession::TurnBuffers first { a };
                assert(a.read_ahead_.empty());
                a.read_ahead_.reserve(3);
                a.read_bytes_.assign(32, std::byte{17});
                staged = a.read_bytes_.data();
                a.runner.receive_buffer_.assign(32, std::byte{23});
                a.runner.received_ = std::span(a.runner.receive_buffer_).subspan(12);
                a.runner.inline_pages_ = std::make_unique<RunnerClient::InlinePage[]>(1);
                a.runner.inline_capacity_ = 1;
                {
                    RunnerSession::TurnBuffers nested { b };
                    assert(b.read_bytes_.empty() && b.read_bytes_.data() != staged);
                    assert(b.runner.received_.empty() && !b.runner.inline_capacity_);
                }
                assert(a.read_bytes_.front() == std::byte{17});
            }
            assert(!a.runner.inline_pages_ && !a.runner.inline_capacity_);
            {
                RunnerSession::TurnBuffers next { b };
                assert(b.read_ahead_.empty() && b.read_ahead_.capacity() >= 3);
                assert(b.read_bytes_.empty() && b.read_bytes_.data() == staged);
                assert(b.runner.inline_pages_ && b.runner.inline_capacity_ == 1);
                assert(b.runner.received_.empty());
                assert(a.runner.received_.size() == 20 && a.runner.received_.front() == std::byte{23});
            }
        }
        std::cout << "PASS range repair, cancellation, demand retry, applied error and lost reply\n";
        assert(vm->task_vm_events()->snapshot().faults == faults);
        assert(vm->find_page_locked(base + page)->backing == backing);
        assert(vm->find_page_locked(base + 2 * page)->backing == last);
        assert(!vm->find_page_locked(base + 3 * page));
        const auto& tail = session.pages_.at(base + 2 * page);
        assert(tail.bytes[16] == std::byte{42} && tail.bytes[17] == std::byte{});
        assert(!session.permits(base + page, NativeAccess::Write));
        assert(session.refresh(*lease, proceed) == StopReason::None);
    }
    // A separately authorized RX mapping can reuse clean file cache
    // neighbors. A refused range must preserve execute on demand retry.
    const unsigned text = base + 8 * page;
    constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
    assert(vm->map_file_backing(text, file_size, rx, file_mapping, cache,
        AddressSpace::PageMappingMode::CopyOnWrite));
    {
        auto lease = bridge.acquire_native_memory();
        for (auto mode : { Reply::Reject, Reply::Success }) {
            RunnerSession code("text");
            code.runner.map_data_supported_ = code.runner.run_repair_supported_ = true;
            RunnerSession::FaultRepair pending;
            assert(!code.load(*lease, text, NativeAccess::Execute, &pending));
            assert(pending.command.operation == ILEMU_A32_REPAIR_MAP_RANGE);
            assert(pending.command.permissions == unsigned(rx));
            reply = mode;
            code.run({}, 1, pending);
            assert(code.permits(text, NativeAccess::Execute));
            assert(!code.permits(text, NativeAccess::Write));
            assert(code.permits(text + page, NativeAccess::Execute) == (mode == Reply::Success));
        }
        assert(!lease->read_ahead_page(text, text + 3 * page, unsigned(rx), true));
    }
    assert(vm->unmap(text, 3 * page));
    std::cout << "PASS RX neighbors, range boundary and demand retry permissions\n";
    std::thread update([&] {
        const std::byte value { 7 };
        assert(pwrite(fd, &value, 1, page) == 1);
        assert(cache->reflect_descriptor_write(fd, page, { &value, 1 }));
    });
    update.join();
    {
        auto lease = bridge.acquire_native_memory();
        assert(session.refresh(*lease, proceed) == StopReason::None);
        assert(session.pages_.at(base + page).bytes.front() == std::byte{7});
    }
    // A shared physical page must stay on the alias-aware fault path,
    // even when both translations are currently read-only.
    const auto shared = std::make_shared<GuestPageBacking>();
    const auto alias = base + 16 * page;
    assert(vm->map_page_backings(alias, 2 * page, MemoryPermission::Read,
        std::array { shared, shared }, AddressSpace::PageMappingMode::Shared));
    {
        auto lease = bridge.acquire_native_memory();
        for (auto addr : { alias, alias + page }) {
            auto result = lease->snapshot_page(addr, NativeAccess::Read);
            assert(result.page && result.page->shared_storage);
            assert(!lease->commit_private_page(addr, result.page->bytes));
            assert(MirrorPage(std::move(*result.page)).bytes.retained());
        }
        assert(!lease->read_ahead_page(alias, alias + page, ILEMU_A32_READ, true));
    }
    assert(vm->protect(alias, 2 * page, rw));
    {
        auto lease = bridge.acquire_native_memory();
        auto first = lease->snapshot_page(alias, NativeAccess::Write);
        auto second = lease->snapshot_page(alias + page, NativeAccess::Write);
        assert(first.page && second.page && first.page->shared_storage &&
            first.page->shared_storage == second.page->shared_storage);
        assert(!lease->commit_private_page(alias, first.page->bytes));
        const auto original = first.page->bytes;
        auto concurrent = original;
        concurrent[1] = std::byte { 74 };
        std::optional<std::uint64_t> published;
        assert(lease->commit_dirty_page(alias + page, original, concurrent,
            second.page->shared_write_generation, &published));
        assert(published && *published != first.page->shared_write_generation);
        auto stale = original;
        stale[2] = std::byte { 23 };
        assert(lease->commit_dirty_page(alias, original, stale,
            first.page->shared_write_generation, &published));
        assert(!published);
        const auto merged = lease->refresh_page(alias);
        assert(merged && merged->bytes[1] == std::byte { 74 } && merged->bytes[2] == std::byte { 23 });
        auto incoming = original;
        incoming.front() = std::byte { 57 };
        assert(lease->commit_dirty_aliases(std::array { alias, alias + page }, original, incoming));
    }
    for (auto addr : { alias, alias + page })
        assert(vm->read8(addr) == 57 && vm->read8(addr + 1) == 74);
    std::cout << "PASS shared RW alias three-way merge and private publication rejection\n";
    auto child = vm->clone();
    {
        auto lease = bridge.acquire_native_memory();
        RunnerSession::FaultRepair repair;
        assert(!session.load(*lease, base + page, NativeAccess::Write, &repair));
        assert(!repair.range && !repair.command.operation);
        assert(session.permits(base + page, NativeAccess::Write));
        const auto& original = session.pages_.at(base + page).bytes;
        assert(original.retained());
        assert(!lease->commit_private_page(base + page, original.copy()));
        auto incoming = original;
        incoming[0] = std::byte{91};
        assert(lease->commit_dirty_page(base + page, original, incoming));
    }
    assert(child->read8(base + page) == 7 && vm->read8(base + page) == 91);
    unsigned char original;
    assert(pread(fd, &original, 1, page) == 1 && original == 7);
    close(fd);
    unlink(file);
    std::cout << "PASS fresh private mapping, cache-only neighbors, unchanged fault count, cold stop, writer contention, EOF, adjacent mapping, invalidation, shared aliases and fork COW\n";
}
