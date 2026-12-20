// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "media/audio_input.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace ilemu {
using namespace std::chrono_literals;

struct AudioInput::Impl {
    using Clock = std::chrono::steady_clock;

    explicit Impl(OpenStream open)
        : worker { [this, open] { run(open); } }
    {
    }

    ~Impl()
    {
        {
            std::lock_guard lock { mutex };
            stopping = true;
        }
        changed.notify_one();
        worker.join();
    }

    void run(OpenStream open)
    {
        std::unique_lock lock { mutex };
        while (true) {
            changed.wait(lock, [this] { return requested_rate || stopping; });
            if (stopping)
                return;
            const auto rate = requested_rate;
            // No guest thread may wait for host audio service calls.
            lock.unlock();
            auto device = open(rate);
            lock.lock();
            if (device) {
                stream = device.get();
                while (!stopping && stream && requested_rate == rate &&
                       Clock::now() < expires) {
                    const auto deadline = expires;
                    changed.wait_until(lock, deadline);
                }
                stream = nullptr;
                lock.unlock();
                device.reset();
                lock.lock();
            } else {
                // Limit retries when the input is busy or unavailable.
                changed.wait_for(lock, 1s, [this, rate] {
                    return stopping || requested_rate != rate;
                });
            }
            if (Clock::now() >= expires)
                requested_rate = 0;
        }
    }

    std::mutex mutex;
    std::condition_variable changed;
    Clock::time_point expires;
    std::uint32_t requested_rate { };
    Stream* stream { };
    bool stopping { };
    std::thread worker;
};

AudioInput::AudioInput(OpenStream open)
    : impl_ { std::make_unique<Impl>(open) }
{
}

AudioInput::~AudioInput() = default;

std::size_t AudioInput::read(
    std::uint32_t rate, std::span<std::int16_t> samples)
{
    if (!rate || samples.empty())
        return 0;
    auto& state = *impl_;
    std::unique_lock lock { state.mutex, std::try_to_lock };
    if (!lock || state.stopping)
        return 0;
    // Also release the device if the firmware stops scheduling callbacks
    // without an explicit route transition (e.g. a terminated audio server).
    state.expires = Impl::Clock::now() + 250ms;
    if (state.requested_rate != rate) {
        state.stream = nullptr;
        state.requested_rate = rate;
        state.changed.notify_one();
    }
    if (!state.stream)
        return 0;
    const auto count = state.stream->read(samples);
    if (count >= 0)
        return static_cast<std::size_t>(count);
    state.stream = nullptr;
    state.changed.notify_one();
    return 0;
}

} // namespace ilemu
