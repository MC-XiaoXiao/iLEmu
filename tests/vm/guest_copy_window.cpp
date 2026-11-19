#include "foundation/guest_copy_window.hpp"
#include "kernel/kernel.hpp"
#include "kernel/guest_read_buffer.hpp"
#include "kernel/guest_receive_message.hpp"
#include "kernel/kevent_wire.hpp"
#include <array>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <sstream>

int main()
{
    using namespace ilemu;
    constexpr auto read_write = MemoryPermission::Read | MemoryPermission::Write;
    AddressSpace memory;
    memory.set_parallel_access(true);
    auto events = std::make_shared<TaskVmEvents>();
    memory.set_task_vm_events(events);
    const TaskVmEvents::Scope actor { events.get() };
    assert(memory.map(0x1000U, 0x3000U, read_write));
    assert(memory.track_write_generation(0x1000U, 0x3000U));

    std::array<std::byte, 48> bytes;
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::byte>(i + 1U);
    const auto generation = memory.range_write_generation(0x1000U, 0x3000U);
    {
        const GuestCopyWindow window { memory };
        assert(memory.owns_exclusive_access());
        assert(window.write(0x1ff0U, bytes));
        std::array<std::byte, 48> copied { };
        assert(window.read(0x1ff0U, copied));
        assert(copied == bytes);
        {
            const GuestCopyWindow nested { memory };
            assert(nested.read(0x1ff0U, copied));
        }
        assert(memory.owns_exclusive_access());
    }
    assert(!memory.owns_exclusive_access());
    assert(memory.range_write_generation(0x1000U, 0x3000U) > generation);

    std::size_t transferred = 0;
    assert(!GuestCopyWindow { memory }.write(0x3ffcU, bytes, &transferred));
    assert(transferred == 4U);
    std::array<std::byte, 4> prefix { };
    assert(GuestCopyWindow { memory }.read(0x3ffcU, prefix));
    assert(std::equal(prefix.begin(), prefix.end(), bytes.begin()));
    assert(!GuestCopyWindow { memory }.read(0xfffffff0U, bytes));
    assert(!GuestCopyWindow { memory }.write(0xfffffff0U, bytes, &transferred));
    assert(transferred == 0U);
    assert(memory.map(0xfffff000U, AddressSpace::page_size, read_write));
    assert(!GuestCopyWindow { memory }.write(0xfffffff0U, bytes, &transferred));
    assert(transferred == 16U); // The address must not wrap to low guest pages.
    std::array<std::byte, 16> top_prefix { };
    assert(GuestCopyWindow { memory }.read(0xfffffff0U, top_prefix));
    assert(std::equal(top_prefix.begin(), top_prefix.end(), bytes.begin()));
    assert(memory.read32(0x1000U) == 0U);

    assert(memory.map(0x5000U, AddressSpace::page_size, MemoryPermission::Read));
    assert(!GuestCopyWindow { memory }.write(0x5000U, bytes));
    assert(memory.read32(0x5000U) == 0U);

    auto child = memory.clone();
    auto child_events = std::make_shared<TaskVmEvents>();
    child->set_task_vm_events(child_events);
    const auto parent_generation = memory.range_write_generation(0x1000U, 0x3000U);
    const auto changed = std::array { std::byte { 0xee } };
    {
        const TaskVmEvents::Scope child_actor { child_events.get() };
        assert(GuestCopyWindow { *child }.write(0x1ff0U, changed));
    }
    assert(memory.read8(0x1ff0U) == 1U);
    assert(child->read8(0x1ff0U) == 0xeeU);
    assert(child_events->snapshot().cow_faults != 0U);
    assert(memory.range_write_generation(0x1000U, 0x3000U) == parent_generation);

    const std::filesystem::path fixture { "build/validation/guest-copy-window-pages" };
    std::filesystem::create_directories(fixture);
    const auto path = fixture / "pages.bin";
    std::array<std::byte, AddressSpace::page_size * 2U> file_bytes;
    for (std::size_t i = 0; i < file_bytes.size(); ++i)
        file_bytes[i] = static_cast<std::byte>(i & 0xffU);
    {
        std::ofstream file { path, std::ios::binary };
        file.write(reinterpret_cast<const char*>(file_bytes.data()), file_bytes.size());
        assert(file.good());
    }
    const auto resident = memory.resident_page_count();
    assert(memory.map_file(0x9000U, file_bytes.size(), read_write, path, 0));
    assert(memory.resident_page_count() == resident);
    std::array<std::byte, 32> file_copy { };
    assert(GuestCopyWindow { memory }.read(0x9ff0U, file_copy));
    assert(std::equal(file_copy.begin(), file_copy.end(), file_bytes.begin() + 0xff0U));
    assert(memory.resident_page_count() == resident + 2U);
    assert(GuestCopyWindow { memory }.write(0x9ff0U, changed));
    {
        std::ifstream file { path, std::ios::binary };
        file.seekg(0xff0U);
        assert(file.get() == 0xf0);
    }

    assert(memory.write32(0x2ffcU, 0U));
    assert(memory.write32(0x3000U, 77U));
    assert(memory.write32(0x3004U, 0x1000U));
    assert(memory.write32(0x3008U, 8U));
    std::vector<GuestReadVector> vectors;
    std::uint64_t residual = 0;
    assert(GuestReadBuffer::import(memory, 0x2ffcU, 2U,
        DarwinGeneration::Ios6, vectors, residual) == 0U);
    assert(vectors.size() == 2U && vectors[0].length == 77U);
    assert(vectors[1].address == 0x1000U && residual == 8U);
    std::vector<GuestReadVector> invalid_vectors;
    assert(!read_guest_iovec_array(memory, 0x3ffcU, 2U, invalid_vectors));
    assert(invalid_vectors.empty());

    using namespace darwin::kqueue;
    assert(memory.write32(0x2ff0U, 0x2ff0U));
    assert(memory.write32(0x2ff4U, 8U));
    assert(memory.write32(0x1100U, 0x4000U));
    assert(memory.write32(0x1104U, 0x80U));
    assert(memory.write32(0x1108U, 0x2ff0U));
    assert(memory.write32(0x110cU, 1U));
    assert(memory.write32(0x1110U, 0x5000U));
    assert(memory.write32(0x1114U, 0U));
    assert(memory.write32(0x1118U, 0U));
    assert(memory.write32(0x111cU, 0U));
    GuestReceiveMessage receive_message;
    assert(receive_message.import(memory, 0x1100U, 0x40U,
        DarwinGeneration::Ios6, 4096U) == 0U);
    assert(receive_message.vectors().size() == 1U);
    assert(receive_message.vectors().front().address == 0x2ff0U);
    assert(receive_message.vectors().front().length == 8U);
    assert(receive_message.finish(memory, 0U, 0x20U));
    assert(memory.read32(0x1100U) == 0x4000U);
    assert(memory.read32(0x1108U) == 0x2ff0U);
    assert(memory.read32(0x110cU) == 1U);
    assert(memory.read32(0x1118U) == 0x60U);
    assert(memory.read32(0x111cU) == 0U);
    AddressSpace read_only_message;
    assert(read_only_message.map(0x1000U, AddressSpace::page_size, read_write));
    for (std::uint32_t offset = 0; offset < darwin::socket::arm32_message::size;
         offset += sizeof(std::uint32_t))
        assert(read_only_message.write32(0x1000U + offset, 0U));
    GuestReceiveMessage read_only_receive;
    assert(read_only_receive.import(read_only_message, 0x1000U, 0U,
        DarwinGeneration::Ios6, 4096U) == 40U);
    // A full recvmsg header requires a nonzero iovec count; import that
    // iovec then revoke header write access before the deferred copyout.
    assert(read_only_message.write32(0x100cU, 1U));
    assert(read_only_message.write32(0x1008U, 0x1100U));
    assert(read_only_message.write32(0x1100U, 0x1200U));
    assert(read_only_message.write32(0x1104U, 8U));
    assert(read_only_receive.import(read_only_message, 0x1000U, 0U,
        DarwinGeneration::Ios6, 4096U) == 0U);
    assert(read_only_message.protect(0x1000U, AddressSpace::page_size,
        MemoryPermission::Read));
    assert(!read_only_receive.finish(read_only_message, 0U, 0U));
    using namespace darwin::kqueue;
    const KeventValue value { 0x12345678U, filter_user,
        event_add | event_clear, user_note_trigger, -7,
        0xabcdef01U, { 0x1122334455667788ULL, 0x8877665544332211ULL },
        0x00150000U };
    for (const auto format :
        { WireFormat::Legacy32, WireFormat::Extended64, WireFormat::QualityOfService }) {
        const KeventWireFormat wire { format };
        const std::array values { value, value, value };
        assert(wire.write_array(memory, 0x1ff8U, values));
        const auto decoded = wire.read_array(memory, 0x1ff8U, values.size());
        assert(decoded && decoded->size() == values.size());
        for (const auto& event : *decoded) {
            assert(event.ident == value.ident && event.filter == value.filter);
            assert(event.flags == value.flags && event.filter_flags == value.filter_flags);
            assert(event.data == value.data && event.user_data == value.user_data);
            if (format != WireFormat::Legacy32)
                assert(event.extension == value.extension);
            if (format == WireFormat::QualityOfService)
                assert(event.qos == value.qos);
        }
        if (format == WireFormat::QualityOfService) {
            assert(memory.read32(0x1ff8U + 28U) == 0U);
            assert(memory.read64(0x1ff8U + 56U) == 0U);
            assert(memory.read64(0x1ff8U + 64U) == 0U);
        }
        assert(!wire.write(memory, 0x5000U, value));
        const auto one = std::array { value };
        assert(!wire.write_array(memory, 0x5000U, one));
        assert(!wire.read_array(memory, 0x3ffcU, 2U));
    }
    // Stat copyout is a user write: it must neither bypass read-only
    // mappings nor mutate the parent of a forked writable mapping.
    std::ostringstream trace;
    Output output { trace };
    CompatibilityKernel kernel { memory, output, fixture,
        DeviceModel::default_model(), true, {},
        resolve_darwin_configuration(fixture, "10A405") };
    assert(!kernel.write_guest_stat(0x5000U, path, true));
    assert(!kernel.write_guest_stat64(0x5000U, path, true));
    assert(!kernel.write_guest_device_stat(0x5000U, 1U, true));
    assert(!kernel.write_guest_device_stat64(0x5000U, 1U, true));
    assert(!kernel.write_guest_kqueue_stat(0x5000U, 0U, false));
    assert(!kernel.write_guest_kqueue_stat(0x5000U, 0U, true));
    assert(memory.read32(0x5000U) == 0U);
    assert(memory.inherit(0x1000U, AddressSpace::page_size,
        VmInheritance::Copy));
    auto stat_child = memory.clone();
    assert(stat_child);
    assert(kernel.write_guest_stat(0x1000U, path, true));
    assert(kernel.write_guest_stat64(0x1000U, path, true));
    assert(stat_child->read32(0x1000U) == 0U);
    std::filesystem::remove_all(fixture);
}
