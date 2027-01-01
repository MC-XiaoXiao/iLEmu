// SPDX-License-Identifier: MPL-2.0
#include "telephony/core_telephony_hle64.hpp"

#include "offline_radio.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/macho.hpp"
#include "foundation/userland_hle64.hpp"

#include <array>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ilemu {
namespace {
    using Call = UserlandHleCall64;
    using Word = std::uint64_t;

    // AAPCS64 returns the two uint32_t fields of CTError in x0. The
    // connection is the first argument, with no hidden result pointer.
    constexpr Word posix_error(std::uint32_t code)
    {
        return (Word { code } << 32) | 1U;
    }
    constexpr Word invalid_argument =
        posix_error(darwin::error::invalid_argument);
    constexpr Word bad_address = posix_error(darwin::error::bad_address);
    constexpr Word no_device =
        posix_error(offline_radio::equipment_info_unavailable_error);

    // Boolean, int and CFTypeRef outputs have different widths even when the
    // corresponding parameters occupy full x registers.
    template <typename T>
    void server_value(Call& call, std::size_t index, T value, Word result = 0)
    {
        const auto output = call.argument(index);
        if (!call.argument(0) || !output) {
            call.set_return(invalid_argument);
            return;
        }
        auto& memory = call.memory();
        bool written;
        if constexpr (std::is_same_v<T, std::uint8_t>)
            written = memory.write8(output, value);
        else if constexpr (std::is_same_v<T, std::uint32_t>)
            written = memory.write32(output, value);
        else {
            static_assert(std::is_same_v<T, Word>);
            written = memory.write64(output, value);
        }
        call.set_return(written ? result : bad_address);
    }

    void signal_strength(Call& call)
    {
        // The public indicators wrapper supplies scratch words for omitted
        // outputs. The server API requires all three int32_t pointers.
        const std::array outputs { call.argument(1), call.argument(2),
            call.argument(3) };
        if (!call.argument(0)) {
            call.set_return(invalid_argument);
            return;
        }
        for (const auto output : outputs) {
            if (!output ||
                !call.memory().accessible(output, 4, MemoryPermission::Write)) {
                call.set_return(output ? bad_address : invalid_argument);
                return;
            }
        }
        for (const auto output : outputs) {
            if (!call.memory().write32(output, 0)) {
                call.set_return(bad_address);
                return;
            }
        }
        call.set_return(0);
    }

    struct RegistrationInfo {
        Word create, set_value, release, key_callbacks, value_callbacks;
        Word status_key, display_status_key, not_registered;
    };

    struct RegistrationReply {
        Word output, dictionary, set_value, release;
        std::array<Word, 2> keys;
        Word not_registered;

        void write_next(Call& call, std::size_t index = 0) const
        {
            if (index < keys.size() && keys[index]) {
                const std::array args { dictionary, keys[index],
                    not_registered };
                if (call.call_guest_function(
                        set_value, args, [*this, index](Call& returned) {
                            write_next(returned, index + 1);
                        }))
                    return;
            } else if (call.memory().write64(output, dictionary)) {
                // Copy transfers the guest dictionary's +1 to the caller.
                call.set_return(0);
                return;
            }
            if (!call.call_guest_function(release, std::array { dictionary },
                    [](Call& returned) { returned.set_return(bad_address); }))
                call.set_return(bad_address);
        }
    };

    void copy_registration_info(Call& call, const RegistrationInfo& info)
    {
        const auto output = call.argument(1);
        if (!call.argument(0) || !output) {
            call.set_return(invalid_argument);
            return;
        }
        auto& memory = call.memory();
        if (!memory.accessible(output, sizeof(Word), MemoryPermission::Write)) {
            call.set_return(bad_address);
            return;
        }
        const auto status = memory.read64(info.status_key).value_or(0);
        const auto display =
            info.display_status_key
                ? memory.read64(info.display_status_key).value_or(0)
                : 0;
        const auto value = memory.read64(info.not_registered).value_or(0);
        if (!status || !value || (info.display_status_key && !display)) {
            call.resume_original();
            return;
        }
        // Some clients distinguish cell and display registration. Let guest
        // CoreFoundation build an owned dictionary using its own callbacks.
        const std::array<Word, 4> args { 0, 0, info.key_callbacks,
            info.value_callbacks };
        if (!call.call_guest_function(info.create, args, [=](Call& created) {
                if (!created.result()) {
                    created.set_return(posix_error(darwin::error::no_memory));
                    return;
                }
                RegistrationReply { output, created.result(), info.set_value,
                    info.release, { status, display }, value }
                    .write_next(created);
            }))
            call.resume_original();
    }
} // namespace

struct CoreTelephonyFunctions64 {
    struct Property {
        Word getter, server, object;
    };
    std::vector<Property> properties;
    std::vector<std::pair<Word, void (*)(Call&)>> queries;
    Word copy_info { };
    RegistrationInfo info { };
};

