// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch guest kernel calls and coordinate process, memory, device
// and IPC services.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/sys/stat.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1228.15.4/bsd/sys/mount.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/syscall_sw.c

#include "foundation/host_file_pager.hpp"
#include "kernel/kernel.hpp"
#include "kernel/task_syscall_counters.hpp"
#include "bsd/security/extensions.hpp"
#include "foundation/application_display.hpp"
#include "foundation/application_path.hpp"
#include "device_state/darwin_kernel_identity.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "bsd/support.hpp"

#include "storage/app_support_hle.hpp"
#include "bluetooth/bluetooth_manager_hle.hpp"
#include "mach/bootstrap_mig_ids.hpp"
#include "graphics/core_animation_remote_abi.hpp"
#include "telephony/core_telephony_hle.hpp"
#include "crypto/core_crypto_hle.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/dns_configuration_hle.hpp"
#include "kernel/graphics_services_input.hpp"
#include "device_state/graphics_services_capabilities.hpp"
#include "kernel/graphics_services_input_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_bsd_interval_timer.hpp"
#include "kernel/kernel_clock.hpp"
#include "kernel/kernel_iokit.hpp"
#include "kernel/kernel_iokit_camera.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_mach_ipc.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/kernel_network.hpp"
#include "storage/lockdown_hle.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mach_port_mig_ids.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "foundation/macho.hpp"
#include "foundation/memory_routine_hle.hpp"
#include "kernel/mbx_connect_hle.hpp"
#include "mach/mig_wire_abi.hpp"
#include "kernel/offline_serial_device.hpp"
#include "foundation/performance.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/thread_act_mig_ids.hpp"
#include "mach/vm_map_mig_ids.hpp"
#include "mach/xnu_mig_adapter.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include "mach/support.hpp"
#include "mach/transport/message_trace.hpp"

namespace ilemu {

std::size_t CompatibilityKernel::bootstrap_checked_in_service_count() const
{
    std::lock_guard lock { shared_state_->mach_mutex };
    return shared_state_->bootstrap_checked_in_services.size();
}

namespace {

    constexpr std::uint32_t carry_flag = 1U << 29U;
    constexpr std::uint32_t ebadf = 9;
    constexpr std::uint32_t efault = 14;
    constexpr std::uint32_t virtual_disk_major = 14;
    constexpr std::uint32_t root_disk_minor = 1;
    constexpr std::uint32_t root_disk_device =
        (virtual_disk_major << 24U) | root_disk_minor;
    // 32-bit ARM XNU's VM_MAX_ADDRESS is 0x80000000. Cache fast traps validate
    // the exclusive end of the range against that user/kernel boundary before
    // touching the cache; keep the check in 64-bit arithmetic so host-side
    // address overflow cannot turn an invalid range into a valid wrapped one.
    constexpr std::uint64_t arm_user_vm_max_address = 0x80000000ULL;

    std::pair<PerfDiagnosticSourceKind, std::uint32_t> svc_diagnostic_source(
        const Cpu& cpu, std::uint32_t immediate)
    {
        if (immediate != 0x80U) {
            return { PerfDiagnosticSourceKind::SvcHle, immediate };
        }
        const auto raw_number = cpu.registers()[12];
        if (raw_number == darwin::arm_fast_trap::syscall_number) {
            return { PerfDiagnosticSourceKind::SvcFast, cpu.registers()[3] };
        }
        const auto signed_number = std::bit_cast<std::int32_t>(raw_number);
        if (signed_number < 0) {
            return { PerfDiagnosticSourceKind::SvcMach,
                static_cast<std::uint32_t>(
                    -static_cast<std::int64_t>(signed_number)) };
        }
        // Darwin syscall 0 is the indirect form: r0 contains the real syscall
        // number and dispatch_bsd_process shifts the remaining arguments before
        // redispatching it. Attribute the complete outer dispatch to that real
        // operation instead of collapsing unrelated cold-start work into bsd-0.
        const auto number = raw_number == 0U ? cpu.registers()[0] : raw_number;
        return { PerfDiagnosticSourceKind::SvcBsd, number };
    }

    // Sample the readiness poll's regions instead of adding several histogram
    // updates to every process on every scheduler turn. A rotating PRNG avoids
    // aliasing a fixed sampling period with the number of live processes.
    class EventPollDiagnostics {
    public:
        enum class Phase : std::size_t { Services, Deadline, Probe, Redrive, Cache, Scan, Count };
        explicit EventPollDiagnostics(Output& output)
            : output_ { output }
        {
            if (!performance_counters().cpu_source_diagnostics_enabled())
                return;
            batch_.random = batch_.random * 6364136223846793005ULL +
                            1442695040888963407ULL;
            sampled_ = (batch_.random >> 58U) == 0U;
            if (sampled_)
                started_ = std::chrono::steady_clock::now();
        }
        ~EventPollDiagnostics()
        {
            if (!sampled_)
                return;
            checkpoint(Phase::Count);
            ++batch_.samples;
            batch_.scans += scanned_;
            batch_.redrives += redriven_;
            if (batch_.samples < 16384U)
                return;
            std::ostringstream report;
            report << "[perf] event-poll-sample count=" << batch_.samples
                   << " scans=" << batch_.scans
                   << " redrives=" << batch_.redrives
                   << " through-ns=" << std::chrono::duration_cast<
                          std::chrono::nanoseconds>(started_.time_since_epoch()).count();
            constexpr std::array names { "services", "deadline", "probe", "redrive", "cache", "scan" };
            for (std::size_t i = 0; i < names.size(); ++i)
                report << ' ' << names[i] << "-ns=" << batch_.nanoseconds[i];
            output_.line(report.str());
            batch_.samples = batch_.scans = batch_.redrives = 0;
            batch_.nanoseconds.fill(0);
        }
        void checkpoint(Phase next)
        {
            if (!sampled_)
                return;
            const auto now = std::chrono::steady_clock::now();
            batch_.nanoseconds[static_cast<std::size_t>(phase_)] +=
                static_cast<std::uint64_t>(std::chrono::duration_cast<
                    std::chrono::nanoseconds>(now - started_).count());
            phase_ = next;
            started_ = now;
        }
        void scanned() { scanned_ = true; }
        void redriven() { redriven_ = true; }
    private:
        struct Batch {
            std::uint64_t random { 1 }, samples { }, scans { }, redrives { };
            std::array<std::uint64_t, 6> nanoseconds { };
        };
        static thread_local Batch batch_;
        Output& output_;
        bool sampled_ { }, scanned_ { }, redriven_ { };
        Phase phase_ { Phase::Services };
        std::chrono::steady_clock::time_point started_;
    };
    thread_local EventPollDiagnostics::Batch EventPollDiagnostics::batch_;

    class SvcDispatchDiagnostics {
    public:
        SvcDispatchDiagnostics(
            Output& output, std::uint32_t process_id, const Cpu& cpu,
            std::uint32_t immediate)
            : enabled_ {
                performance_counters().cpu_source_diagnostics_enabled()
            }
            , process_id_ { process_id }
            , output_ { output }
        {
            if (!enabled_)
                return;
            const auto [kind, number] = svc_diagnostic_source(cpu, immediate);
            kind_ = kind;
            number_ = number;
            processor_ = cpu.processor_id();
            pc_ = cpu.registers()[15];
            started_ = std::chrono::steady_clock::now();
        }

        SvcDispatchDiagnostics(const SvcDispatchDiagnostics&) = delete;
        SvcDispatchDiagnostics& operator=(
            const SvcDispatchDiagnostics&) = delete;

        ~SvcDispatchDiagnostics()
        {
            if (!enabled_)
                return;
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - started_);
            const auto nanoseconds =
                static_cast<std::uint64_t>(elapsed.count());
            performance_counters().record_diagnostic_svc_dispatch(
                kind_, process_id_, number_, nanoseconds);
            // One-shot slow calls can be evicted from the bounded source table
            // by per-generation scheduler records before a window is printed.
            if (nanoseconds >= 50'000'000U) {
                output_.line("[perf] kernel-stall pid=" +
                    std::to_string(process_id_) + " processor=" +
                    std::to_string(processor_) + " kind=" +
                    std::to_string(static_cast<unsigned>(kind_)) +
                    " number=" + std::to_string(number_) + " pc=" +
                    std::to_string(pc_) + " started-ns=" +
                    std::to_string(std::chrono::duration_cast<
                        std::chrono::nanoseconds>(started_.time_since_epoch()).count()) +
                    " elapsed-ns=" + std::to_string(nanoseconds));
            }
        }

    private:
        bool enabled_ { };
        PerfDiagnosticSourceKind kind_ { };
        std::uint32_t process_id_ { };
        std::uint32_t number_ { };
        Output& output_;
        std::size_t processor_ { };
        std::uint32_t pc_ { };
        std::chrono::steady_clock::time_point started_;
    };

    OpenGlesGuestCapabilitySet open_gles_capabilities_for_device(
        GraphicsAcceleratorKind accelerator)
    {
        switch (accelerator) {
        case GraphicsAcceleratorKind::MbxLite:
            return OpenGlesGuestCapabilitySet::MbxLiteLegacy;
        case GraphicsAcceleratorKind::Sgx535:
            return OpenGlesGuestCapabilitySet::Sgx535;
        case GraphicsAcceleratorKind::Sgx543:
            return OpenGlesGuestCapabilitySet::Sgx543;
        }
        return OpenGlesGuestCapabilitySet::MbxLiteLegacy;
    }

} // namespace

CompatibilityKernel::CompatibilityKernel(AddressSpace& memory, Output& output,
    std::filesystem::path rootfs, DeviceModel device,
    std::optional<bool> activated, LockdownCapabilities lockdown_capabilities,
    std::optional<DarwinConfiguration> configuration)
    : CompatibilityKernel { memory, output, std::move(rootfs),
        std::move(device), activated, lockdown_capabilities,
        std::move(configuration), nullptr }
{
}

CompatibilityKernel::CompatibilityKernel(AddressSpace& memory,
    const CompatibilityKernel& parent, std::optional<bool> activated,
    LockdownCapabilities lockdown_capabilities)
    : CompatibilityKernel { memory, parent.output_, parent.rootfs_,
        parent.device_model_, activated, lockdown_capabilities, std::nullopt,
        &parent }
{
}

