#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include <cassert>
#include <fstream>
#include "mach/support.hpp"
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
    // Each source must activate an initially idle knote without a queue scan.
    cpu.registers().fill(0);
    kernel.dispatch_bsd_kqueue(cpu, 362U);
    assert(!(cpu.cpsr() & 0x20000000U));
    const auto sources_queue = cpu.registers()[0];
    const auto source_collect = [&] {
        selected.clear();
        return kernel.collect_ready_kevents(0, sources_queue, 0, 8,
            WireFormat::Legacy32, false, nullptr, nullptr, {}, &selected).value();
    };
    const auto add_source = [&](std::uint64_t ident, std::int16_t filter,
                                std::uint32_t notes = 0) {
        assert(kernel.apply_kevent_change(sources_queue,
            {ident, filter, event_add | event_clear, notes, 0, 0}) == 0);
    };
    const auto write_byte = [&](std::uint32_t fd) {
        assert(memory.write8(path_address, 'x'));
        cpu.registers().fill(0);
        cpu.registers()[0] = fd; cpu.registers()[1] = path_address;
        cpu.registers()[2] = 1;
        kernel.dispatch_bsd_descriptor_memory(cpu, darwin::syscall::write);
        assert(!(cpu.cpsr() & 0x20000000U) && cpu.registers()[0] == 1);
    };
    const auto read_byte = [&](std::uint32_t fd) {
        cpu.registers().fill(0);
        cpu.registers()[0] = fd; cpu.registers()[1] = path_address;
        cpu.registers()[2] = 1;
        kernel.dispatch_bsd_descriptor_memory(cpu, darwin::syscall::read);
        assert(!(cpu.cpsr() & 0x20000000U) && cpu.registers()[0] == 1);
    };
    cpu.registers().fill(0); cpu.registers()[0] = 1; cpu.registers()[1] = 1;
    cpu.registers()[3] = path_address;
    kernel.dispatch_bsd_socket(cpu, darwin::syscall::socket_pair);
    assert(!(cpu.cpsr() & 0x20000000U));
    const auto socket_reader = *memory.read32(path_address);
    const auto socket_writer = *memory.read32(path_address + 4);
    add_source(socket_reader, filter_read);
    assert(source_collect() == 0);
    write_byte(socket_writer);
    assert(source_collect() == 1 && selected.front().ident == socket_reader);
    read_byte(socket_reader); assert(source_collect() == 0);
    assert(kernel.release_file_descriptor(socket_reader));
    assert(kernel.release_file_descriptor(socket_writer));

    cpu.registers().fill(0);
    kernel.dispatch_bsd_descriptor_memory(cpu, 42U); // pipe
    assert(!(cpu.cpsr() & 0x20000000U));
    const auto pipe_reader = cpu.registers()[0], pipe_writer = cpu.registers()[1];
    add_source(pipe_reader, filter_read);
    assert(source_collect() == 0);
    write_byte(pipe_writer);
    assert(source_collect() == 1 && selected.front().ident == pipe_reader);
    read_byte(pipe_reader); assert(source_collect() == 0);

    // A port owns its fileglob; fd close, kernel-held send rights and imported
    // descriptors independently retain it. Closing the final writer activates
    // the pipe reader, so this also exercises final-reference notifications.
    const std::weak_ptr<Glob> writer_glob = files.find(pipe_writer)->glob;
    cpu.registers().fill(0); cpu.registers()[0] = pipe_writer;
    cpu.registers()[1] = path_address;
    kernel.dispatch_bsd_fileport(cpu, darwin::syscall::fileport_makeport);
    assert(!(cpu.cpsr() & 0x20000000U));
    const auto fileport_name = *memory.read32(path_address);
    auto& state = *kernel.shared_state_;
    const auto fileport_object = state.mach_namespaces.lookup(
        kernel.process().pid, fileport_name)->object;
    assert(kernel.release_file_descriptor(pipe_writer));
    assert(!writer_glob.expired() && source_collect() == 0);
    cpu.registers().fill(0); cpu.registers()[0] = fileport_name;
    kernel.dispatch_bsd_fileport(cpu, darwin::syscall::fileport_makefd);
    assert(!(cpu.cpsr() & 0x20000000U));
    const auto imported_writer = cpu.registers()[0];
    assert(files.find(imported_writer)->glob == writer_glob.lock());
    assert(files.require<&Proc::flags>(imported_writer) == 1U);
    mach_support::retain_kernel_send_right_locked(state, fileport_object);
    assert(mach_support::destroy_port_name_locked(state, kernel.process().pid, fileport_name));
    assert(state.mach_port_objects.contains(fileport_object));
    mach_support::release_kernel_send_right_locked(state, fileport_object);
    assert(!state.mach_port_objects.contains(fileport_object));
    assert(!writer_glob.expired() && source_collect() == 0);
    assert(kernel.release_file_descriptor(imported_writer));
    assert(writer_glob.expired());
    assert(source_collect() == 1 && selected.front().ident == pipe_reader);
    assert(kernel.release_file_descriptor(pipe_reader));

    const auto vnode_path = std::filesystem::absolute(root / "watched");
    { std::ofstream file {vnode_path}; file << 'a'; }
    const auto vnode_fd = *kernel.allocate_file_descriptor();
    files.ensure<&Vnode::path>(vnode_fd) = vnode_path;
    add_source(vnode_fd, filter_vnode, vnode_note_write | vnode_note_extend);
    assert(source_collect() == 0);
    { std::ofstream file {vnode_path, std::ios::app}; file << 'b'; }
    static_cast<void>(state.guest_file_generation_registry->publish(
        vnode_path, GuestFileMutationKind::Write));
    assert(source_collect() == 1 && (selected.front().filter_flags & vnode_note_write));
    assert(source_collect() == 0);
    assert(kernel.release_file_descriptor(vnode_fd));

    const auto port_object = state.allocate_mach_object();
    assert(state.mach_port_objects.create(port_object, kernel.process().pid));
    const auto receive_name = *state.mach_namespaces.copyout(kernel.process().pid,
        port_object, xnu::ipc::type_mask(xnu::ipc::Right::Receive));
    add_source(receive_name, filter_mach_port);
    assert(source_collect() == 0);
    MachMessage message; message.bytes.resize(24); message.destination = port_object;
    state.enqueue_mach_message_locked(port_object, std::move(message));
    assert(source_collect() == 1 && selected.front().ident == receive_name);
    assert(state.mach_queue_locked(port_object)->select(PendingMachReceive {}, state.clock.now()));
    state.note_mach_message_dequeued_locked(port_object);
    assert(source_collect() == 0);
    assert(mach_support::destroy_port_name_locked(state, kernel.process().pid, receive_name));
    assert(kernel.release_file_descriptor(sources_queue));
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
