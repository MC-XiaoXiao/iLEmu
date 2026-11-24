// SPDX-License-Identifier: MPL-2.0
#include "cpu64_memory.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <span>
#include <string_view>
#include <thread>

namespace {
using namespace ilemu;

constexpr auto page_size = AddressSpace64::page_size;
constexpr auto read_only = MemoryPermission::Read;
constexpr auto writable = read_only | MemoryPermission::Write;
constexpr auto verified_executable = read_only | MemoryPermission::Execute;
constexpr std::uint64_t base = 0x1'0020'0000;

void require(bool condition, std::string_view explanation)
{
    if (!condition) {
        std::cerr << explanation << '\n';
        std::exit(EXIT_FAILURE);
    }
}

std::uint64_t read_word(Cpu64Memory& memory, std::uint64_t address)
{
    std::uint64_t word {};
    require(memory.read(address, std::as_writable_bytes(std::span { &word, 1 }), read_only),
        "callback read failed");
    return word;
}

void write_word(Cpu64Memory& memory, std::uint64_t address, std::uint64_t word)
{
    require(memory.write(address, std::as_bytes(std::span { &word, 1 })),
        "callback write failed");
}

void check_private_pages()
{
    AddressSpace64 space;
    require(space.map(base, 2 * page_size, writable), "map private pages");
    require(space.write64(base, 15), "populate private page");
    auto sibling = space.clone();

    Cpu64Memory memory { space };
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 15, "read COW page before write");
        const auto index = base / page_size;
        if (memory.write_table())
            require(memory.write_table()[index] == nullptr, "read must not publish write access");
        require(read_word(memory, base) == 15, "read cached COW page");
        write_word(memory, base, 21);
        require(read_word(memory, base) == 21, "cached node must observe COW replacement");
        if (memory.read_table()) {
            const auto* entry = memory.read_table()[index];
            require(entry, "private page must publish read access");
            auto address = reinterpret_cast<std::uintptr_t>(entry);
            if constexpr (Cpu64Memory::absolute_offset_page_table)
                address += static_cast<std::uintptr_t>(base);
            const auto* mapped = reinterpret_cast<const std::byte*>(address);
            require(*mapped == std::byte { 21 },
                "direct read table must also observe COW replacement");
        }
        require(read_word(memory, base + page_size) == 0, "read demand-zero page");
        write_word(memory, base + page_size, 34);
        require(read_word(memory, base + page_size) == 34, "newly allocated page must be visible");
        std::array<std::byte, 8> split {};
        require(memory.read(base + page_size - 4, split, read_only) && split[4] == std::byte { 34 },
            "split read must transfer both pages");
    }
    require(sibling->read64(base) == 15, "local write must preserve sibling backing");
    require(space.protect(base + page_size, page_size, MemoryPermission::None),
        "revoke page permission");
    {
        const Cpu64Memory::Slice slice { memory };
        std::array<std::byte, 8> output {};
        output.fill(std::byte { 0xaa });
        require(!memory.read(base + page_size, output, read_only),
            "cached page must not survive permission change");
        require(!memory.read(base + page_size - 4, output, read_only),
            "split read must check both pages");
        require(output.front() == std::byte { 0xaa }, "failed split read mutated output");
    }
    require(space.unmap(base, 2 * page_size), "unmap cached pages");
    require(space.map(base, page_size, verified_executable), "remap old address");
    require(space.map(base + page_size, page_size, MemoryPermission::Execute),
        "map execute-only page");
    constexpr std::uint32_t instruction = 0xd503201fU;
    require(space.copy_in(base, std::as_bytes(std::span { &instruction, 1 })), "load new instruction");
    require(space.copy_in(base + page_size, std::as_bytes(std::span { &instruction, 1 })),
        "load execute-only instruction");
    space.require_verified_execution(true);
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == instruction, "remap must be visible");
        require(!memory.read_code(base), "cached readable page cannot grant execution");
    }
    require(space.mark_verified_code(base, sizeof(instruction)), "verify new instruction");
    require(space.mark_verified_code(base + page_size, sizeof(instruction)),
        "verify execute-only instruction");
    {
        const Cpu64Memory::Slice slice { memory };
        require(memory.read_code(base) == instruction, "read verified instruction");
        require(!memory.read_code(base + sizeof(instruction)), "verify each instruction range");
        require(memory.read_code(base + page_size) == instruction, "fetch execute-only instruction");
        std::array<std::byte, 4> output {};
        require(!memory.read(base + page_size, output, read_only),
            "instruction fetch must not grant read access");
    }
}

