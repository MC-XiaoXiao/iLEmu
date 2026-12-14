// SPDX-License-Identifier: MPL-2.0
// Host transport double. Build with -fno-access-control, assertions enabled,
// and the foundation libraries (omit the production runner_client object).
#include "foundation/address_space.hpp"
#include "foundation/arm_cpu_model.hpp"
#include "foundation/execution_memory.hpp"
#include "foundation/native_canonical_storage.hpp"
#include "foundation/prepared_file_pages.hpp"
#include "runner_session.hpp"
#include <cassert>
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
static unsigned finds, unmaps;
static std::size_t pushed;
static std::weak_ptr<void> pin;
static constexpr unsigned page = native_page_size;
RunnerClient::RunnerClient(const std::filesystem::path&, const std::atomic_bool*, const RunnerStartupControl*)
{
    canonical_range_supported_ = canonical_page_supported_ = true;
    alias_channel_ = 1;
}
RunnerClient::~RunnerClient() = default;
void RunnerClient::stop() noexcept {}
void RunnerClient::unmap(unsigned, unsigned bytes)
{
    assert(!pin.expired() && bytes == 6 * page);
    ++unmaps;
}
bool RunnerClient::try_map_and_push(unsigned, unsigned permissions, std::span<const std::byte> data)
{
    assert(!(permissions & ILEMU_A32_WRITE));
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
void RunnerClient::map_data_alias(unsigned, int) { std::abort(); }
void RunnerClient::map_canonical_page(unsigned, int, std::size_t, CanonicalTarget, unsigned count)
{
    assert(count == 4);
}
void RunnerClient::protect(unsigned, unsigned) {}
void RunnerClient::push(unsigned, const NativePageBytes&) {}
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
    constexpr auto base = low_address_limit * 32;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto anywhere = AddressSpace::AnonymousMappingMode::Anywhere;
    const auto proceed = [] { return StopReason::None; };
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
    assert(vm->map_anonymous(base, 6 * page, rw, anywhere));
    session.anonymous_allocation(base + page, base + 5 * page);
    {
        auto lease = bridge.acquire_native_memory();
        assert(!session.load(*lease, base, NativeAccess::Read));
        assert(!session.load(*lease, base + 5 * page, NativeAccess::Read));
        assert(!session.load(*lease, base + page, NativeAccess::Write));
        assert(session.canonical_pages_.size() == 4);
        auto& first = session.canonical_pages_.at(base + page);
        pin = first.pin;
        std::static_pointer_cast<NativeCanonicalSlot>(first.pin)->bytes()[0] = std::byte{42};
    }
    assert(vm->unmap(base, 6 * page));
    {
        auto lease = bridge.acquire_native_memory();
        assert(session.refresh(*lease, proceed) == StopReason::None);
        assert(unmaps == 1 && pin.expired() && !session.pages_.size());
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
                assert(fresh.pages_.at(address).bytes.front() == std::byte{});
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
        assert(!session.load(*lease, base, NativeAccess::Read));
        assert(pushed == 3 * page && session.pages_.size() == 3);
        assert(vm->task_vm_events()->snapshot().faults == faults);
        assert(vm->find_page_locked(base + page)->backing == backing);
        assert(vm->find_page_locked(base + 2 * page)->backing == last);
        assert(!vm->find_page_locked(base + 3 * page));
        const auto& tail = session.pages_.at(base + 2 * page);
        assert(tail.bytes[16] == std::byte{42} && tail.bytes[17] == std::byte{});
        assert(!session.permits(base + page, NativeAccess::Write));
        assert(session.refresh(*lease, proceed) == StopReason::None);
    }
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
        }
        assert(!lease->read_ahead_page(alias, alias + page, ILEMU_A32_READ, true));
    }
    auto child = vm->clone();
    {
        auto lease = bridge.acquire_native_memory();
        assert(!session.load(*lease, base + page, NativeAccess::Write));
        assert(session.permits(base + page, NativeAccess::Write));
        const auto& original = session.pages_.at(base + page).bytes;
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