CompatibilityKernel::CompatibilityKernel(AddressSpace& memory, Output& output,
    std::filesystem::path rootfs, DeviceModel device,
    std::optional<bool> activated, LockdownCapabilities lockdown_capabilities,
    std::optional<DarwinConfiguration> configuration,
    const CompatibilityKernel* parent)
    : memory_ { memory }
    , output_ { output }
    , rootfs_ { std::move(rootfs) }
    , device_model_ { device }
    , hfs_volumes_ { parent ? parent->hfs_volumes_
                            : hfs::VolumeLayout { rootfs_,
                                  device_model_.memory.storage_bytes } }
    , hfs_metadata_ { rootfs_ }
    , display_state_ { parent ? parent->display_state_
                              : std::make_shared<DisplayState>(
                                    device_model_.screen.panel,
                                    std::chrono::nanoseconds {
                                        iokit_abi::display_vsync::
                                            period_absolute_time }) }
    , wifi_state_ { parent ? parent->wifi_state_
                           : std::make_shared<WifiState>() }
    , audio_service_ { parent ? parent->audio_service_
                              : std::make_shared<AudioService>(rootfs_) }
    , ringer_switch_state_ { parent ? parent->ringer_switch_state_
                                    : std::make_shared<RingerSwitchState>() }
    , userland_hle_ { memory_, output_ }
    , hid_event_system_hle_ { userland_hle_ }
    , iokit_method_hle_ { userland_hle_ }
    , system_configuration_hle_ { userland_hle_ }
    , darwin_notify_state_hle_ { userland_hle_ }
    , audio_toolbox_hle_ { userland_hle_ }
    , core_media_hle_ { userland_hle_ }
    , core_audio_hle_ { userland_hle_, audio_service_ }
    , apple80211_hle_ { userland_hle_, wifi_state_,
        [this](const WifiSnapshot& before, const WifiSnapshot& after) {
            apply_wifi_transition(before, after);
        } }
    , presentation_tracker_ { parent ? parent->presentation_tracker_
                                     : std::make_shared<PresentationTracker>() }
    , scene_coordinator_ { parent ? parent->scene_coordinator_
                                  : std::make_shared<SceneCoordinator>() }
    , core_surface_hle_ { userland_hle_, display_state_, surface_store_,
        presentation_tracker_ }
    , opengles_hle_ { userland_hle_, display_state_, surface_store_ }
    , mbx2d_hle_ { userland_hle_, display_state_, surface_store_,
        presentation_tracker_ }
    , mobile_framebuffer_hle_ { userland_hle_, display_state_, surface_store_,
        presentation_tracker_ }
    , shared_state_ { [&] {
        if (parent)
            return parent->shared_state_;
        if (!configuration)
            configuration = resolve_darwin_configuration(rootfs_);
        return std::make_shared<KernelSharedState>(configuration->version,
            configuration->identity.operating_system_release,
            configuration->version_name);
    }() }
    , task_syscalls_ { std::make_shared<TaskSyscallCounters>() }
    , task_vm_events_ { std::make_shared<TaskVmEvents>() }
    , signal_state_ { shared_state_->darwin_version }
{
    surface_store_->reserve_identifier(
        iokit_abi::mobile_framebuffer_default_surface_id);
    memory_.set_file_generation_registry(
        shared_state_->guest_file_generation_registry);
    memory_.set_shared_file_writer(shared_state_->shared_file_writer);
    shared_state_->file_io.set_shared_file_writer(shared_state_->shared_file_writer);
    audio_service_->set_output_gain(shared_state_->audio_output_gain);
    core_audio_hle_.set_output_gain(shared_state_->audio_output_gain);
    shared_state_->shared_mapping_page_cache->set_generation_registry(
        shared_state_->guest_file_generation_registry);
    opengles_hle_.set_guest_capabilities(
        open_gles_capabilities_for_device(device_model_.screen.accelerator));
    if (!parent) {
        display_state_->set_orientation_resolver(
            [state = shared_state_, scenes = scene_coordinator_](
                std::uint32_t owner_process_id) {
                // A system compositor can publish a frame while an active
                // client is still visible (for example, a keyboard or volume
                // HUD over a landscape App). In that state the compositor's
                // portrait process is not the orientation owner of the pixels.
                // During Home the client is Exiting instead, so SpringBoard's
                // portrait frame must win. Keep the process owner as the
                // default and use the active client only for system-owned
                // overlay publishes.
                const auto foreground_scene = scenes->foreground_client_scene();
                const auto active_scene = scenes->active_client_scene();
                std::lock_guard lock { state->mach_mutex };
                const auto owner = state->processes.find(owner_process_id);
                const auto owner_is_application =
                    owner != state->processes.end() &&
                    is_application_path(
                        owner->second.executable_path);
                if (!owner_is_application && active_scene &&
                    active_scene->state == ClientSceneState::Active) {
                    if (const auto client = state->processes.find(
                            active_scene->client_process_id);
                        client != state->processes.end()) {
                        return client->second.display_orientation;
                    }
                }
                if (owner != state->processes.end()) {
                    return owner->second.display_orientation;
                }
                if (foreground_scene) {
                    if (const auto process = state->processes.find(
                            foreground_scene->client_process_id);
                        process != state->processes.end()) {
                        return process->second.display_orientation;
                    }
                }
                return DisplayOrientation::Portrait;
            });
    }
    apple80211_hle_.set_event_injection_handler(
        [this](std::uint32_t descriptor, std::uint32_t event) {
            inject_wifi_driver_event(descriptor, event);
        });
    if (!parent) {
        auto resolved = std::move(*configuration);
        shared_state_->display_console.configure(resolved.version);
        shared_state_->darwin_kernel_identity = std::move(resolved.identity);
        configure_darwin_notify_state();
        shared_state_->device_product_type =
            device_model_.identity.product_type;
        shared_state_->device_board_config =
            device_model_.identity.board_config;
        shared_state_->device_hardware_model =
            device_model_.identity.hardware_model();
        shared_state_->device_model_number =
            device_model_.identity.model_number;
        shared_state_->device_ram_bytes = device_model_.memory.ram_bytes;
        shared_state_->graphics_services_capability_memory =
            make_graphics_services_capability_memory(rootfs_, device_model_);
        shared_state_->device_cpu_type = arm_mach_cpu_type;
        shared_state_->graphics_accelerator = device_model_.screen.accelerator;
        shared_state_->audio_hardware_profile = device_model_.audio;
        shared_state_->graphics_driver_bundle =
            device_model_.screen.resolve_driver_bundle(rootfs_);
        shared_state_->framebuffer_service_class =
            (resolved.version >= DarwinGeneration::Ios7)
                ? "AppleCLCD"
                : std::string {
                      device_model_.screen.framebuffer_service_class
                  };
        shared_state_->external_framebuffer =
            device_model_.screen.external_framebuffer;
        shared_state_->ambient_light_sensor =
            device_model_.ambient_light_sensor;
        shared_state_->apple_key_store_available =
            device_model_.keybag.apple_key_store_available;
        shared_state_->effaceable_storage_available =
            device_model_.keybag.effaceable_storage_available;
        shared_state_->virtual_effaceable_storage_available =
            device_model_.keybag.virtual_effaceable_storage_available;
        shared_state_->effaceable_storage_blob =
            device_model_.keybag.virtual_effaceable_storage_blob;
        shared_state_->device_cpu_subtype =
            mach_cpu_subtype_for_model(device_model_.processor.model);
        const auto virtual_baseband =
            device_model_.baseband.transport == BasebandTransport::Virtual;
        const auto offline_baseband =
            device_model_.baseband.transport == BasebandTransport::Offline;
        const auto baseband_device_available =
            virtual_baseband || device_model_.baseband.device_available;
        // Keep the registry/CoreTelephony surface present in Offline mode so
        // stock clients can settle on the normal Offline state. Offline still
        // exposes a fixed mux control endpoint for the daemon's setup ABI, but
        // it only records logical channels; it has no modem input and no
        // host-bound output.
        shared_state_->baseband_device_state.set_available(
            baseband_device_available);
        shared_state_->baseband_device_state.set_transmit_queue_writable(
            baseband_device_available);
        shared_state_->baseband_device_state.set_dynamic_channels_available(
            virtual_baseband ||
            (offline_baseband && baseband_device_available));
        shared_state_->baseband_device_state.set_mux_channel_capacity(
            offline_baseband && baseband_device_available
                ? bsd::baseband_device::offline_mux_channel_capacity
                : 0U);
        shared_state_->baseband_device_state.set_offline_control_enabled(
            offline_baseband);
        shared_state_->mounts.clear();
        // fstab describes available volumes, not already mounted filesystems.
        // The kernel boots from root; userland checks and mounts data
        // afterwards.
        const auto& root_volume = hfs_volumes_.for_guest_path("/");
        shared_state_->mounts.push_back({ "hfs", root_volume.mount_point,
            root_volume.mounted_device, root_volume.mount_flags });
        device_model_.screen.panel = display_state_->geometry();
        shared_state_->display_geometry = device_model_.screen.panel;
        shared_state_->user_interface_geometry =
            device_model_.screen.user_interface;
    }
    hid_event_system_hle_.set_shared_state(shared_state_);
    core_surface_hle_.set_shared_state(shared_state_);
    core_surface_hle_.set_scene_coordinator(scene_coordinator_);
    core_surface_hle_.set_surface_port_handlers(
        [this](std::uint32_t process_id, std::uint32_t surface_id) {
            std::lock_guard lock { shared_state_->mach_mutex };
            return mach_support::create_surface_transport_send_right_locked(
                *shared_state_, *surface_store_, process_id, surface_id);
        },
        [this](std::uint32_t process_id,
            std::uint32_t port_name) -> std::optional<std::uint32_t> {
            std::lock_guard lock { shared_state_->mach_mutex };
            return mach_support::resolve_surface_transport_locked(
                *shared_state_, process_id, port_name);
        });
    opengles_hle_.set_shared_state(shared_state_);
    opengles_hle_.set_scene_coordinator(scene_coordinator_);
    mbx2d_hle_.set_shared_state(shared_state_);
    mobile_framebuffer_hle_.set_shared_state(shared_state_);
    mobile_framebuffer_hle_.set_scene_coordinator(scene_coordinator_);
    mobile_framebuffer_hle_.set_frame_presented_handler(
        [this](std::uint32_t process_id) {
            {
                std::lock_guard lock { shared_state_->mach_mutex };
                shared_state_->mark_foreground_transition_locked(
                    KernelSharedState::ForegroundTransitionMilestone::
                        DestinationFirstFrame,
                    process_id, display_state_->presented_frames());
            }
            graphics_services_input::complete_home_transition_after_present(
                *shared_state_, process_id, scene_coordinator_.get());
        });
    mobile_framebuffer_hle_.set_semantic_presentation_handler(
        [this](std::uint32_t process_id) {
            const auto frame_sequence = display_state_->presented_frames();
            const auto content_revision = display_state_->content_revision();
            std::lock_guard lock { shared_state_->mach_mutex };
            shared_state_->mark_foreground_transition_locked(
                KernelSharedState::ForegroundTransitionMilestone::
                    DestinationFirstFrame,
                process_id, frame_sequence);
            shared_state_->note_foreground_transition_content_change_locked(
                process_id, content_revision);
        });
    register_core_telephony_hle(
        userland_hle_, [this] { return wifi_state_; },
        [this](const WifiSnapshot& before, const WifiSnapshot& after) {
            apply_wifi_transition(before, after);
            apple80211_hle_.publish_state_change(before, after);
        },
        device_model_.baseband.transport != BasebandTransport::Virtual);
    register_dns_configuration_hle(userland_hle_);
    register_app_support_hle(userland_hle_);
    register_lockdown_hle(userland_hle_, activated, lockdown_capabilities);
    register_bluetooth_manager_hle(userland_hle_);
    register_core_crypto_hle(userland_hle_);
    register_memory_routine_hle(userland_hle_,
        arm_architecture_for_model(device_model_.processor.model));
    register_mbx_connect_hle(userland_hle_);
    graphics_services_input::register_springboard_alert_observers(userland_hle_,
        [this](std::uint32_t object,
            graphics_services_input::SpringBoardAlertObservation observation) {
            graphics_services_input::record_springboard_alert_state(
                *shared_state_, object, observation);
        });
    graphics_services_input::register_springboard_lock_observer(
        userland_hle_, [this](bool locked) {
            graphics_services_input::record_springboard_lock_state(
                *shared_state_, locked);
        });
    graphics_services_input::register_application_suspension_observer(
        userland_hle_,
        [this](std::uint32_t process_id, bool suspended) {
            graphics_services_input::record_application_suspension_state(
                *shared_state_, process_id, suspended,
                scene_coordinator_.get());
        },
        [this](std::uint32_t process_id) {
            const auto already_recorded = [&] {
                std::lock_guard lock { shared_state_->mach_mutex };
                return shared_state_->application_touch_suspended &&
                       shared_state_->application_suspension_reason ==
                           KernelSharedState::ApplicationSuspensionReason::
                               Lock &&
                       shared_state_->suspended_application_scene_process_id ==
                           process_id;
            }();
            if (already_recorded)
                return;
            graphics_services_input::suspend_active_application(*shared_state_,
                KernelSharedState::ApplicationSuspensionReason::Lock,
                scene_coordinator_.get(), 0U);
        });
    thread_ports_.emplace(0, process_.thread_port);
    if (!parent) {
        if (!mach_task_identity::initialize_root(*shared_state_, process_)) {
            throw std::runtime_error {
                "failed to initialize root Mach task identity"
            };
        }
        shared_state_->processes[process_.pid] =
            KernelSharedState::ProcessRecord { process_.parent_pid,
                process_.membership, process_.uid, process_.effective_uid,
                process_.gid, process_.effective_gid, process_.groups,
                process_.persona, process_.nice_value, process_.exit_status,
                process_.termination_signal, process_.exited, false, false, { },
                "launchd", "/sbin/launchd", { "/sbin/launchd" },
                { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/var/root",
                    "SHELL=/bin/sh" },
                KernelSharedState::GraphicsInputAbi::Darwin9_0, { }, 0U, { },
                { }, DisplayOrientation::Portrait, { }, 0U };
        shared_state_->processes[process_.pid].execution_policy = process_.execution_policy;
        process_.execution_policy->importance()->set_donor(true);
        shared_state_->processes[process_.pid].memory_status =
            darwin::memorystatus::initial_state(shared_state_->darwin_version);
        shared_state_->processes[process_.pid].syscall_counters =
            task_syscalls_;
        shared_state_->processes[process_.pid].vm_events = task_vm_events_;
    }
    memory_.set_task_vm_events(task_vm_events_);
    install_commpage();
}

void CompatibilityKernel::configure_darwin_notify_state()
{
    darwin_notify_state_hle_.set_version(shared_state_->darwin_version);
    darwin_notify_state_hle_.set_native_server_ready_query(
        [weak_state = std::weak_ptr<KernelSharedState> { shared_state_ }] {
            const auto state = weak_state.lock();
            if (!state)
                return false;
            std::lock_guard lock { state->mach_mutex };
            return state->bootstrap_checked_in_services.contains(
                "com.apple.system.notification_center");
        });
    darwin_notify_state_hle_.set_native_server_provider_query([this] {
        std::call_once(shared_state_->launchd_job_catalog_once, [this] {
            shared_state_->launchd_job_catalog = LaunchdJobCatalog::load(rootfs_);
        });
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto process = shared_state_->processes.find(process_.pid);
        return shared_state_->launchd_job_catalog &&
               process != shared_state_->processes.end() &&
               shared_state_->launchd_job_catalog->executable_provides_service(
                   process->second.executable_path,
                   "com.apple.system.notification_center");
    });
    const auto provider = [state = ringer_switch_state_] {
        return static_cast<std::uint64_t>(state->active());
    };
    darwin_notify_state_hle_.set_provider(
        std::string { ringer_switch_notification_name }, provider);
    darwin_notify_state_hle_.set_provider(
        std::string { springboard_ringer_switch_notification_name }, provider);
    darwin_notify_state_hle_.set_notification_dispatcher(
        [weak_state = std::weak_ptr<KernelSharedState> { shared_state_ }](
            std::uint32_t process_id, std::uint32_t port_name,
            std::uint32_t token) {
            const auto state = weak_state.lock();
            if (!state)
                return;
            std::lock_guard lock { state->mach_mutex };
            const auto destination =
                state->mach_namespaces.resolve(process_id, port_name);
            if (!destination ||
                !state->mach_port_objects.contains(*destination)) {
                return;
            }
            MachMessage message;
            message.bytes.resize(
                darwin::mig_wire::message_header_size, std::byte { 0 });
            const auto write_word = [&message](std::size_t offset,
                                        std::uint32_t value) {
                for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
                    message.bytes[offset + byte] =
                        static_cast<std::byte>(value >> (byte * 8U));
                }
            };
            write_word(darwin::mig_wire::header_bits_offset, 19U);
            write_word(darwin::mig_wire::header_size_offset,
                static_cast<std::uint32_t>(message.bytes.size()));
            write_word(
                darwin::mig_wire::header_remote_port_offset, *destination);
            write_word(darwin::mig_wire::header_identifier_offset, token);
            message.destination = *destination;
            message.sender_pid = 0;
            state->enqueue_mach_message_locked(
                *destination, std::move(message));
        });
}

bool CompatibilityKernel::set_virtual_processor_count(
    std::size_t processor_count)
{
    if (processor_count == 0 ||
        processor_count > std::numeric_limits<std::uint8_t>::max()) {
        return false;
    }
    virtual_processor_count_ = static_cast<std::uint32_t>(processor_count);
    install_commpage();
    return true;
}

void CompatibilityKernel::enqueue_baseband_input(
    std::span<const std::byte> bytes)
{
    shared_state_->baseband_device_state.enqueue_receive(bytes);
}

void CompatibilityKernel::set_baseband_receive_eof(bool eof)
{
    shared_state_->baseband_device_state.set_receive_eof(eof);
}

void CompatibilityKernel::enqueue_touch_input(const TouchInput& input)
{
    const PerformanceLatencyScope latency { PerfLatencyKind::InputEnqueue };
    performance_counters().discard_pending_vsync_callbacks();
    std::uint64_t input_sequence = 0;
    const auto queued =
        hid_event_system_hle_.enqueue_touch(input, &input_sequence);
    wake_graphics_input_receivers();
    const auto enqueued_at = std::chrono::steady_clock::now();
    const auto phase = [phase = input.phase] {
        switch (phase) {
        case TouchPhase::Down:
            return "down";
        case TouchPhase::Move:
            return "move";
        case TouchPhase::Up:
            return "up";
        case TouchPhase::Cancel:
            return "cancel";
        }
        return "unknown";
    }();
    performance_counters().record_diagnostic_input("touch", phase, input.x,
        input.y, queued, input_sequence, enqueued_at);
    if (input.phase != TouchPhase::Move &&
        performance_counters().cpu_source_diagnostics_enabled()) {
        const std::lock_guard lock { shared_state_->mach_mutex };
        output_.line("[perf] launch-intent action=touch phase=" + std::string { phase } +
            " sequence=" + std::to_string(input_sequence) +
            " pending=" + std::to_string(shared_state_->pending_application_launch_touch_sequence.value_or(0U)) +
            " foreground=" + std::to_string(shared_state_->foreground_application_attempt_process_id.value_or(0U)));
    }
    output_.write("[input] touch phase=" + std::string { phase } + " x=" +
                  std::to_string(input.x) + " y=" + std::to_string(input.y) +
                  (queued ? " queued\n" : " ignored (no HID receiver)\n"));
}

void CompatibilityKernel::enqueue_system_button(const SystemButtonInput& input)
{
    enqueue_system_button_impl(input, false);
}

std::optional<std::uint32_t>
CompatibilityKernel::graphics_input_receiver_process_id() const
{
    std::lock_guard lock { shared_state_->mach_mutex };
    const auto service = shared_state_->bootstrap_service_objects.find(
        std::string { graphics_services_input::system_event_service });
    if (service == shared_state_->bootstrap_service_objects.end())
        return std::nullopt;
    const auto port =
        shared_state_->mach_port_objects.lookup(service->second);
    if (!port || port->receive_owner == 0U)
        return std::nullopt;
    const auto process = shared_state_->processes.find(port->receive_owner);
    if (process == shared_state_->processes.end() || process->second.exited)
        return std::nullopt;
    return port->receive_owner;
}