void check_vfork_page_replacement()
{
    AddressSpace64 parent;
    require(parent.map(base, page_size, writable), "map shared vfork address");
    require(parent.write64(base, 11), "populate the original vfork page");
    auto child = parent.borrow_for_vfork();
    Cpu64Memory memory { parent };
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 11, "warm the parent's resident lookup");
    }

    require(child->unmap(base, page_size), "unmap from the vfork child");
    require(child->map(base + page_size, page_size, writable), "map an adjacent page");
    require(child->write64(base + page_size, 19), "populate the adjacent page");
    require(child->map(base, page_size, writable), "replace the original vfork mapping");
    require(child->write64(base, 37), "populate the replacement page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 37, "parent reads the replacement page");
        require(read_word(memory, base + page_size) == 19, "adjacent mapping stays distinct");
    }
}

void check_exclusive_writes()
{
    AddressSpace64 space;
    require(space.map(base, 3 * page_size, writable), "map exclusive pages");
    require(space.write64(base, 15), "populate first exclusive page");
    auto sibling = space.clone();
    Cpu64Memory memory { space };
    const auto exchange = [&](std::uint64_t address, std::uint64_t expected,
                              std::uint64_t desired) {
        return memory.write_exclusive(address, std::as_bytes(std::span { &expected, 1 }),
            std::as_bytes(std::span { &desired, 1 }));
    };
    const auto boundary = base + 2 * page_size - 4;
    const std::array<std::byte, 8> zero {};
    std::array<std::byte, 8> desired {};
    desired.fill(std::byte { 0x72 });

    {
        const Cpu64Memory::Slice slice { memory };
        require(read_word(memory, base) == 15, "cache exclusive COW page");
        require(!exchange(base, 14, 29), "reject mismatched exclusive write");
        require(read_word(memory, base) == 15, "mismatched exclusive write preserves bytes");
        require(exchange(base, 15, 29), "update exclusive COW page");
        require(read_word(memory, base) == 29, "cached page observes exclusive COW replacement");

        const auto before = space.task_vm_events().snapshot();
        if (memory.write_table()) {
            const auto index = base / page_size;
            require(memory.write_table()[index] &&
                    memory.write_table()[index] == memory.read_table()[index],
                "private exclusive write must publish matching read and write entries");
        }
        {
            const TaskVmEvents::Scope events { &space.task_vm_events() };
            require(!exchange(base, 15, 33), "reject mismatch after exclusive page publication");
            require(read_word(memory, base) == 29, "hot exclusive mismatch must preserve bytes");
            require(exchange(base, 29, 33), "write using a previously published exclusive page");
        }
        require(read_word(memory, base) == 33, "hot exclusive write must update bytes");
        const auto after = space.task_vm_events().snapshot();
        require(before.faults == after.faults && before.pageins == after.pageins &&
                before.cow_faults == after.cow_faults,
            "resident private exclusive writes must not charge VM faults");

        const auto demand_zero = base + page_size;
        require(!exchange(demand_zero, 1, 41), "reject mismatched demand-zero write");
        require(exchange(demand_zero, 0, 41), "allocate a page on a matching demand-zero write");
        require(read_word(memory, demand_zero) == 41, "read allocated exclusive page");

        auto expected = zero;
        expected.back() = std::byte { 1 };
        require(!memory.write_exclusive(boundary, expected, desired),
            "reject a split write when its second page mismatches");
        std::array<std::byte, 8> actual {};
        require(memory.read(boundary, actual, read_only) && actual == zero,
            "rejected split write preserves both pages");
        require(memory.write_exclusive(boundary, zero, desired), "write across a page boundary");
        require(memory.read(boundary, actual, read_only) && actual == desired,
            "matching split write updates both pages");
    }
    require(sibling->read64(base) == 15, "exclusive COW preserves the sibling page");
    if (memory.write_table()) {
        const auto index = base / page_size;
        require(!memory.write_table()[index] && !memory.read_table()[index],
            "ending a slice must retire both exclusive page entries");
    }
    require(space.protect(base, page_size, read_only),
        "revoke permission on the formerly published exclusive page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!exchange(base, 33, 44), "reject exclusive write after permission revocation");
        require(read_word(memory, base) == 33, "denied exclusive write must preserve bytes");
    }
    require(space.protect(base + 2 * page_size, page_size, read_only),
        "revoke write permission on the second page");
    {
        const Cpu64Memory::Slice slice { memory };
        require(!memory.write_exclusive(boundary, desired, zero),
            "reject a split write when its second page is read-only");
        std::array<std::byte, 8> actual {};
        require(memory.read(boundary, actual, read_only) && actual == desired,
            "denied split write preserves both pages");
    }
}

