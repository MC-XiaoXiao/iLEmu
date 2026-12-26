// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/execution_memory.hpp"
#include "foundation/macho.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"
#include "session_catalog.hpp"
#include "../src/execution/native_a32/runner_client.hpp"
#include "../src/execution/native_a32/mirror_page_map.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace ilemu;
using Registry = UserlandHleRegistry;
using Mode = AddressSpace::PageMappingMode;
using Access = execution::NativeAccess;
constexpr auto page = AddressSpace::page_size;
constexpr unsigned base = 0x31000000;
constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;

static_assert(!runtime_detail::use_session_catalog(true, false));
static_assert(runtime_detail::use_session_catalog(true, true));
static_assert(runtime_detail::use_session_catalog(false, false));
static_assert(runtime_detail::use_session_catalog(false, true));

static auto extent(AddressSpace& space, unsigned address)
{
    ExecutionMemory memory(space, default_arm_cpu_model());
    auto lease = memory.acquire_native_memory();
    return lease->immutable_extent(address, Access::Execute, 1024 * 1024);
}

static void check_aliases(const std::filesystem::path& path)
{
    AddressSpace vm;
    auto cache = vm.file_page_cache();
    auto file = cache->open_mapping(path, 0, 3 * page).value();
    assert(vm.map_file_backing(base, 3 * page, rw, file, cache, Mode::SharedFile));
    assert(vm.native_has_writable_aliases() && vm.read8(base));
    assert(vm.inherit(base, 3 * page, VmInheritance::None));
    auto child = vm.clone();
    assert(!child->native_has_writable_aliases());
    assert(vm.unmap(base + page, page) && vm.native_shared_file_mapping_count_ == 2);
    assert(vm.unmap(base, page) && vm.native_has_writable_aliases());
    assert(vm.unmap(base + 2 * page, page) && !vm.native_has_writable_aliases());
    assert(vm.map_file_backing(base, 3 * page, rw, file, cache, Mode::SharedFile));
    assert(vm.protect_with_result(base + page, page, rw, false, true).succeeded);
    assert(vm.native_shared_file_mapping_count_ == 2);
    assert(vm.unmap(base, 3 * page) && !vm.native_has_writable_aliases());
    assert(vm.map_file_backing(base, 3 * page, MemoryPermission::Read, file, cache, Mode::SharedFile));
    assert(vm.read8(base + page) && !vm.native_has_writable_aliases());
    assert(vm.protect(base + page, page, rw) && vm.native_has_writable_aliases());
    assert(vm.protect(base + page, page, MemoryPermission::Read) && !vm.native_has_writable_aliases());
    assert(vm.unmap(base, 3 * page) && !vm.native_has_writable_aliases());
    assert(vm.map(base, page, rw));
    auto shared = vm.share_pages(base, page);
    assert(shared && vm.native_has_writable_aliases());
    assert(vm.share_pages(base, page) && vm.native_shared_page_count_ == 1);
    assert(child->map_page_backings(base, page, rw, *shared, Mode::CopyOnWrite));
    assert(!child->native_has_writable_aliases());
    assert(child->write32(base, 22) && !child->native_has_writable_aliases());
    assert(vm.unmap(base, page) && !vm.native_has_writable_aliases());
    assert(vm.map(base, page, rw) && vm.inherit(base, page, VmInheritance::Share));
    child = vm.clone();
    assert(vm.native_has_writable_aliases() && child->native_has_writable_aliases());
    assert(child->unmap(base, page) && !child->native_has_writable_aliases());
    auto retired = vm.retire_mappings(AddressSpace::Retirement::Exec);
    assert(!vm.native_has_writable_aliases());
}

