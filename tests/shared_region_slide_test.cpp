// SPDX-License-Identifier: MPL-2.0
#include "bsd/vm/shared_region_slide_v1.hpp"
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/darwin_address_layout.hpp"
#include "foundation/file_page_transform.hpp"
#include "foundation/output.hpp"
#include "foundation/performance.hpp"
#include "kernel/kernel.hpp"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
using namespace ilemu;
constexpr auto page = AddressSpace::page_size;
constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
constexpr auto metadata = page;
constexpr auto table = 20U;
constexpr auto entries = table + 7U; // Intentionally unaligned.
constexpr auto bitmap = page / 32U;
constexpr auto info_size = entries + 3U * bitmap;
constexpr auto slide = page * 3U;
constexpr auto file_offset = page;

void make_metadata(AddressSpace& memory)
{
    assert(memory.map(metadata, page, rw));
    assert(memory.write32(metadata, 1));
    assert(memory.write32(metadata + 4, table));
    assert(memory.write32(metadata + 8, 3));
    assert(memory.write32(metadata + 12, entries));
    assert(memory.write32(metadata + 16, 3));
    assert(memory.write16(metadata + table, 2));
    assert(memory.write16(metadata + table + 2, 0));
    assert(memory.write16(metadata + table + 4, 1));
    assert(memory.write8(metadata + entries + bitmap, 2));
    const auto first = metadata + entries + 2 * bitmap;
    assert(memory.write8(first, 1));
    assert(memory.write8(first + 7, 0x80));
    assert(memory.write8(first + 8, 1));
    assert(memory.write8(first + bitmap - 1, 0x80));
}

auto prepare(const AddressSpace& memory, std::uint32_t size = 3 * page)
{
    return prepare_shared_region_slide_v1(memory, size, file_offset, slide, metadata, info_size);
}

void validation()
{
    auto memory = std::make_unique<AddressSpace>();
    const auto noop = prepare_shared_region_slide_v1(*memory, 0, 0, 0, 0, 0);
    assert(!noop.transform() && !noop.error);
    assert(prepare(*memory).error == 22); // Unmapped metadata.
    make_metadata(*memory);
    assert(prepare(*memory, 2 * page).error == 22);
    assert(prepare(*memory, 2 * page + 7).error == 22); // Last pointer straddles EOF.
    assert(prepare(*memory, 2 * page + 8).error == 0);
    assert(memory->write16(metadata + table + 4, 3));
    assert(prepare(*memory).error == 14);
    assert(memory->write16(metadata + table + 4, 1));
    for (auto field : {0U, 4U, 8U, 12U, 16U}) {
        const auto saved = memory->read32(metadata + field).value();
        assert(memory->write32(metadata + field, UINT32_MAX));
        assert(prepare(*memory).error == 22);
        assert(memory->write32(metadata + field, saved));
    }
    const auto result = prepare(*memory);
    assert(result.transform() && !result.error);
    auto source = std::make_shared<GuestPageBacking>();
    auto& cache = *memory->file_page_cache();
    assert(result.transform()->apply(cache, source, file_offset + page) == source);
    assert(result.transform()->apply(cache, source, file_offset + 3 * page) == source);
}

using Snapshot = std::shared_ptr<const std::vector<std::byte>>;

Snapshot snapshot(int fd)
{
    auto bytes = std::make_shared<std::vector<std::byte>>(4 * page);
    assert(::pread(fd, bytes->data(), bytes->size(), 0) == 4 * page);
    return bytes;
}

