// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "android_camera.hpp"
#include "media/audio_input.hpp"

#include <aaudio/AAudio.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace ilemu {
namespace {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    bool camera_active()
    {
        const auto camera = android_camera();
        for (auto facing : { CameraFacing::Back, CameraFacing::Front }) {
            if (camera->active_streams(facing) &&
                camera->acquire_latest(facing))
                return true;
        }
        return false;
    }

    AAudioStream* open_input(std::int32_t rate)
    {
        AAudioStreamBuilder* builder = nullptr;
        if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK)
            return nullptr;
        AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
        AAudioStreamBuilder_setInputPreset(
            builder, AAUDIO_INPUT_PRESET_CAMCORDER);
        AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
        AAudioStreamBuilder_setSampleRate(builder, rate);
        AAudioStreamBuilder_setChannelCount(builder, 1);
        AAudioStreamBuilder_setBufferCapacityInFrames(builder, 4096);
        AAudioStream* stream = nullptr;
        const auto result = AAudioStreamBuilder_openStream(builder, &stream);
        AAudioStreamBuilder_delete(builder);
        if (result != AAUDIO_OK)
            return nullptr;
        if (AAudioStream_getSampleRate(stream) != rate ||
            AAudioStream_getChannelCount(stream) != 1 ||
            AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_I16 ||
            !camera_active() ||
            AAudioStream_requestStart(stream) != AAUDIO_OK) {
            AAudioStream_close(stream);
            return nullptr;
        }
        return stream;
    }

    // Never wait for the Android audio service on a guest thread. The worker
    // owns open/close, and the guest can only read immediately available PCM.
    class CameraMicrophone final : public AudioInput {
    public:
        ~CameraMicrophone() override
        {
            {
                std::lock_guard lock { mutex_ };
                stopping_ = true;
            }
            changed_.notify_one();
            worker_.join();
        }

        std::size_t read(
            std::uint32_t rate, std::span<std::int16_t> samples) override
        {
            if (samples.empty() || !camera_active())
                return 0;
            std::unique_lock lock { mutex_, std::try_to_lock };
            if (!lock || stopping_)
                return 0;
            // Stop if the input route is removed, callbacks stall, or the
            // camera closes without another HAL call.
            expires_ = Clock::now() + 250ms;
            if (requested_ != rate) {
                requested_ = rate;
                changed_.notify_one();
            }
            if (!stream_ || restart_ ||
                AAudioStream_getSampleRate(stream_) !=
                    static_cast<std::int32_t>(rate))
                return 0;
            const auto read = AAudioStream_read(stream_, samples.data(),
                static_cast<std::int32_t>(samples.size()), 0);
            if (read >= 0)
                return static_cast<std::size_t>(read);
            restart_ = true;
            changed_.notify_one();
            return 0;
        }

    private:
        void run()
        {
            std::unique_lock lock { mutex_ };
            while (true) {
                changed_.wait(lock, [this] { return requested_ || stopping_; });
                if (stopping_)
                    return;
                const auto rate = requested_;
                stream_ = open_input(static_cast<std::int32_t>(rate));
                if (!stream_) {
                    // Avoid repeatedly opening an unavailable or busy input.
                    changed_.wait_for(lock, 1s, [this] { return stopping_; });
                } else {
                    while (!stopping_ && !restart_ && requested_ == rate &&
                           Clock::now() < expires_) {
                        const auto deadline = expires_;
                        changed_.wait_until(lock, deadline);
                    }
                    AAudioStream_close(stream_);
                    stream_ = nullptr;
                    restart_ = false;
                }
                if (Clock::now() >= expires_)
                    requested_ = 0;
            }
        }

        std::mutex mutex_;
        std::condition_variable changed_;
        Clock::time_point expires_;
        std::uint32_t requested_ { };
        AAudioStream* stream_ { };
        bool stopping_ { };
        bool restart_ { };
        std::thread worker_ { [this] { run(); } };
    };
}

void enable_camera_microphone(bool permitted)
{
    set_host_audio_input(
        permitted ? std::make_shared<CameraMicrophone>() : nullptr);
}
} // namespace ilemu
