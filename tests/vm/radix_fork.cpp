// SPDX-License-Identifier: MPL-2.0
#include "foundation/address_space.hpp"
#include "foundation/file_page_cache.hpp"
#include "foundation/performance.hpp"
#include <array>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>

int main()
{
    using namespace ilemu;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
    performance_counters().reset(true);
    {
        constexpr std::uint32_t first = 0x003c0000U;
        constexpr std::uint32_t page_count = 128U;
        AddressSpace original;
        original.set_parallel_access(false);
        assert(original.map(first, page_count * AddressSpace::page_size, rw));
        assert(original.map(0x800000U, AddressSpace::page_size, rw));
        for (std::uint32_t page = 0U; page < page_count; ++page)
            assert(original.write32(first + page * AddressSpace::page_size, page));
        auto** original_reads = original.jit_read_page_table();
        const auto before = address_space_write_stats().copy_on_write_detaches;
        auto first_child = original.clone();
        auto second_child = original.clone();
        assert(first_child && second_child);
        auto** first_reads = first_child->jit_read_page_table();
        auto** second_reads = second_child->jit_read_page_table();
        assert(original.resident_page_count() == page_count);
        assert(first_child->resident_page_count() == page_count);
        assert(second_child->resident_page_count() == page_count);
        for (std::uint32_t page = 0U; page < page_count; ++page) {
            const auto address = first + page * AddressSpace::page_size;
            const auto index = address / AddressSpace::page_size;
            assert(first_child->read32(address) == page);
            assert(second_child->read32(address) == page);
            assert(original_reads[index]);
            assert(first_reads[index] == original_reads[index]);
            assert(second_reads[index] == original_reads[index]);
        }
        assert(first_child->read32(0x800000U) == 0U);
        assert(first_child->resident_page_count() == page_count);
        assert(address_space_write_stats().copy_on_write_detaches == before);
        const auto reservation = first_child->load_exclusive(first, 4U);
        assert(reservation && reservation->value == 0U);
        first_child->retire_exclusive(first, *reservation);
        assert(address_space_write_stats().copy_on_write_detaches == before);
        assert(!first_child->compare_exchange32(first, 1U, 1000U));
        assert(address_space_write_stats().copy_on_write_detaches == before);
        assert(first_child->write32(first, 1000U));
        assert(original.read32(first) == 0U && second_child->read32(first) == 0U);
        assert(first_reads[first / AddressSpace::page_size] !=
            original_reads[first / AddressSpace::page_size]);
        assert(first_reads[first / AddressSpace::page_size + 1U] ==
            original_reads[first / AddressSpace::page_size + 1U]);
        assert(address_space_write_stats().copy_on_write_detaches == before + 1U);
        assert(first_child->write32(first, 1001U));
        assert(address_space_write_stats().copy_on_write_detaches == before + 1U);
        assert(original.write32(first + AddressSpace::page_size, 1002U));
        assert(first_child->read32(first + AddressSpace::page_size) == 1U);
        assert(second_child->read32(first + AddressSpace::page_size) == 1U);
        assert(address_space_write_stats().copy_on_write_detaches == before + 2U);
        assert(first_child->write32(0x800000U, 1003U));
        assert(original.read32(0x800000U) == 0U);
        assert(first_child->resident_page_count() == page_count + 1U);
        assert(address_space_write_stats().copy_on_write_detaches == before + 2U);
    }
    {
        AddressSpace original;
        original.set_parallel_access(false);
        constexpr std::uint32_t address = 0x3000U;
        assert(original.map(address, AddressSpace::page_size, rw));
        assert(original.write32(address, 17U));
        auto** reads = original.jit_read_page_table();
        const auto index = address / AddressSpace::page_size;
        const auto published = reinterpret_cast<std::uintptr_t>(reads[index]);
        auto child = original.clone();
        assert(child && child->write32(address, 25U));
        // The remaining private mapping keeps the published page immutable.
        // Its host copy does not charge a guest COW fault for a second owner.
        TaskVmEvents events;
        const TaskVmEvents::Scope actor { &events };
        assert(original.write32(address, 31U));
        assert(reinterpret_cast<std::uintptr_t>(reads[index]) != published);
        assert(events.snapshot().cow_faults == 0);
        assert(original.read32(address) == 31U && child->read32(address) == 25U);
        const auto detached = reads[index];
        assert(original.write32(address, 33U) && reads[index] == detached);
    }
    AddressSpace parent;
    parent.set_parallel_access(false);
    assert(parent.map(0x1000U, 0x4000U, rw));
    assert(parent.map(0xfffff000U, 0x1000U, rw));
    assert(parent.write32(0x1000U, 11U));
    assert(parent.write32(0x2000U, 22U));
    assert(parent.write32(0x3000U, 33U));
    assert(parent.write32(0xfffffffCU, 44U));
    assert(parent.inherit(0x2000U, 0x1000U, VmInheritance::Share));
    assert(parent.inherit(0x3000U, 0x1000U, VmInheritance::None));
    auto** writes = parent.jit_write_page_table();
    auto** reads = parent.jit_read_page_table();
    const auto read_pointer = reads[1U];
    assert(writes[1U] && writes[2U]);
    auto child = parent.clone();
    assert(child && writes[1U] == nullptr && writes[2U] != nullptr);
    assert(reads[1U] == read_pointer);
    assert(child->resident_page_count() == 3U && !child->read32(0x3000U));
    assert(child->read32(0x1000U) == 11U && child->read32(0x4000U) == 0U);
    assert(child->write32(0x1000U, 111U) && parent.read32(0x1000U) == 11U);
    assert(parent.write32(0xfffffffCU, 444U) && child->read32(0xfffffffCU) == 44U);
    assert(child->write32(0x2000U, 222U) && parent.read32(0x2000U) == 222U);
    assert(child->protect(0x1000U, 0x1000U, MemoryPermission::Read));
    assert(!child->write32(0x1000U, 0U) && parent.write32(0x1000U, 12U));
    assert(child->unmap(0x2000U, 0x1000U) && parent.read32(0x2000U) == 222U);
    auto grandchild = child->clone();
    assert(grandchild && grandchild->read32(0x1000U) == 111U);

    // Copy inheritance of a genuinely shared object must resist writes from
    // every live alias, including an alias outside the cloning address space.
    AddressSpace shared, alias;
    shared.set_parallel_access(false);
    alias.set_parallel_access(false);
    assert(shared.map(0x1000U, 0x1000U, rw));
    assert(shared.write32(0x1000U, 7U));
    const auto pages = shared.share_pages(0x1000U, 0x1000U);
    assert(pages && alias.map_page_backings(0x1000U, 0x1000U, rw, *pages,
        AddressSpace::PageMappingMode::Shared));
    assert(shared.map_page_backings(0x2000U, 0x1000U, rw, *pages,
        AddressSpace::PageMappingMode::Shared));
    auto** shared_reads = shared.jit_read_page_table();
    auto** alias_reads = alias.jit_read_page_table();
    auto** alias_writes = alias.jit_write_page_table();
    assert(shared_reads[1U] && alias_reads[1U] && alias_writes[1U]);
    const auto shared_before = address_space_write_stats().copy_on_write_detaches;
    auto snapshot = shared.clone();
    assert(snapshot && snapshot->shared_page_count() == 2U);
    assert(address_space_write_stats().copy_on_write_detaches == shared_before);
    assert(!shared_reads[1U] && !shared_reads[2U]);
    alias.synchronize_shared_write_tracking();
    assert(!alias_reads[1U] && !alias_writes[1U]);
    assert(snapshot && alias.write32(0x1000U, 8U));
    assert(address_space_write_stats().copy_on_write_detaches == shared_before + 1U);
    assert(shared.read32(0x1000U) == 8U && snapshot->read32(0x1000U) == 7U);
    assert(snapshot->exchange32(0x1000U, 9U) == 7U && alias.read32(0x1000U) == 8U);
    assert(snapshot->read32(0x2000U) == 9U && shared.read32(0x2000U) == 8U);
    assert(address_space_write_stats().copy_on_write_detaches == shared_before + 1U);
    auto next_snapshot = snapshot->clone();
    assert(next_snapshot && address_space_write_stats().copy_on_write_detaches == shared_before + 1U);
    assert(next_snapshot->write32(0x2000U, 10U));
    assert(next_snapshot->read32(0x1000U) == 10U && snapshot->read32(0x1000U) == 9U);
    assert(address_space_write_stats().copy_on_write_detaches == shared_before + 2U);
    AddressSpace mapped_copy;
    const auto mapped_before = address_space_write_stats().copy_on_write_detaches;
    assert(mapped_copy.map_page_backings(0x1000U, 0x1000U, rw, *pages,
        AddressSpace::PageMappingMode::CopyOnWrite));
    assert(address_space_write_stats().copy_on_write_detaches == mapped_before);
    assert(alias.write32(0x1000U, 11U));
    assert(mapped_copy.read32(0x1000U) == 8U && shared.read32(0x1000U) == 11U);
    assert(mapped_copy.write32(0x1000U, 12U) && alias.read32(0x1000U) == 11U);

    // VM_PROT_COPY must stop identifying a private shadow as the live vnode.
    const auto fixture = std::filesystem::path {"build/validation/radix-fork-file"};
    std::filesystem::create_directories(fixture.parent_path());
    std::array<char, 0x2000U> zeros {};
    { std::ofstream file {fixture, std::ios::binary}; file.write(zeros.data(), zeros.size()); }
    {
        AddressSpace private_parent;
        private_parent.set_parallel_access(false);
        assert(private_parent.map_file(0x1000U, zeros.size(), rw, fixture, 0U));
        assert(private_parent.resident_page_count() == 0U);
        auto lazy_child = private_parent.clone();
        assert(lazy_child && lazy_child->resident_page_count() == 0U);
        assert(private_parent.resident_page_count() == 0U);
        assert(private_parent.read32(0x1000U) == 0U);
        const auto before = address_space_write_stats().copy_on_write_detaches;
        auto private_child = private_parent.clone();
        assert(private_child && private_child->resident_page_count() == 1U);
        auto** parent_reads = private_parent.jit_read_page_table();
        auto** child_reads = private_child->jit_read_page_table();
        assert(parent_reads[1U] && parent_reads[1U] == child_reads[1U]);
        assert(address_space_write_stats().copy_on_write_detaches == before);
        assert(private_child->write32(0x1000U, 91U));
        assert(private_parent.read32(0x1000U) == 0U);
        assert(lazy_child->read32(0x1000U) == 0U);
        assert(private_parent.write32(0x1000U, 92U));
        assert(private_child->read32(0x1000U) == 91U);
        assert(lazy_child->read32(0x1000U) == 0U);
        assert(private_child->read32(0x2000U) == 0U);
        assert(private_parent.resident_page_count() == 1U);
        assert(private_child->resident_page_count() == 2U);
        assert(address_space_write_stats().copy_on_write_detaches == before + 2U);
        std::ifstream file {fixture, std::ios::binary};
        assert(file.get() == 0);
    }
    auto cache = std::make_shared<FilePageCache>();
    const auto backing = cache->open_mapping(fixture, 0U, 0x2000U);
    assert(backing);
    AddressSpace file_parent, file_alias;
    assert(file_parent.map_file_backing(0x1000U, 0x2000U, rw, *backing, cache,
        AddressSpace::PageMappingMode::SharedFile));
    // The same file mapping crosses two VM regions with copy inheritance.
    assert(file_parent.protect(0x2000U, 0x1000U, MemoryPermission::Read));
    assert(file_alias.map_file_backing(0x1000U, 0x2000U, rw, *backing, cache,
        AddressSpace::PageMappingMode::SharedFile));
    assert(file_parent.resident_page_count() == 0U);
    const auto file_before = address_space_write_stats().copy_on_write_detaches;
    auto file_child = file_parent.clone();
    assert(address_space_write_stats().copy_on_write_detaches == file_before);
    const auto descriptor = ::open(fixture.c_str(), O_RDWR);
    assert(descriptor >= 0);
    const std::array descriptor_bytes { std::byte { 41 }, std::byte { }, std::byte { }, std::byte { } };
    assert(::pwrite(descriptor, descriptor_bytes.data(), descriptor_bytes.size(), 0) == 4);
    assert(cache->reflect_descriptor_write(descriptor, 0U, descriptor_bytes) == 1U);
    assert(file_parent.read32(0x1000U) == 41U && file_child->read32(0x1000U) == 0U);
    assert(file_alias.read32(0x1000U) == 41U);
    assert(address_space_write_stats().copy_on_write_detaches == file_before + 1U);
    assert(::close(descriptor) == 0);
    assert(file_child && file_alias.write32(0x1000U, 42U));
    assert(file_parent.read32(0x1000U) == 42U && file_child->read32(0x1000U) == 0U);
    assert(file_parent.protect_with_result(0x1000U, 0x1000U, rw, false, true).succeeded);
    assert(file_alias.write32(0x1000U, 44U));
    assert(file_parent.read32(0x1000U) == 42U && file_alias.read32(0x1000U) == 44U);
    assert(file_parent.shared_memory_identity(0x1000U) !=
        file_alias.shared_memory_identity(0x1000U));
    assert(file_parent.write32(0x1000U, 43U) && file_alias.read32(0x1000U) == 44U);
    assert(file_alias.write32(0x2000U, 45U));
    assert(file_parent.read32(0x2000U) == 45U && file_child->read32(0x2000U) == 0U);
    file_parent.clear(); file_alias.clear(); file_child->clear();
    std::filesystem::remove(fixture);
}
