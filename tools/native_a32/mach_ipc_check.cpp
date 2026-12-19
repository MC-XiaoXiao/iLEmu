// SPDX-License-Identifier: MPL-2.0
#include "kernel/kernel.hpp"
#include "device_state/darwin_configuration.hpp"
#include "execution/kernel_entry.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/darwin_abi.hpp"
#include "mach/mig_wire_abi.hpp"
#include "media/celestial_volume_protocol.hpp"

#include <array>
#include <cassert>
#include <cstring>
#include <iostream>
#include <future>
#include <thread>

using namespace ilemu;

int main()
{
    using namespace darwin::mach_message;
    using namespace darwin::mig_wire;
    using namespace xnu::ipc;
    auto memory = std::make_unique<AddressSpace>();
    Output output(std::cout);
    output.set_verbose(false);
    // Resolve the dispatch tables as well as the visible Darwin version.
    auto kernel = std::make_unique<CompatibilityKernel>(*memory, output,
        std::filesystem::path {}, DeviceModel::default_model(), std::nullopt,
        LockdownCapabilities {}, resolve_darwin_configuration({}, "12A365"));
    auto& state = *kernel->shared_state_;
    const auto pid = kernel->process().pid;
    Dynarmic::ExclusiveMonitor monitor { 2 };
    Cpu cpu(0, *memory, monitor);
    constexpr auto base = 0x10000000U;
    constexpr auto target = base + 512U;
    constexpr auto end = base + AddressSpace::page_size;
    assert(memory->map_anonymous(base, AddressSpace::page_size,
        MemoryPermission::Read | MemoryPermission::Write,
        AddressSpace::AnonymousMappingMode::Anywhere));
    const auto port = [&] {
        const auto object = state.allocate_mach_object();
        assert(state.mach_port_objects.create(object, pid));
        state.mach_queues.try_emplace(object);
        const auto name = state.mach_namespaces.allocate(pid, object,
            type_mask(Right::Receive) | type_mask(Right::Send));
        assert(name);
        return *name;
    };
    const auto dest = port();
    const auto other = port();
    const auto object = *state.mach_namespaces.resolve(pid, dest);
    auto receive_name = dest;
    const auto call = [&](unsigned address, unsigned options, unsigned size,
                          unsigned capacity = 256U) {
        auto& r = cpu.registers();
        r[0] = address;
        r[1] = options;
        r[2] = size;
        r[3] = capacity;
        r[4] = receive_name;
        r[5] = 0;
        kernel->dispatch_mach_message(cpu, target);
        return r[0];
    };
    constexpr auto both = option_send | option_receive | option_receive_timeout;
    constexpr auto id = 0x12345678U;
    const auto put = [&](std::initializer_list<unsigned> words) {
        assert(memory->copy_in(base, std::as_bytes(std::span(words))));
    };
    put({ 0, 0, dest, 0, 0, id });
    assert(call(base, option_send, 28) == send_invalid_header);
    assert(call(end - 24, option_send, 28) == send_invalid_data);
    put({ disposition_copy_send | (disposition_copy_send << 16), 0,
        dest, 0, other, id });
    assert(call(base, option_send, 24) == send_invalid_voucher);
    assert(state.mach_message_count_locked(object) == 0);

    // A real ATM_CREATE voucher survives copyout only when requested.
    const std::array recipe { 1U, 510U, 0U, 0U };
    const auto voucher = kernel->create_mach_voucher(
        mach_task_identity::initial_host_self_name, std::as_bytes(std::span(recipe)));
    assert(!voucher.error && voucher.name);
    put({ disposition_copy_send | (disposition_copy_send << 16), 0,
        dest, 0, voucher.name, id });
    assert(call(base, both | option_receive_voucher, 24) == 0);
    assert(memory->read32(target + 16) == voucher.name);
    assert(call(base, both, 24) == 0 && memory->read32(target + 16) == 0);

    // Aliased destination and reply MOVE_SEND need two references.
    put({ disposition_move_send | (disposition_move_send << 8), 0,
        dest, dest, 0, id });
    assert(call(base, option_send, 24) == send_invalid_right);
    assert(state.mach_namespaces.user_references(pid, dest, Right::Send) == 1);

    put({ disposition_copy_send, 999, dest, 0, 0, id });
    assert(call(base, both, 24) == 0);
    assert(memory->read32(base + 4) == 999);
    assert(memory->read32(target + 4) == 24);
    assert(memory->read32(target + 12) == dest);
    assert(memory->read32(target + 20) == id);
    assert(call(base, option_send, 24) == 0);
    assert(state.mach_port_objects.set_queue_limit(object, 1));
    const auto refs = [&] {
        return *state.mach_namespaces.user_references(pid, dest, Right::Send);
    };
    const auto before = refs();
    assert(call(base, option_send | option_send_timeout, 24) == send_timed_out);
    assert(memory->read32(base) == disposition_move_send && refs() == before + 1);
    assert(memory->read32(base + 4) == 24);
    constexpr auto poll = option_receive | option_receive_timeout;
    assert(call(base, poll | option_receive_large, 0, 8) == receive_too_large);
    assert(call(base, poll, 0) == 0);
    assert(call(base, poll, 0) == receive_timed_out);

    // Two descriptors followed by a payload outside the sent range.
    put({ message_complex_bit | disposition_copy_send, 52, dest, 0, 0, id, 2,
        other, 0, port_descriptor_metadata(disposition_copy_send),
        base + 52, 4, ool_descriptor_metadata(false), id });
    assert(call(base, both, 52) == 0);
    assert(memory->read32(target + 28) == other);
    assert(memory->read32(*memory->read32(target + 40)) == id);
    // A reply capability must be consumed exactly once.
    put({ disposition_copy_send | (disposition_make_send_once << 8),
        24, dest, other, 0, id });
    assert(call(base, both, 24) == 0);
    const auto reply = *memory->read32(target + 8);
    assert(state.mach_namespaces.contains(pid, reply));
    put({ disposition_move_send_once, 24, reply, 0, 0, id });
    receive_name = other;
    assert(call(base, both, 24) == 0);
    assert(!state.mach_namespaces.contains(pid, reply));

    // A queued port-set member and an oversized copyout with an audit trailer.
    const auto set = state.allocate_mach_object();
    assert(state.create_mach_port_set_locked(set));
    receive_name = *state.mach_namespaces.allocate(pid, set, type_mask(Right::PortSet));
    // The active RUN service owns no task lock. A busy namespace must
    // decline before changing membership. The same request can then commit.
    kernel->set_native_thread_execution(true);
    execution::KernelEntry entry;
    entry.service = [](std::uint32_t) { return false; };
    kernel->prepare_thread_entry(cpu, entry);
    assert(!entry.view); // The initial periodic sample is due.
    cpu.registers()[12] = 20; // Ordinary getpid entry takes the sample.
    kernel->dispatch(cpu, 0x80);
    kernel->prepare_thread_entry(cpu, entry);
    assert(entry.port_service && entry.view);
    assert(!entry.port_service({ 31, 0, 0, 0 }));
    const auto task = mach_task_identity::initial_task_self_name;
    const IlemuPortCall insert { 22, task, dest, receive_name };
    std::promise<void> held, release;
    std::thread holder([&] {
        std::lock_guard lock { state.mach_mutex };
        held.set_value();
        release.get_future().wait();
    });
    held.get_future().wait();
    assert(!entry.port_service(insert));
    release.set_value();
    holder.join();
    assert(entry.port_service(insert) == 0);
    assert(entry.port_service(insert) == 11); // KERN_ALREADY_IN_SET
    std::cout << "PASS scalar Mach service, busy decline and membership commit\n";
    put({ disposition_copy_send, 300, dest, 0, 0, id });
    assert(memory->write32(base + 296, id));
    assert(call(base, both | (trailer_audit << trailer_elements_shift), 300, 352) == 0);
    assert(memory->read32(target + 12) == dest);
    assert(memory->read32(target + 296) == id);
    assert(memory->read32(target + 304) == trailer_audit_size);
    const IlemuPortCall extract { 23, task, dest, receive_name };
    assert(entry.port_service(extract) == 0);
    assert(entry.port_service(extract) == 12); // KERN_NOT_IN_SET

    // Park the receiver, post from another processor and finish the ticket.
    receive_name = dest;
    call(base, option_receive, 0);
    assert(kernel->pending_mach_receives_.contains(0));
    Cpu sender(1, *memory, monitor);
    auto& r = sender.registers();
    r[0] = base;
    r[1] = option_send;
    r[2] = 24;
    kernel->dispatch_mach_message(sender, std::nullopt);
    assert(r[0] == 0 && state.mach_message_count_locked(object) == 0);
    assert(kernel->deliver_pending_event(cpu));
    assert(cpu.registers()[0] == 0 && kernel->pending_mach_receives_.empty());
    assert(memory->read32(target + 20) == id);

    using namespace celestial_volume_protocol;
    assert(observation(0) == Observation::None && observation(id) == Observation::None);
    for (auto identifier : { 1031U, 2030U, 2026U })
        assert(observation(identifier) == Observation::SourceProperty);
    assert(observation(1127) == Observation::SourceCreated);
    assert(observation(2153) == Observation::CategoryVolume);
    std::array<unsigned, 16> body { };
    body[8] = 42;
    body[10] = 5;
    std::memcpy(&body[11], "rate", 5);
    body[13] = 4;
    body[14] = 0x3f800000U;
    const auto payload = std::as_bytes(std::span(body));
    const auto rate = decode_source_float_property_request(1031, payload);
    assert(rate && rate->source == 42 && rate->property == "rate" && rate->value == 1);
    assert(!decode_source_float_property_request(id, payload));
    assert(!decode_source_float_property_request(1031, payload.first(44)));
    std::cout << "PASS Mach IPC\n";
}