static void check_macho(const std::filesystem::path& path)
{
    std::vector<std::uint32_t> words(128 * 1024 / 4);
    const std::uint32_t header[] { 0xfeedface, 12, 6, 6, 2, 112, 0 };
    std::ranges::copy(header, words.begin());
    for (unsigned i : { 0U, 1U }) {
        auto* segment = words.data() + 7 + i * 14;
        segment[0] = 1;
        segment[1] = 56;
        std::memcpy(segment + 2, i ? "__DATA" : "__TEXT", 6);
        segment[6] = base + i * page;
        segment[7] = segment[9] = page;
        segment[8] = i * page;
        segment[10] = segment[11] = i ? 3 : 5;
    }
    words[page / 4] = 123;
    const auto write = [&](bool fat) {
        std::ofstream out(path, std::ios::binary);
        if (fat) {
            const std::uint32_t container[] { 0xbebafeca, 0x01000000, 0x0c000000,
                0x06000000, 0x00100000, 0x00000200, 0x0c000000 };
            out.write(reinterpret_cast<const char*>(container), sizeof(container));
            out.seekp(page);
        }
        out.write(reinterpret_cast<const char*>(words.data()), words.size() * 4);
    };
    write(false);
    check_aliases(path);
    const auto image = MachOImage::parse(path);
    assert(image.immutable_file_view_ && image.immutable_file_view_->acquire_read_only_descriptor());
    assert(MachOImage::parse(path).immutable_file_view_ == image.immutable_file_view_);
    AddressSpace memory;
    FileMappingBatchContext batch {};
    image.map_into(memory, &batch);
    std::filesystem::resize_file(path, 0);
    std::filesystem::remove(path);
    assert(extent(memory, base)->permissions == 5 && !extent(memory, base + page));
    assert(memory.read32(base) == words.front() && memory.read32(base + page) == 123);
    assert(memory.find_page_locked(base + page)->backing->has_immutable_bytes());
    auto child = memory.clone();
    assert(memory.write32(base + page, 456) && child->read32(base + page) == 123);
    write(true);
    for (int i = 0; i < 2; ++i) {
        auto fat = MachOImage::parse(path);
        assert(fat.fat_container_ && !fat.immutable_file_view_ && fat.bytes_);
    }
}

static void check_publication(const std::filesystem::path& root)
{
    const auto missing = root / "missing";
    assert(setenv("TMPDIR", missing.c_str(), 1) == 0);
    // Isolate the syscall filter from later tests and fork publishers before
    // starting any threads, so each process has its own cache stripe locks.
    const auto wait_success = [](pid_t child) {
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    const auto restricted = fork();
    assert(restricted >= 0);
    if (!restricted) {
        sock_filter filter[] {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
#ifdef __NR_link
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_link, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
#endif
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_linkat, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
#ifdef SYS_renameat2
            // A plain replacing rename must never be needed on this host.
#ifdef __NR_rename
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_rename, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EIO),
#endif
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_renameat, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EIO),
#endif
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_fsync, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EIO),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
        };
        sock_fprog program { static_cast<unsigned short>(std::size(filter)), filter };
        assert(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
        assert(!prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program));
        assert(::link("absent", "denied") == -1 && errno == EACCES);

        // Race distinct processes on fresh cache misses. All must observe
        // the same inode even when multiple temporary files are ready.
        int results[2];
        assert(pipe(results) == 0);
        std::array<pid_t, 4> publishers {};
        for (auto& child : publishers) {
            child = fork();
            assert(child >= 0);
            if (!child) {
                close(results[0]);
                std::vector<std::byte> content(256 * page, std::byte { 0x5a });
                const auto view = ImmutableFileView::publish(content);
                assert(view);
                const auto inode = view->generation().inode;
                assert(write(results[1], &inode, sizeof(inode)) == sizeof(inode));
                _exit(0);
            }
        }
        close(results[1]);
        for (auto child : publishers)
            wait_success(child);
        std::uint64_t winner = 0;
        for (unsigned i = 0; i < publishers.size(); ++i) {
            std::uint64_t inode = 0;
            assert(read(results[0], &inode, sizeof(inode)) == sizeof(inode));
            assert(inode && (!winner || winner == inode));
            winner = inode;
        }
        close(results[0]);

        std::array<std::byte, page> bytes {};
        bytes.back() = std::byte { 0x7a };
        std::shared_ptr<const ImmutableFileView> second;
        std::jthread concurrent([&] { second = ImmutableFileView::publish(bytes); });
        auto first = ImmutableFileView::publish(bytes);
        concurrent.join();
        assert(first && first == second && std::ranges::equal(first->bytes(), bytes));
        const auto path = first->backing_path();
        assert(path.parent_path() == root / ("ilemu-shared-cache-" + std::to_string(getuid())));
        struct stat st {};
        assert(!stat(path.parent_path().c_str(), &st) && (st.st_mode & 0777) == 0700);
        assert(!stat(path.c_str(), &st) && (st.st_mode & 0777) == 0444);
        const auto inode = st.st_ino;
        assert(ImmutableFileView::open(path, first->generation(), sha256(bytes), bytes.size()) == first);
        first.reset();
        second.reset();
        auto reopened = ImmutableFileView::publish(bytes);
        assert(reopened && reopened->generation().inode == inode);
        assert(!stat(path.c_str(), &st) && st.st_ino == inode);

        // Also exercise the source-vnode copy path on a distinct cache miss.
        const auto source = root / "source";
        bytes[0] = std::byte { 0x42 };
        std::ofstream(source, std::ios::binary).write(
            reinterpret_cast<const char*>(bytes.data()), bytes.size());
        const int fd = ::open(source.c_str(), O_RDONLY | O_CLOEXEC);
        assert(fd >= 0);
        const auto generation = file_descriptor_generation(fd);
        ::close(fd);
        assert(generation);
        const auto file = ImmutableFileView::open(source, *generation, sha256(bytes), bytes.size());
        assert(file && file->acquire_read_only_descriptor() && std::ranges::equal(file->bytes(), bytes));
        for (const auto& entry : std::filesystem::directory_iterator(path.parent_path()))
            assert(entry.path().filename().string().find(".tmp-") == std::string::npos);
        _exit(0);
    }
    wait_success(restricted);
    assert(!std::filesystem::exists(missing));
    assert(setenv("TMPDIR", root.c_str(), 1) == 0);
}