void lazy_pages(const std::filesystem::path& path, const Snapshot& file)
{
    auto first = std::make_unique<AddressSpace>();
    auto second = std::make_unique<AddressSpace>();
    second->share_file_page_cache(*first);
    constexpr auto preferred = 4 * page;
    constexpr auto address_slide = 2 * page;
    constexpr auto base = preferred + address_slide;
    for (auto* memory : {first.get(), second.get()}) {
        make_metadata(*memory);
        assert(memory->map(preferred, page, rw));
        assert(memory->write32(preferred, 123));
        const auto resident = memory->resident_page_count();
        assert(memory->map_file(base, 3 * page, rw, path, file_offset, {}, {}, file));
        assert(memory->track_write_generation(base, 3 * page));
        const auto generation = memory->range_write_generation(base, 3 * page);
        assert(generation);
        assert(prepare(*memory).install(*memory, preferred, address_slide, 3 * page) == 0);
        // The guest can discard or overwrite the metadata immediately.
        assert(memory->unmap(metadata, page));
        assert(memory->resident_page_count() == resident - 1);
        assert(memory->read32(preferred) == 123);
        assert(memory->read32(base) == slide - 1); // Unsigned addition wraps.
        assert(memory->read32(base + 4) == 0);
        assert(memory->read32(base + 63 * 4) == slide);
        assert(memory->read32(base + 64 * 4) == slide);
        assert(memory->read32(base + page - 4) == slide);
        assert(memory->resident_page_count() == resident);
        assert(memory->range_write_generation(base, 3 * page) == generation);
        assert(memory->read32(base + page) == 0);
        assert(memory->read32(base + 2 * page + 4) == slide);
    }
    const auto key = second->exclusive_reservation_key(base);
    assert(first->exclusive_reservation_key(base) == key);
    assert(first->write32(base, 42));
    assert(first->exclusive_reservation_key(base) != key);
    assert(second->read32(base) == slide - 1);
    assert(second->exclusive_reservation_key(base) == key);
}

void anonymous_tail(const std::filesystem::path& path, const Snapshot& file)
{
    auto memory = std::make_unique<AddressSpace>();
    make_metadata(*memory);
    constexpr auto base = 4 * page;
    constexpr auto size = 2 * page + 8;
    const auto resident = memory->resident_page_count();
    assert(memory->map_file(base, page, MemoryPermission::Read, path, file_offset, {}, {}, file));
    assert(memory->map_anonymous(base + page, size - page, MemoryPermission::Read,
        AddressSpace::AnonymousMappingMode::Exclusive));
    assert(prepare(*memory, size).install(*memory, base, 0, page) == 0);
    // Only the marked partial tail page has been materialized.
    assert(memory->resident_page_count() == resident + 1);
    assert(memory->read32(base + page) == 0);
    assert(memory->read32(base + 2 * page) == 0);
    assert(memory->read32(base + 2 * page + 4) == slide);
    assert(!memory->write32(base + 2 * page + 4, 42));
    assert(memory->read32(base) == slide - 1);
    assert(memory->resident_page_count() == resident + 2);
}

