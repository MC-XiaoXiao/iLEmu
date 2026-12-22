// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define the display, audio, control and resource services supplied
// by a frontend.

#pragma once

#include <memory>
#include <functional>
#include <string>

#include "foundation/host_memory.hpp"

namespace ilemu {

class AudioDecoder;
class AudioInput;
class AudioSink;
class ControlChannel;
class DisplayPresenter;
class CameraInput;
class SensorInput;
struct DeviceModel;

struct SessionAudio {
    std::shared_ptr<AudioSink> sink;
    std::shared_ptr<AudioDecoder> decoder;
    std::string backend_name { "none" };
    std::string decoder_name { "pcm-caf-only" };
};

// Host services are supplied by the embedding frontend. No native window,
// audio, terminal descriptor or operating-system SDK crosses this boundary.
class SessionHost {
public:
    virtual ~SessionHost() = default;
    [[nodiscard]] virtual bool stop_requested() const { return false; }
    virtual void initialize_graphics() = 0;
    [[nodiscard]] virtual std::unique_ptr<DisplayPresenter> create_display(
        const DeviceModel& device) = 0;
    [[nodiscard]] virtual std::unique_ptr<ControlChannel> create_control(
        const DeviceModel& device) = 0;
    [[nodiscard]] virtual SessionAudio create_audio() = 0;
    [[nodiscard]] virtual std::shared_ptr<AudioInput> microphone() { return {}; }
    [[nodiscard]] virtual std::shared_ptr<CameraInput> camera() { return {}; }
    [[nodiscard]] virtual std::shared_ptr<SensorInput> sensors() { return {}; }
    [[nodiscard]] virtual HostMemorySnapshot memory_snapshot() const = 0;
    [[nodiscard]] virtual HostMemoryBudgetSnapshot
    memory_budget_snapshot() const = 0;
    [[nodiscard]] virtual std::uint64_t thread_cpu_time_nanoseconds() const = 0;
    // A frontend may retain its event owner while one stable Guest owner runs
    // this loop. A true callback argument permits singleton execution there.
    // Only JIT sessions use live commands to interrupt running Guest slices.
    virtual void run_guest_control(bool /* jit_control_input */,
        const std::function<void(bool)>& control)
    { control(false); }
};

} // namespace ilemu