static void check_descriptors()
{
    const auto count = [] {
        return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
            std::filesystem::directory_iterator {});
    };
    const auto initial = count();
    std::vector<std::shared_ptr<const ImmutableFileView>> views;
    std::shared_ptr<const int> first;
    for (unsigned i = 0; i < 96; ++i) {
        std::array<std::byte, page> data {};
        data[0] = static_cast<std::byte>(i);
        auto view = ImmutableFileView::publish(data);
        assert(view && view->acquire_read_only_descriptor());
        if (!i)
            first = view->acquire_read_only_descriptor();
        views.push_back(view);
    }
    assert(count() <= initial + 65);
    assert(fcntl(*first, F_GETFL) >= 0);
    // The first FD was evicted while still borrowed. A concurrent scan may
    // churn all slots, but cannot recycle an outstanding descriptor.
    std::jthread reverse([&] {
        for (auto it = views.rbegin(); it != views.rend(); ++it) {
            auto pin = (*it)->acquire_read_only_descriptor();
            std::byte value {};
            assert(pin && pread(*pin, &value, 1, 0) == 1 && value == (*it)->bytes()[0]);
        }
    });
    for (unsigned i = 0; i < views.size(); ++i) {
        const auto pin = views[i]->acquire_read_only_descriptor();
        unsigned char byte = 0;
        assert(pin && pread(*pin, &byte, 1, 0) == 1 && byte == i);
        struct stat st {};
        assert(!fstat(*pin, &st) && (st.st_mode & 0777) == 0444);
    }
    reverse.join();
    for (const auto& view : views)
        assert(view->acquire_read_only_descriptor());
    assert(std::filesystem::remove(views.front()->backing_path()));
    assert(!views.front()->acquire_read_only_descriptor());
    assert(views.front()->bytes()[0] == std::byte {});
}

struct SearchSession final : execution::NativeMemorySession {
    bool supports_anywhere_search() const noexcept override { return true; }
    std::optional<std::uint32_t> find_anywhere_range(
        std::uint32_t start, std::uint32_t size, std::uint32_t end) override
    {
        const auto result = std::max(0x10000000U, start);
        if (std::uint64_t { result } + size > end)
            return {};
        return result;
    }
};

