// SPDX-License-Identifier: MPL-2.0
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/arm64_wait_sources.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_process_policy_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/port/lifecycle.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string_view>

namespace {
using namespace ilemu;
using namespace darwin::mach_message;
namespace policy = darwin::process_policy;
namespace ipc = xnu::ipc;
constexpr auto buffer = 0x1'0010'0000ULL;
constexpr std::uint32_t raised = 0x2000'0000U;
constexpr std::uint32_t no_importance = 0x0004'0000U;
constexpr std::uint32_t explicit_kernel_importance = 0x0008'0000U;
constexpr std::uint32_t timeout_send = option_send_timeout;
constexpr std::uint32_t timeout_receive = option_receive_timeout;
constexpr std::uint32_t send_timeout = 0x1000'0004U;
constexpr std::uint32_t receive_too_big = 0x1000'4004U;
constexpr std::uint32_t receive_invalid_buffer = receive_invalid_data;

void require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

struct Guest {
    Guest()
    {
        require(memory.map(buffer, AddressSpace64::page_size,
            MemoryPermission::Read | MemoryPermission::Write), "map guest buffer");
    }

    std::uint64_t call(std::int32_t number, std::span<const std::uint64_t> args = {})
    {
        auto& x = cpu.state().x;
        std::fill_n(x.begin(), 8, 0);
        std::ranges::copy(args, x.begin());
        x[16] = static_cast<std::uint64_t>(static_cast<std::int64_t>(number));
        kernel->dispatch(cpu, 0x80);
        return x[0];
    }

    std::uint64_t send(std::uint32_t name, std::uint32_t options = 0,
        std::uint32_t bits = type_copy_send, std::uint32_t move_receive = 0)
    {
        const auto size = move_receive ? 40U : 24U;
        const std::array header { bits | (move_receive ? bits_complex : 0U),
            size, name, 0U, 0U, 0x716U, move_receive ? 1U : 0U, move_receive, 0U, 16U << 16 };
        for (std::size_t i = 0; i < size / sizeof(std::uint32_t); ++i)
            require(memory.write32(buffer + 4 * i, header[i]), "write LP64 send header");
        return call(-31, std::array<std::uint64_t, 6> {
            buffer, option_send | options, size, 0, 0, 0 });
    }

    std::uint64_t receive(std::uint32_t name, std::uint32_t options = timeout_receive,
        std::uint32_t size = 256, std::uint64_t address = buffer)
    {
        return call(-31, std::array<std::uint64_t, 6> {
            address, option_receive | options, 0, size, name, 0 });
    }

    std::uint64_t importance_control(std::uint32_t operation)
    {
        return call(policy::syscall_number, std::array<std::uint64_t, 6> {
            policy::scope_process, policy::action_enable, policy::policy_apptype,
            operation, 0, kernel->pid() });
    }

    bool message_raised() const { return (memory.read32(buffer).value_or(0) & raised) != 0; }

    AddressSpace64 memory;
    Cpu64 cpu { memory };
    std::unique_ptr<Arm64DarwinKernel> kernel;
};

struct Endpoint {
    std::uint32_t name;
    std::uint32_t send_name;
    std::uint32_t object;
};

struct Fixture {
    explicit Fixture(std::filesystem::path path)
        : volume(std::move(path))
    {
        std::filesystem::create_directories(volume);
        const auto device = DeviceModel::find("iPhone6,1");
        require(device != nullptr, "find N51 compatibility device");
        sender.kernel = std::make_unique<Arm64DarwinKernel>(sender.memory, output, volume,
            shared, ProcessContext {}, *device);
        spawn(receiver, 12, DarwinProcessType::AdaptiveDaemon);
        spawn(other, 13, DarwinProcessType::AdaptiveDaemon);
        require(sender.importance_control(policy::ios_donate_importance) == 0,
            "mark legacy sender a donor");
    }

    void spawn(Guest& guest, std::uint32_t pid, DarwinProcessType type)
    {
        Arm64ProcessRequest request;
        request.image.path = "/fixture";
        request.attributes.process_type = type;
        auto result = sender.kernel->spawn_process(guest.memory, pid, request);
        require(result.kernel != nullptr && result.error == 0, "spawn fixture guest context");
        guest.kernel = std::move(result.kernel);
    }

    const std::shared_ptr<ProcessExecutionPolicy>& execution_policy(const Guest& guest) const
    {
        return shared->processes.at(guest.kernel->pid()).execution_policy;
    }

    ipc::TaskImportance& importance(const Guest& guest) const
    {
        return *execution_policy(guest)->importance();
    }