void CompatibilityKernel::enqueue_system_button_impl(
    const SystemButtonInput& input, bool force_home_transition)
{
    const PerformanceLatencyScope latency { PerfLatencyKind::InputEnqueue };
    performance_counters().discard_pending_vsync_callbacks();
    bool wake_button_pressed_while_display_asleep = false;
    bool wake_only_system_button = false;
    if (input.phase == SystemButtonPhase::Down &&
        (input.button == SystemButton::Home ||
            input.button == SystemButton::Lock)) {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (input.button == SystemButton::Home) {
            if (performance_counters().cpu_source_diagnostics_enabled())
                output_.line("[perf] launch-intent action=host-home-reset pending=" +
                    std::to_string(shared_state_->pending_application_launch_touch_sequence.value_or(0U)));
            shared_state_->pending_application_launch_touch_sequence.reset();
        }
        const auto display_asleep =
            shared_state_->requested_display_power_state.value_or(1U) == 0U;
        if (display_asleep && !force_home_transition) {
            wake_button_pressed_while_display_asleep = true;
            wake_only_system_button = true;
        } else if (!force_home_transition &&
                   input.button == SystemButton::Home &&
                   !shared_state_->foreground_application_owns_home_locked() &&
                   (shared_state_->springboard_unlock_touch_pending ||
                       shared_state_->springboard_unlock_touch_active)) {
            // The LCD can already be on while SpringBoard still owns the lock
            // scene. Home is then another wake notification, not an App-exit
            // barrier.
            wake_only_system_button = true;
        }
    }
    if (wake_button_pressed_while_display_asleep) {
        graphics_services_input::record_lock_wake_request(*shared_state_);
    }
    std::uint64_t system_input_sequence = 0;
    const auto result =
        graphics_services_input::enqueue_system_button(
            *shared_state_, input, &system_input_sequence);
    wake_graphics_input_receivers();
    const auto enqueued_at = std::chrono::steady_clock::now();
    // A sleeping Home or Sleep/Wake button is a wake request for SpringBoard,
    // not a new suspend transition. The firmware prepares its lock scene and
    // then requests LCD power through IOKit.
    if ((input.button == SystemButton::Home ||
            input.button == SystemButton::Lock) &&
        input.phase == SystemButtonPhase::Down &&
        (!wake_only_system_button || force_home_transition)) {
        graphics_services_input::suspend_active_application(*shared_state_,
            input.button == SystemButton::Lock
                ? KernelSharedState::ApplicationSuspensionReason::Lock
                : KernelSharedState::ApplicationSuspensionReason::Home,
            scene_coordinator_.get(), system_input_sequence);
    }
    const auto button = [value = input.button] {
        switch (value) {
        case SystemButton::Home:
            return "home";
        case SystemButton::Lock:
            return "lock";
        case SystemButton::VolumeUp:
            return "volume-up";
        case SystemButton::VolumeDown:
            return "volume-down";
        }
        return "unknown";
    }();
    performance_counters().record_diagnostic_input(
        std::string { "button-" } + button,
        input.phase == SystemButtonPhase::Down ? "down" : "up", 0.0F, 0.0F,
        result == graphics_services_input::EnqueueResult::Queued,
        system_input_sequence, enqueued_at);
    output_.write("[input] button=" + std::string { button } + " phase=" +
                  (input.phase == SystemButtonPhase::Down ? "down" : "up") +
                  (result == graphics_services_input::EnqueueResult::Queued
                          ? " queued\n"
                          : " deferred\n"));
}

void CompatibilityKernel::wake_graphics_input_receivers()
{
    if (!mach_message_wake_handler_)
        return;

    std::vector<std::pair<std::uint32_t, std::uint32_t>> receivers;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        auto& candidates = shared_state_->mach_graphics_input_queue_candidates;
        for (auto candidate = candidates.begin(); candidate != candidates.end();) {
            const auto object = *candidate;
            const auto queue = shared_state_->message_queue(object);
            if (queue == nullptr || queue->empty() ||
                !std::any_of(queue->begin(), queue->end(), [&](const auto& message) {
                    return shared_state_->device_mach_messages.metadata(message).graphics_input_sequence != 0U &&
                           shared_state_->device_mach_messages.metadata(message).graphics_input_kind !=
                               DeviceMachMessageMetadata::GraphicsInputKind::
                                   None;
                })) {
                candidate = candidates.erase(candidate);
                continue;
            }
            ++candidate;
            const auto port = shared_state_->mach_port_objects.lookup(object);
            if (!port || port->receive_owner == 0U)
                continue;
            receivers.emplace_back(port->receive_owner, object);
            // A Mach receive may block on a port set rather than on the
            // member port itself.  Host-originated input has no sender CPU
            // whose send path can walk the set links, so notify every set
            // containing this queued member as well.  The app-level wake
            // callback resolves the actual FIFO waiter and keeps the guest
            // receive ABI unchanged.
            if (const auto links =
                shared_state_->mach_port_set_links_by_member.find(object);
                links != shared_state_->mach_port_set_links_by_member.end()) {
                for (const auto& link : links->second) {
                    // Port sets are namespace objects and therefore do not
                    // necessarily have a MachPortObject entry of their own;
                    // the member receive right identifies their owner.
                    receivers.emplace_back(port->receive_owner,
                        link.set_object);
                }
            }
        }
    }

    std::sort(receivers.begin(), receivers.end());
    receivers.erase(std::unique(receivers.begin(), receivers.end()),
        receivers.end());
    if (mach_message_wake_handler_) {
        for (const auto& [process_id, object] : receivers) {
            static_cast<void>(mach_message_wake_handler_(process_id, object));
        }
    }
}

void CompatibilityKernel::set_ringer_switch_active(bool active)
{
    if (!ringer_switch_state_->set_active(active))
        return;
    performance_counters().discard_pending_vsync_callbacks();
    darwin_notify_state_hle_.publish(ringer_switch_notification_name);
    darwin_notify_state_hle_.publish(
        springboard_ringer_switch_notification_name);
    const auto result = graphics_services_input::enqueue_ringer_switch_change(
        *shared_state_, active);
    wake_graphics_input_receivers();
    output_.write(
        "[input] ringer-switch=" + std::string { active ? "ring" : "silent" } +
        (result == graphics_services_input::EnqueueResult::Queued
                ? " queued\n"
                : " deferred\n"));
}

void CompatibilityKernel::toggle_ringer_switch()
{
    const auto active = ringer_switch_state_->toggle();
    performance_counters().discard_pending_vsync_callbacks();
    darwin_notify_state_hle_.publish(ringer_switch_notification_name);
    darwin_notify_state_hle_.publish(
        springboard_ringer_switch_notification_name);
    const auto result = graphics_services_input::enqueue_ringer_switch_change(
        *shared_state_, active);
    wake_graphics_input_receivers();
    output_.write(
        "[input] ringer-switch=" + std::string { active ? "ring" : "silent" } +
        (result == graphics_services_input::EnqueueResult::Queued
                ? " queued\n"
                : " deferred\n"));
}

bool CompatibilityKernel::display_powered_on() const
{
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    return shared_state_->requested_display_power_state.value_or(1U) != 0;
}

std::uint8_t CompatibilityKernel::display_backlight_level() const
{
    return display_state_->backlight_level();
}

void CompatibilityKernel::set_baseband_capture_enabled(bool enabled)
{
    shared_state_->baseband_device_state.set_transmit_capture_enabled(enabled);
}

void CompatibilityKernel::set_baseband_transmit_sink(
    bsd::baseband_device::State::TransmitSink sink)
{
    shared_state_->baseband_device_state.set_transmit_sink(std::move(sink));
}

std::vector<std::byte> CompatibilityKernel::take_baseband_output()
{
    return shared_state_->baseband_device_state.take_transmitted();
}

bool CompatibilityKernel::refresh_display_scanout()
{
    bool power_on = false;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        power_on =
            shared_state_->requested_display_power_state.value_or(1U) != 0U;
    }

    if (!power_on) {
        core_surface_hle_.discard_default_scanout();
        display_state_->set_powered_on(false);
        return false;
    }

    const auto waking = !display_state_->powered_on();
    // Once SpringBoard uses transactional MobileFramebuffer layers, SwapEnd is
    // the sole frame boundary. Polling the legacy default surface here would
    // expose partially rendered offscreen buffers between layer transactions.
    if (mobile_framebuffer_hle_.has_active_layers()) {
        core_surface_hle_.discard_default_scanout();
        display_state_->set_powered_on(true);
        return false;
    }

    // Stage the legacy backing while the panel is still dark, then reveal the
    // retained scanout.  Reversing this order exposes the pre-wake App or a
    // partially cleared SpringBoard buffer for one host frame.
    if (waking) {
        const auto refreshed =
            core_surface_hle_.refresh_default_scanout(memory_, process_.pid);
        if (!core_surface_hle_.default_scanout_pending())
            display_state_->set_powered_on(true);
        if (refreshed) {
            output_.write(
                "[display] scanout pid=" + std::to_string(process_.pid) +
                " frame=" + std::to_string(display_state_->presented_frames()) +
                "\n");
        }
        return refreshed;
    }

    display_state_->set_powered_on(true);
    const auto now = shared_state_->clock.now();
    // A completed readback belongs to the already scheduled frame. Consume it
    // on its native completion wake without advancing the next vsync deadline.
    if (!core_surface_hle_.default_scanout_ready()) {
        if (next_display_scanout_deadline_ &&
            now < *next_display_scanout_deadline_)
            return false;
        next_display_scanout_deadline_ =
            now + iokit_abi::display_vsync::period_absolute_time;
    }
    const auto refreshed =
        core_surface_hle_.refresh_default_scanout(memory_, process_.pid);
    if (refreshed) {
        output_.write(
            "[display] scanout pid=" + std::to_string(process_.pid) +
            " frame=" + std::to_string(display_state_->presented_frames()) +
            "\n");
    }
    return refreshed;
}

bool CompatibilityKernel::owns_display_scanout() const
{
    const auto backing =
        surface_store_->find(iokit_abi::mobile_framebuffer_default_surface_id);
    return backing && backing->provenance.producer_process_id == process_.pid;
}


void CompatibilityKernel::prepare_exec(std::size_t processor_id)
{
    process_.execution_policy->importance()->reset_legacy();
    abandon_file_io();
    signal_state_.exec(processor_id);
    signal_sender_ = { };
    release_close_on_exec_descriptors();
    std::erase_if(thread_working_directories_, [processor_id](const auto& entry) {
        return entry.first != processor_id;
    });
    install_commpage();
    hid_event_system_hle_.reset(process_.pid);
    iokit_method_hle_.reset();
    userland_hle_.reset_mappings();
    darwin_notify_state_hle_.reset();
    core_audio_hle_.reset();
    userland_hle_.record_loaded_image(process_image_);
    apple80211_hle_.reset(process_.pid);
    core_surface_hle_.reset();
    opengles_hle_.reset();
    mbx2d_hle_.reset();
    mobile_framebuffer_hle_.reset();
    next_display_scanout_deadline_.reset();
    // execsigs resets caught handlers. Ignored dispositions and the caller's
    // signal mask survive replacement of its address space.
    reset_signal_actions_for_exec();
    alternate_signal_stacks_.clear();
    reset_pthread_runtime();
    // The process-private workqueue kqueue belongs to the old pthread
    // runtime and its knote udata points into the replaced address space.
    kqueues_.erase(darwin::kqueue::workqueue_descriptor);
    kqueue_events_.erase(darwin::kqueue::workqueue_descriptor);
    apply_psynch_mutex_qos(shared_state_->psynch_runtime->clear_process(process_.pid));
    const auto current_thread_port =
        thread_ports_.find(processor_id) != thread_ports_.end()
            ? thread_ports_.at(processor_id)
            : process_.thread_port;
    std::optional<std::uint32_t> surviving_thread_object;
    std::optional<std::uint32_t> surviving_thread_policy;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        mach_support::reset_task_trace_memory_locked(*shared_state_, process_.pid);
        if (const auto task = shared_state_->task_thread_port_objects.find(process_.pid);
            task != shared_state_->task_thread_port_objects.end()) {
            if (const auto current =
                    task->second.find(static_cast<std::uint32_t>(processor_id));
                current != task->second.end())
                surviving_thread_object = current->second;
        }
        if (!surviving_thread_object) {
            surviving_thread_object = shared_state_->mach_namespaces.resolve(
                process_.pid, current_thread_port);
        }
        if (surviving_thread_object) {
            if (const auto policy = process_.thread_disk_io_policies.find(
                    *surviving_thread_object);
                policy != process_.thread_disk_io_policies.end()) {
                surviving_thread_policy = policy->second;
            }
        }
        shared_state_->task_thread_port_objects.erase_task(process_.pid);
        if (surviving_thread_object) {
            shared_state_->task_thread_port_objects.set(process_.pid,
                static_cast<std::uint32_t>(processor_id), *surviving_thread_object);
        }
    }
    process_.thread_disk_io_policies.clear();
    if (surviving_thread_object && surviving_thread_policy) {
        process_.thread_disk_io_policies.emplace(
            *surviving_thread_object, *surviving_thread_policy);
    }
    thread_ports_.clear();
    thread_ports_.emplace(processor_id, current_thread_port);
    last_delivered_graphics_inputs_.clear();
    disabled_thread_signals_.clear();
    pending_thread_aborts_.clear();
    pending_bsd_entries_.clear();
    cancel_thread_waits();
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        shared_state_->cancel_mach_sends_locked(process_.pid);
        shared_state_->cancel_mach_receives_locked(process_.pid);
    }
    exception_delivery_.clear(*shared_state_);
    synchronous_exceptions_.clear();
    cancel_workqueue_kevent_wait();
    clear_ulock_waits();
    scheduler_yields_.clear();
    scheduler_handoffs_.clear();
    aio_completions_.clear();
}