static void check_atlas()
{
    std::ostringstream log;
    Output output(log);
    AddressSpace memory;
    auto model = make_arm_cpu_model(ArmCpuModelKind::CortexA8, 600000000);
    CpuCluster cluster(1, 1, memory, true, *model);
    auto& cpu = cluster.cpu(0);
    constexpr auto policy = Registry::RoutinePolicy::PreferFirmware;
    Registry registry(memory, output, policy);
    std::vector<std::byte> data(8 * page, std::byte { 0x11 });
    auto view = ImmutableFileView::publish(data);
    assert(view && memory.map_file(base, data.size(), rx, "member", 0, {}, {}, {}, view));
    DyldSharedCache cache;
    auto& file = cache.files_.emplace_back();
    file.path = "member";
    file.immutable_file_view = view;
    auto plan = std::make_shared<Registry::SharedHlePlan>();
    plan->architecture = ArmArchitectureVersion::Armv7;
    struct Site { unsigned offset; const char* name; bool thumb; std::uint8_t size; };
    constexpr Site sites[] {
        { page + 4, "_arm", false, 4 }, { page + 16, "_short", true, 2 },
        { page + 20, "_next", true, 2 }, { 2 * page, "_wide", true, 4 },
        { 2 * page + 32, "-[Widget draw]", false, 4 },
        { 5 * page - 2, "_cross", true, 4 }, { 6 * page, "_overlay", false, 4 }
    };
    unsigned objc_dispatches = 0;
    const auto configure = [&](Registry& owner) {
        for (const auto& site : sites) {
            if (site.offset == 2 * page + 32) {
                owner.register_objc_instance_method("/test", "Widget", "draw", site.name,
                    [&](UserlandHleCall& call) {
                        assert(call.symbol() == "-[Widget draw]");
                        ++objc_dispatches;
                        call.resume_original_persistently();
                    });
                continue;
            }
            owner.register_function("/test", site.name, [](UserlandHleCall& call) {
                if (call.symbol() == "_arm")
                    call.resume_original_persistently();
                else
                    call.resume_original();
            }, Registry::SymbolLookup::Image, site.offset == 6 * page
                ? Registry::EntryPatch::InstructionFetch : Registry::EntryPatch::Memory);
        }
        owner.compact_registrations();
    };
    configure(registry);
    for (const auto& site : sites) {
        const auto& rule = registry.registrations_[plan->patches.size()];
        plan->patches.push_back({ 0, 0, site.offset, site.size, site.thumb, false,
            site.name, registry.rule_key(rule), true });
    }
    plan->build_image_patch_index();
    bool complete = true;
    registry.prepared_cache_ = registry.build_prepared_cache(cache, plan, complete);
    registry.shared_hle_plan_registration_generation_ = registry.registration_generation_;
    assert(complete);
    const auto install = [&] {
        return registry.install_mapped_image_impl(cpu, 1, "/test", "member",
            0, {}, base, data.size(), 0, plan->architecture, {}, 0, 0);
    };
    assert(install() == 7);
    constexpr auto arm = base + page + 4;
    constexpr auto thumb = base + page + 16;
    assert(registry.installed_calls_.size() == 2 && registry.shared_calls_.size() == 1);
    assert(memory.read32(arm) == (0xef000000U | userland_hle_svc_namespace | 1));
    assert(memory.read32(thumb) == 0x1111dffa && memory.read32(base + 2 * page) == 0xbf00dffa);
    assert(memory.read32(base + 5 * page - 2) == 0xbf00dffa);
    assert(memory.read32(base + 6 * page) == 0x11111111);
    assert(memory.read32(base + 6 * page, MemoryPermission::Execute) ==
        (0xef000000U | userland_hle_svc_namespace | 7));
    assert(!extent(memory, base + 4 * page) && !extent(memory, base + 6 * page));
    assert(!memory.executable_backing_identity(arm, 4));
    const AddressSpace::ImmutableFileDataRange patch { page + 4, 4 };
    assert(!memory.matches_immutable_file_data(base, { &patch, 1 }, *view));
    auto atlas = extent(memory, base + 2 * page);
    assert(atlas && atlas->base == base + page && atlas->size == 2 * page &&
        atlas->permissions == 5 && atlas->offset_pages == 0);
    assert(extent(memory, base)->size == page && extent(memory, base + 3 * page)->size == page);
    assert(registry.installed_call(arm)->original == std::vector<std::byte>(4, std::byte { 0x11 }));
    // Reinstallation must neither detach nor save a previously installed SVC.
    static_cast<void>(install());
    assert(extent(memory, base + page)->bytes == atlas->bytes);
    assert(registry.installed_call(arm)->original == std::vector<std::byte>(4, std::byte { 0x11 }));
    auto child = memory.clone();
    Registry fork(*child, output, policy);
    configure(fork);
    fork.inherit_mappings(registry);
    assert(fork.shared_call(thumb) == registry.shared_call(thumb));
    assert(extent(*child, base + page)->bytes == atlas->bytes);
    Registry spawned(*child, output, policy);
    configure(spawned);
    spawned.inherit_prepared_cache(registry);
    assert(spawned.prepared_cache_ == registry.prepared_cache_ && !spawned.has_call(arm));
    cpu.set_cpsr(0x10);
    constexpr auto objc = base + 2 * page + 32;
    assert(registry.shared_call(objc) && registry.shared_call(objc) == fork.shared_call(objc));
    assert(registry.installed_call(objc)->original == std::vector<std::byte>(4, std::byte { 0x11 }));
    assert(memory.read32(objc) == (0xef000000U | userland_hle_svc_namespace | 5));
    cpu.registers()[15] = objc + 4;
    assert(registry.dispatch(cpu, 1, userland_hle_svc_namespace | 5));
    assert(objc_dispatches == 1 && memory.read32(cpu.registers()[15]) == 0x11111111);
    assert(extent(memory, base + 2 * page)->bytes == atlas->bytes);
    cpu.registers()[15] = arm + 4;
    assert(registry.dispatch(cpu, 1, userland_hle_svc_namespace | 1));
    assert(memory.read32(cpu.registers()[15]) == 0x11111111);
    assert(extent(memory, base + page)->bytes == atlas->bytes);
    memory.native_memory_session_ = std::make_unique<SearchSession>();
    UserlandHleCall call(registry, cpu, memory, output, 1, "install");
    constexpr std::array<std::uint32_t, 4> code { 8, 12, 0xe12fff1e, 0xef000000 };
    const std::span bytes(reinterpret_cast<const std::uint8_t*>(code.data()), sizeof(code));
    constexpr std::array<std::string_view, 1> names { "_short" };
    // Hide the next symbol so only the shared call index can stop the jump.
    registry.installed_symbols_ = std::make_shared<Registry::SymbolIndex>(*registry.installed_symbols_);
    std::erase_if(*registry.installed_symbols_, [](const auto& row) { return row->name == "_next"; });
    assert(!call.install_arm_frontend(names, bytes, {}));
    cpu.set_cpsr(0x30);
    cpu.registers()[15] = thumb + 2;
    assert(registry.dispatch(cpu, 1, userland_hle_thumb_svc));
    assert(memory.read16(thumb) == 0x1111 && !registry.has_call(thumb) && fork.has_call(thumb));
    assert(!extent(memory, base + page) && extent(*child, base + page));
    assert(memory.protect(base + 2 * page, page, rw));
    assert(memory.write32(base + 2 * page, 42) && memory.protect(base + 2 * page, page, rx));
    assert(!extent(memory, base + 2 * page) && memory.atlas_pages_.empty());
    auto overlaid = child->clone();
    const std::array replacement { std::byte { 1 }, std::byte { 2 } };
    const AddressSpace::CopyInOperation overlay { arm, replacement };
    assert(overlaid->overlay_instructions({ &overlay, 1 }));
    assert(!extent(*overlaid, base + page) && !overlaid->atlas_pages_.contains(base + page));
    auto copied = child->clone();
    assert(copied->copy_in_batch({ &overlay, 1 }));
    assert(!extent(*copied, base + page) && copied->read16(arm) == 0x0201);
    assert(child->inherit(base + page, page, VmInheritance::None));
    auto grandchild = child->clone();
    assert(!grandchild->atlas_pages_.contains(base + page));
    assert(child->unmap(base + page, page) && !child->atlas_pages_.contains(base + page));
    fork.reset_mappings();
    child->clear();
    assert(fork.shared_calls_.empty() && !fork.has_call(arm) && child->atlas_pages_.empty());
    registry.reset_mappings();
    assert(registry.removed_calls_.empty() && registry.installed_calls_.empty());
}