void check_file_backed_pages()
{
    const auto close_file = [](std::FILE* file) { std::fclose(file); };
    const std::unique_ptr<std::FILE, decltype(close_file)> file { std::tmpfile(), close_file };
    require(file != nullptr, "open a temporary file mapping source");
    std::array<std::byte, page_size> contents {};
    contents[0] = std::byte { 42 };
    require(std::fwrite(contents.data(), 1, contents.size(), file.get()) == contents.size() &&
            std::fflush(file.get()) == 0,
        "populate file mapping source");

    AddressSpace64 space;
    AddressSpace64 reader;
    require(space.map_file(base, page_size, writable, "arm64-memory-callbacks", 0,
                AddressSpace64::MappingMode::Exclusive, fileno(file.get())),
        "map a demand-paged file");
    require(reader.map_file(base, page_size, read_only, "arm64-memory-callbacks", 0,
                AddressSpace64::MappingMode::Exclusive, fileno(file.get())),
        "map a second view of the file");
    Cpu64Memory memory { space };
    const Cpu64Memory::Slice slice { memory };
    require(read_word(memory, base) == 42 && read_word(memory, base) == 42,
        "materialize and reread file data");
    require(reader.read64(base) == 42, "fault the second file view");
    write_word(memory, base, 43);
    require(read_word(memory, base) == 43 && reader.read64(base) == 42,
        "cached file page must observe local detach and preserve other views");
}

void check_external_aliases()
{
    AddressSpace64 space;
    AddressSpace64 alias;
    require(space.map(base, page_size, writable), "map external page");
    require(space.write64(base, 17), "populate external page");
    const auto backings = space.share_pages(base, page_size);
    require(backings && alias.map_page_backings(base, *backings, writable),
        "map external writer");
    Cpu64Memory memory { space };
    const Cpu64Memory::Slice slice { memory };
    require(read_word(memory, base) == 17, "read exported page");
    if (memory.read_table())
        require(memory.read_table()[base / page_size] == nullptr,
            "exported page must stay on synchronized callbacks");

    std::thread writer { [&] { require(alias.write64(base, 29), "write through external alias"); } };
    writer.join();
    require(read_word(memory, base) == 29, "cached page must observe external writes");
    const std::uint64_t expected = 29;
    const std::uint64_t desired = 31;
    require(memory.write_exclusive(base, std::as_bytes(std::span { &expected, 1 }),
                std::as_bytes(std::span { &desired, 1 })) && alias.read64(base) == desired,
        "exclusive write updates the externally writable backing");
}

