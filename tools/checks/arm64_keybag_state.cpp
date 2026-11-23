/* SPDX-License-Identifier: MPL-2.0 */
// Exercise MobileKeyBag's LP64 IOKit request sequence with an empty volume.
#include "../../src/kernel/bsd/security/seatbelt_profile.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/mig_wire_abi.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <string_view>

using namespace ilemu;
using namespace darwin::mig_wire;
using iokit_abi::Message;

namespace {

constexpr auto task_self = mach_task_identity::initial_task_self_name;
constexpr auto master = mach_task_identity::initial_io_master_name;
constexpr std::uint64_t buffer = 0x110000000;

class Task {
public:
    Task(Output& output, const std::filesystem::path& volume,
        const std::shared_ptr<KernelSharedState>& state, ProcessContext process,
        const DeviceModel& device)
        : kernel_ { memory_, output, volume, state, std::move(process), device }
    {
        assert(memory_.map(buffer, AddressSpace64::page_size,
            MemoryPermission::Read | MemoryPermission::Write));
    }

    void clear()
    {
        assert(memory_.copy_in(buffer, std::array<std::byte, 128> {}));
    }

    std::uint32_t word(std::uint32_t offset)
    {
        return memory_.read32(buffer + offset).value();
    }

    void write(std::uint32_t offset, std::uint32_t value)
    {
        assert(memory_.write32(buffer + offset, value));
    }

    std::uint32_t find(Message id, std::string_view value)
    {
        clear();
        const auto size = static_cast<std::uint32_t>(value.size() + 1);
        write(36, size);
        assert(memory_.copy_in(buffer + 40, std::as_bytes(std::span { value })));
        call(id, master, 40 + ((size + 3U) & ~3U));
        return word(28);
    }

    std::uint32_t open(std::uint32_t service, std::uint32_t owner,
        std::uint32_t type = 0)
    {
        clear();
        write(24, 2);
        write(28, owner);
        write(36, port_descriptor_metadata(disposition_copy_send));
        write(48, ool_descriptor_type << descriptor_type_shift);
        write(60, 1); // Little-endian NDR after the LP64 OOL descriptor.
        write(64, type);
        write(72, 1); // NDR for the empty properties dictionary.
        call(Message::ServiceOpenExtended, service, 80, true);
        assert(word(4) == iokit_abi::service_open_extended::reply_size);
        return word(iokit_abi::service_open_extended::result_offset);
    }

    std::uint32_t method(std::uint32_t connection, std::uint32_t selector,
        std::uint32_t scalar_capacity = 0, std::uint32_t structure_capacity = 0)
    {
        clear();
        write(32, selector);
        write(60, structure_capacity);
        write(64, scalar_capacity);
        call(Message::ConnectMethod, connection, 84);
        return word(iokit_abi::connect_method::return_code_offset);
    }

    void call(Message id, std::uint32_t remote, std::uint32_t size,
        bool complex = false)
    {
        const auto reply = static_cast<std::uint32_t>(trap(-26));
        assert(reply);
        const auto identifier = static_cast<std::uint32_t>(id);
        const std::array header { 0x1513U | (complex ? message_complex_bit : 0U),
            size, remote, reply, 0U, identifier };
        assert(memory_.copy_in(buffer, std::as_bytes(std::span { header })));
        assert(trap(-31, buffer, 3, size, 1024, reply) == 0);
        assert(word(20) == identifier + 100);
    }

private:
    std::uint64_t trap(std::int32_t number, std::uint64_t a0 = 0,
        std::uint64_t a1 = 0, std::uint64_t a2 = 0, std::uint64_t a3 = 0,
        std::uint64_t a4 = 0)
    {
        auto& x = cpu_.state().x;
        std::ranges::copy(std::array<std::uint64_t, 8> { a0, a1, a2, a3, a4 },
            x.begin());
        x[16] = static_cast<std::uint32_t>(number);
        kernel_.dispatch(cpu_, 0x80);
        return x[0];
    }

