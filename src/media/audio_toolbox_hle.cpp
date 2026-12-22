// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest AudioToolbox services to the emulated audio hardware.

#include "media/audio_toolbox_hle.hpp"

#include <cstdint>
#include <string>
#include <string_view>

#include "foundation/address_space.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view audio_toolbox_image {
        "/AudioToolbox.framework/AudioToolbox"
    };

    void register_audio_component(UserlandHleCall& call)
    {
        // AudioCodecs registers both software and hardware implementations.
        // Without IOAudio2Transformer, advertising the hardware codec makes
        // AudioQueue select a decoder that cannot be opened during Prime.
        constexpr std::uint32_t decoder = 0x61646563; // 'adec'
        constexpr std::uint32_t encoder = 0x61656e63; // 'aenc'
        constexpr std::uint32_t apple_hardware = 0x61706877; // 'aphw'
        const auto description = call.argument(0);
        const auto type = call.memory().read32(description);
        if ((type == decoder || type == encoder) &&
            call.memory().read32(description + 8U) == apple_hardware) {
            call.set_return(0);
            return;
        }
        call.resume_original_persistently();
    }

} // namespace

AudioToolboxHle::AudioToolboxHle(UserlandHleRegistry& registry)
{
    registry.register_function(std::string { audio_toolbox_image },
        "_AudioComponentRegister", register_audio_component);
    const auto register_play = [&](std::string symbol) {
        registry.register_function(std::string { audio_toolbox_image },
            std::move(symbol),
            [this](UserlandHleCall& call) { play_system_sound(call); });
    };
    register_play("_AudioServicesPlaySystemSound");
    register_play("_AudioServicesPlayInterfaceSound");
    register_play("_AudioServicesPlayAlertSound");
}

void AudioToolboxHle::play_system_sound(UserlandHleCall& call)
{
    const auto sound_id = call.argument(0);
    call.output().line(
        "[audio] system-sound pid=" + std::to_string(call.process_id()) +
        " id=" + std::to_string(sound_id) + " service=native");
    // The firmware service owns the system-sound registry and resource
    // selection. Keeping this boundary native avoids duplicating either IDs or
    // paths in the emulator as new system sounds appear.
    call.resume_original();
}

} // namespace ilemu