std::shared_ptr<const CoreTelephonyFunctions64> resolve_core_telephony64(
    const DyldSharedCache& cache)
{
    const auto library = cache.find_image(
        "/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony");
    if (!library)
        return { };
    const auto image = cache.parse_arm64_image(library->index);
    if (!image)
        return { };
    const auto symbol = [](const MachOImage64& source,
                            std::string_view name) -> Word {
        const auto* entry = source.find_symbol(name);
        return entry && entry->section ? entry->value : 0;
    };
    const auto ct = [&](std::string_view name) { return symbol(*image, name); };
    auto functions = std::make_shared<CoreTelephonyFunctions64>();
    const auto not_registered = ct(offline_radio::not_registered);
    functions->properties = {
        { ct("_CTRegistrationGetStatus"),
            ct("__CTServerConnectionGetRegistrationStatus"), not_registered },
        { ct("_CTSIMSupportGetSIMStatus"),
            ct("__CTServerConnectionGetSIMStatus"),
            ct(offline_radio::sim_ready) },
        { ct("_CTRegistrationGetNetworkSelectionMode"),
            ct("__CTServerConnectionGetNetworkSelectionMode"),
            ct(offline_radio::selection_disabled) },
        { 0, ct("__CTServerConnectionGetRadioAccessTechnology"),
            ct(offline_radio::technology_unknown) },
    };
    // For scalar and carrier queries the native wrappers already call these
    // server functions. Leave connection and notification lifetimes to the
    // guest.
    const auto query = [&](std::string_view name, void (*handler)(Call&)) {
        if (const auto entry = ct(name))
            functions->queries.emplace_back(entry, handler);
    };
    for (const auto name : {
             "__CTServerConnectionGetEmergencyCallStatus",
             "__CTServerConnectionGetEmergencyCallBackMode",
             "__CTServerConnectionIsUserIdentityModuleRequired",
             "__CTServerConnectionNetworkSelectionMenuAvailable",
             "__CTServerConnectionNetworkNeedReselect",
             "__CTServerConnectionIsDataAttached",
             "__CTServerConnectionGetCellularDataIsEnabled",
             "__CTServerConnectionIsPhoneNumberRegistrationSupported",
         })
        query(name, [](Call& call) { server_value<std::uint8_t>(call, 1, 0); });

    const auto empty_string = [](Call& call) {
        server_value<Word>(call, 1, 0);
    };
    for (const auto name : offline_radio::empty_strings)
        query(name, empty_string);
    query("__CTServerConnectionCopyLocalizedOperatorName", empty_string);
    query("__CTServerConnectionCopyAbbreviatedOperatorName", empty_string);
    for (const auto name : offline_radio::unavailable_objects)
        query(name,
            [](Call& call) { server_value<Word>(call, 1, 0, no_device); });

    query("__CTServerConnectionGetSignalStrength", signal_strength);
    query("__CTServerConnectionGetRegistrationCauseCode",
        [](Call& call) { server_value<std::uint32_t>(call, 1, 0xffffffffU); });
    query("__CTServerConnectionGetPacketContextCount",
        [](Call& call) { server_value<std::uint32_t>(call, 1, 0, no_device); });
    // Packet context queries take the context ID before the output.
    query("__CTServerConnectionGetPacketContextActive",
        [](Call& call) { server_value<std::uint8_t>(call, 2, 0); });
    query("__CTServerConnectionCopyDataStatus",
        [](Call& call) { server_value<Word>(call, 2, 0, no_device); });
    query("__CTServerConnectionCopyPacketContextInterfaceNameByServiceType",
        [](Call& call) {
            if (!call.argument(1))
                call.set_return(invalid_argument);
            else
                server_value<Word>(call, 2, 0, no_device);
        });

    functions->copy_info = ct("__CTServerConnectionCopyRegistrationInfo");
    if (!functions->copy_info)
        return functions;
    const auto foundation = cache.find_image(
        "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation");
    if (const auto cf =
            foundation ? cache.parse_arm64_image(foundation->index) : nullptr) {
        functions->info = { symbol(*cf, "_CFDictionaryCreateMutable"),
            symbol(*cf, "_CFDictionarySetValue"), symbol(*cf, "_CFRelease"),
            symbol(*cf, "_kCFTypeDictionaryKeyCallBacks"),
            symbol(*cf, "_kCFTypeDictionaryValueCallBacks"),
            ct("_kCTRegistrationStatus"), ct("_kCTRegistrationDisplayStatus"),
            not_registered };
    }
    return functions;
}

void register_core_telephony_hle64(UserlandHleRegistry64& registry,
    const CoreTelephonyFunctions64& functions, std::uint32_t slide)
{
    const auto relocate = [slide](Word address) -> Word {
        return address && address < AddressSpace64::user_address_end - slide
                   ? address + slide
                   : 0;
    };
    const auto install = [&](Word entry,
                             UserlandHleRegistry64::Handler handler) {
        if (const auto address = relocate(entry))
            static_cast<void>(
                registry.register_function(address, std::move(handler)));
    };
    for (const auto& [entry, handler] : functions.queries)
        install(entry, handler);
    for (const auto& property : functions.properties) {
        const auto object = relocate(property.object);
        if (!object)
            continue;
        install(property.getter, [object](Call& call) {
            if (const auto value = call.memory().read64(object).value_or(0))
                call.set_return(value);
            else
                call.resume_original();
        });
        install(property.server, [object](Call& call) {
            if (const auto value = call.memory().read64(object).value_or(0))
                server_value(call, 1, value);
            else
                call.resume_original();
        });
    }
    if (!functions.copy_info)
        return;
    auto info = functions.info;
    for (auto* address :
        { &info.create, &info.set_value, &info.release, &info.key_callbacks,
            &info.value_callbacks, &info.status_key, &info.not_registered }) {
        *address = relocate(*address);
        if (!*address)
            return;
    }
    // Older CoreTelephony images only expose a single registration key.
    info.display_status_key = relocate(info.display_status_key);
    if (functions.info.display_status_key && !info.display_status_key)
        return;
    install(functions.copy_info,
        [info](Call& call) { copy_registration_info(call, info); });
}
} // namespace ilemu
