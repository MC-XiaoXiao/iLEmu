// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace ilemu {

class AudioInput {
public:
    virtual ~AudioInput() = default;
    // Return available mono samples immediately. The HAL fills gaps with silence.
    virtual std::size_t read(std::uint32_t rate, std::span<std::int16_t>) = 0;
};

void set_host_audio_input(std::shared_ptr<AudioInput> input);

} // namespace ilemu
