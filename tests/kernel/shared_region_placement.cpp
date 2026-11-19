// SPDX-License-Identifier: MPL-2.0
#include "kernel/kernel.hpp"
#include "foundation/darwin_errno.hpp"

#include <cassert>
#include <dynarmic/interface/exclusive_monitor.h>
#include <fstream>
#include <sstream>

int main()
{
    using namespace ilemu;
    const std::filesystem::path root { "build/validation/shared-region-rootfs" };
    std::filesystem::create_directories(root);
    const auto path = root / "backing";
    std::ofstream(path).put('x');
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto page = AddressSpace::page_size;
    constexpr std::uint32_t base = 0x30000000U;
    constexpr std::uint32_t limit = 0x40000000U;
    constexpr std::uint32_t args = 0x1000U;
    constexpr std::uint32_t result = 0x1100U;
    AddressSpace memory;
    assert(memory.map(args, page, rw));
    std::ostringstream log;
    Output output { log };
    CompatibilityKernel kernel { memory, output, root, DeviceModel::default_model(),
        true, {}, resolve_darwin_configuration(root, "5A347") };
    constexpr std::uint32_t fd = 5U;
    kernel.files_.ensure<&KernelSharedState::VnodeBackend::path>(fd) = path;
    Dynarmic::ExclusiveMonitor monitor { 1U };
    Cpu cpu { 0U, memory, monitor };
    auto& regs = cpu.registers();
    const auto invoke = [&](std::uint32_t number) {
        regs[12] = number;
        kernel.dispatch(cpu, 0x80U);
        return (cpu.cpsr() & 0x20000000U) ? regs[0] : 0U;
    };
    const auto check = [&](std::uint32_t output_address) {
        regs[0] = output_address;
        return invoke(294U);
    };
    // An empty region takes precedence over a bad copyout. The end bound
    // itself is excluded, while a mapping straddling the start is visible.
    assert(memory.map(limit, page, rw));
    assert(check(0U) == darwin::error::no_memory);
    assert(memory.map(base - page, 2 * page, MemoryPermission::None));
    assert(check(0U) == darwin::error::bad_address);
    assert(check(result) == 0U && memory.read64(result) == base);
    assert(memory.unmap(base - page, 2 * page));
    const auto obstacle = base + 2 * page;
    assert(memory.map(obstacle, 2 * page, rw));
    assert(memory.write32(obstacle, 0xabcdef01U));
    assert(check(result) == 0U && memory.read64(result) == obstacle);

    const auto mapping = [&](unsigned index, std::uint32_t address, std::uint32_t size) {
        const auto entry = args + 20U * index;
        assert(memory.write32(entry, address));
        assert(memory.write32(entry + 4, size));
        assert(memory.write32(entry + 8, 0U));
        assert(memory.write32(entry + 12, 3U));
        assert(memory.write32(entry + 16, 0x13U)); // zero-fill, read/write
    };
    const auto install = [&](unsigned count, std::uint32_t slide_output) {
        regs[0] = fd;
        regs[1] = count;
        regs[2] = args;
        regs[3] = slide_output;
        return invoke(299U);
    };
    // Only an interior page collides. Fixed placement must preserve the old
    // page. Movable TEXT and DATA must clear both obstacles with one slide.
    constexpr auto data = base + 0x08000000U;
    mapping(0, base, 3 * page);
    mapping(1, data, page);
    assert(install(2, 0U) == darwin::error::no_memory);
    assert(memory.read32(obstacle) == 0xabcdef01U && !memory.mapped(base, page));
    assert(memory.map(data + 4 * page, 2 * page, rw));
    assert(install(2, result) == 0U && memory.read32(result) == 6 * page);
    assert(memory.mapped(base + 6 * page, 3 * page));
    assert(memory.mapped(data + 6 * page, page));
    assert(memory.read32(obstacle) == 0xabcdef01U);

    // Overlaps within the supplied list arise only as entries are applied.
    // Failure must unwind the newly installed prefix.
    mapping(0, base + 16 * page, 2 * page);
    mapping(1, base + 17 * page, page);
    assert(install(2, 0U) == darwin::error::no_memory);
    assert(!memory.mapped(base + 16 * page, page));
    assert(!memory.mapped(base + 17 * page, page));
}
