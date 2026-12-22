// SPDX-License-Identifier: MPL-2.0
#include "foundation/address_space64.hpp"
#include "foundation/prepared_file_pages.hpp"
#include "foundation/shared_file_writeback.hpp"

#include <cassert>
#include <cstdlib>
#include <unistd.h>

using namespace ilemu;

int main()
{
    char path[] = "/tmp/ilemu-shared-vnode-XXXXXX";
    const int fd = ::mkstemp(path);
    assert(fd >= 0);
    constexpr auto page = AddressSpace64::page_size;
    constexpr auto base = 0x10000U;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
    auto registry = std::make_shared<GuestFileGenerationRegistry>();
    AddressSpace64 first, second, snapshot;
    const auto map = [&](AddressSpace64& space, bool shared = true) {
        assert(space.map_file(base, AddressSpace64::user_page_size, rw, path, 0,
            AddressSpace64::MappingMode::Exclusive, fd, {}, {}, shared ? registry : nullptr));
    };
    const auto resize = [&](off_t size) {
        assert(::ftruncate(fd, size) == 0);
        AddressSpace64::reflect_file_descriptor_truncate(fd, size);
    };
    const auto flush = [&] {
        assert(AddressSpace64::flush_shared_file_descriptor(fd));
    };
    const auto disk = [&](off_t offset) {
        std::uint8_t value {};
        assert(::pread(fd, &value, 1, offset) == 1);
        return value;
    };

    resize(8);
    FilePageCache cache;
    const auto original = cache.open_mapping(path, 0, 8).value();
    auto lazy = cache.load_page(original, 0, 8, true);
    auto private_page = cache.load_page(original, 0, 8);
    assert(private_page != lazy && private_page->materialize());
    map(first);
    map(snapshot, false);
    assert(snapshot.read8(base + 12) == 0);
    assert(first.write8(base, 1));
    // A new mapping can discover growth before any explicit notification.
    assert(::pwrite(fd, "x", 1, 12) == 1);
    const auto grown = cache.open_mapping(path, 0, 13).value();
    assert(cache.load_page(grown, 0, 13, true) == lazy);
    assert(cache.load_page(grown, 0, 8) != private_page);
    auto short_read = PreparedFilePages::read(cache, original, 0, 8, true);
    assert(short_read);
    short_read->commit(cache, true);
    lazy->materialize();
    assert(lazy->bytes[12] == std::byte { 'x' });
    map(second);
    assert(second.read8(base + 12) == 'x');
    const std::array<const AddressSpace64*, 2> aliases { &first, &second };
    assert(AddressSpace64::resident_page_count(aliases) == 1);
    assert(second.read8(base) == 1 && first.read8(base + 12) == 'x');
    assert(second.write8(base + 11, 2) && first.read8(base + 11) == 2);
    assert(first.write8(base + 10, 3) && second.read8(base + 10) == 3);
    assert(snapshot.read8(base + 12) == 0);
    flush();
    assert(disk(10) == 3 && disk(11) == 2);

    assert(first.write8(base + 1, 9));
    auto pending = capture_arm64_shared_writeback(fd);
    resize(5);
    assert(pending && pending->finish(false)->succeeded());
    assert(::lseek(fd, 0, SEEK_END) == 5 && disk(1) == 9);
    assert(first.write8(base + 9, 4));
    assert(second.write8(base + 2, 5));
    flush();
    assert(::lseek(fd, 0, SEEK_END) == 5 && disk(2) == 5);
    resize(page + 7);
    for (unsigned i = 5; i < 13; ++i)
        assert(first.read8(base + i) == 0 && second.read8(base + i) == 0);
    assert(first.write8(base + page + 6, 6) && second.read8(base + page + 6) == 6);
    assert(AddressSpace64::resident_page_count(aliases) == 2);
    flush();
    assert(disk(page + 6) == 6);

    resize(5);
    assert(first.write8(base + 6, 7));
    assert(::lseek(fd, 10, SEEK_SET) == 10);
    constexpr std::array data { std::byte { 'y' }, std::byte { 'z' } };
    assert(::write(fd, data.data(), data.size()) == 2);
    AddressSpace64::reflect_file_descriptor_write(fd, 10, data);
    assert(first.read8(base + 6) == 0 && second.read8(base + 10) == 'y');
    assert(first.read8(base + 11) == 'z');
    assert(second.write8(base + 11, 8));
    flush();
    assert(disk(11) == 8 && ::lseek(fd, 0, SEEK_END) == 12);
    // An extending write can skip an entire resident page tail.
    assert(second.write8(base + 20, 10));
    assert(first.write8(base + page + 2, 11));
    assert(::pwrite(fd, data.data(), data.size(), page + 4) == 2);
    AddressSpace64::reflect_file_descriptor_write(fd, page + 4, data);
    assert(first.read8(base + 20) == 0 && second.read8(base + page + 2) == 0);
    assert(first.read8(base + page + 4) == 'y');
    assert(second.write8(base + 20, 12));
    flush();
    assert(disk(20) == 12 && disk(page + 5) == 'z');
    assert(::close(fd) == 0);
    assert(::unlink(path) == 0);
}