std::size_t CompatibilityKernel::install_mapped_user_image(Cpu& cpu,
    const std::filesystem::path& image_path, std::uint32_t mapping_address,
    std::uint32_t mapping_size, std::uint64_t file_offset,
    bool shared_cache_mapping, std::shared_ptr<const MachOImage> prepared_image)
{
    const auto diagnostics_enabled =
        performance_counters().cpu_source_diagnostics_enabled();
    auto phase_started = diagnostics_enabled
                             ? std::chrono::steady_clock::now()
                             : std::chrono::steady_clock::time_point { };
    const auto checkpoint = [&](std::uint32_t phase) {
        if (!diagnostics_enabled)
            return;
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                now - phase_started);
        performance_counters().record_diagnostic_svc_dispatch(
            PerfDiagnosticSourceKind::MappedImagePhase, process_.pid, phase,
            static_cast<std::uint64_t>(elapsed.count()));
        phase_started = std::chrono::steady_clock::now();
    };
    // A dyld shared-cache mapping is backed by a container/subcache rather than
    // by a standalone Mach-O file. Its image header and linkedit data are
    // distributed across cache mappings, so MachOImage::parse(path) cannot be
    // used here. HLE patching also must not write into shared cache __TEXT;
    // the cache image is parsed at its container offset and patched through
    // MAP_PRIVATE/COW pages instead.
    const auto architecture =
        arm_architecture_for_model(device_model_.processor.model);
    constexpr std::string_view uikit_image { "/UIKit.framework/UIKit" };
    constexpr std::string_view graphics_services_image {
        "/GraphicsServices.framework/GraphicsServices"
    };
    constexpr std::string_view quartz_core_image {
        "/QuartzCore.framework/QuartzCore"
    };
    constexpr std::string_view ioaccelerator_image {
        "/IOAccelerator.framework/IOAccelerator"
    };
    const auto apply_image_abi =
        [&](std::string_view logical_image_path,
            const std::filesystem::path& source_path,
            std::optional<std::uint64_t> image_header_offset,
            std::optional<ContentIdentity> source_identity,
            std::shared_ptr<const MachOImage> parsed_image = { }) {
            const auto path = std::string { logical_image_path };
            if (path.ends_with(uikit_image)) {
                std::lock_guard mach_lock { shared_state_->mach_mutex };
                if (const auto process =
                        shared_state_->processes.find(process_.pid);
                    process != shared_state_->processes.end() &&
                    process->second.graphics_input_abi ==
                        KernelSharedState::GraphicsInputAbi::LegacyMouse) {
                    process->second.graphics_input_abi =
                        KernelSharedState::GraphicsInputAbi::Darwin9_0;
                }
                return;
            }
            if (!path.ends_with(graphics_services_image) &&
                !path.ends_with(quartz_core_image) &&
                !path.ends_with(ioaccelerator_image)) {
                return;
            }

            if (image_header_offset && !parsed_image)
                return;
            const auto image =
                parsed_image
                    ? std::move(parsed_image)
                    : std::make_shared<MachOImage>(MachOImage::parse(
                          source_path, architecture, std::move(source_identity),
                          ImmutableSnapshotKind::RuntimeHot,
                          image_header_offset));
            if (path.ends_with(ioaccelerator_image)) {
                if (const auto profile = IOAccelEventAbi::detect(*image)) {
                    std::lock_guard mach_lock { shared_state_->mach_mutex };
                    shared_state_->ioaccel_event_abi = *profile;
                }
                return;
            }
            if (path.ends_with(graphics_services_image)) {
                const auto profile =
                    GraphicsServicesInputAbi::detect(*image);
                if (!profile)
                    return;
                std::lock_guard mach_lock { shared_state_->mach_mutex };
                if (const auto process =
                        shared_state_->processes.find(process_.pid);
                    process != shared_state_->processes.end() &&
                    process->second.graphics_input_abi != *profile) {
                    process->second.graphics_input_abi = *profile;
                    output_.write(
                        "[input] GraphicsServices touch ABI profile=" +
                        std::string {
                            GraphicsServicesInputAbi::for_abi(*profile)
                                .name } +
                        " pid=" + std::to_string(process_.pid) + "\n");
                }
                return;
            }

            const auto profile = CoreAnimationRemoteAbi::detect(*image);
            if (!profile)
                return;
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            if (const auto process =
                    shared_state_->processes.find(process_.pid);
                process != shared_state_->processes.end() &&
                process->second.core_animation_remote_abi != profile) {
                process->second.core_animation_remote_abi = *profile;
                output_.write("[scene] CoreAnimation remote profile=" +
                              std::string { profile->name } +
                              " pid=" + std::to_string(process_.pid) + "\n");
            }
        };
    std::size_t installed = 0;
    const auto* cache = dyld_shared_cache_for(image_path);
    if (cache != nullptr) {
        if (mapping_size == 0U ||
            file_offset >
                std::numeric_limits<std::uint64_t>::max() - mapping_size) {
            return 0;
        }
        const auto source_file = std::find_if(cache->files().begin(),
            cache->files().end(), [&](const DyldCacheFileView& file) {
                return std::filesystem::path { file.path } == image_path;
            });
        if (source_file == cache->files().end())
            return 0;
        const auto source_file_index = static_cast<std::uint32_t>(
            std::distance(cache->files().begin(), source_file));
        static_cast<void>(
            userland_hle_.resolve_mapped_shared_cache_data_symbols(
                image_path, mapping_address, mapping_size, file_offset));
        const auto image_indices = cache->images_intersecting_file_range(
            source_file_index, file_offset, mapping_size);
        for (const auto image_index : image_indices) {
            if (image_index >= cache->images().size())
                continue;
            const auto& image = cache->images()[image_index];
            const auto header = std::find_if(image.executable_ranges.begin(),
                image.executable_ranges.end(),
                [&](const DyldCacheRange& range) {
                    return range.address == image.unslid_load_address &&
                           range.file_index == source_file_index;
                });
            if (header == image.executable_ranges.end())
                continue;
            const auto& source = *source_file;
            const auto profile_relevant =
                image.path.ends_with(graphics_services_image) ||
                image.path.ends_with(quartz_core_image) ||
                image.path.ends_with(ioaccelerator_image);
            std::shared_ptr<const MachOImage> parsed_image;
            if (profile_relevant) {
                parsed_image = cache->parse_image(image.index, architecture);

            }
            installed += userland_hle_.install_mapped_shared_cache_image(cpu,
                process_.pid, image.path, std::filesystem::path { source.path },
                header->file_offset, mapping_address, mapping_size, file_offset,
                source.content_identity, architecture, parsed_image,
                source_file_index, image.index);
            apply_image_abi(image.path,
                std::filesystem::path { source.path }, header->file_offset,
                source.content_identity, std::move(parsed_image));
        }
    } else if (!shared_cache_mapping) {
        installed =
            userland_hle_.install_mapped_image(cpu, process_.pid, image_path,
                mapping_address, mapping_size, file_offset, architecture,
                prepared_image);
    }
    const auto cache_mapping = shared_cache_mapping || cache != nullptr;
    checkpoint(1U);
    if (!cache_mapping && mapped_executable_handler_) {
        mapped_executable_handler_(
            image_path, mapping_address, mapping_size, file_offset);
    }
    checkpoint(2U);
    if (cache_mapping) {
        checkpoint(3U);
        return installed;
    }
    apply_image_abi(
        image_path.generic_string(), image_path, std::nullopt, std::nullopt,
        std::move(prepared_image));
    checkpoint(3U);
    return installed;
}

void CompatibilityKernel::install_main_image_hle(
    Cpu& cpu, std::shared_ptr<const MachOImage> image)
{
    for (const auto& segment : image->segments()) {
        if (segment.file_size == 0)
            continue;
        static_cast<void>(install_mapped_user_image(cpu, image->path(),
            segment.vm_address, segment.file_size, segment.file_offset,
            false, image));
    }
}

void CompatibilityKernel::set_process_image(std::string_view guest_path,
    std::span<const std::byte> code_signature_entitlements,
    const MachOImage* dynamic_linker, const MachOImage* executable)
{
    process_image_ = guest_path;
    if (is_application_path(guest_path) &&
        guest_working_directory_ == std::filesystem::path { "/" }) {
        guest_working_directory_ =
            std::filesystem::path { guest_path }
                .parent_path()
                .lexically_normal();
        output_.write(
            "[vfs] application-cwd " +
            guest_working_directory_.string() + "\n");
    }
    auto name = std::filesystem::path { guest_path }.filename().string();
    if (name.empty())
        name = "unknown";
    if (name.size() > 16)
        name.resize(16);
    auto& record = shared_state_->processes[process_.pid];
    const auto new_process_incarnation =
        record.incarnation == 0U || record.exited;
    record.parent_pid = process_.parent_pid;
    record.membership = process_.membership;
    record.execution_policy = process_.execution_policy;
    record.uid = process_.uid;
    record.effective_uid = process_.effective_uid;
    record.gid = process_.gid;
    record.effective_gid = process_.effective_gid;
    record.groups = process_.groups;
    record.audit_session_id = process_.audit_session_id;
    record.nice_value = process_.nice_value;
    if (new_process_incarnation) {
        record.start_wall_nanoseconds = shared_state_->clock.wall_time();
        if (const auto parent = shared_state_->processes.find(process_.parent_pid);
            parent != shared_state_->processes.end())
            record.parent_incarnation = parent->second.incarnation;
        record.memory_status =
            darwin::memorystatus::initial_state(shared_state_->darwin_version);
        record.incarnation = shared_state_->next_process_incarnation++;
        if (record.incarnation == 0U)
            record.incarnation = shared_state_->next_process_incarnation++;
        record.pid_suspended = false;
        record.signal_stopped = false;
        record.child_wait_status = { };
        record.voluntary_context_switches = 0;
        // A reused PID denotes a new task. Ordinary exec retains its history.
        if (record.exited) {
            task_vm_events_ = std::make_shared<TaskVmEvents>();
            memory_.set_task_vm_events(task_vm_events_);
        }
        record.vm_events = task_vm_events_;
        record.children_resource_usage = { };
        record.exit_resource_usage = { };
    }
    record.exited = false;
    userland_hle_.set_process_incarnation(record.incarnation);
    record.in_vfork = false;
    record.has_executed = true;
    record.executable_uuid = executable && executable->uuid()
        ? *executable->uuid() : std::array<std::byte, 16> { };
    record.audit_identity_version = shared_state_->next_audit_identity_version++;
    record.exit_status = 0;
    record.termination_signal = 0;
    record.command = std::move(name);
    record.executable_path = std::string { guest_path };
    // The loader maps dyld at its preferred address. Publish the live native
    // section, which dyld itself fills as images are loaded and unloaded.
    record.dyld_all_image_info_address = 0;
    record.dyld_all_image_info_size = 0;
    if (dynamic_linker != nullptr) {
        for (const auto& segment : dynamic_linker->segments()) {
            for (const auto& section : segment.sections) {
                if (section.segment == "__DATA" &&
                    section.name == "__all_image_info") {
                    record.dyld_all_image_info_address = section.address;
                    record.dyld_all_image_info_size = section.size;
                }
            }
        }
    }
    if (!shared_state_->platform_trust_cache) {
        shared_state_->platform_trust_cache.emplace();
        const auto path = rootfs_.parent_path() / "firmware" / "kernelcache.macho";
        std::ifstream file { path, std::ios::binary | std::ios::ate };
        if (file && file.tellg() > 0 && file.tellg() <= 256 * 1024 * 1024) {
            std::vector<std::byte> bytes(static_cast<std::size_t>(file.tellg()));
            file.seekg(0);
            if (file.read(reinterpret_cast<char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()))) {
                *shared_state_->platform_trust_cache = PlatformTrustCache::from_kernel(bytes);
                output_.write("[codesign] platform trust entries=" +
                    std::to_string(shared_state_->platform_trust_cache->size()) + "\n");
            }
        }
    }
    record.code_signing_flags = 0;
    record.code_signing_identity.clear();
    if (const auto signature = executable ? executable->code_signature() : std::nullopt;
        signature && shared_state_->platform_trust_cache->contains(signature->hash)) {
        // XNU kern_exec propagates executable policy flags, not arbitrary
        // process-status bits from the on-disk CodeDirectory.
        constexpr std::uint32_t executable_policy_mask = 0x00703b00U;
        record.code_signing_flags = 0x04000001U |
            (signature->flags & executable_policy_mask);
        record.code_signing_identity = signature->identifier;
    }
    record.code_signature_entitlements.assign(
        code_signature_entitlements.begin(), code_signature_entitlements.end());
    record.display_orientation =
        detect_application_display_orientation(rootfs_, guest_path);
    record.application_display = detect_application_display(rootfs_,
        guest_path, shared_state_->user_interface_geometry);
    if (record.application_display.kind !=
        ApplicationDisplayMode::Native) {
        output_.write("[display] application profile=iphone-compatibility-1x "
                      "pid=" + std::to_string(process_.pid) + "\n");
    }
    if (record.display_orientation != DisplayOrientation::Portrait) {
        output_.write("[display] application orientation=" +
                      std::string { display_orientation_name(
                          record.display_orientation) } +
                      " pid=" + std::to_string(process_.pid) + "\n");
    }
    record.graphics_input_abi =
        KernelSharedState::GraphicsInputAbi::LegacyMouse;
    if (record.arguments.empty())
        record.arguments.push_back(record.executable_path);
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        auto& events = shared_state_->process_kevent_states[process_.pid];
        ++events.exec_generation;
        if (events.exec_generation == 0U)
            events.exec_generation = 1U;
        events.events.signal();
    }
}

void CompatibilityKernel::set_process_arguments(
    const std::vector<std::string>& arguments,
    const std::vector<std::string>& environment)
{
    auto& record = shared_state_->processes[process_.pid];
    record.arguments = arguments;
    record.environment = environment;
}

std::optional<KernelSharedState::DescriptorTransfer>
CompatibilityKernel::export_descriptor(std::uint32_t fd) const
{
    for (unsigned depth = 0; depth < 256; ++depth) {
        const auto duplicate = duplicated_descriptors_.find(fd);
        if (duplicate == duplicated_descriptors_.end())
            break;
        fd = duplicate->second;
    }
    if (const auto file = file_descriptors_.find(fd);
        file != file_descriptors_.end()) {
        KernelSharedState::DescriptorTransfer transfer;
        transfer.kind = KernelSharedState::DescriptorTransfer::Kind::File;
        transfer.file_path = file->second;
        if (const auto offset = file_offsets_.find(fd); offset != file_offsets_.end())
            transfer.file_offset = offset->second;
        if (const auto flags = file_status_flags_.find(fd);
            flags != file_status_flags_.end())
            transfer.file_status_flags = flags->second;
        if (const auto description = regular_file_open_descriptions_.find(fd);
            description != regular_file_open_descriptions_.end()) {
            transfer.regular_file_open_description = description->second;
        }
        if (const auto block = virtual_block_descriptors_.find(fd);
            block != virtual_block_descriptors_.end()) {
            transfer.block_device = block->second;
        }
        return transfer;
    }
    const auto virtual_descriptor = virtual_descriptors_.find(fd);
    if (virtual_descriptor == virtual_descriptors_.end())
        return std::nullopt;
    KernelSharedState::DescriptorTransfer transfer;
    transfer.kind = KernelSharedState::DescriptorTransfer::Kind::Virtual;
    transfer.virtual_type = virtual_descriptor->second;
    if (const auto semaphore = posix_semaphore_descriptors_.find(fd);
        semaphore != posix_semaphore_descriptors_.end()) {
        transfer.posix_semaphore = semaphore->second;
    }
    if (const auto flags = file_status_flags_.find(fd);
        flags != file_status_flags_.end())
        transfer.file_status_flags = flags->second;
    else
        transfer.file_status_flags = darwin::open_flag::read_write;
    if (const auto baseband = baseband_open_description(fd))
        transfer.baseband_open_description = baseband;
    if (const auto endpoint = socket_pair_endpoints_.find(fd);
        endpoint != socket_pair_endpoints_.end()) {
        transfer.socket_endpoint = endpoint->second;
    }
    if (const auto listener = unix_listener_states_.find(fd);
        listener != unix_listener_states_.end()) {
        transfer.unix_listener_state = listener->second;
    }
    if (const auto state = route_socket_states_.find(fd);
        state != route_socket_states_.end()) {
        transfer.route_socket_state = state->second;
    }
    if (const auto socket = virtual_udp_sockets_.find(fd);
        socket != virtual_udp_sockets_.end()) {
        transfer.virtual_udp_socket = socket->second;
    }
    if (const auto socket = isolated_stream_sockets_.find(fd);
        socket != isolated_stream_sockets_.end()) {
        transfer.isolated_stream_socket = socket->second;
    }
    // Passing a descriptor retains its open socket, including queued rights
    // after the sender closes the original fd. Import must share this state.
    if (const auto socket = host_sockets_.find(fd); socket != host_sockets_.end()) {
        transfer.host_socket = socket->second;
    }
    if (const auto endpoint = kernel_control_endpoints_.find(fd);
        endpoint != kernel_control_endpoints_.end()) {
        transfer.kernel_control_endpoint = endpoint->second;
    }
    if (const auto bound = bound_socket_names_.find(fd);
        bound != bound_socket_names_.end()) {
        transfer.bound_name = bound->second;
    }
    if (const auto options = socket_options_.find(fd);
        options != socket_options_.end()) {
        transfer.socket_options = options->second;
    }
    transfer.listening = listening_sockets_.contains(fd);
    if (const auto queue = kqueues_.find(fd); queue != kqueues_.end()) {
        transfer.kqueue_registrations = queue->second;
    }
    return transfer;
}

