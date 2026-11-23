// SPDX-License-Identifier: MPL-2.0
#include "foundation/address_space64.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/content_identity.hpp"
#include "kernel/arm64_shared_region.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <unistd.h>

using namespace ilemu;

int main()
{
    constexpr auto page = AddressSpace64::page_size;
    constexpr std::uint64_t base = 0x1'8000'0000;
    constexpr std::uint64_t records = 0x30000;
    constexpr auto read = MemoryPermission::Read;
    constexpr auto write = MemoryPermission::Write;
    constexpr auto execute = MemoryPermission::Execute;

    auto path = (std::filesystem::temp_directory_path() / "ilemu-dyld-XXXXXX").string();
    const int fd = mkstemp(path.data());
    assert(fd >= 0);
    std::array<std::uint32_t, 2 * page / sizeof(std::uint32_t)> words {};
    words[0] = 17;
    words[page / sizeof(std::uint32_t)] = 31;
    const auto bytes = std::as_bytes(std::span { words });
    assert(::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    const auto generation = file_descriptor_generation(fd);
    assert(generation);
    const auto view = ImmutableFileView::open(path, *generation, sha256(bytes), bytes.size());
    assert(view);
    const auto code = std::make_shared<const GuestVerifiedCodeFile>(
        GuestVerifiedCodeFile { view, 0, page });
    struct Mapping {
        std::uint64_t address, size, offset;
        std::uint32_t maximum, initial;
    };
    // The RO alias deliberately covers the very same file bytes as RX.
    const std::array<Mapping, 3> ranges {{
        { base, page, 0, 5, 5 },
        { base + page, page, 0, 5, 1 },
        { base + 2 * page, page, page, 3, 3 },
    }};
    AddressSpace64 first, second;
    const std::array<const AddressSpace64*, 2> spaces { &first, &second };
    for (auto* space : { &first, &second }) {
        space->require_verified_execution(true);
        assert(space->map(records, page, read | write));
        assert(space->write(records, std::as_bytes(std::span { ranges })));
        Arm64SharedRegion region { *space };
        assert(region.map(path, ranges.size(), records, 0, 0, 0, fd, code) == 0);
        assert(space->read32(base, execute) == 17);
        assert(space->read32(base + page) == 17);
        assert(space->read32(base + 2 * page) == 31);
        assert(!space->verified_code(base + page, 4));
        assert(!space->protect(base + page, page, read | execute));
    }
    // Two private records pages plus three physical cache pages.
    assert(AddressSpace64::resident_page_count(spaces) == 5);
    const std::uint32_t replacement = 71;
    assert(pwrite(fd, &replacement, sizeof(replacement), page) ==
        static_cast<ssize_t>(sizeof(replacement)));
    assert(first.read32(base + 2 * page) == 31);
    assert(first.write32(base + 2 * page, 89));
    assert(second.read32(base + 2 * page) == 31);
    assert(AddressSpace64::resident_page_count(spaces) == 6);

    // A newly opened mapping sees the descriptor's current generation.
    AddressSpace64 current;
    assert(current.map(records, page, read | write));
    assert(current.write(records, std::as_bytes(std::span { ranges }.last(1))));
    Arm64SharedRegion region { current };
    assert(region.map(path, 1, records, 0, 0, 0, fd, code) == 0);
    assert(current.read32(base + 2 * page) == replacement);
    assert(close(fd) == 0);
    assert(unlink(path.c_str()) == 0);
}
