/* SPDX-License-Identifier: MPL-2.0 */
#include "kernel/kernel_iokit_keybag.hpp"

#include "../../mach/support.hpp"
#include "crypto/key_store.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/code_signature.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <string>

namespace ilemu::kernel_iokit::keybag {

std::uint32_t ensure_aes_service_locked(KernelSharedState& state, std::uint32_t parent_object)
{
    if (state.aes_accelerator_service)
        return state.aes_accelerator_service;
    const auto object = state.allocate_mach_object();
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);
    state.iokit_services.emplace(object, KernelSharedState::IOKitService {
        std::string { aes_service_class }, { "IOService" }, {},
        "IOService:/IOResources/IOAESAccelerator", parent_object,
        KernelSharedState::IOKitUserClientKind::AesAccelerator });
    state.aes_accelerator_service = object;
    return object;
}

bool can_use_backup_key_locked(const KernelSharedState& state, std::uint32_t pid)
{
    constexpr std::uint32_t cs_valid = 1U;
    const auto subject = state.processes.find(pid);
    return state.key_store && subject != state.processes.end() && !subject->second.exited &&
        (subject->second.code_signing_flags & cs_valid) &&
        CodeSignature::has_boolean_entitlement(subject->second.code_signature_entitlements,
            "com.apple.keystore.devicebackup");
}

MethodResult dispatch_arm64_aes_method_locked(AddressSpace64& memory,
    const KernelSharedState& state, std::uint32_t pid, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_capacity, std::uint32_t output_capacity)
{
    using mach_support::read_little_word;
    constexpr std::size_t request_size = 88;
    constexpr std::uint32_t backup_key = 0x83b;
    constexpr std::uint32_t encrypt = 0;
    constexpr std::size_t iv_offset = 20;
    constexpr std::size_t block_size = 16;
    const auto error = [](std::uint32_t code) { return MethodResult { code, {}, {} }; };
    if (!can_use_backup_key_locked(state, pid))
        return error(iokit_abi::not_privileged);
    if (selector != 1)
        return error(iokit_abi::unsupported);
    if (!scalars.empty() || scalar_capacity || input.size() != request_size ||
        output_capacity < request_size)
        return error(iokit_abi::bad_argument);

    // LP64 IOAESAccelerator requests carry the two user addresses in-band.
    // Only the entitled device-backup encryption operation is implemented.
    if (read_little_word(input, 36) != encrypt || read_little_word(input, 40) != 128 ||
        read_little_word(input, 76) != backup_key || read_little_word(input, 80) != 0)
        return error(iokit_abi::unsupported);
    const auto address = [&](std::size_t offset) {
        return read_little_word(input, offset) |
            (std::uint64_t { read_little_word(input, offset + 4) } << 32U);
    };
    const auto source = address(0);
    const auto destination = address(8);
    const auto size = read_little_word(input, 16);
    if (!size || size > 64U * 1024U || size % block_size || !source || !destination ||
        !memory.accessible(destination, size, MemoryPermission::Write))
        return error(iokit_abi::bad_argument);
    std::vector<std::byte> data(size);
    if (!memory.copy_out(source, data))
        return error(iokit_abi::bad_argument);
    const auto encrypted = state.key_store->encrypt_backup_identifier(
        data, input.subspan<iv_offset, block_size>());
    if (!encrypted || encrypted->size() != size)
        return error(iokit_abi::error);
    MethodResult result { iokit_abi::success, {}, { input.begin(), input.end() } };
    std::copy_n(encrypted->end() - block_size, block_size, result.inband_output.begin() + iv_offset);
    if (!memory.copy_in(destination, *encrypted))
        return error(iokit_abi::bad_argument);
    return result;
}

} // namespace ilemu::kernel_iokit::keybag
