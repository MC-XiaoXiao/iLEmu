// SPDX-License-Identifier: GPL-3.0-or-later
#include "storage/lockdown_hle64.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/macho.hpp"
#include "foundation/userland_hle64.hpp"

#include <array>
#include <limits>
#include <string_view>

namespace ilemu {
namespace {
    using Call = UserlandHleCall64;
    using Functions = LockdownPublicFunctions64;

    void source(Call& call, const PublicStateReadObserver& observer,
        PublicStateReadSource kind, std::string_view property)
    {
        if (observer) {
            try {
                observer(call, kind, property);
            } catch (...) {
                // Diagnostics cannot change a public query's result.
            }
        }
    }
    void original(Call& call, const PublicStateReadObserver& observer,
        std::string_view property)
    {
        call.resume_original();
        source(
            call, observer, PublicStateReadSource::OriginalFunction, property);
    }
    void activation(Call& call, bool activated, const Functions& functions,
        const PublicStateReadObserver& observer)
    {
        if (functions.create_string == 0) {
            original(call, observer, "ActivationState");
            return;
        }
        const auto text =
            call.intern_string(activated ? "Activated" : "Unactivated");
        const std::array<std::uint64_t, 3> arguments { 0, text, 0x08000100U };
        if (text == 0 ||
            !call.tail_call_guest_function(functions.create_string, arguments))
            original(call, observer, "ActivationState");
        else
            source(call, observer, PublicStateReadSource::ConfiguredModel,
                "ActivationState");
    }
    void brick(Call& call, bool activated, const Functions& functions,
        const PublicStateReadObserver& observer)
    {
        const auto value = call.memory()
                               .read64(activated ? functions.boolean_false
                                                 : functions.boolean_true)
                               .value_or(0);
        if (value != 0) {
            call.set_return(value);
            source(call, observer, PublicStateReadSource::ConfiguredModel,
                "BrickState");
        } else
            original(call, observer, "BrickState");
    }
    void compare_brick(Call& call, std::uint64_t key, bool activated,
        bool supported, Functions functions, PublicStateReadObserver observer)
    {
        const auto target =
            supported ? call.memory().read64(functions.brick_key).value_or(0)
                      : 0;
        if (key != 0 && key == target) {
            brick(call, activated, functions, observer);
            return;
        }
        const std::array arguments { key, target };
        if (key == 0 || target == 0 ||
            !call.call_guest_function(functions.equal, arguments,
                [activated, functions, observer](Call& returned) {
                    if ((returned.result() & 0xffU) != 0)
                        brick(returned, activated, functions, observer);
                    else
                        original(returned, observer, "other");
                }))
            original(call, observer, "other");
    }
}

std::optional<LockdownPublicFunctions64> resolve_lockdown_public_functions64(
    const DyldSharedCache& cache)
{
    const auto library = cache.find_image("/usr/lib/liblockdown.dylib");
    const auto foundation = cache.find_image(
        "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation");
    if (!library || !foundation)
        return std::nullopt;
    const auto lockdown = cache.parse_arm64_image(library->index);
    const auto cf = cache.parse_arm64_image(foundation->index);
    if (!lockdown || !cf)
        return std::nullopt;
    const auto symbol = [](const MachOImage64& image, std::string_view name) {
        const auto found = image.find_symbol(name);
        return found && found->section != 0 ? found->value : 0;
    };
    Functions functions { symbol(*lockdown, "_lockdown_copy_value"),
        symbol(*lockdown, "_lockdown_copy_activationState"),
        symbol(*lockdown, "_lockdown_copy_brickState"),
        symbol(*lockdown, "_kLockdownActivationStateKey"),
        symbol(*lockdown, "_kLockdownBrickStateKey"),
        symbol(*cf, "_CFStringCreateWithCString"), symbol(*cf, "_CFEqual"),
        symbol(*cf, "_kCFBooleanFalse"), symbol(*cf, "_kCFBooleanTrue") };
    if (functions.copy_value == 0 && functions.copy_activation_state == 0 &&
        functions.copy_brick_state == 0)
        return std::nullopt;
    return functions;
}

void register_lockdown_hle64(UserlandHleRegistry64& registry,
    std::shared_ptr<const LockdownPublicModel> model, Functions functions,
    std::uint64_t slide, PublicStateReadObserver observer)
{
    if (!model || !model->activated)
        return;
    const auto relocate = [slide](std::uint64_t& address) {
        if (address != 0) {
            if (address > std::numeric_limits<std::uint64_t>::max() - slide)
                return false;
            address += slide;
        }
        return true;
    };
    if (!relocate(functions.copy_value) ||
        !relocate(functions.copy_activation_state) ||
        !relocate(functions.copy_brick_state) ||
        !relocate(functions.activation_key) || !relocate(functions.brick_key) ||
        !relocate(functions.create_string) || !relocate(functions.equal) ||
        !relocate(functions.boolean_false) || !relocate(functions.boolean_true))
        return;
    const auto activated = *model->activated;
    static_cast<void>(
        registry.register_function(functions.copy_activation_state,
            [model, activated, functions, observer](Call& call) {
                activation(call, activated, functions, observer);
            }));
    if (model->capabilities.brick_state) {
        static_cast<void>(registry.register_function(functions.copy_brick_state,
            [model, activated, functions, observer](
                Call& call) { brick(call, activated, functions, observer); }));
    }
    static_cast<void>(registry.register_function(functions.copy_value,
        [model, activated, functions, observer](Call& call) {
            const auto key = call.argument(2);
            const auto target =
                call.memory().read64(functions.activation_key).value_or(0);
            if (key != 0 && key == target) {
                activation(call, activated, functions, observer);
                return;
            }
            const std::array arguments { key, target };
            if (key == 0 || target == 0 ||
                !call.call_guest_function(functions.equal, arguments,
                    [key, model, activated, functions, observer](
                        Call& returned) {
                        if ((returned.result() & 0xffU) != 0)
                            activation(
                                returned, activated, functions, observer);
                        else
                            compare_brick(returned, key, activated,
                                model->capabilities.brick_state, functions,
                                observer);
                    }))
                compare_brick(call, key, activated,
                    model->capabilities.brick_state, functions, observer);
        }));
}
} // namespace ilemu
