// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "android_host.hpp"
#include "android_camera.hpp"
#include "android_sensors.hpp"
#include "runtime/host_event_owner.hpp"

#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

#include "app/android_touch_timing.hpp"
#include "app/live_control.hpp"
#include "app/sdl_audio_sink.hpp"
#include "app/sdl_display.hpp"
#include "foundation/device_model.hpp"
#include "host/ffmpeg_audio_decoder.hpp"
#include "host/native_gles.hpp"
#include "host/resource_usage.hpp"
#include "host/video_encoder.hpp"

namespace ilemu {
namespace {
    std::mutex control_wake_mutex;
    std::function<void()> control_wake;
} // namespace

void set_android_control_wake(std::function<void()> wake)
{
    std::lock_guard lock { control_wake_mutex };
    control_wake = std::move(wake);
}

void notify_android_control_input()
{
    // Clearing the callback must wait for the last access to the event owner.
    std::lock_guard lock { control_wake_mutex };
    if (control_wake)
        control_wake();
}

AndroidHost::AndroidHost(
    std::filesystem::path control_path, const std::atomic<bool>& stop)
    : control_path_ { std::move(control_path) }
    , stop_ { stop }
    , event_owner_ { std::make_unique<HostEventOwner>() }
{
    // Private app storage restricts this channel to the app and adb run-as in
    // debuggable builds. RDWR keeps the parser alive between command writers.
    ::unlink(control_path_.c_str());
    if (::mkfifo(control_path_.c_str(), 0600) != 0)
        throw std::system_error(errno, std::generic_category(), "control fifo");
    control_fd_ =
        ::open(control_path_.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (control_fd_ < 0) {
        const auto error = errno;
        ::unlink(control_path_.c_str());
        throw std::system_error(error, std::generic_category(), "open control");
    }
}

AndroidHost::~AndroidHost()
{
    if (control_fd_ >= 0)
        ::close(control_fd_);
    ::unlink(control_path_.c_str());
}

bool AndroidHost::stop_requested() const
{ return stop_.load() || event_owner_->stop_requested(); }

void AndroidHost::run_guest_control(bool jit_control_input,
    const std::function<void(bool)>& control)
{
    struct ResetWake {
        ~ResetWake()
        {
            set_android_control_wake({ });
            android_touch_timing::set_batch_wake({ });
        }
    } reset;
    android_touch_timing::set_batch_wake(
        [this] { event_owner_->notify_display_input(); });
    if (jit_control_input)
        set_android_control_wake([this] { event_owner_->notify_control_input(); });
    event_owner_->run_guest_control(control, [this] { return stop_.load(); },
        jit_control_input);
}

std::shared_ptr<CameraInput> AndroidHost::camera() { return android_camera(); }
std::shared_ptr<SensorInput> AndroidHost::sensors() { return android_sensors(); }

void AndroidHost::initialize_graphics()
{
    register_native_gles_renderer();
    register_host_video_encoder();
}

std::unique_ptr<DisplayPresenter> AndroidHost::create_display(
    const DeviceModel& device)
{
    return event_owner_->wrap_display(std::make_unique<SdlDisplay>(
        device.screen.panel, device.screen.user_interface));
}

std::unique_ptr<ControlChannel> AndroidHost::create_control(
    const DeviceModel& device)
{
    return event_owner_->wrap_control(std::make_unique<LiveControl>(control_fd_,
        device.screen.user_interface, device.input.system_gestures));
}

SessionAudio AndroidHost::create_audio()
{
    SessionAudio audio;
    audio.sink = std::make_shared<SdlAudioSink>();
    audio.backend_name = "sdl";
    if (FfmpegAudioDecoder::available()) {
        audio.decoder = std::make_shared<FfmpegAudioDecoder>();
        audio.decoder_name = "ffmpeg";
    }
    return audio;
}

HostMemorySnapshot AndroidHost::memory_snapshot() const
{
    return host_memory_snapshot();
}
HostMemoryBudgetSnapshot AndroidHost::memory_budget_snapshot() const
{
    return host_memory_budget_snapshot();
}

std::uint64_t AndroidHost::thread_cpu_time_nanoseconds() const
{
    return host_thread_cpu_time_nanoseconds();
}

} // namespace ilemu
