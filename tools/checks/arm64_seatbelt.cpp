/* SPDX-License-Identifier: MPL-2.0 */
#include "bsd/security/sandbox.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/macho.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <cassert>
#include <filesystem>
#include <iostream>

using namespace ilemu;

int main(int argc, char** argv)
{
    namespace sandbox = bsd::sandbox;
    namespace error = darwin::error;
    if (argc > 2) {
        std::cerr << "usage: ilemu_arm64_seatbelt_check [11A470a-rootfs]\n";
        return 2;
    }
    const std::filesystem::path rootfs = argc == 2 ? argv[1] : "";
    AddressSpace64 memory;
    KernelSharedState state { DarwinGeneration::Ios7, "13.0.0", "11A470a" };
    state.darwin_kernel_identity.build_version = "11A470a";
    sandbox::configure_arm64_enforcement_locked(state);
    constexpr std::uint32_t pid = 29;
    auto& process = state.processes[pid];
    constexpr std::uint64_t request = 0x100001000, bytes = request + 64;
    assert(memory.map(request, AddressSpace64::page_size,
        MemoryPermission::Read | MemoryPermission::Write));
    const auto install = [&] {
        return sandbox::install_compiled_arm64(memory, state, pid, request, rootfs);
    };
    assert(!sandbox::ios7_named_profile("com.apple.sandboxd"));
    assert(sandbox::ios7_named_profile("mDNSResponder"));
    assert(install() == error::no_syscall);
    assert(memory.write64(request + 8, sandbox::ios7_daemon_profile_size));
    assert(install() == error::bad_address);
    assert(memory.write64(request, bytes));
    assert(install() == error::no_syscall);
    assert(!process.seatbelt_profile && !memory.requires_verified_execution());

    if (argc == 2) {
        const auto program = MachOImage::parse_arm64(rootfs / "usr/libexec/sandboxd");
        // The policy in this signed 11A470a executable is independent of the
        // parser used by the kernel to find and authenticate the named entry.
        constexpr std::size_t file_offset = 310640;
        assert(program.bytes().size() >= file_offset + sandbox::ios7_daemon_profile_size);
        const auto declaration = program.bytes().subspan(file_offset, sandbox::ios7_daemon_profile_size);
        assert(sandbox::ios7_compiled_profile(declaration));
        assert(memory.write(bytes, declaration));
        assert(install() == error::no_syscall);
        state.platform_trust_cache = PlatformTrustCache::from_kernel_file(
            rootfs.parent_path() / "firmware/kernelcache.macho");
        process.code_signing_flags = 1;
        process.code_signing_identity = "com.apple.tccd";
        assert(install() == error::operation_not_permitted);
        process.code_signing_identity = "com.apple.sandboxd";
        assert(memory.write8(bytes, std::to_integer<std::uint8_t>(declaration[0]) ^ 1U));
        assert(install() == error::no_syscall && !process.seatbelt_profile);
        assert(memory.write(bytes, declaration));
        assert(install() == 0 && memory.requires_verified_execution());
        assert(process.seatbelt_profile->firmware_signing_identifier() == "com.apple.sandboxd");
        assert(sandbox::enforce(state, pid, { .operation = "process-fork" }) ==
            error::operation_not_permitted);
        assert(install() == error::operation_not_permitted);
    }
    std::cout << "ARM64 compiled Seatbelt declaration checks passed\n";
}