void check_syscall(const std::filesystem::path& path, int descriptor)
{
    const auto fd = static_cast<std::uint32_t>(descriptor);
    auto memory = std::make_unique<AddressSpace>();
    // Delay the map log inside the syscall to exercise the slow-call
    // threshold independently of filesystem speed or host load.
    struct SlowSink : std::stringbuf {
        std::streamsize xsputn(const char* data, std::streamsize size) override
        {
            if (std::string_view(data, static_cast<std::size_t>(size)).starts_with("[shared-region] map"))
                std::this_thread::sleep_for(std::chrono::milliseconds{12});
            return std::stringbuf::xsputn(data, size);
        }
    } sink;
    std::ostream log(&sink);
    Output output(log);
    CpuCluster cpus { 1, *memory };
    auto kernel = std::make_unique<CompatibilityKernel>(*memory, output,
        std::filesystem::path{}, DeviceModel::default_model(), std::nullopt,
        LockdownCapabilities{}, std::nullopt, nullptr);
    make_metadata(*memory);
    auto& cpu = cpus.cpu(0);
    const auto base = darwin_address_bounds(kernel->shared_state_->darwin_version).shared_region_base;
    kernel->file_descriptors_[fd] = path;
    constexpr auto mapping = 2 * page;
    assert(memory->map(mapping, page, rw));
    assert(memory->write64(mapping, base));
    assert(memory->write64(mapping + 8, 3 * page));
    assert(memory->write64(mapping + 16, file_offset));
    assert(memory->write32(mapping + 24, 3));
    const auto invoke = [&](std::uint32_t protection, std::uint32_t info = metadata) {
        assert(memory->write32(mapping + 28, protection));
        auto& registers = cpu.registers();
        registers[0] = fd;
        registers[1] = 1;
        registers[2] = mapping;
        registers[3] = slide;
        registers[4] = info;
        registers[5] = info_size;
        assert(kernel->dispatch_bsd_shared_region(cpu, 438));
        return registers[0];
    };
    constexpr auto marked = 0x20U | 1U;
    assert(memory->write32(metadata, 99));
    assert(invoke(marked) == 22);
    assert(!memory->accessible(base, page, MemoryPermission::Read));
    assert(memory->write32(metadata, 1));
    assert(memory->write16(metadata + table + 2, 3));
    assert(invoke(marked) == 14);
    assert(!memory->accessible(base, page, MemoryPermission::Read));
    assert(memory->write16(metadata + table + 2, 0));
    constexpr auto write_only = 0x20U | 2U;
    assert(invoke(write_only) == 14);
    assert(!memory->accessible(base, page, MemoryPermission::None));
    // Reference only the empty bitmap. Unreferenced nonempty entries do not count.
    assert(memory->write16(metadata + table, 0));
    assert(memory->write16(metadata + table + 4, 0));
    assert(invoke(write_only) == 0);
    assert(!memory->read32(base) && memory->write32(base, 9));
    assert(memory->unmap(base, 3 * page));
    assert(memory->write16(metadata + table, 2));
    assert(memory->write16(metadata + table + 4, 1));

    // An ordinary file can change in place before the first guest read.
    assert(invoke(marked) == 0);
    constexpr std::uint32_t replacement = 37;
    assert(::pwrite(descriptor, &replacement, sizeof(replacement), file_offset) == sizeof(replacement));
    assert(memory->read32(base) == slide - 1);
    assert(!memory->write32(base, 42));
    assert(memory->unmap(base, 3 * page));

    // The second target page itself carries the metadata. Reading it makes
    // the interval resident before a lazy transform could be attached.
    assert(memory->write64(mapping + 8, 2 * page));
    assert(memory->write32(metadata + 8, 2));
    const auto info = memory->read_bytes(metadata, info_size).value();
    assert(::pwrite(descriptor, info.data(), info.size(), file_offset + page) == info_size);
    assert(invoke(marked, base + page) == 0);
    assert(memory->read32(base) == replacement + slide);
    assert(memory->read_bytes(base + page, info_size) == info);
    assert(memory->unmap(base, 2 * page));

    // Repeat on an immutable snapshot to force the attachment failure path.
    const auto file = snapshot(descriptor);
    assert(memory->map_file(base, 2 * page, MemoryPermission::Read, path,
        file_offset, {}, {}, file));
    const auto prepared = prepare_shared_region_slide_v1(*memory, 2 * page,
        file_offset, slide, base + page, info_size);
    assert(prepared.install(*memory, base, 0, 2 * page) == 0);
    assert(memory->read32(base) == replacement + slide);
    assert(memory->read_bytes(base + page, info_size) == info);
    assert(memory->protect(base, page, MemoryPermission::Read | MemoryPermission::Execute));
    assert(!memory->executable_backing_identity(base, page));
    assert(memory->unmap(base, 2 * page));

    // Even a pristine immutable mapping must enforce the read check. The
    // retained recipe still points at the validated, now unmapped metadata.
    assert(memory->map_file(base, 2 * page, MemoryPermission::Write, path,
        file_offset, {}, {}, file));
    assert(prepared.install(*memory, base, 0, 2 * page) == 14);
    assert(memory->unmap(base, 2 * page));
    assert(memory->write64(mapping + 8, 3 * page));
    assert(memory->write32(metadata + 8, 3));
    assert(sink.str().find("shared-region slow") == std::string::npos);
    auto& counters = performance_counters();
    counters.reset(true);
    counters.set_cpu_source_diagnostics(true);
    assert(counters.begin_display_window());
    assert(invoke(marked | 0x10U) == 0); // Entirely anonymous VM_PROT_ZF.
    assert(counters.end_display_window());
    counters.reset(false);
    const auto diagnostic = sink.str();
    for (auto field : {"shared-region slow pid=", " version=1 slide=", " total-ms=",
             " map-ms=", " slide-ms=", " hle-ms="})
        assert(diagnostic.find(field) != std::string::npos);
    assert(memory->read32(base) == slide && memory->read32(base + page) == 0);
    assert(memory->read32(base + 2 * page + 4) == slide);
    assert(!memory->write32(base, 42));
}
} // namespace

int main()
{
    validation();
    char path[] = "ilemu-slide-XXXXXX";
    const int fd = ::mkstemp(path);
    assert(fd >= 0);
    const std::uint32_t pointer = UINT32_MAX;
    assert(::ftruncate(fd, 4 * page) == 0);
    assert(::pwrite(fd, &pointer, sizeof(pointer), file_offset) == sizeof(pointer));
    const auto file = snapshot(fd);
    lazy_pages(path, file);
    anonymous_tail(path, file);
    check_syscall(path, fd);
    assert(::close(fd) == 0);
    assert(::unlink(path) == 0);
}