static void check_mirror_table()
{
    using namespace execution::native_a32;
    MirrorPageMap pages;
    constexpr std::array keys { 0U, 0x3f000U, 0x40000U, 0x3ff000U, 0x400000U,
        0x80000000U, 0xffc00000U, 0xfffff000U };
    auto make = [] {
        execution::NativePage data;
        data.private_write_safe = true;
        data.permissions = 3;
        return MirrorPage(std::move(data));
    };
    for (auto it = keys.rbegin(); it != keys.rend(); ++it) {
        assert(!pages.contains(*it));
        assert(pages.emplace(*it, make()).second);
        assert(!pages.emplace(*it, make()).second);
    }
    auto stable = pages.find(keys.back());
    auto it = pages.begin();
    for (auto key : keys) {
        assert(it != pages.end() && it->first == key);
        assert(pages.lower_bound(key) == it && pages.find(key) == it);
        assert(pages.find(key + 1) == pages.end());
        ++it;
        assert(pages.lower_bound(key + 1) == it);
    }
    assert(it == pages.end() && pages.lower_bound(UINT32_MAX) == it);
    for (auto key : std::span(keys).first(keys.size() - 1))
        pages.erase(key);
    assert(stable == pages.begin() && stable->first == keys.back());
    pages.erase(stable);
    assert(!pages.size() && pages.begin() == pages.end());
    pages.emplace(0, make());
    pages.clear();
    assert(!pages.contains(0));
}