void check_fork_shared_pages()
{
    AddressSpace64 space;
    require(space.map(base, page_size, writable), "map inheritable page");
    require(space.write64(base, 81), "populate inheritable page");
    require(space.inherit(base, page_size, VmInheritance::Share), "enable shared inheritance");
    const auto sibling = space.clone();
    Cpu64Memory memory { space };
    const Cpu64Memory::Slice slice { memory };
    require(read_word(memory, base) == 81, "read fork-shared page");
    if (memory.read_table())
        require(memory.read_table()[base / page_size] == nullptr,
            "fork-family resident page must stay on synchronized callbacks");
    const bool updated = sibling->write64(base, 82);
    require(updated && read_word(memory, base) == 82, "read updated fork-family page");
}

void run_benchmark()
{
    constexpr std::size_t resident_pages = 8192;
    constexpr std::size_t hot_pages = 32;
    constexpr std::size_t slices = 6000;
    AddressSpace64 reader;
    AddressSpace64 writer;
    require(reader.map(base, resident_pages * page_size, writable), "map benchmark range");
    for (std::size_t page = 0; page < resident_pages; ++page)
        require(reader.write64(base + page * page_size, page + 1), "populate benchmark page");

    Cpu64Memory memory { reader };
    const auto measure_reads = [&](std::string_view kind, unsigned repetitions) {
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t checksum = 0;
        for (std::size_t slice_index = 0; slice_index < slices; ++slice_index) {
            const Cpu64Memory::Slice slice { memory };
            for (std::size_t visit = 0; visit < hot_pages * repetitions; ++visit) {
                const auto hot = (visit * 13 + slice_index * 5) % hot_pages;
                checksum += read_word(memory, base + hot * 257 * page_size);
            }
        }
        const auto reads = slices * hot_pages * repetitions;
        const auto elapsed = std::chrono::duration<double, std::nano>(
            std::chrono::steady_clock::now() - start).count();
        const auto expected = (hot_pages * (hot_pages - 1) / 2 * 257 + hot_pages) *
            slices * repetitions;
        require(checksum == expected, "benchmark checksum");
        std::cout << kind << ", " << repetitions << " reads/page/slice, "
                  << elapsed / static_cast<double>(reads) << " ns/read, "
                  << reads << " reads\n";
    };

    // Direct reads normally leave the callback once their PTE is installed.
    measure_reads("private first callback", 1);
    for (std::size_t hot = 0; hot < hot_pages; ++hot) {
        const auto address = base + hot * 257 * page_size;
        const auto backing = reader.share_pages(address, page_size);
        require(backing && writer.map_page_backings(address, *backing, writable),
            "set up benchmark callback-only backing");
    }
    for (const auto repetitions : { 1U, 4U, 16U })
        measure_reads("external callback", repetitions);

    AddressSpace64 cow;
    require(cow.map(base, resident_pages * page_size, writable), "map benchmark COW pages");
    for (std::size_t page = 0; page < resident_pages; ++page)
        require(cow.write64(base + page * page_size, page), "populate COW benchmark page");
    const auto original = cow.clone();
    Cpu64Memory cow_memory { cow };
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t first = 0; first < resident_pages; first += hot_pages) {
        const Cpu64Memory::Slice slice { cow_memory };
        for (std::size_t page = first; page < first + hot_pages; ++page) {
            const auto address = base + page * page_size;
            require(read_word(cow_memory, address) == page, "read shared COW backing");
            write_word(cow_memory, address, page + 1);
            require(read_word(cow_memory, address) == page + 1, "read detached backing");
        }
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(
        std::chrono::steady_clock::now() - start).count();
    require(original->read64(base) == 0, "COW benchmark source changed");
    std::cout << "local COW read/write/read, " << elapsed / resident_pages
              << " ns/page, " << resident_pages << " pages\n";
}

} // namespace

int main(int argc, char** argv)
{
    check_private_pages();
    check_vfork_page_replacement();
    check_exclusive_writes();
    check_file_backed_pages();
    check_external_aliases();
    check_fork_shared_pages();
    std::cout << "ARM64 memory callback checks passed\n";
    if (argc > 1 && std::string_view { argv[1] } == "--benchmark")
        run_benchmark();
}
