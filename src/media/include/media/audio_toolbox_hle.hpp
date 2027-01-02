// SPDX-License-Identifier: GPL-3.0-or-later
//
// Adapt guest AudioToolbox system-sound calls to emulator audio
// services.

#pragma once

namespace ilemu {

class UserlandHleRegistry;

class AudioToolboxHle {
public:
    explicit AudioToolboxHle(UserlandHleRegistry& registry);

private:
    void play_system_sound(class UserlandHleCall& call);
};

} // namespace ilemu
