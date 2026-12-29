// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "runtime/session_host.hpp"
#include <atomic>
#include <filesystem>
#include <functional>

namespace ilemu {

class HostEventOwner;
struct LiveControlCommand;

bool post_android_control(LiveControlCommand command);
void notify_android_control_input();

class AndroidHost final : public SessionHost {
public:
    AndroidHost(
        std::filesystem::path control_path, const std::atomic<bool>& stop);
    ~AndroidHost() override;
    AndroidHost(const AndroidHost&) = delete;
    AndroidHost& operator=(const AndroidHost&) = delete;

    bool stop_requested() const override;
    void initialize_graphics() override;
    std::unique_ptr<DisplayPresenter> create_display(
        const DeviceModel&) override;
    std::unique_ptr<ControlChannel> create_control(const DeviceModel&) override;
    SessionAudio create_audio() override;
    std::shared_ptr<AudioInput> microphone() override;
    std::shared_ptr<CameraInput> camera() override;
    std::shared_ptr<SensorInput> sensors() override;
    HostMemorySnapshot memory_snapshot() const override;
    HostMemoryBudgetSnapshot memory_budget_snapshot() const override;
    std::uint64_t thread_cpu_time_nanoseconds() const override;
    void run_guest_control(bool jit_control_input,
        const std::function<void(bool)>& control) override;

private:
    std::filesystem::path control_path_;
    const std::atomic<bool>& stop_;
    int control_fd_ { -1 };
    std::unique_ptr<HostEventOwner> event_owner_;
};

} // namespace ilemu