    Endpoint endpoint(const Guest& from, const Guest& to, bool accepts = true,
        std::optional<std::uint32_t> limit = std::nullopt)
    {
        const std::lock_guard lock { shared->mach_mutex };
        const auto allocated = port_mig::Lifecycle::allocate_locked(*shared,
            to.kernel->pid(), static_cast<std::uint32_t>(ipc::Right::Receive));
        require(allocated.error == 0 && allocated.name != 0, "allocate receive right");
        const auto object = shared->mach_namespaces.resolve(to.kernel->pid(), allocated.name);
        require(object.has_value(), "resolve allocated IPC object");
        if (accepts)
            require(shared->mach_port_objects.set_importance_receiver(*object),
                "mark port importance donating");
        if (limit)
            require(shared->mach_port_objects.set_queue_limit(*object, *limit), "set message queue limit");
        const auto send_name = shared->mach_namespaces.copyout(from.kernel->pid(), *object,
            ipc::type_mask(ipc::Right::Send));
        require(send_name.has_value(), "install sender-side right");
        return { allocated.name, *send_name, *object };
    }

    std::uint64_t port_assertions(const Endpoint& endpoint)
    {
        const std::lock_guard lock { shared->mach_mutex };
        return shared->mach_port_objects.lookup(endpoint.object)->importance->assertions();
    }

    void drop(Guest& guest)
    {
        require(guest.importance_control(policy::ios_drop_importance) == 0, "drop legacy token");
    }