std::optional<std::uint32_t> CompatibilityKernel::import_descriptor(
    const KernelSharedState::DescriptorTransfer& transfer)
{
    const auto fd = allocate_file_descriptor();
    if (!fd)
        return std::nullopt;
    if (transfer.kind == KernelSharedState::DescriptorTransfer::Kind::File) {
        file_descriptors_[*fd] = transfer.file_path;
        file_offsets_[*fd] = transfer.file_offset;
        file_status_flags_[*fd] = transfer.file_status_flags;
        if (transfer.regular_file_open_description) {
            regular_file_open_descriptions_[*fd] =
                transfer.regular_file_open_description;
        } else {
            static_cast<void>(ensure_regular_file_open_description(*fd));
        }
        if (transfer.block_device) {
            virtual_block_descriptors_[*fd] = *transfer.block_device;
        }
    } else {
        virtual_descriptors_[*fd] = transfer.virtual_type;
        if (transfer.posix_semaphore) {
            posix_semaphore_descriptors_[*fd] = transfer.posix_semaphore;
        }
        file_status_flags_[*fd] = transfer.file_status_flags;
        if (transfer.baseband_open_description) {
            baseband_open_descriptions_[*fd] =
                transfer.baseband_open_description;
        }
        if (transfer.virtual_type == "route-socket") {
            std::lock_guard route_lock { shared_state_->route_socket_mutex };
            route_socket_states_[*fd] =
                transfer.route_socket_state
                    ? transfer.route_socket_state
                    : std::make_shared<KernelSharedState::RouteSocketState>(
                          KernelSharedState::RouteSocketState {
                              shared_state_->next_route_socket_identifier++,
                              shared_state_->next_route_message_identifier,
                              0 });
        }
        if (transfer.socket_endpoint) {
            socket_pair_endpoints_[*fd] = *transfer.socket_endpoint;
        }
        if (transfer.virtual_udp_socket) {
            virtual_udp_sockets_[*fd] = transfer.virtual_udp_socket;
        }
        if (transfer.isolated_stream_socket) {
            isolated_stream_sockets_[*fd] = transfer.isolated_stream_socket;
        }
        if (transfer.socket_options) {
            socket_options_[*fd] = transfer.socket_options;
        }
        if (transfer.host_socket) {
            host_sockets_[*fd] = transfer.host_socket;
        }
        if (transfer.kernel_control_endpoint) {
            kernel_control_endpoints_[*fd] = transfer.kernel_control_endpoint;
        }
        if (transfer.unix_listener_state) {
            unix_listener_states_[*fd] = transfer.unix_listener_state;
        }
        if (!transfer.bound_name.empty()) {
            bound_socket_names_[*fd] = transfer.bound_name;
        }
        if (transfer.listening)
            listening_sockets_.insert(*fd);
        if (!transfer.kqueue_registrations.empty() ||
            transfer.virtual_type == "kqueue") {
            kqueues_[*fd] = transfer.kqueue_registrations;
        }
    }
    // SCM_RIGHTS never propagates FD_CLOEXEC to the newly installed fd.
    descriptor_flags_[*fd] = 0;
    return fd;
}

bool CompatibilityKernel::deliver_pending_event(Cpu& cpu)
{
    const PerformanceLatencyScope latency { PerfLatencyKind::KernelEventDelivery,
        performance_counters().cpu_source_diagnostics_enabled() };
    std::lock_guard lock { mutex_ };
    if (deliver_pending_signal(cpu))
        return true;
    bool delivered = false;
    const auto processor = cpu.processor_id();
    if (userland_hle_.pending_call(processor)) {
        userland_hle_.service_host_completions();
        delivered = !process_.exited &&
                    userland_hle_.complete_pending_call(cpu, process_.pid);
        if (delivered) {
            if (!pending_thread_aborts_.empty())
                static_cast<void>(complete_thread_abort(cpu));
            if (signal_state_.ready(processor))
                static_cast<void>(process_pending_signals(processor));
            static_cast<void>(deliver_pending_signal(cpu));
        }
        refresh_pending_event_processor_locked(processor);
        return delivered;
    }
    auto& record = *thread_waits_[processor];
    [[maybe_unused]] const auto generation = record.generation;
    delivered = complete_thread_wait(cpu);
    assert(record.kind == WaitKind::None || record.result == WaitResult::Waiting ||
        record.generation != generation);
    if (!pending_thread_aborts_.empty())
        delivered = complete_thread_abort(cpu) || delivered;
    if (delivered && signal_state_.ready(processor) &&
        process_pending_signals(processor))
        cpu.request_guest_preemption();
    if (process_.exited)
        cpu.halt(Dynarmic::HaltReason::UserDefined1);
    delivered = deliver_pending_signal(cpu) || delivered;
    refresh_pending_event_processor_locked(processor);
    return delivered;
}

void CompatibilityKernel::service_pending_events()
{
    const PerformanceLatencyScope latency { PerfLatencyKind::KernelEventPoll,
        performance_counters().cpu_source_diagnostics_enabled() };
    EventPollDiagnostics poll_diagnostics { output_ };
    std::lock_guard lock { mutex_ };
    HostSocketEvents::instance().commit();
    service_completed_file_renames();
    service_file_io();
    opengles_hle_.service_graphics_completions(!process_.exited);
    mbx2d_hle_.service_graphics_completions();
    mobile_framebuffer_hle_.service_graphics_completions();
    userland_hle_.service_host_completions();
    // Host scanout has no guest HLE observer. Consume its retained completion
    // at the same serial boundary even when no guest thread is runnable.
    if (!process_.exited && core_surface_hle_.default_scanout_ready()) {
        if (owns_display_scanout())
            static_cast<void>(refresh_display_scanout());
        else
            core_surface_hle_.discard_default_scanout();
    }
    const auto guest_now = shared_state_->clock.now();
    hid_event_system_hle_.service_deadlines(guest_now);
    service_host_wait_completions();
    while (!scheduled_wifi_driver_events_.empty() &&
        scheduled_wifi_driver_events_.begin()->first <= guest_now) {
        const auto previous_deadline = next_wifi_driver_event_deadline();
        const auto event = scheduled_wifi_driver_events_.begin()->second;
        scheduled_wifi_driver_events_.erase(scheduled_wifi_driver_events_.begin());
        if (next_wifi_driver_event_deadline() != previous_deadline)
            note_timer_deadline_transition();
        inject_wifi_driver_event(0, event);
    }
    expire_thread_waits(guest_now);
    poll_diagnostics.checkpoint(EventPollDiagnostics::Phase::Deadline);
    const auto workqueue_deadline = workqueue_kevent_deadline();
    const auto workqueue_timer_due =
        workqueue_deadline && guest_now >= *workqueue_deadline;
    if (workqueue_kevent_redrive_ || workqueue_timer_due) {
        poll_diagnostics.checkpoint(EventPollDiagnostics::Phase::Redrive);
        poll_diagnostics.redriven();
        static_cast<void>(request_workqueue_kevents(nullptr));
    }
}

std::optional<std::size_t> CompatibilityKernel::next_ready_event()
{
    std::lock_guard lock { mutex_ };
    while (!ready_signal_processors_.empty()) {
        const auto processor = *ready_signal_processors_.begin();
        if (caught_signal_ready(processor))
            return processor;
        ready_signal_processors_.erase(processor);
    }
    if (const auto processor = userland_hle_.next_ready_call())
        return processor;
    if (!wait_completions_.ready().empty())
        return wait_completions_.ready().front().processor;
    return std::nullopt;
}

std::optional<std::chrono::steady_clock::time_point>
CompatibilityKernel::next_host_event_poll_deadline()
{
    std::lock_guard lock { mutex_ };
    if (host_completions_->pending() || userland_hle_.host_completions_pending() ||
        userland_hle_.next_ready_call() || !ready_signal_processors_.empty() ||
        shared_state_->io_events->pending() ||
        workqueue_kevent_redrive_)
        return std::chrono::steady_clock::now();
    const auto io_deadline = shared_state_->io_events->next_deadline();
    if (shared_state_->file_io.needs_service(process_.pid) ||
        shared_state_->file_rename_host_completions->pending())
        return std::chrono::steady_clock::now();
    if (!wait_completions_.ready().empty())
        return std::chrono::steady_clock::now();
    return io_deadline;
}

bool CompatibilityKernel::has_pending_event_locked(
    std::size_t processor) const
{
    return userland_hle_.pending_call(processor) ||
           exception_delivery_.waiting(processor) ||
           thread_wait_kind(processor) != WaitKind::None;
}

void CompatibilityKernel::refresh_pending_event_processor_locked(
    std::size_t processor, const BsdSyscallContext* entry)
{
    const auto event = has_pending_event_locked(processor);
    const auto blocked = event;
    // Reuse the continuation walk: ordinary BSD calls retain no snapshot or
    // heap allocation. Preserve the outer entry before syscall(0) shifts its
    // arguments or a blocking handler publishes a provisional return value.
    if (entry && blocked)
        pending_bsd_entries_.insert_or_assign(processor, *entry);
    else if (!blocked && !pending_bsd_entries_.empty())
        pending_bsd_entries_.erase(processor);
    if (caught_signal_ready(processor))
        ready_signal_processors_.insert(processor);
    else
        ready_signal_processors_.erase(processor);
}

std::optional<std::uint64_t>
CompatibilityKernel::take_last_delivered_graphics_input(std::size_t processor)
{
    std::lock_guard lock { mutex_ };
    const auto found = last_delivered_graphics_inputs_.find(processor);
    if (found == last_delivered_graphics_inputs_.end())
        return std::nullopt;
    const auto sequence = found->second;
    last_delivered_graphics_inputs_.erase(found);
    return sequence;
}

void CompatibilityKernel::wait_on_timer(Cpu& cpu, PendingTimer pending)
{
    auto& record = thread_wait_record(cpu.processor_id());
    const auto deadline = pending.deadline;
    auto object = reinterpret_cast<std::uintptr_t>(&record);
    bool ready = false;
    if (pending.bootstrap_retry) {
        // Only the bootstrap registration state belongs to the Mach lock.
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto& generation = shared_state_->bootstrap_service_generations.at(
            pending.bootstrap_retry->service_name);
        object = reinterpret_cast<std::uintptr_t>(&generation);
        ready = generation != pending.bootstrap_retry->observed_generation;
    }
    record.continuation = std::move(pending);
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::Timer,
        { WaitKind::Timer, object }, deadline);
    if (ready)
        shared_state_->waitq.clear_wait(record, WaitResult::Awakened);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::complete_timer(Cpu& cpu, const PendingTimer& pending,
    std::uint32_t result)
{
    if (pending.kind == PendingTimerKind::ClockSleep &&
        pending.wakeup_time_address) {
        const auto now = pending.calendar_clock
                             ? shared_state_->clock.wall_time()
                             : shared_state_->clock.now();
        const auto seconds = static_cast<std::uint32_t>(
            now / darwin::mach::clock::nanoseconds_per_second);
        const auto nanoseconds = static_cast<std::uint32_t>(
            now % darwin::mach::clock::nanoseconds_per_second);
        // XNU clock_sleep_trap deliberately ignores copyout's result.
        static_cast<void>(memory_.write32(
            *pending.wakeup_time_address +
                darwin::mach::clock::timespec_seconds_offset,
            seconds));
        static_cast<void>(memory_.write32(
            *pending.wakeup_time_address +
                darwin::mach::clock::timespec_nanoseconds_offset,
            nanoseconds));
    }
    cpu.registers()[0] = result;
    cpu.clear_halt();
}

std::string CompatibilityKernel::wait_reason(std::size_t processor) const
{
    if (const auto sequence = userland_hle_.pending_call_sequence(processor))
        return "graphics-hle(sequence=" + std::to_string(*sequence) + ")";
    if (thread_wait_kind(processor) == WaitKind::FileIo)
        return "file-io(fd=" + std::to_string(
            std::get<std::shared_ptr<FileIoOperation>>(thread_waits_[processor]->continuation)->descriptor) + ")";
    if (thread_wait_kind(processor) == WaitKind::AioSuspend)
        return "aio_suspend";
    if (thread_wait_kind(processor) == WaitKind::FileRename)
        return "rename";
    if (thread_wait_kind(processor) == WaitKind::FilesystemDispatch)
        return "filesystem namespace";
    if (thread_wait_kind(processor) == WaitKind::ProcessImage)
        return "process-image";
    if (thread_wait_kind(processor) == WaitKind::FilePageFault)
        return "file-page(address=" + std::to_string(
            std::get<FilePageFault>(thread_waits_[processor]->continuation).address) + ")";
    if (thread_wait_kind(processor) == WaitKind::FileMapping)
        return "mmap(fd=" + std::to_string(
            std::get<PendingFileMapping>(thread_waits_[processor]->continuation).arguments[4]) + ")";
    if (thread_wait_kind(processor) == WaitKind::Flock) {
        const auto* pending = &std::get<PendingFlock>(thread_waits_[processor]->continuation);
        return "flock(fd=" + std::to_string(pending->fd) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::RecordLock) {
        const auto* pending = &std::get<PendingRecordLock>(thread_waits_[processor]->continuation);
        const auto& wait = *pending;
        const auto file = file_descriptors_.find(wait.fd);
        const auto conflict = shared_state_->advisory_file_locks->record_conflict(
            wait.permanent_file_id, wait.owner, wait.range);
        const auto end = [](const auto& range) {
            return range.end ? std::to_string(*range.end) : std::string { "eof" };
        };
        return "fcntl-lock(fd=" + std::to_string(wait.fd) +
               ",file-id=" + std::to_string(wait.permanent_file_id) +
               ",path=" + (file != file_descriptors_.end()
                               ? file->second.string() : std::string { "closed" }) +
               ",owner=" +
               (wait.owner.kind == bsd::RecordLockOwner::Kind::Process
                       ? "process:" : "description:") +
               std::to_string(wait.owner.identifier) +
               ",range=" + std::to_string(wait.range.start) + ".." + end(wait.range) +
               ",blocker=" + (conflict
                   ? std::to_string(conflict->owner_pid) + ":" +
                         std::to_string(conflict->start) + ".." + end(*conflict)
                   : std::string { "none" }) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::HostConnect)
        return "connect(fd=" + std::to_string(std::get<PendingHostConnect>(thread_waits_[processor]->continuation).fd) + ")";
    if (thread_wait_kind(processor) == WaitKind::HostAccept)
        return "accept(fd=" + std::to_string(std::get<PendingHostAccept>(thread_waits_[processor]->continuation).fd) + ")";
    if (thread_wait_kind(processor) == WaitKind::HostWrite)
        return "write(fd=" + std::to_string(std::get<PendingHostWrite>(thread_waits_[processor]->continuation).fd) + ")";
    if (thread_wait_kind(processor) == WaitKind::UnixAccept)
        return "accept(fd=" + std::to_string(std::get<PendingUnixAccept>(thread_waits_[processor]->continuation).fd) + ")";

    if (thread_wait_kind(processor) == WaitKind::SignalSuspend)
        return "sigsuspend";
    if (thread_wait_kind(processor) == WaitKind::SignalWait)
        return "sigwait";
    if (thread_wait_kind(processor) == WaitKind::Semaphore) {
        const auto& pending = std::get<PendingSemaphoreWait>(
            thread_waits_[processor]->continuation);
        return "semaphore(port=" + std::to_string(pending.semaphore) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::Psynch) {
        const auto& pending = std::get<PendingPsynchWait>(thread_waits_[processor]->continuation);
        const auto kind = [&] {
            switch (pending.kind) {
            case DarwinPsynchWaitKind::Mutex:
                return "mutex";
            case DarwinPsynchWaitKind::Condition:
                return "condition";
            case DarwinPsynchWaitKind::ReadLock:
                return "rw-read";
            case DarwinPsynchWaitKind::WriteLock:
                return "rw-write";
            }
            return "unknown";
        }();
        return "psynch(" + std::string { kind } + ",address=" +
               std::to_string(pending.address) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::Ulock) {
        const auto& pending = std::get<PendingUlockWait>(thread_waits_[processor]->continuation);
        return "ulock(address=" + std::to_string(pending.address) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::Timer) {
        const auto& timer = std::get<PendingTimer>(thread_waits_[processor]->continuation);
        const auto operation = [&] {
            switch (timer.kind) {
            case PendingTimerKind::MachWaitUntil:
                return "mach_wait_until";
            case PendingTimerKind::ThreadSwitch:
                return "thread_switch";
            case PendingTimerKind::ClockSleep:
                return "clock_sleep";
            }
            return "timer";
        }();
        return std::string { operation } +
               "(deadline=" + std::to_string(timer.deadline) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::Select) {
        const auto& pending = std::get<PendingSelect>(
            std::get<PendingMultiplex>(thread_waits_[processor]->continuation).invocation);
        return "select(nfds=" + std::to_string(pending.descriptor_count) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::Poll) {
        const auto& pending = std::get<PendingPoll>(
            std::get<PendingMultiplex>(thread_waits_[processor]->continuation).invocation);
        return "poll(nfds=" + std::to_string(pending.entries.size()) + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::Recvmsg)
        return "recvmsg(fd=" + std::to_string(std::get<PendingRecvmsg>(thread_waits_[processor]->continuation).fd) + ")";
    if (thread_wait_kind(processor) == WaitKind::SocketRead)
        return "read(fd=" + std::to_string(std::get<PendingSocketRead>(thread_waits_[processor]->continuation).fd) + ")";
    if (thread_wait_kind(processor) == WaitKind::Kevent) {
        const auto& pending = std::get<PendingKevent>(
            std::get<PendingMultiplex>(thread_waits_[processor]->continuation).invocation);
        const auto queue = kqueues_.find(pending.queue_fd);
        const auto registrations =
            queue == kqueues_.end() ? 0U : queue->second.size();
        std::string reason = "kevent(fd=" + std::to_string(pending.queue_fd) +
            ",registrations=" + std::to_string(registrations);
        const std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (queue != kqueues_.end()) {
            for (const auto& event : queue->second) {
                reason += ";ident=" + std::to_string(event.ident) +
                    ",filter=" + std::to_string(event.filter) +
                    ",flags=" + std::to_string(event.flags) +
                    ",fflags=" + std::to_string(event.filter_flags) +
                    ",enabled=" + std::to_string(event.enabled);
                if (event.filter != darwin::kqueue::filter_mach_port)
                    continue;
                const auto object = shared_state_->mach_namespaces.resolve(
                    process_.pid, static_cast<std::uint32_t>(event.ident));
                if (!object)
                    continue;
                reason += ",object=" + std::to_string(*object);
                if (const auto members = shared_state_->mach_port_sets.find(*object);
                    members != shared_state_->mach_port_sets.end()) {
                    reason += ",members=";
                    for (const auto member : members->second.members)
                        reason += std::to_string(member) + "/";
                }
            }
        }
        for (const auto& named : shared_state_->mach_namespaces.entries(process_.pid)) {
            const auto messages = shared_state_->message_queue(named.entry.object);
            if (messages == nullptr || messages->empty())
                continue;
            reason += ";queued-name=" + std::to_string(named.name) +
                ",object=" + std::to_string(named.entry.object) +
                ",rights=" + std::to_string(named.entry.type) +
                ",depth=" + std::to_string(messages->size());
        }
        return reason + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::MachSend)
        return std::string { "mach_msg_send(object=" } + std::to_string(
            std::get<PendingMachSend>(thread_waits_[processor]->continuation).ticket->destination) + ")";
    if (thread_wait_kind(processor) == WaitKind::MachReceive) {
        const auto& pending = std::get<PendingMachReceive>(thread_waits_[processor]->continuation);
        std::string reason =
            "mach_msg(port=" + std::to_string(pending.receive_name);
        const std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (const auto object = shared_state_->mach_namespaces.resolve(
                process_.pid, pending.receive_name)) {
            reason += ",object=" + std::to_string(*object);
            if (const auto members =
                    shared_state_->mach_port_sets.find(*object);
                members != shared_state_->mach_port_sets.end()) {
                reason += ",members=" + std::to_string(members->second.members.size());
                for (const auto member : members->second.members)
                    reason += "/" + std::to_string(member);
            }
        }
        return reason + ")";
    }
    if (thread_wait_kind(processor) == WaitKind::Child) {
        const auto& pending = std::get<PendingWait>(thread_waits_[processor]->continuation);
        return "wait4(target=" + std::to_string(pending.target_pid) + ")";
    }
    return "none";
}