    AddressSpace64 memory_;
    Cpu64 cpu_ { memory_ };
    Arm64DarwinKernel kernel_;
};

std::shared_ptr<const bsd::sandbox::SeatbeltProfile> keybag_policy(bool allow)
{
    using bsd::sandbox::SeatbeltProfile;
    constexpr std::string_view client_class = "AppleKeyStoreUserClient";
    const std::array operations { std::string_view { "default" },
        std::string_view { "iokit-open" } };
    std::array<std::uint8_t, 40 + 5 + client_class.size()> profile {
        0, 0, 5, 0, 0, 0, 2, 0,  // Header and default operation.
        3, 0, 0, 0, 0, 0, 0, 0,  // iokit-open operation.
        1, 0, 1, 0, 0, 0, 0, 0,  // Terminal deny.
        0, 0x11, 5, 0, 4, 0, 2, 0, // Match an IOKit user-client class.
        1, 0, static_cast<std::uint8_t>(!allow), 0, 0, 0, 0, 0,
        static_cast<std::uint8_t>(client_class.size()), 0, 0, 0, 0,
    };
    std::ranges::copy(client_class, profile.begin() + 45);
    return SeatbeltProfile::decode_ios7(
        std::as_bytes(std::span { profile }), operations);
}

} // namespace

int main()
{
    const std::filesystem::path volume { ILEMU_KEYBAG_VOLUME };
    std::filesystem::create_directories(volume);
    const auto n51 = *DeviceModel::find("iPhone6,1");
    auto unavailable = n51;
    unavailable.keybag.apple_key_store_available = false;
    Output output { std::cout };
    const auto state = [] {
        return std::make_shared<KernelSharedState>(
            DarwinGeneration::Ios7, "13.0.0", "11A470a");
    };
    constexpr auto registry_path = "IOService:/IOResources/AppleKeyStore";
    constexpr auto matching =
        "<dict><key>IOProviderClass</key><string>AppleKeyStore</string></dict>";

    auto absent_state = state();
    Task absent { output, volume, absent_state, ProcessContext {}, unavailable };
    assert(absent.find(Message::RegistryEntryFromPath, registry_path) == 0);
    assert(absent.find(Message::ServiceGetMatchingServiceAfterVariableOutput, matching) == 0);

    auto shared = state();
    ProcessContext parent_process {};
    parent_process.effective_uid = 501;
    Task parent { output, volume, shared, parent_process, n51 };
    const auto service = parent.find(Message::RegistryEntryFromPath, registry_path);
    assert(service != 0);
    assert(parent.find(Message::ServiceGetMatchingServiceAfterVariableOutput, matching) == service);
    assert(parent.open(service, task_self, 1) == iokit_abi::bad_argument);

    shared->processes.at(1).seatbelt_profile = keybag_policy(false);
    assert(shared->processes.at(1).seatbelt_profile);
    assert(parent.open(service, task_self) == iokit_abi::not_permitted);
    shared->processes.at(1).seatbelt_profile = keybag_policy(true);
    assert(shared->processes.at(1).seatbelt_profile);
    assert(parent.open(service, task_self) == iokit_abi::success);
    const auto connection = parent.word(28);
    assert(connection != 0);
    const auto object = shared->mach_namespaces.resolve(1, connection).value();
    assert(parent.method(connection, 0) == iokit_abi::success);
    assert(parent.word(4) == 52 && parent.word(40) == 0);
    assert(parent.method(connection, 17, 1) == iokit_abi::success);
    assert(parent.word(4) == 60 && parent.word(36) == 0 &&
        parent.word(40) == 1 && parent.word(44) == 3 && parent.word(48) == 0);
    assert(parent.method(connection, 17) == iokit_abi::bad_argument);
    assert(parent.method(connection, 17, 1, 4) == iokit_abi::bad_argument);
    assert(parent.method(connection, 0, 1) == iokit_abi::bad_argument);
    assert(parent.method(connection, 10) == iokit_abi::unsupported);

    ProcessContext child_process {};
    child_process.pid = 2;
    child_process.parent_pid = 1;
    child_process.effective_uid = 501;
    assert(mach_task_identity::inherit_child(*shared, parent_process,
        child_process, false));
    Task child { output, volume, shared, child_process, n51 };
    const auto transferred = shared->mach_namespaces.copyout(
        2, object, xnu::ipc::type_mask(xnu::ipc::Right::Send)).value();
    assert(child.method(transferred, 17, 1) == darwin::mig::bad_id);
    child.clear();
    child.call(Message::ServiceClose, transferred, 24);
    assert(child.word(32) == darwin::mig::bad_id);
    assert(parent.method(connection, 17, 1) == iokit_abi::success);

    parent.clear();
    parent.call(Message::ServiceClose, connection, 24);
    assert(parent.word(32) == iokit_abi::success);
    assert(!shared->iokit_connections.contains(object));
    assert(!shared->mach_port_objects.contains(object));

    std::cout << "ARM64 AppleKeyStore read-only IOKit lifecycle passed\n";
}
