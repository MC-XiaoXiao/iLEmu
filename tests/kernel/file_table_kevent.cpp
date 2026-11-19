#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include <cassert>
#include <dynarmic/interface/exclusive_monitor.h>
#include <sstream>

int main()
{
    using namespace ilemu;
    using namespace darwin::kqueue;
    using Glob = KernelSharedState::FileGlob;
    using Proc = KernelSharedState::FileProc;
    using Vnode = KernelSharedState::VnodeBackend;
    using Kqueue = KernelSharedState::KqueueBackend;
    const std::filesystem::path root { "build/validation/file-table-rootfs" };
    std::filesystem::create_directories(root);
    AddressSpace memory;
    std::ostringstream trace;
    Output output { trace };
    CompatibilityKernel kernel {memory, output, root, DeviceModel::default_model(),
        true, {}, resolve_darwin_configuration(root, "10A405")};
    auto& files = kernel.files_;
    assert(kernel.descriptor_valid(0));
    files.ensure<&Vnode::path>(3) = root / "file";
    files.ensure<&Glob::offset>(3) = 10;
    files.ensure<&Glob::status_flags>(3) = 2;
    files.ensure<&Proc::flags>(3) = 1;
    files.duplicate(3, 4);
    assert(files.find(3)->glob == files.find(4)->glob);
    assert(!files.has<&Proc::flags>(4));
    files.require<&Glob::offset>(4) += 5;
    assert(static_cast<std::uint64_t>(files.require<&Glob::offset>(3)) == 15);
    auto child = files;
    child.require<&Glob::status_flags>(4) = 7;
    child.ensure<&Proc::flags>(4) = 1;
    assert(static_cast<std::uint32_t>(files.require<&Glob::status_flags>(3)) == 7);
    assert(!files.has<&Proc::flags>(4));
    const auto transfer = kernel.export_descriptor(4);
    assert(transfer);
    const auto imported = kernel.import_descriptor(*transfer);
    assert(imported && files.find(*imported)->glob == files.find(4)->glob);
    assert(kernel.release_file_descriptor(*imported));
    assert(kernel.release_file_descriptor(3));
    assert(files.find(4)->glob == child.find(3)->glob);
    files.ensure<&Kqueue::queue>(5);
    files.ensure<&Glob::kind>(5) = "kqueue";
    assert(!kernel.export_descriptor(5));
    auto& queue = files.require<&Kqueue::queue>(5);
    std::vector<KeventValue> selected;
    const auto collect = [&](std::uint32_t count = 8) {
        selected.clear();
        return kernel.collect_ready_kevents(0, 5, 0, count,
            WireFormat::Legacy32, false, nullptr, nullptr, {}, &selected).value();
    };
    KeventValue user {1, filter_user, event_add | event_clear,
        user_note_trigger, 7, 0};
    assert(kernel.apply_kevent_change(5, user) == 0);
    assert(collect(0) == 1); // readiness probes retain the active event
    assert(collect() == 1 && selected.front().data == 7);
    assert(collect() == 0);
    user.flags = 0;
    assert(kernel.apply_kevent_change(5, user) == 0);
    assert(collect() == 1 && collect() == 0);
    user.flags = event_add | event_dispatch;
    assert(kernel.apply_kevent_change(5, user) == 0);
    assert(collect() == 1 && collect() == 0);
    user.flags = event_enable;
    assert(kernel.apply_kevent_change(5, user) == 0);
    assert(collect() == 1);
    user.ident = 2;
    user.flags = event_add | event_one_shot;
    assert(kernel.apply_kevent_change(5, user) == 0);
    assert(collect() == 1 && queue.size() == 1);
    user.ident = 3;
    user.flags = event_add | event_clear | event_udata_specific;
    user.user_data = 11;
    assert(kernel.apply_kevent_change(5, user) == 0);
    user.user_data = 12;
    assert(kernel.apply_kevent_change(5, user) == 0);
    assert(collect(1) == 1 && collect(1) == 1 && collect() == 0);
    const KeventValue read {4, filter_read, event_add, 0, 0, 0};
    assert(kernel.apply_kevent_change(5, read) == 0);
    assert(collect() == 1 && collect() == 1); // level readiness remains active
    assert(!files.find(4)->glob->klist.empty());
    assert(kernel.release_file_descriptor(4));
    assert(collect() == 0);
    assert(queue.size() == 3);
    const KeventValue proc {kernel.process().pid, filter_process,
        event_add | event_clear, process_note_exec, 0, 0};
    assert(kernel.apply_kevent_change(5, proc) == 0);
    assert(collect() == 0);
    auto& process_events = kernel.shared_state_->process_kevent_states[kernel.process().pid];
    ++process_events.exec_generation;
    process_events.events.signal();
    assert(collect() == 1 && (selected.front().filter_flags & process_note_exec));
    assert(collect() == 0);
    const KeventValue timer {42, filter_timer, event_add | event_one_shot, 0, 1, 0};
    assert(kernel.apply_kevent_change(5, timer) == 0);
    assert(collect() == 0);
    kernel.shared_state_->clock.tick(1'000'000);
    assert(collect() == 1 && collect() == 0);
    files.ensure<&Kqueue::queue>(6);
    files.ensure<&Glob::kind>(6) = "kqueue";
    const KeventValue nested {5, filter_read, event_add, 0, 0, 0};
    assert(kernel.apply_kevent_change(6, nested) == 0);
    assert(kernel.collect_ready_kevents(0, 6, 0, 0) == 0);
    const KeventValue cycle {6, filter_read, event_add, 0, 0, 0};
    assert(kernel.apply_kevent_change(5, cycle) == darwin::error::invalid_argument);
    Dynarmic::ExclusiveMonitor monitor {1};
    Cpu cpu {0, memory, monitor};
    constexpr std::uint32_t path_address = 0x10000000U;
    constexpr std::uint32_t guard_address = path_address + 128U;
    assert(memory.map(path_address, 4096U,
        MemoryPermission::Read | MemoryPermission::Write));
    assert(memory.write64(guard_address, 0x123456789abcdef0ULL));
    CompatibilityKernel later_kernel {memory, output, root, DeviceModel::default_model(),
        true, {}, resolve_darwin_configuration(root, "11A465")};
    for (const auto number : {441U, 484U}) {
        auto& guarded_kernel = number == 441U ? kernel : later_kernel;
        auto& guarded_files = guarded_kernel.files_;
        for (const auto& path : {std::string {"/dev/null"}, std::string {"/missing"}}) {
            for (std::uint32_t index = 0; index <= path.size(); ++index)
                assert(memory.write8(path_address + index, path.c_str()[index]));
            cpu.clear_halt();
            cpu.registers().fill(0);
            cpu.registers()[0] = path_address;
            cpu.registers()[1] = guard_address;
            cpu.registers()[2] = DarwinFileGuard::duplicate | DarwinFileGuard::close;
            cpu.registers()[3] = 0x01000000U;
            const auto invocation = cpu.registers();
            auto rename = std::make_shared<PendingFileRename>();
            auto& state = *guarded_kernel.shared_state_;
            state.file_rename_completions.push_back(rename);
            state.filesystem_renames_pending.store(1);
            guarded_kernel.dispatch_bsd_guarded_file(cpu, number);
            assert(guarded_kernel.thread_wait_kind(0) == WaitKind::FilesystemDispatch);
            const auto& pending = std::get<PendingFilesystemDispatch>(
                guarded_kernel.thread_waits_[0]->continuation);
            assert(pending.number == number && pending.registers == invocation);
            assert(!guarded_files.contains(path_address));
            state.filesystem_renames_pending.store(0);
            state.file_rename_completions.clear();
            rename->completion.complete();
            guarded_kernel.service_host_wait_completions();
            assert(guarded_kernel.complete_thread_wait(cpu));
            assert(guarded_kernel.thread_wait_kind(0) == WaitKind::None);
            if (path == "/dev/null") {
                assert((cpu.cpsr() & 0x20000000U) == 0);
                const auto fd = cpu.registers()[0];
                assert(guarded_files.require<&Proc::guard>(fd).identifier ==
                    0x123456789abcdef0ULL);
                assert(guarded_files.require<&Proc::flags>(fd) ==
                    (DarwinFileGuard::descriptor_close_on_exec |
                        DarwinFileGuard::descriptor_close_on_fork));
                assert(guarded_kernel.release_file_descriptor(fd));
            } else {
                assert((cpu.cpsr() & 0x20000000U) != 0);
                assert(cpu.registers()[0] == darwin::error::no_entry);
            }
        }
    }
    later_kernel.retire_waits();
    cpu.registers()[0] = 5;
    kernel.dispatch_bsd_socket(cpu, darwin::syscall::bind);
    assert((cpu.cpsr() & 0x20000000U) && cpu.registers()[0] == 38);
    namespace wifi = darwin::network::apple80211_driver;
    files.ensure<&Glob::kind>(7) = wifi::event_descriptor_kind;
    auto& stream = files.ensure<&KernelSharedState::SocketBackend::wifi>(7);
    stream = std::make_shared<wifi::EventStream>();
    files.duplicate(7, 8);
    kernel.inject_wifi_driver_event(0, 1);
    const auto record = stream->prepare_read(4096);
    assert(!record.empty());
    stream->consume(record.size());
    assert(!stream->readable());
    user.ident = 9;
    user.flags = event_add | event_clear;
    assert(kernel.apply_kevent_change(5, user) == 0);
    assert(kernel.collect_ready_kevents(0, 6, 0, 0) == 1);
    assert(collect() == 1 && collect() == 0);
    AddressSpace child_memory;
    CompatibilityKernel child_kernel {child_memory, output, root, DeviceModel::default_model(),
        true, {}, resolve_darwin_configuration(root, "10A405")};
    child_kernel.inherit_process_state(kernel, 42);
    assert(!child_kernel.descriptor_valid(5) && !child_kernel.descriptor_valid(6));
    assert(child_kernel.files_.find(0)->glob == files.find(0)->glob);
    child_kernel.retire_waits();
    assert(kernel.release_file_descriptor(0));
    assert(!kernel.descriptor_valid(0));
    assert(kernel.allocate_file_descriptor() == 0);
    kernel.retire_waits();
    std::filesystem::remove_all(root);
}