    std::filesystem::path volume;
    std::ostringstream log;
    Output output { log };
    std::shared_ptr<KernelSharedState> shared = std::make_shared<KernelSharedState>(
        DarwinGeneration::Ios7, "13.0.0", "11A470a");
    Guest sender;
    Guest receiver;
    Guest other;
};

void check_delivery_and_balance(Fixture& f)
{
    const auto port = f.endpoint(f.sender, f.receiver);
    require(f.execution_policy(f.receiver)->qos_policy().background,
        "adaptive receiver starts in background");
    require(f.sender.send(port.send_name) == 0, "send an eligible boosting message");
    auto& task = f.importance(f.receiver);
    require(f.port_assertions(port) == 1 && task.boosted() &&
        !f.execution_policy(f.receiver)->qos_policy().background,
        "queued port assertion should raise adaptive scheduling policy");
    f.importance(f.sender).set_donor(false);
    require(task.boosted(), "later donor changes must not revoke this in-flight legacy assertion");
    require(f.receiver.receive(port.name) == 0 && f.receiver.message_raised(),
        "successful copyout should mark the message raised");
    require(task.legacy_assertions() == 1 && f.port_assertions(port) == 0,
        "one assertion moves from queued port to receiver");
    require(f.receiver.importance_control(policy::ios_hold_importance) == 0 &&
        task.legacy_assertions() == 2, "second begin on a live token requests explicit HOLDIMP");
    f.drop(f.receiver);
    f.drop(f.receiver);
    require(!task.boosted() && f.execution_policy(f.receiver)->qos_policy().background,
        "balanced token completion drops scheduling boost");
    require(f.receiver.importance_control(policy::ios_drop_importance) ==
        darwin::error::value_too_large, "legacy underflow reports EOVERFLOW");

    require(f.sender.send(port.send_name, explicit_kernel_importance, type_copy_send | raised) == 0,
        "send untrusted kernel-only importance bits");
    require(f.receiver.receive(port.name) == 0 && !f.receiver.message_raised() && !task.boosted(),
        "non-donor cannot forge an assertion");
    require(f.sender.importance_control(policy::ios_donate_importance) == 0, "restore donor trait");
    require(f.sender.send(port.send_name, no_importance) == 0 &&
        f.receiver.receive(port.name) == 0 && !f.receiver.message_raised() && !task.boosted(),
        "MACH_SEND_NOIMPORTANCE suppresses the boost");
    const auto plain = f.endpoint(f.sender, f.receiver, false);
    require(f.sender.send(plain.send_name) == 0 && f.receiver.receive(plain.name) == 0 &&
        !f.receiver.message_raised() && !task.boosted(), "destination must enable donation");
}

void check_error_paths(Fixture& f)
{
    const auto port = f.endpoint(f.sender, f.receiver, true, 1);
    auto& task = f.importance(f.receiver);
    require(f.sender.send(port.send_name) == 0 && f.port_assertions(port) == 1, "fill the port queue");
    require(f.sender.send(port.send_name, timeout_send) == send_timeout &&
        f.port_assertions(port) == 1, "immediate send failure must remove only its assertion");
    require(f.sender.send(port.send_name) == 0 && f.sender.kernel->take_thread_block() &&
        f.port_assertions(port) == 2, "queued-capacity send must carry its assertion while blocked");
    {
        const std::lock_guard lock { f.shared->mach_mutex };
        f.shared->cancel_mach_sends_locked(f.sender.kernel->pid());
    }
    require(f.port_assertions(port) == 1, "cancelled blocked send must release its assertion");
    static_cast<void>(f.sender.kernel->collect_ready_threads(f.sender.cpu.counter_ticks()));
    require(f.receiver.receive(port.name, timeout_receive | option_receive_large, 4) == receive_too_big
        && f.port_assertions(port) == 1 && task.legacy_assertions() == 0,
        "MACH_RCV_LARGE must preserve an undelivered assertion");
    require(f.receiver.receive(port.name, timeout_receive, 4) == receive_too_big &&
        f.port_assertions(port) == 0 && !task.boosted(), "destructive receive-too-large cancels the boost");
    require(f.sender.send(port.send_name) == 0 &&
        f.receiver.receive(port.name, timeout_receive, 256, buffer + 0x9000) == receive_invalid_buffer &&
        !task.boosted() && task.legacy_assertions() == 0,
        "bad receive buffer cannot leak an unobservable legacy token");

    require(f.receiver.receive(port.name, 0) == 0 && f.receiver.kernel->take_thread_block(),
        "block a direct receive");
    std::vector<std::uint32_t> targets;
    auto& waiters = f.shared->mach_receive_waiters;
    waiters.set_completion_handler([&](auto pid) { targets.push_back(pid); });
    waiters.topology_changed(port.object + 1);
    require(targets.empty() && !f.receiver.kernel->wait_sources(),
        "unrelated port does not trigger or poll a direct receiver");
    waiters.topology_changed(port.object);
    require(targets == std::vector { f.receiver.kernel->pid() }, "targeted port change");
    targets.clear();
    require(f.sender.send(port.send_name) == 0 && task.boosted(), "direct handoff holds assertion");
    require(targets == std::vector { f.receiver.kernel->pid() }, "targeted Mach completion");
    waiters.set_completion_handler({});
    require(f.receiver.kernel->collect_ready_threads(f.receiver.cpu.counter_ticks(), true).empty(),
        "an unrelated I/O probe leaves a direct handoff for its targeted wake");
    const auto ready = f.receiver.kernel->collect_ready_threads(f.receiver.cpu.counter_ticks());
    require(ready.size() == 1 && ready[0].x0 == 0 && f.receiver.message_raised(),
        "direct handoff exports its legacy token at actual receive");
    f.drop(f.receiver);
    require(!task.boosted(), "direct handoff balances too");
}

void check_receive_right_transfer(Fixture& f)
{
    const auto watched = f.endpoint(f.sender, f.receiver);
    const auto transit = f.endpoint(f.receiver, f.other);
    require(f.sender.send(watched.send_name) == 0 && f.importance(f.receiver).boosted(),
        "prepare a boosted receive right for transit");
    require(f.receiver.send(transit.send_name, no_importance, type_copy_send, watched.name) == 0 &&
        !f.importance(f.receiver).boosted() && f.importance(f.other).boosted(),
        "queued message assertion follows the moved receive right's transit destination");
    require(f.other.receive(transit.name) == 0 && !f.other.message_raised(),
        "receive carrier without a separate assertion");
    const auto new_name = f.other.memory.read32(buffer + 28).value_or(0);
    require(new_name != 0 && f.importance(f.other).boosted(), "copyout retains moved-port boost");
    require(f.other.receive(new_name) == 0 && f.other.message_raised() &&
        f.importance(f.other).legacy_assertions() == 1,
        "new receiver takes responsibility for the original message");
    f.drop(f.other);
    require(!f.importance(f.other).boosted(), "moved-port token balances");

    const auto drop_on_exec = f.endpoint(f.sender, f.other);
    require(f.sender.send(drop_on_exec.send_name) == 0 && f.other.receive(drop_on_exec.name) == 0 &&
        f.importance(f.other).legacy_assertions() == 1, "prepare retained userspace token");
    require(f.sender.send(drop_on_exec.send_name) == 0, "keep a second queued port boost");
    Arm64ProcessRequest request {};
    request.image.path = "/synthetic-exec";
    request.replace = true;
    require(f.other.kernel->prepare_exec(request) == 0, "prepare exec bookkeeping");
    f.other.kernel->finish_exec(request);
    require(f.importance(f.other).legacy_assertions() == 0 && f.importance(f.other).boosted(),
        "exec resets obsolete userspace tokens while preserving queued port assertion");
    require(f.other.receive(drop_on_exec.name) == 0 && f.other.message_raised(),
        "queued message survives exec with its assertion");
    f.drop(f.other);
    require(!f.importance(f.other).boosted(), "replacement image can balance the new token");
}

} // namespace

int main()
{
    Fixture fixture { ILEMU_IMPORTANCE_VOLUME };
    check_delivery_and_balance(fixture);
    check_error_paths(fixture);
    check_receive_right_transfer(fixture);
    std::cout << "LP64 Darwin 13 Mach importance checks passed\n";
}