static void check_canonical_writes()
{
    using Lease = execution::NativeMemoryLease;
    for (unsigned operation = 0; operation < 3; ++operation) {
        AddressSpace vm;
        vm.set_parallel_access(true);
        ExecutionMemory memory(vm, default_arm_cpu_model());
        assert(vm.map(base, page, rw) && vm.write8(base, 7));
        auto lease = memory.acquire_native_memory();
        assert(lease->snapshot_page(base, Access::Write).page);
        auto mapping = lease->offer_unobserved_canonical_page(base);
        assert(mapping);
        const auto stamp = lease->canonical_observer_stamp();
        assert(stamp);
        lease.reset();
        const std::byte bytes[] { std::byte { 19 }, std::byte { 23 } };
        assert(vm.copy_in(base + 12, bytes));
        lease = memory.acquire_native_memory();
        assert(lease->refresh_stamps().canonical == stamp);
        std::span<Lease::CanonicalPage> batch { &*mapping, 1 };
        lease->validate_unobserved_canonical_pages(batch);
        assert(mapping->permitted);
        lease.reset();
        if (operation == 0)
            assert(vm.protect(base, page, MemoryPermission::Read));
        else if (operation == 1)
            assert(vm.unmap(base, page));
        else
            assert(vm.share_pages(base, page));
        lease = memory.acquire_native_memory();
        assert(lease->canonical_observer_stamp() != stamp);
        lease->validate_unobserved_canonical_pages(batch);
        assert(!mapping->permitted);
    }
}

static void check_exchange()
{
    using namespace std::chrono_literals;
    using execution::native_a32::RunnerClient;
    using Clock = std::chrono::steady_clock;
    std::array<std::unique_ptr<RunnerClient>, 4> runners;
    CpuThreadState state {};
    state.extension_registers[63] = 0x76543210;
    for (auto& runner : runners) {
        runner = std::make_unique<RunnerClient>(ILEMU_A32_TEST_HELPER);
        assert(runner->reply_futex_);
    }
    for (unsigned pass = 0; pass < 4; ++pass) {
        for (auto& runner : runners) {
            state.registers[0] = pass % 3;
            const auto outcome = runner->run(state, 100, RunnerClient::InlineRequest {});
            assert(runner->exchange_active_ && outcome.result.reason == ILEMU_A32_SVC);
            assert(outcome.result.state.d[31] == 0x7654321000000000ULL);
            const unsigned count = pass == 1 ? 1 : pass == 2 ? 9 : 0;
            assert(outcome.dirty_count == count && outcome.inline_pages.size() == count);
            if (count)
                assert(runner->last_reply_parked_);
            for (unsigned i = 0; i < count; ++i) {
                assert(outcome.promoted_pages()[i] == (i + 1) * page);
                assert(outcome.inline_pages[i].bytes.front() == std::byte(42 + i));
            }
            if (pass == 1) {
                assert(!runner->inline_pages_ && &outcome.result != &runner->stream_result_);
                runner->protect(page, ILEMU_A32_READ);
                assert(outcome.result.reason == ILEMU_A32_SVC &&
                    outcome.inline_pages[0].bytes.front() == std::byte { 42 });
            }
            if (pass == 2)
                assert(outcome.inline_pages.data() == runner->inline_pages_.get());
        }
        std::this_thread::sleep_for(12ms);
    }
    state.registers[0] = 3;
    const auto start = Clock::now();
    try {
        runners.front()->run(state, 100);
        assert(false);
    } catch (const std::runtime_error& error) {
        assert(std::strstr(error.what(), "closed its reply pipe"));
        assert(Clock::now() - start < 100ms);
    }
}

int main()
{
    char root[] = "/tmp/ilemu-native-memory-XXXXXX";
    assert(mkdtemp(root) && setenv("TMPDIR", root, 1) == 0);
    assert(setenv("ILEMU_SHARED_CACHE_DIR", root, 1) == 0);
    check_mirror_table();
    check_canonical_writes();
    check_exchange();
    check_publication(root);
    check_macho(std::filesystem::path(root) / "image");
    check_descriptors();
    check_atlas();
    std::filesystem::remove_all(root);
}