std::optional<std::uint64_t> CompatibilityKernel::next_timer_deadline() const
{
    return timer_deadline_snapshot().deadline;
}

void CompatibilityKernel::note_timer_deadline_transition() noexcept
{
    ++local_timer_deadline_generation_;
}

CompatibilityKernel::TimerDeadlineSnapshot
CompatibilityKernel::timer_deadline_snapshot() const
{
    return timer_deadline_snapshot(shared_timer_deadline_snapshot());
}

CompatibilityKernel::TimerDeadlineSnapshot
CompatibilityKernel::timer_deadline_snapshot(
    const TimerDeadlineSnapshot& shared) const
{
    const auto consider = [](std::optional<std::uint64_t>& deadline,
                              std::optional<std::uint64_t> candidate) {
        if (candidate && (!deadline || *candidate < *deadline))
            deadline = candidate;
    };

    // WiFi insertion, dequeue and teardown update the local timer generation.
    auto deadline = next_wifi_driver_event_deadline();
    // CoreAudio refresh_io_proc_deadline() updates the IOProc generation.
    consider(deadline, core_audio_hle_.next_io_proc_deadline());
    // Timer::set_deadline() updates the generation on setitimer, fire and exit.
    consider(deadline, interval_timer_.deadline);
    // WaitQueue updates the completion generation when it changes a deadline.
    consider(deadline, wait_completions_.next_deadline());
    // Source refresh and cancellation update the local timer generation.
    consider(deadline, workqueue_kevent_deadline());
    // Sensor set_deadline() and callback delivery update the HID generations.
    consider(deadline, hid_event_system_hle_.next_sample_deadline());
    // Shared timer and device producers publish the shared kernel generation.
    consider(deadline, shared.deadline);
    return TimerDeadlineSnapshot {
        shared.generation, deadline,
        { local_timer_deadline_generation_, wait_completions_.deadline_generation(),
            core_audio_hle_.deadline_generation(), interval_timer_.generation,
            hid_event_system_hle_.deadline_generation() } };
}

CompatibilityKernel::TimerDeadlineSnapshot
CompatibilityKernel::shared_timer_deadline_snapshot() const
{
    const auto consider = [](std::optional<std::uint64_t>& deadline,
                              std::optional<std::uint64_t> candidate) {
        if (candidate && (!deadline || *candidate < *deadline))
            deadline = candidate;
    };
    std::uint64_t generation = 0;
    for (unsigned attempt = 0; attempt < 2U; ++attempt) {
        generation = shared_state_->kernel_event_generation_snapshot();
        if (!shared_timer_deadline_snapshot_ ||
            shared_timer_deadline_snapshot_->generation != generation) {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            generation = shared_state_->kernel_event_generation_snapshot();
            if (!shared_state_->shared_timer_deadline_cache_valid ||
                shared_state_->shared_timer_deadline_cache_generation !=
                    generation) {
                auto shared_deadline =
                    shared_state_->mach_timer_deadlines.next_deadline();
                consider(shared_deadline,
                    next_clock_alarm_deadline_locked(*shared_state_));
                consider(shared_deadline,
                    shared_state_->display_console.next_deadline());
                consider(shared_deadline,
                    shared_state_->panel_backlight.next_deadline());
                consider(shared_deadline,
                    kernel_iokit::display::next_vsync_deadline_locked(
                        *shared_state_));
                consider(shared_deadline,
                    kernel_iokit::camera::next_capture_deadline_locked(
                        *shared_state_));
                shared_state_->shared_timer_deadline_cache = shared_deadline;
                shared_state_->shared_timer_deadline_cache_generation =
                    generation;
                shared_state_->shared_timer_deadline_cache_valid = true;
            }
            shared_timer_deadline_snapshot_ = TimerDeadlineSnapshot {
                generation, shared_state_->shared_timer_deadline_cache };
        }
        const auto after =
            shared_state_->kernel_event_generation_snapshot();
        if (after == generation)
            return *shared_timer_deadline_snapshot_;
    }
    return *shared_timer_deadline_snapshot_;
}

std::optional<std::uint64_t>
CompatibilityKernel::next_display_vsync_deadline() const
{
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    return kernel_iokit::display::next_vsync_deadline_locked(*shared_state_);
}

void CompatibilityKernel::advance_absolute_time(std::uint64_t deadline)
{
    const auto next_service_deadline = next_timer_deadline();
    shared_state_->clock.advance_to(deadline);
    if (!next_service_deadline || *next_service_deadline > deadline)
        return;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        auto due_ports = shared_state_->mach_timer_deadlines.keys_due(deadline);
        std::sort(due_ports.begin(), due_ports.end());
        for (const auto port : due_ports) {
            auto& timer = shared_state_->mach_timers.at(port);
            MachMessage message;
            message.bytes.resize(48);
            const auto put32 = [&](std::size_t offset, std::uint32_t value) {
                for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
                    message.bytes[offset + byte] =
                        static_cast<std::byte>(value >> (byte * 8U));
                }
            };
            put32(0, 19); // MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0)
            put32(4, static_cast<std::uint32_t>(message.bytes.size()));
            put32(8, port);
            put32(12, 0);
            put32(16, 0);
            put32(20, 0);
            message.destination = port;
            shared_state_->enqueue_mach_message_locked(
                port, std::move(message));
            timer.deadline.reset();
            shared_state_->mach_timer_deadlines.erase(port);
            shared_state_->note_kernel_event_transition();
            output_.write(
                "[timer] expired port=" + std::to_string(port) + "\n");
        }
        deliver_due_clock_alarms_locked(*shared_state_, deadline);
        kernel_iokit::display::deliver_due_vsync_locked(
            *shared_state_, deadline);
    }
    service_time_dependent_devices(deadline);
}

void CompatibilityKernel::service_time_dependent_devices(std::uint64_t deadline)
{
    const auto next_service_deadline = next_timer_deadline();
    if (!next_service_deadline || *next_service_deadline > deadline)
        return;
    std::optional<std::vector<std::uint32_t>> console_pixels;
    std::optional<std::uint8_t> backlight_level;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        const auto backlight_deadline =
            shared_state_->panel_backlight.next_deadline();
        if (backlight_deadline && *backlight_deadline <= deadline) {
            backlight_level = shared_state_->panel_backlight.advance(deadline,
                iokit_abi::display_vsync::period_absolute_time);
            shared_state_->note_kernel_event_transition();
        }
        const auto console_deadline = shared_state_->display_console.next_deadline();
        console_pixels = shared_state_->display_console.take_frame(deadline,
            shared_state_->display_geometry,
            shared_state_->user_interface_geometry,
            shared_state_->requested_display_power_state.value_or(1U) != 0U);
        if (console_deadline != shared_state_->display_console.next_deadline())
            shared_state_->note_kernel_event_transition();
    }
    if (backlight_level)
        display_state_->set_backlight_level(*backlight_level);
    if (console_pixels) {
        // Console pixels have kernel ownership. Retire an exited client's
        // scanout identity before presenting through the usual host boundary.
        display_state_->clear(0xff000000U);
        display_state_->replace_pixels(std::move(*console_pixels));
        display_state_->set_powered_on(true);
        display_state_->present();
    }
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        // Non-primary runtimes are advanced through this service path by the
        // host scheduler. Keep their display clients equivalent to the
        // primary runtime: a registered VSYNC deadline must materialize its
        // notification in the owning runtime's Mach queue.
        kernel_iokit::display::deliver_due_vsync_locked(
            *shared_state_, deadline);
    }
    kernel_iokit::camera::service_due_captures(
        *shared_state_, process_.pid, memory_, *surface_store_, deadline);
    if (kernel_bsd::interval_timer::service_due(interval_timer_, deadline)) {
        static_cast<void>(
            deliver_signal(kernel_bsd::interval_timer::expiration_signal));
    }
    schedule_due_audio_io(deadline);
}

void CompatibilityKernel::schedule_due_audio_io(std::uint64_t deadline)
{
    auto callback = core_audio_hle_.take_due_io_proc(deadline);
    if (!callback)
        return;
    if (callback->process_id != process_.pid || !thread_create_handler_) {
        core_audio_hle_.io_proc_schedule_failed(
            callback->process_id, callback->native, callback->io_proc_id);
        return;
    }
    const auto update_thread_pointer = [&](std::size_t processor) {
        if (!thread_pointer_update_handler_)
            return !callback->cthread_self.has_value();
        return thread_pointer_update_handler_(process_.pid,
            static_cast<std::uint32_t>(processor), callback->cthread_self);
    };
    if (callback->processor) {
        darwin::arm_thread::GeneralState state { };
        std::copy(callback->registers.begin(), callback->registers.end(),
            state.begin());
        state[darwin::arm_thread::cpsr_index] = callback->cpsr;
        const auto slot = static_cast<std::uint32_t>(*callback->processor);
        if (thread_state_update_handler_ && thread_wake_handler_ &&
            update_thread_pointer(*callback->processor) &&
            thread_state_update_handler_(process_.pid, slot,
                darwin::arm_thread::general_state_flavor, state)) {
            const auto wake_result = thread_wake_handler_(process_.pid, slot);
            if (wake_result.handled)
                return;
        }
        userland_hle_.unbind_thread_callback(*callback->processor);
        if (thread_terminate_handler_) {
            static_cast<void>(
                thread_terminate_handler_(process_.pid, *callback->processor));
        }
        core_audio_hle_.io_proc_schedule_failed(
            callback->process_id, callback->native, callback->io_proc_id);
        output_.write("[coreaudio-device] io-proc wake failed pid=" +
                      std::to_string(process_.pid) + "\n");
        return;
    }
    const auto processor =
        thread_create_handler_(callback->registers, callback->cpsr);
    if (!processor || !update_thread_pointer(*processor) ||
        !userland_hle_.bind_thread_callback(
            *processor, std::move(callback->completion))) {
        if (processor && thread_terminate_handler_) {
            static_cast<void>(
                thread_terminate_handler_(process_.pid, *processor));
        }
        core_audio_hle_.io_proc_schedule_failed(
            callback->process_id, callback->native, callback->io_proc_id);
        output_.write("[coreaudio-device] io-proc schedule failed pid=" +
                      std::to_string(process_.pid) + "\n");
        return;
    }
    signal_state_.initialize(*processor, 0);
    core_audio_hle_.io_proc_thread_scheduled(callback->process_id,
        callback->native, callback->io_proc_id, *processor);
}

void CompatibilityKernel::reap_stopped_audio_threads()
{
    for (const auto processor :
        core_audio_hle_.take_retired_io_proc_threads()) {
        signal_state_.retire(processor);
        userland_hle_.unbind_thread_callback(processor);
        if (thread_terminate_handler_) {
            static_cast<void>(
                thread_terminate_handler_(process_.pid, processor));
        }
    }
}

void CompatibilityKernel::advance_time_by(std::uint64_t interval)
{
    const auto now = shared_state_->clock.now();
    const auto deadline =
        interval > std::numeric_limits<std::uint64_t>::max() - now
            ? std::numeric_limits<std::uint64_t>::max()
            : now + interval;
    advance_absolute_time(deadline);
}

void CompatibilityKernel::attach(Cpu& cpu)
{
    cpu.set_svc_handler([this](Cpu& source, std::uint32_t immediate) {
        dispatch(source, immediate);
    });
}

std::optional<std::uint32_t> CompatibilityKernel::thread_object_for_processor(
    std::size_t processor) const
{
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    if (const auto task =
            shared_state_->task_thread_port_objects.find(process_.pid);
        task != shared_state_->task_thread_port_objects.end()) {
        if (const auto thread =
                task->second.find(static_cast<std::uint32_t>(processor));
            thread != task->second.end()) {
            return thread->second;
        }
    }
    return std::nullopt;
}

void CompatibilityKernel::clear_thread_io_policy(std::size_t processor_id)
{
    if (const auto thread_object = thread_object_for_processor(processor_id)) {
        process_.thread_disk_io_policies.erase(*thread_object);
    }
}

std::vector<GuestFileMutationEvent>
CompatibilityKernel::take_guest_file_mutations(std::size_t maximum_events)
{
    return shared_state_->guest_file_generation_registry->take_mutations(
        maximum_events);
}

