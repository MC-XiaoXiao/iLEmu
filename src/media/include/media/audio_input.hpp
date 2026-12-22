// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace ilemu {

// Each session owns one microphone. The host stream is opened lazily on a
// worker and only while the guest continues to request input buffers.
class AudioInput final {
public:
    class Stream {
    public:
        virtual ~Stream() = default;
        // Non-blocking mono PCM. A negative result requests a reopen.
        virtual std::int32_t read(std::span<std::int16_t>) = 0;
    };
    using OpenStream = std::unique_ptr<Stream> (*)(std::uint32_t rate);

    explicit AudioInput(OpenStream open);
    ~AudioInput();
    // Return available samples immediately. The HAL fills gaps with silence.
    std::size_t read(std::uint32_t rate, std::span<std::int16_t> samples);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// An active guest input still gets clocked silence when host capture is
// unavailable. A disabled hardware stream no longer owns a callback buffer.
struct AudioInputRoute {
    AudioInput* source { };
    bool active { true };
};

} // namespace ilemu
