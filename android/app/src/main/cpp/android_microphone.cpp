// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "android_host.hpp"
#include "media/audio_input.hpp"

#include <aaudio/AAudio.h>

namespace ilemu {
namespace {
    class AndroidMicrophone final : public AudioInput::Stream {
    public:
        static std::unique_ptr<Stream> open(std::uint32_t rate)
        {
            AAudioStreamBuilder* builder = nullptr;
            if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK)
                return {};
            AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
            AAudioStreamBuilder_setInputPreset(builder, AAUDIO_INPUT_PRESET_GENERIC);
            AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
            const auto sample_rate = static_cast<std::int32_t>(rate);
            AAudioStreamBuilder_setSampleRate(builder, sample_rate);
            AAudioStreamBuilder_setChannelCount(builder, 1);
            AAudioStreamBuilder_setBufferCapacityInFrames(builder, 4096);
            AAudioStream* stream = nullptr;
            const auto result = AAudioStreamBuilder_openStream(builder, &stream);
            AAudioStreamBuilder_delete(builder);
            if (result != AAUDIO_OK)
                return {};
            auto input = std::make_unique<AndroidMicrophone>(stream);
            if (AAudioStream_getSampleRate(stream) != sample_rate ||
                AAudioStream_getChannelCount(stream) != 1 ||
                AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_I16 ||
                AAudioStream_requestStart(stream) != AAUDIO_OK)
                return {};
            return input;
        }

        explicit AndroidMicrophone(AAudioStream* stream)
            : stream_ { stream }
        {
        }

        ~AndroidMicrophone() override { AAudioStream_close(stream_); }

        std::int32_t read(std::span<std::int16_t> samples) override
        {
            return AAudioStream_read(stream_, samples.data(),
                static_cast<std::int32_t>(samples.size()), 0);
        }

    private:
        AAudioStream* stream_;
    };
} // namespace

std::shared_ptr<AudioInput> AndroidHost::microphone()
{
    return std::make_shared<AudioInput>(&AndroidMicrophone::open);
}
} // namespace ilemu