void CompatibilityKernel::inherit_process_state(
    const CompatibilityKernel& parent, std::uint32_t child_pid,
    ProcessInheritance inheritance, std::size_t parent_processor)
{
    const auto inherit_fork_state = inheritance == ProcessInheritance::Fork;
    shared_state_ = parent.shared_state_;
    hfs_metadata_ = parent.hfs_metadata_;
    memory_.share_file_page_cache(parent.memory_);
    memory_.set_file_generation_registry(
        shared_state_->guest_file_generation_registry);
    shared_timer_deadline_snapshot_.reset();
    display_state_ = parent.display_state_;
    presentation_tracker_ = parent.presentation_tracker_;
    scene_coordinator_ = parent.scene_coordinator_;
    // posix_spawn starts with a fresh virtual address space, not a fresh device
    // namespace. CoreSurface IDs are global transport names and must still
    // resolve to the producer's shared backing when firmware sends them to a
    // compositor task.
    surface_store_->share_registry(*parent.surface_store_);
    wifi_state_ = parent.wifi_state_;
    audio_service_ = parent.audio_service_;
    ringer_switch_state_ = parent.ringer_switch_state_;
    if (inherit_fork_state) {
        darwin_notify_state_hle_.inherit_state(parent.darwin_notify_state_hle_);
    }
    pthread_runtime_.inherit_from(parent.pthread_runtime_, inherit_fork_state);
    configure_darwin_notify_state();
    core_audio_hle_.set_service(audio_service_);
    core_audio_hle_.set_output_gain(shared_state_->audio_output_gain);
    apple80211_hle_.set_wifi_state(wifi_state_);
    core_surface_hle_.set_display(display_state_);
    core_surface_hle_.set_presentation_tracker(presentation_tracker_);
    hid_event_system_hle_.set_shared_state(shared_state_);
    core_surface_hle_.set_shared_state(shared_state_);
    core_surface_hle_.set_scene_coordinator(scene_coordinator_);
    opengles_hle_.set_shared_state(shared_state_);
    opengles_hle_.set_scene_coordinator(scene_coordinator_);
    mbx2d_hle_.set_shared_state(shared_state_);
    mobile_framebuffer_hle_.set_shared_state(shared_state_);
    mobile_framebuffer_hle_.set_presentation_tracker(presentation_tracker_);
    mobile_framebuffer_hle_.set_scene_coordinator(scene_coordinator_);
    opengles_hle_.set_display(display_state_);
    mbx2d_hle_.set_display(display_state_);
    mbx2d_hle_.set_presentation_tracker(presentation_tracker_);
    mobile_framebuffer_hle_.set_display(display_state_);
    if (inherit_fork_state) {
        userland_hle_.inherit_mappings(parent.userland_hle_);
        apple80211_hle_.inherit_state(
            parent.apple80211_hle_, parent.process_.pid, child_pid);
        core_surface_hle_.inherit_state(parent.core_surface_hle_);
        opengles_hle_.inherit_state(
            parent.opengles_hle_, parent.process_.pid, child_pid,
            parent_processor);
        mbx2d_hle_.inherit_state(parent.mbx2d_hle_);
        mobile_framebuffer_hle_.inherit_state(parent.mobile_framebuffer_hle_);
    }
    guest_working_directory_ = parent.working_directory(parent_processor);
    thread_working_directories_.clear();
    if (inherit_fork_state)
        process_image_ = parent.process_image_;
    process_ = parent.process_;
    process_.membership = std::make_shared<ProcessMembership>(*parent.process_.membership);
    process_.execution_policy = std::make_shared<ProcessExecutionPolicy>();
    const auto& inherited_policy = *parent.process_.execution_policy;
    auto inherited_type = inherited_policy.type();
    if (inherit_fork_state && inherited_type == DarwinProcessType::AdaptiveDaemon)
        inherited_type = inherited_policy.importance()->boosted()
            ? DarwinProcessType::InteractiveDaemon : DarwinProcessType::BackgroundDaemon;
    process_.execution_policy->set_spawn_policy(
        inherited_type, inherited_policy.qos_policy().clamp);
    process_.parent_pid = parent.process_.pid;
    process_.pid = child_pid;
    process_.exited = false;
    process_.exit_status = 0;
    process_.termination_signal = 0;
    process_.host_port = parent.process_.host_port;
    process_.clock_port = parent.process_.clock_port;
    process_.calendar_clock_port = parent.process_.calendar_clock_port;
    process_.io_master_port = parent.process_.io_master_port;
    process_.io_registry_options_port =
        parent.process_.io_registry_options_port;
    // fork/posix_spawn creates a new current uthread. Process policy is copied
    // with proc, but a stale parent uthread policy must not follow its new
    // kernel thread object.
    process_.thread_disk_io_policies.clear();
    file_descriptors_ = parent.file_descriptors_;
    // Inherited descriptors also inherit namespace changes already in flight;
    // the child's current thread does not inherit the parent's syscall wait.
    file_rename_effects_ = parent.file_rename_effects_;
    regular_file_open_descriptions_ = parent.regular_file_open_descriptions_;
    virtual_block_descriptors_ = parent.virtual_block_descriptors_;
    file_offsets_ = parent.file_offsets_;
    file_status_flags_ = parent.file_status_flags_;
    descriptor_flags_ = parent.descriptor_flags_;
    virtual_descriptors_ = parent.virtual_descriptors_;
    network_policy_descriptors_ = parent.network_policy_descriptors_;
    nexus_controllers_ = parent.nexus_controllers_;
    posix_semaphore_descriptors_ = parent.posix_semaphore_descriptors_;
    baseband_open_descriptions_ = parent.baseband_open_descriptions_;
    wifi_driver_event_streams_ = parent.wifi_driver_event_streams_;
    offline_serial_state_.inherit_configuration(parent.offline_serial_state_);
    bpf_descriptors_ = parent.bpf_descriptors_;
    host_sockets_ = parent.host_sockets_;
    virtual_udp_sockets_ = parent.virtual_udp_sockets_;
    isolated_stream_sockets_ = parent.isolated_stream_sockets_;
    kernel_control_endpoints_ = parent.kernel_control_endpoints_;
    host_network_policy_ = parent.host_network_policy_;
    bound_socket_names_ = parent.bound_socket_names_;
    listening_sockets_ = parent.listening_sockets_;
    unix_listener_states_ = parent.unix_listener_states_;
    socket_options_ = parent.socket_options_;
    duplicated_descriptors_ = parent.duplicated_descriptors_;
    system_event_filters_ = parent.system_event_filters_;
    apple80211_scan_delivered_ = parent.apple80211_scan_delivered_;
    system_event_next_identifiers_ = parent.system_event_next_identifiers_;
    route_socket_states_ = parent.route_socket_states_;
    socket_pair_endpoints_ = parent.socket_pair_endpoints_;
    if (inherit_fork_state) {
        vm_purgable_states_ = parent.vm_purgable_states_;
    }
    // A fresh spawn address space still inherits signal state; explicit
    // spawn attributes override it after exec has reset caught handlers.
    signal_actions_ = parent.signal_actions_;
    signal_state_.reset(0, parent.signal_state_.inherited_mask(parent_processor));
    kqueues_ = parent.kqueues_;
    kqueue_events_.clear();
    // KEVENT_FLAG_WORKQ selects process-private state, not an inheritable
    // descriptor. The child builds its own queue on first registration.
    kqueues_.erase(darwin::kqueue::workqueue_descriptor);
    kqueue_events_.erase(darwin::kqueue::workqueue_descriptor);
    // Descriptors with FD_CLOFORK close in the child. Other guarded
    // descriptors inherit their guard along with the descriptor.
    descriptor_guards_ = parent.descriptor_guards_;
    std::vector<std::uint32_t> close_on_fork_descriptors;
    for (const auto& [fd, flags] : descriptor_flags_) {
        if ((flags & DarwinFileGuard::descriptor_close_on_fork) != 0U)
            close_on_fork_descriptors.push_back(fd);
    }
    for (const auto fd : close_on_fork_descriptors)
        static_cast<void>(release_file_descriptor(fd));
    random_state_ = parent.random_state_ ^ child_pid;
    thread_ports_.clear();
    thread_ports_.emplace(0, process_.thread_port);
    alternate_signal_stacks_.clear();
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (!mach_task_identity::inherit_child(
                *shared_state_, parent.process_, process_, true)) {
            throw std::runtime_error {
                "failed to inherit child Mach task identity"
            };
        }
    }
    const auto parent_record =
        shared_state_->processes.find(parent.process_.pid);
    auto child_record = parent_record != shared_state_->processes.end()
                            ? parent_record->second
                            : KernelSharedState::ProcessRecord { };
    child_record.parent_pid = process_.parent_pid;
    child_record.membership = process_.membership;
    child_record.execution_policy = process_.execution_policy;
    child_record.uid = process_.uid;
    child_record.effective_uid = process_.effective_uid;
    child_record.gid = process_.gid;
    child_record.effective_gid = process_.effective_gid;
    child_record.groups = process_.groups;
    child_record.audit_session_id = process_.audit_session_id;
    child_record.nice_value = process_.nice_value;
    child_record.syscall_counters = task_syscalls_;
    child_record.vm_events = task_vm_events_;
    child_record.in_vfork = false;
    child_record.has_executed = false;
    child_record.memory_status =
        darwin::memorystatus::initial_state(shared_state_->darwin_version);
    child_record.exit_status = 0;
    child_record.termination_signal = 0;
    child_record.exited = false;
    child_record.pid_suspended = false;
    child_record.task_user_stop_count = 0;
    child_record.task_legacy_stop_count = 0;
    child_record.task_resume_port = 0;
    child_record.signal_stopped = false;
    child_record.child_wait_status = { };
    child_record.voluntary_context_switches = 0;
    child_record.children_resource_usage = { };
    child_record.exit_resource_usage = { };
    child_record.incarnation = shared_state_->next_process_incarnation++;
    child_record.parent_incarnation =
        shared_state_->processes[parent.process_.pid].incarnation;
    child_record.start_wall_nanoseconds = shared_state_->clock.wall_time();
    child_record.audit_identity_version = shared_state_->next_audit_identity_version++;
    if (child_record.incarnation == 0U)
        child_record.incarnation = shared_state_->next_process_incarnation++;
    if (child_record.command.empty())
        child_record.command = "unknown";
    userland_hle_.set_process_incarnation(child_record.incarnation);
    shared_state_->processes[child_pid] = std::move(child_record);
    if (shared_state_->sandbox_extensions)
        shared_state_->sandbox_extensions->fork_process(parent.process_.pid, child_pid);
}

void CompatibilityKernel::dispatch(Cpu& cpu, std::uint32_t svc_immediate)
{
    if (svc_immediate == 0x80U && cpu.registers()[12] == 0xfffffffdU) {
        // locore.s: fleh_swi_trap_tb returns without thread_exception_return.
        dispatch_mach_clock_trap(cpu, 3);
        return;
    }
    const SvcDispatchDiagnostics diagnostics { output_, process_.pid, cpu,
        svc_immediate };
    if (svc_immediate == 0x80U &&
        cpu.registers()[12] == darwin::arm_fast_trap::syscall_number) {
        dispatch_arm_fast_trap(cpu);
        std::lock_guard lock { mutex_ };
        complete_svc_return(cpu);
        return;
    }
    std::optional<BsdSyscallContext> bsd_entry;
    std::lock_guard lock { mutex_ };
    const auto sample_time = shared_state_->clock.now();
    if (shared_state_->microstackshots.claim_sample(sample_time))
        sample_microstackshot(cpu, sample_time);
    if (svc_immediate == 0x80U && cpu.registers()[12] == 0xffffffe1U &&
        cpu.registers()[2] == 0U && (cpu.registers()[1] & 2U) != 0U &&
        hid_event_system_hle_.has_pending_events())
        static_cast<void>(hid_event_system_hle_.prepare_pending_event(
            cpu, process_.pid, svc_immediate));
    if (apple80211_hle_.has_pending_events() &&
        apple80211_hle_.deliver_pending_event(
            cpu, process_.pid, svc_immediate)) {
        output_.write(
            "[wifi-service] event-deliver pid=" + std::to_string(process_.pid) +
            " cpu=" + std::to_string(cpu.processor_id()) + "\n");
    } else if (userland_hle_.dispatch_required(svc_immediate) &&
        userland_hle_.dispatch(cpu, process_.pid, svc_immediate)) {
        reap_stopped_audio_threads();
    } else if (svc_immediate != 0x80) {
        trace_unknown(cpu, "SVC", svc_immediate);
        // An unexpected SVC immediate is an invalid instruction encoding for
        // the supported ARM userspace ABI, rather than an unimplemented kernel
        // entry. Keep that fatal policy explicit and separate from unknown-ABI
        // tracing.
        cpu.halt(Dynarmic::HaltReason::UserDefined4);
    } else {
        const auto number = static_cast<std::int32_t>(cpu.registers()[12]);
        if (number < 0) {
            task_syscalls_->record_mach();
            dispatch_mach(cpu,
                static_cast<std::uint32_t>(
                    -static_cast<std::int64_t>(number)));
        } else {
            // Count the outer entry only; syscall(0) redispatches internally.
            task_syscalls_->record_unix();
            bsd_entry = BsdSyscallContext { cpu.registers(), cpu.cpsr() };
            dispatch_bsd(cpu, static_cast<std::uint32_t>(number));
        }
    }
    refresh_pending_event_processor_locked(cpu.processor_id(),
        bsd_entry ? &*bsd_entry : nullptr);
    complete_svc_return(cpu);
}

void CompatibilityKernel::complete_svc_return(Cpu& cpu)
{
    if (!pending_thread_aborts_.empty())
        static_cast<void>(complete_thread_abort(cpu));
    if (signal_state_.ready(cpu.processor_id()) &&
        process_pending_signals(cpu.processor_id()))
        cpu.request_guest_preemption();
    static_cast<void>(deliver_pending_signal(cpu));
    if (process_.exited)
        cpu.halt(Dynarmic::HaltReason::UserDefined1);
}

void CompatibilityKernel::dispatch_arm_fast_trap(Cpu& cpu)
{
    auto& registers = cpu.registers();
    const auto cache_range_valid = [](std::uint32_t address,
                                       std::uint32_t length) {
        return static_cast<std::uint64_t>(address) + length <=
               arm_user_vm_max_address;
    };
    const auto fail_cache_trap = [&cpu](std::uint32_t address,
                                     std::uint32_t length,
                                     MemoryPermission access) {
        // XNU's recovery path triages EXC_BAD_ACCESS. Feed the same fault
        // through Dynarmic when this SVC is running inside an executor; a
        // deferred SVC receives the scheduler-visible fatal halt boundary from
        // Cpu instead.
        cpu.raise_memory_fault(address, length, access);
    };
    switch (registers[3]) {
    case darwin::arm_fast_trap::instruction_cache_invalidate: {
        const auto address = registers[0];
        const auto length = registers[1];
        if (!cache_range_valid(address, length)) {
            fail_cache_trap(address, length, MemoryPermission::Execute);
            return;
        }
        if (length != 0) {
            if (!memory_.mapped(address, length)) {
                fail_cache_trap(address, length, MemoryPermission::Execute);
                return;
            }
            // iPhoneOS 1.0's UIKit emits ARM trampolines into writable heap
            // pages, calls this trap, and immediately branches to them without
            // a vm_protect/mprotect transition. Preserve that first-generation
            // ARM behavior by making an already-mapped invalidated range
            // executable; never create memory as a side effect of the trap.
            if (darwin_version_route_supported(arm_cache_trap_execute_route,
                    shared_state_->darwin_version)) {
                static_cast<void>(
                    memory_.map(address, length, MemoryPermission::Execute));
            }
            cpu.invalidate_cache_range(address, length);
        }
        // XNU returns from these cache traps through the original saved state,
        // so all user registers (including r0) remain unchanged.
        return;
    }
    case darwin::arm_fast_trap::data_cache_flush:
        if (!cache_range_valid(registers[0], registers[1])) {
            fail_cache_trap(registers[0], registers[1], MemoryPermission::Read);
            return;
        }
        if (registers[1] != 0 && !memory_.mapped(registers[0], registers[1])) {
            fail_cache_trap(registers[0], registers[1], MemoryPermission::Read);
            return;
        }
        // Guest writes already update the coherent AddressSpace immediately.
        // Preserve the saved registers just as the real trap return path does.
        return;
    case darwin::arm_fast_trap::thread_set_cthread_self:
        cpu.set_cthread_self(registers[0]);
        return;
    case darwin::arm_fast_trap::thread_get_cthread_self:
        registers[0] = cpu.cthread_self().value_or(0);
        return;
    default:
        trace_unknown(cpu, "ARM fast trap", registers[3]);
        return;
    }
}

void CompatibilityKernel::bsd_success(
    Cpu& cpu, std::uint32_t value, std::uint32_t second_value)
{
    cpu.registers()[0] = value;
    cpu.registers()[1] = second_value;
    cpu.set_cpsr(cpu.cpsr() & ~carry_flag);
}

void CompatibilityKernel::bsd_error(Cpu& cpu, std::uint32_t error)
{
    cpu.registers()[0] = error;
    cpu.set_cpsr(cpu.cpsr() | carry_flag);
}

bool CompatibilityKernel::write_guest_stat(std::uint32_t address,
    const std::filesystem::path& path, bool follow_symlink, int host_descriptor)
{
    // Darwin 8 32-bit struct stat is 96 bytes. Keep this explicit instead of
    // copying the host struct: field widths and alignment differ by ABI.
    std::array<std::byte, 96> bytes { };
    auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffU);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
    };
    auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t i = 0; i < 4; ++i) {
            bytes[offset + i] =
                static_cast<std::byte>((value >> (i * 8U)) & 0xffU);
        }
    };
    auto put64 = [&](std::size_t offset, std::uint64_t value) {
        for (std::size_t i = 0; i < 8; ++i) {
            bytes[offset + i] =
                static_cast<std::byte>((value >> (i * 8U)) & 0xffU);
        }
    };

    auto metadata =
        query_hfs_metadata(path, follow_symlink, false, host_descriptor);
    if (!metadata)
        return false;
    put32(0, root_disk_device); // st_dev
    put32(4, metadata->permanent_id); // st_ino
    put16(8, static_cast<std::uint16_t>(metadata->mode)); // st_mode
    put16(10, static_cast<std::uint16_t>(std::min(metadata->link_count,
                  static_cast<std::uint32_t>(
                      std::numeric_limits<std::uint16_t>::max()))));
    put32(12, metadata->owner); // st_uid
    put32(16, metadata->group); // st_gid
    put32(20, 0); // st_rdev
    put32(24, static_cast<std::uint32_t>(metadata->access_time.seconds));
    put32(28, static_cast<std::uint32_t>(metadata->access_time.nanoseconds));
    put32(32, static_cast<std::uint32_t>(metadata->modification_time.seconds));
    put32(36,
        static_cast<std::uint32_t>(metadata->modification_time.nanoseconds));
    put32(40, static_cast<std::uint32_t>(metadata->change_time.seconds));
    put32(44, static_cast<std::uint32_t>(metadata->change_time.nanoseconds));
    put64(48, metadata->data_length); // st_size
    put64(56, (metadata->data_allocation_size + 511U) / 512U); // st_blocks
    put32(64, AddressSpace::page_size); // st_blksize
    put32(68, metadata->flags); // st_flags
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_device_stat(
    std::uint32_t address, std::uint32_t minor, bool character_device)
{
    std::array<std::byte, 96> bytes { };
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffU);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t byte = 0; byte < 4; ++byte) {
            bytes[offset + byte] = static_cast<std::byte>(value >> (byte * 8U));
        }
    };
    put32(0, 1); // st_dev
    put32(4, 0x100U + minor); // stable virtual inode
    put16(8, static_cast<std::uint16_t>(
                 (character_device ? 0020000U : 0060000U) | 0640U));
    put16(10, 1); // st_nlink
    put32(20, (virtual_disk_major << 24U) | minor); // Darwin device rdev
    put32(64, AddressSpace::page_size); // st_blksize
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_kqueue_stat(std::uint32_t address,
    std::uint64_t pending_event_count, bool stat64_layout)
{
    // XNU exposes DTYPE_KQUEUE through fstat as a FIFO. CoreFoundation uses
    // this contract to validate descriptors before creating run-loop sources.
    // Keep the legacy and stat64 layouts explicit because ARM32 field offsets
    // differ even though both carry the same kqueue metadata.
    std::array<std::byte, 108> bytes { };
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffU);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t byte = 0; byte < 4; ++byte) {
            bytes[offset + byte] =
                static_cast<std::byte>(value >> (byte * 8U));
        }
    };
    const auto put64 = [&](std::size_t offset, std::uint64_t value) {
        for (std::size_t byte = 0; byte < 8; ++byte) {
            bytes[offset + byte] =
                static_cast<std::byte>(value >> (byte * 8U));
        }
    };
    constexpr std::uint16_t fifo_mode = 0010000U;
    if (stat64_layout) {
        put16(4, fifo_mode); // st_mode
        put64(60, pending_event_count); // st_size
        put32(76, darwin::kqueue::arm32_event::size); // st_blksize
        return memory_.copy_in(address, bytes);
    }
    put16(8, fifo_mode); // st_mode
    put64(48, pending_event_count); // st_size
    put32(64, darwin::kqueue::arm32_event::size); // st_blksize
    return memory_.copy_in(address,
        std::span<const std::byte> { bytes }.first(96));
}

bool CompatibilityKernel::write_guest_stat64(std::uint32_t address,
    const std::filesystem::path& path, bool follow_symlink, int host_descriptor)
{
    // Darwin 9 ARM32 struct stat64 keeps 64-bit inode, size, block count, and
    // qspare fields, while time_t/long timespec members remain 32-bit and
    // 64-bit integers are only 4-byte aligned on this firmware ABI.
    std::array<std::byte, 108> bytes { };
    auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffU);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
    };
    auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t i = 0; i < 4; ++i) {
            bytes[offset + i] =
                static_cast<std::byte>((value >> (i * 8U)) & 0xffU);
        }
    };
    auto put64 = [&](std::size_t offset, std::uint64_t value) {
        for (std::size_t i = 0; i < 8; ++i) {
            bytes[offset + i] =
                static_cast<std::byte>((value >> (i * 8U)) & 0xffU);
        }
    };
    auto put_time = [&](std::size_t offset, const hfs::Timestamp& timestamp) {
        put32(offset, static_cast<std::uint32_t>(timestamp.seconds));
        put32(offset + 4U, static_cast<std::uint32_t>(timestamp.nanoseconds));
    };

    auto metadata =
        query_hfs_metadata(path, follow_symlink, false, host_descriptor);
    if (!metadata)
        return false;

    put32(0, root_disk_device); // st_dev
    put16(4, static_cast<std::uint16_t>(metadata->mode)); // st_mode
    put16(6, static_cast<std::uint16_t>(std::min(metadata->link_count,
                 static_cast<std::uint32_t>(
                     std::numeric_limits<std::uint16_t>::max()))));
    put64(8, metadata->permanent_id); // st_ino
    put32(16, metadata->owner);
    put32(20, metadata->group);
    put32(24, 0); // st_rdev
    put_time(28, metadata->access_time);
    put_time(36, metadata->modification_time);
    put_time(44, metadata->change_time);
    put_time(52, metadata->creation_time);
    put64(60, metadata->data_length);
    put64(68, (metadata->data_allocation_size + 511U) / 512U);
    put32(76, AddressSpace::page_size);
    put32(80, metadata->flags);
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_device_stat64(
    std::uint32_t address, std::uint32_t minor, bool character_device)
{
    std::array<std::byte, 108> bytes { };
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffU);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t byte = 0; byte < 4; ++byte) {
            bytes[offset + byte] = static_cast<std::byte>(value >> (byte * 8U));
        }
    };
    const auto put64 = [&](std::size_t offset, std::uint64_t value) {
        for (std::size_t byte = 0; byte < 8; ++byte) {
            bytes[offset + byte] = static_cast<std::byte>(value >> (byte * 8U));
        }
    };
    put32(0, 1); // st_dev
    put16(4, static_cast<std::uint16_t>(
                 (character_device ? 0020000U : 0060000U) | 0640U));
    put16(6, 1); // st_nlink
    put64(8, 0x100U + minor); // stable virtual inode
    put32(24, (virtual_disk_major << 24U) | minor);
    put32(76, AddressSpace::page_size);
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_statfs(
    std::uint32_t address, const hfs::VolumeMetadata& volume)
{
    // Darwin 8's 32-bit legacy statfs layout is 272 bytes.
    std::array<std::byte, 272> bytes { };
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffU);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t index = 0; index < 4; ++index) {
            bytes[offset + index] =
                static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
        }
    };
    const auto put_string = [&](std::size_t offset, std::size_t capacity,
                                std::string_view value) {
        const auto count = std::min(capacity - 1, value.size());
        for (std::size_t index = 0; index < count; ++index) {
            bytes[offset + index] = static_cast<std::byte>(value[index]);
        }
    };
    put16(2, static_cast<std::uint16_t>(volume.mount_flags));
    put32(4, volume.block_size);
    put32(8, volume.io_block_size);
    put32(12, volume.total_blocks);
    put32(16, volume.free_blocks);
    put32(20, volume.free_blocks);
    put32(24, 0xffff'ffffU); // HFS reports no practical inode ceiling
    put32(28, 0xffff'ffffU - volume.next_catalog_id);
    put32(32, 1); // fsid[0]
    put32(48, volume.mount_flags);
    put_string(60, 15, "hfs");
    put_string(75, 90, volume.mount_point);
    put_string(165, 90, volume.mounted_device);
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_statfs64(
    std::uint32_t address, const hfs::VolumeMetadata& volume)
{
    // Darwin 9's 32-bit statfs64 ABI.  See xnu bsd/sys/mount.h:
    // two 32-bit sizes, five 64-bit counters, fsid_t, owner/type/flags/subtype,
    // then fixed-size type and path strings.
    std::array<std::byte, 2168> bytes { };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t index = 0; index < 4; ++index) {
            bytes[offset + index] =
                static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
        }
    };
    const auto put64 = [&](std::size_t offset, std::uint64_t value) {
        for (std::size_t index = 0; index < 8; ++index) {
            bytes[offset + index] =
                static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
        }
    };
    const auto put_string = [&](std::size_t offset, std::size_t capacity,
                                std::string_view value) {
        const auto count = std::min(capacity - 1, value.size());
        for (std::size_t index = 0; index < count; ++index) {
            bytes[offset + index] = static_cast<std::byte>(value[index]);
        }
    };

    put32(0, volume.block_size);
    put32(4, volume.io_block_size);
    put64(8, volume.total_blocks);
    put64(16, volume.free_blocks);
    put64(24, volume.free_blocks);
    put64(32, 0xffff'ffffULL); // HFS reports no practical inode ceiling
    put64(40, 0xffff'ffffULL - volume.next_catalog_id);
    put32(48, 1); // fsid[0]
    put32(56, 0); // owner
    put32(60, volume.filesystem_type);
    put32(64, volume.mount_flags);
    put32(68, 0); // f_fssubtype
    put_string(72, 16, "hfs");
    put_string(88, 1024, volume.mount_point);
    put_string(1112, 1024, volume.mounted_device);
    return memory_.copy_in(address, bytes);
}

std::filesystem::path CompatibilityKernel::resolve_guest_path(
    const std::string& path, bool follow_final_symlink,
    std::optional<std::size_t> processor) const
{
    return bsd_support::resolve_guest_path(
        rootfs_, working_directory(processor), path, follow_final_symlink);
}

std::optional<hfs::Metadata> CompatibilityKernel::query_hfs_metadata(
    const std::filesystem::path& path, bool follow_symlink,
    bool include_directory_entry_count, int host_descriptor) const
{
    auto metadata = hfs_metadata_.query(
        path, follow_symlink, include_directory_entry_count, host_descriptor);
    if (!metadata)
        return std::nullopt;
    const std::lock_guard filesystem_lock { shared_state_->filesystem_mutex };
    if (const auto override =
            shared_state_->hfs_metadata_overrides.find(metadata->host_identity);
        override != shared_state_->hfs_metadata_overrides.end()) {
        hfs::MetadataProvider::apply_override(*metadata, override->second);
    }
    return metadata;
}

std::optional<std::vector<std::byte>>
CompatibilityKernel::query_hfs_named_attribute(
    const std::filesystem::path& path, bool follow_symlink,
    std::string_view name, int host_descriptor) const
{
    const auto metadata =
        hfs_metadata_.query(path, follow_symlink, false, host_descriptor);
    if (!metadata)
        return std::nullopt;
    {
        const std::lock_guard filesystem_lock {
            shared_state_->filesystem_mutex
        };
        if (const auto inode =
                shared_state_->hfs_named_attribute_overrides.find(
                    metadata->host_identity);
            inode != shared_state_->hfs_named_attribute_overrides.end()) {
            if (const auto attribute = inode->second.find(std::string { name });
                attribute != inode->second.end()) {
                return attribute->second;
            }
        }
    }
    return hfs_metadata_.named_attribute(
        path, name, follow_symlink, host_descriptor);
}

std::vector<std::string> CompatibilityKernel::query_hfs_named_attributes(
    const std::filesystem::path& path, bool follow_symlink,
    int host_descriptor) const
{
    const auto metadata =
        hfs_metadata_.query(path, follow_symlink, false, host_descriptor);
    if (!metadata)
        return { };
    std::set<std::string> names;
    for (auto& name :
        hfs_metadata_.named_attributes(path, follow_symlink, host_descriptor)) {
        names.emplace(std::move(name));
    }
    {
        const std::lock_guard filesystem_lock {
            shared_state_->filesystem_mutex
        };
        if (const auto inode =
                shared_state_->hfs_named_attribute_overrides.find(
                    metadata->host_identity);
            inode != shared_state_->hfs_named_attribute_overrides.end()) {
            for (const auto& [name, value] : inode->second) {
                if (value)
                    names.emplace(name);
                else
                    names.erase(name);
            }
        }
    }
    return { names.begin(), names.end() };
}

std::uint32_t CompatibilityKernel::file_descriptor_limit() const
{
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
        process_.resource_limits[darwin::resource::open_files].current,
        darwin::resource::maximum_open_files));
}

std::optional<std::uint32_t>
CompatibilityKernel::allocate_file_descriptor() const
{
    for (std::uint32_t descriptor = 3; descriptor < file_descriptor_limit();
        ++descriptor) {
        if (!file_descriptors_.contains(descriptor) &&
            !virtual_descriptors_.contains(descriptor) &&
            !duplicated_descriptors_.contains(descriptor)) {
            return descriptor;
        }
    }
    return std::nullopt;
}

void CompatibilityKernel::copy_kqueue_descriptor_state(
    std::uint32_t source, std::uint32_t destination)
{
    // dup/dup2 create another descriptor for the same kqueue object. The
    // descriptor table keeps duplicate aliases separately, so follow the
    // alias chain before copying the registration set.
    for (unsigned depth = 0; depth < 256U; ++depth) {
        if (const auto queue = kqueues_.find(source);
            queue != kqueues_.end()) {
            kqueues_[destination] = queue->second;
            return;
        }
        const auto duplicate = duplicated_descriptors_.find(source);
        if (duplicate == duplicated_descriptors_.end())
            return;
        source = duplicate->second;
    }
}

void CompatibilityKernel::trace_unknown(
    Cpu& cpu, std::string kind, std::uint32_t number)
{
    std::ostringstream message;
    message << "[kernel] unsupported " << kind << ' ' << number << " pc=0x"
            << std::hex << cpu.registers()[15];
    for (std::size_t index = 0; index < 7; ++index) {
        message << " r" << std::dec << index << "=0x" << std::hex
                << cpu.registers()[index];
    }
    message << std::dec << '\n';
    output_.write(message.str());
}

} // namespace ilemu
