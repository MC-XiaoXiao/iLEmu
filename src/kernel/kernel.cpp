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

#include "execution/native_dispatch.hpp"
#include "foundation/file_page_fault.hpp"
#include "foundation/host_file_pager.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kevent_notifications.hpp"
#include "kernel/local_socket_receive.hpp"
#include "kernel/null_device.hpp"
#include "kernel/darwin_sysctl.hpp"
#include "foundation/host_file_mapping.hpp"
#include "kernel/task_syscall_counters.hpp"
#include "bsd/security/extensions.hpp"
#include "foundation/application_display.hpp"
#include "foundation/application_path.hpp"
#include "device_state/darwin_kernel_identity.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "bsd/support.hpp"
#include "bsd/process/identity.hpp"
#include "bsd/filesystem/mounted_volume.hpp"

#include "storage/app_support_hle.hpp"
#include "bluetooth/bluetooth_manager_hle.hpp"
#include "mach/bootstrap_mig_ids.hpp"
#include "graphics/core_animation_remote_abi.hpp"
#include "graphics/core_graphics_resample_hle.hpp"
#include "graphics/vimage_tent_hle.hpp"
#include "telephony/core_telephony_hle.hpp"
#include "crypto/core_crypto_hle.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/darwin_proc_info_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/dns_configuration_hle.hpp"
#include "kernel/graphics_services_input.hpp"
#include "kernel/graphics_services_input_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_bsd_interval_timer.hpp"
#include "kernel/kernel_clock.hpp"
#include "kernel/kernel_display_configuration.hpp"
#include "kernel/kernel_iokit.hpp"
#include "kernel/kernel_iokit_audio.hpp"
#include "kernel/kernel_iokit_camera.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_mach_ipc.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/kernel_network.hpp"
#include "storage/lockdown_hle.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "kernel/mach_timer.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mach_port_mig_ids.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "foundation/macho.hpp"
#include "foundation/firmware_routine.hpp"
#include "foundation/memory_routine_hle.hpp"
#include "foundation/dyld_cache_lookup_hle.hpp"
#include "kernel/mbx_connect_hle.hpp"
#include "mach/mig_wire_abi.hpp"
#include "kernel/offline_serial_device.hpp"
#include "foundation/performance.hpp"
#include "foundation/unicode_search_hle.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/thread_act_mig_ids.hpp"
#include "mach/vm_map_mig_ids.hpp"
#include "mach/xnu_mig_adapter.hpp"
#include "media/audio_input.hpp"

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
#include <type_traits>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include "mach/support.hpp"
#include "mach/port/guarded.hpp"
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
    // 32-bit ARM XNU's VM_MAX_ADDRESS is 0x80000000. Cache fast traps validate
    // the exclusive end of the range against that user/kernel boundary before
    // touching the cache; keep the check in 64-bit arithmetic so host-side
    // address overflow cannot turn an invalid range into a valid wrapped one.
    constexpr std::uint64_t arm_user_vm_max_address = 0x80000000ULL;

    constexpr std::string_view legacy_system_image { "/usr/lib/libSystem.B.dylib" };
    constexpr std::string_view legacy_spin_lock { "_OSSpinLockLock" };
    // The single-core ARMv6 Lock, Try and Unlock routines are contiguous.
    // Check all three before strengthening the plain STR in Unlock.
    constexpr std::uint32_t legacy_unlock_store_offset = 72U;
    constexpr FirmwareRoutine legacy_spin_routines { 80U,
        { 0xee, 0x92, 0x25, 0x8f, 0x05, 0xbc, 0x56, 0xdd,
          0xc2, 0x76, 0xa9, 0x03, 0x4f, 0xd5, 0x15, 0xbb,
          0x3c, 0x1a, 0x58, 0xb6, 0x47, 0x92, 0x81, 0x7f,
          0xad, 0x00, 0xa5, 0x87, 0xbb, 0x82, 0x2e, 0x6e } };

    constexpr std::string_view gt_racing_executable {
        "/GTRacing.app/GTRacing"
    };
    constexpr std::string_view ca_transaction_flush {
        "+[CATransaction flush]"
    };
    constexpr std::uint32_t gt_racing_set_status_bar_visibility = 0x00044cdcU;

    bool supports_gt_racing_status_bar_sync(
        const DeviceModel& device, const DarwinKernelIdentity& firmware)
    {
        return device.identity.product_type == "iPhone5,1" &&
               firmware.build_version == "10B350";
    }

    bool matches_gt_racing_status_bar_sync(const MachOImage& image)
    {
        constexpr std::array uuid {
            std::byte { 0xf2 },
            std::byte { 0xc8 },
            std::byte { 0x00 },
            std::byte { 0xe0 },
            std::byte { 0xbe },
            std::byte { 0x40 },
            std::byte { 0xc4 },
            std::byte { 0x3e },
            std::byte { 0x5a },
            std::byte { 0x23 },
            std::byte { 0xa1 },
            std::byte { 0xbc },
            std::byte { 0xd1 },
            std::byte { 0x1d },
            std::byte { 0xc1 },
            std::byte { 0xba },
        };
        return image.uuid() == uuid &&
               image.read_vm_u32(gt_racing_set_status_bar_visibility) ==
                   0x490ab580U &&
               image.read_vm_u32(0x00044cfcU) == 0x68002301U;
    }

    void register_gt_racing_status_bar_sync(UserlandHleRegistry& registry)
    {
        registry.register_address(
            std::string { gt_racing_executable },
            gt_racing_set_status_bar_visibility | 1U,
            "GTRacingSetStatusBarVisibility",
            [](UserlandHleCall& call) {
                // The game asks UIKit to hide the bar with animation when
                // visibility is zero. Resume then leaves its rendering pthread
                // outside a CFRunLoop turn, so commit that thread's pending
                // native transaction before returning to the game.
                if (call.argument(0) != 0U || call.cpu().processor_id() == 0U) {
                    call.resume_original_persistently();
                    return;
                }
                call.resume_original_persistently(
                    [](UserlandHleCall& completed) {
                        const auto result = completed.argument(0);
                        if (!completed.call_guest_function(ca_transaction_flush,
                                [result](UserlandHleCall& flushed) {
                                    flushed.set_return(result);
                                })) {
                            completed.set_return(result);
                        }
                    });
            },
            matches_gt_racing_status_bar_sync);
    }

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
        static bool sample(EventPollSampleBatch& batch)
        {
            batch.random = batch.random * 6364136223846793005ULL + 1442695040888963407ULL;
            return (batch.random >> 58U) == 0U;
        }
        EventPollDiagnostics(Output& output, EventPollSampleBatch& batch)
            : sample_batch_ { &batch }, output_ { output }, started_ { std::chrono::steady_clock::now() }
        {
        }
        ~EventPollDiagnostics() { finish_sample(); }
        struct Disabled {
            Disabled(Output&, EventPollSampleBatch&) { }
            void checkpoint(Phase) const { }
            void scanned() const { }
            void redriven() const { }
        };
        void checkpoint(Phase next)
        {
            const auto now = std::chrono::steady_clock::now();
            sample_batch_->nanoseconds[static_cast<std::size_t>(phase_)] +=
                static_cast<std::uint64_t>(std::chrono::duration_cast<
                    std::chrono::nanoseconds>(now - started_).count());
            phase_ = next;
            started_ = now;
        }
        void scanned() { scanned_ = true; }
        void redriven() { redriven_ = true; }
    private:
        [[gnu::noinline]] void finish_sample()
        {
            checkpoint(Phase::Count);
            ++sample_batch_->samples;
            sample_batch_->scans += scanned_;
            sample_batch_->redrives += redriven_;
            if (sample_batch_->samples < 16384U)
                return;
            std::ostringstream report;
            report << "[perf] event-poll-sample count=" << sample_batch_->samples
                   << " scans=" << sample_batch_->scans
                   << " redrives=" << sample_batch_->redrives
                   << " through-ns=" << std::chrono::duration_cast<
                          std::chrono::nanoseconds>(started_.time_since_epoch()).count();
            constexpr std::array names { "services", "deadline", "probe", "redrive", "cache", "scan" };
            for (std::size_t i = 0; i < names.size(); ++i)
                report << ' ' << names[i] << "-ns=" << sample_batch_->nanoseconds[i];
            output_.line(report.str());
            sample_batch_->samples = sample_batch_->scans = sample_batch_->redrives = 0;
            sample_batch_->nanoseconds.fill(0);
        }
        EventPollSampleBatch* sample_batch_;
        Output& output_;
        bool scanned_ { }, redriven_ { };
        Phase phase_ { Phase::Services };
        std::chrono::steady_clock::time_point started_;
    };

    // Sample only diagnostic windows. Publish after unlock so histogram
    // contention does not become part of the measured critical section.
    class TaskEntryLock {
        using Clock = std::chrono::steady_clock;
        std::unique_lock<std::mutex> lock_;
        bool timed_;
        Clock::time_point start_, entered_;

    public:
        explicit TaskEntryLock(std::mutex& mutex)
            : lock_ { mutex, std::defer_lock }
            , timed_ { performance_counters().cpu_source_diagnostics_enabled() }
        {
            if (timed_)
                start_ = Clock::now();
            lock_.lock();
            if (timed_)
                entered_ = Clock::now();
        }
        TaskEntryLock(std::mutex& mutex, std::try_to_lock_t, unsigned retries = 3U,
            bool backoff = false)
            : lock_ { mutex, std::try_to_lock }
            , timed_ { false }
        {
            // A sibling may be leaving a short trap. Give it a bounded
            // chance to unlock without ever sleeping behind the owner.
            for (unsigned retry = 0; !lock_.owns_lock() && retry < retries; ++retry) {
                // Spread the last native attempts over a short critical
                // section without generating extra atomic lock traffic.
                const auto pauses = backoff ? 1U + retry / 4U : 1U;
                for (unsigned pause = 0; pause < pauses; ++pause) {
#if defined(__aarch64__)
                    __asm__ volatile("yield");
#elif defined(__x86_64__) && defined(__GNUC__)
                    __builtin_ia32_pause();
#endif
                }
                if (lock_.try_lock())
                    break;
            }
            timed_ = lock_.owns_lock() && performance_counters().cpu_source_diagnostics_enabled();
            if (timed_)
                start_ = entered_ = Clock::now();
        }
        [[nodiscard]] bool owns_lock() const noexcept { return lock_.owns_lock(); }
        ~TaskEntryLock()
        {
            if (!timed_ || !lock_.owns_lock())
                return;
            const auto end = Clock::now();
            lock_.unlock();
            using std::chrono::duration_cast;
            using std::chrono::nanoseconds;
            performance_counters().record_latency(PerfLatencyKind::KernelTaskLockWait,
                static_cast<std::uint64_t>(duration_cast<nanoseconds>(entered_ - start_).count()));
            performance_counters().record_latency(PerfLatencyKind::KernelTaskLockHeld,
                static_cast<std::uint64_t>(duration_cast<nanoseconds>(end - entered_).count()));
        }
    };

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
        case GraphicsAcceleratorKind::PowerVrG6430:
            return OpenGlesGuestCapabilitySet::PowerVrG6430;
        }
        return OpenGlesGuestCapabilitySet::MbxLiteLegacy;
    }

} // namespace

CompatibilityKernel::CompatibilityKernel(AddressSpace& memory, Output& output,
    std::filesystem::path rootfs, DeviceModel device,
    std::optional<bool> activated, LockdownCapabilities lockdown_capabilities,
    std::optional<DarwinConfiguration> configuration,
    std::shared_ptr<DisplayState> display,
    UserlandHleRegistry::RoutinePolicy routine_policy)
    : CompatibilityKernel { memory, output, std::move(rootfs),
        std::move(device), activated, lockdown_capabilities,
        std::move(configuration), std::move(display), nullptr, routine_policy }
{
}

CompatibilityKernel::CompatibilityKernel(AddressSpace& memory,
    const CompatibilityKernel& parent, std::optional<bool> activated,
    LockdownCapabilities lockdown_capabilities, ChildTopology topology)
    : CompatibilityKernel { memory, parent.output_, parent.rootfs_,
        parent.device_model_, activated, lockdown_capabilities, std::nullopt,
        parent.display_state_, &parent, parent.userland_hle_.routine_policy(), topology }
{
}

CompatibilityKernel::CompatibilityKernel(AddressSpace& memory, Output& output,
    std::filesystem::path rootfs, DeviceModel device,
    std::optional<bool> activated, LockdownCapabilities lockdown_capabilities,
    std::optional<DarwinConfiguration> configuration,
    std::shared_ptr<DisplayState> display,
    const CompatibilityKernel* parent,
    UserlandHleRegistry::RoutinePolicy routine_policy, ChildTopology topology)
    : memory_ { memory }
    , output_ { output }
    , rootfs_ { std::move(rootfs) }
    , device_model_ { std::move(device) }
    , hfs_volumes_ { parent ? parent->hfs_volumes_
                            : hfs::VolumeLayout { rootfs_,
                                  device_model_.memory.storage_bytes } }
    , hfs_metadata_ { parent ? parent->hfs_metadata_ : hfs::MetadataProvider { rootfs_ } }
    , display_state_ { display ? std::move(display)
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
    , userland_hle_ { memory_, output_, routine_policy }
    , hid_event_system_hle_ { userland_hle_,
          [this] { return ringer_switch_state_->active(); } }
    , iokit_method_hle_ { userland_hle_ }
    , system_configuration_hle_ { userland_hle_ }
    , darwin_notify_state_hle_ { userland_hle_ }
    , audio_toolbox_hle_ { userland_hle_ }
    , core_media_hle_ { userland_hle_,
        [this](std::uint32_t luma, unsigned width, unsigned height) {
            return surface_store_->camera_source_at(luma, width, height);
        } }
    , core_audio_hle_ { userland_hle_, audio_service_,
        [this]() -> std::optional<CoreAudioHle::CallbackThreadLayout> {
            const auto& registration = pthread_runtime_.registration();
            if (!registration)
                return std::nullopt;
            return CoreAudioHle::CallbackThreadLayout {
                registration->pthread_size, registration->tsd_offset };
        },
        [this](std::uint32_t channels, bool queued) {
            return kernel_iokit::audio::input_route(
                *shared_state_, process_, channels, queued);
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
    if (parent) {
        // The boot's cache already has its writer and vnode registry.
        memory_.share_file_page_cache(parent->memory_);
    } else {
        memory_.set_file_generation_registry(shared_state_->guest_file_generation_registry);
        memory_.set_shared_file_writer(shared_state_->shared_file_writer);
    }
    surface_store_->reserve_identifier(
        iokit_abi::mobile_framebuffer_default_surface_id);
    core_audio_hle_.set_output_gain(shared_state_->audio_output_gain);
    opengles_hle_.set_surface_clients(core_surface_hle_);
    opengles_hle_.set_scanout_query([this](std::uint32_t id) {
        return mobile_framebuffer_hle_.scans_surface(id);
    });
    opengles_hle_.set_guest_capabilities(
        open_gles_capabilities_for_device(device_model_.screen.accelerator));
    if (!parent) {
        shared_state_->file_io.set_shared_file_writer(shared_state_->shared_file_writer);
        audio_service_->set_output_gain(shared_state_->audio_output_gain);
        shared_state_->shared_mapping_page_cache->set_generation_registry(
            shared_state_->guest_file_generation_registry);
        display_state_->set_orientation_resolver(
            [state = shared_state_, scenes = scene_coordinator_](
                std::uint32_t owner_process_id) {
                // Older compositors flatten overlays into their own backing.
                // Use the active client for their orientation until the system
                // UI explicitly supplies a panel orientation.
                const auto foreground_scene = scenes->foreground_client_scene();
                const auto active_scene = scenes->active_client_scene();
                std::lock_guard lock { state->mach_mutex };
                if (state->system_interface_orientation)
                    return *state->system_interface_orientation;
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
    core_audio_hle_.set_schedule_change_handler(
        [this] { note_local_device_timer_transition(); });
    shared_state_->note_local_device_timer_transition();
    if (!parent) {
        auto resolved = std::move(*configuration);
        configure_kernel_display(*shared_state_, rootfs_, device_model_);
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
        shared_state_->device_product_id = device_model_.identity.product_id;
        shared_state_->ringer_switch_function =
            device_model_.input.ringer_switch_function;
        shared_state_->device_ram_bytes = device_model_.memory.ram_bytes;
        shared_state_->device_cpu_type = mach_cpu_type_for_architecture(
            arm_architecture_for_model(device_model_.processor.model));
        shared_state_->audio_hardware_profile = device_model_.audio;
        shared_state_->graphics_driver_bundle =
            device_model_.screen.resolve_driver_bundle(rootfs_);
        shared_state_->framebuffer_service_class =
            device_model_.screen.framebuffer_service_class;
        shared_state_->external_framebuffer =
            device_model_.screen.external_framebuffer;
        shared_state_->camera_profile = device_model_.camera;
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
        // Keep the registry/CoreTelephony surface present in Offline mode so
        // stock clients can settle on the normal Offline state. Offline still
        // exposes a fixed mux control endpoint for the daemon's setup ABI, but
        // it only records logical channels; it has no modem input and no
        // host-bound output.
        shared_state_->baseband_device_state.configure(device_model_.baseband);
        const std::lock_guard mount_lock { shared_state_->filesystem_mutex };
        shared_state_->mounts.clear();
        // fstab describes available volumes, not already mounted filesystems.
        // The kernel boots from root; userland checks and mounts data
        // afterwards.
        const auto& root_volume = hfs_volumes_.volume_for_path("/");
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
                shared_state_->display_console.frame_presented();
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
        },
        device_model_.baseband.transport != BasebandTransport::Virtual,
        shared_state_->darwin_version);
    register_dns_configuration_hle(userland_hle_);
    register_app_support_hle(userland_hle_);
    register_lockdown_hle(userland_hle_, activated, lockdown_capabilities);
    register_bluetooth_manager_hle(userland_hle_, shared_state_->darwin_version);
    register_core_crypto_hle(userland_hle_);
    const auto architecture = arm_architecture_for_model(device_model_.processor.model);
    if (architecture == ArmArchitectureVersion::Armv6K &&
        routine_policy == UserlandHleRegistry::RoutinePolicy::PreferFirmware) {
        userland_hle_.register_guest_function(
            legacy_system_image, legacy_spin_lock);
    }
    if (architecture == ArmArchitectureVersion::Armv7) {
        register_core_graphics_resample_hle(userland_hle_);
        register_vimage_tent_hle(userland_hle_);
    }
    register_memory_routine_hle(userland_hle_, architecture);
    register_dyld_cache_lookup_hle(userland_hle_, architecture,
        [this] { return dyld_shared_cache_; });
    register_unicode_search_hle(userland_hle_, architecture);
    register_mbx_connect_hle(userland_hle_);
    const auto record_system_interface_orientation =
        [this](UserlandHleCall& call, std::uint32_t value) {
            // UIKit's landscape values are the opposite of UIDeviceOrientation.
            constexpr std::array interface_orientations {
                DisplayOrientation::Portrait,
                DisplayOrientation::PortraitUpsideDown,
                DisplayOrientation::LandscapeRight,
                DisplayOrientation::LandscapeLeft
            };
            if (value >= 1U && value <= interface_orientations.size()) {
                std::lock_guard lock { shared_state_->mach_mutex };
                const auto process =
                    shared_state_->processes.find(call.process_id());
                const auto orientation = interface_orientations[value - 1U];
                if (process != shared_state_->processes.end() &&
                    process->second.executable_path.ends_with(
                        "/SpringBoard.app/SpringBoard") &&
                    shared_state_->system_interface_orientation !=
                        orientation) {
                    shared_state_->system_interface_orientation = orientation;
                    output_.line("[display] system interface orientation=" +
                        std::string { display_orientation_name(orientation) });
                }
            }
            call.resume_original_persistently();
        };
    // Loading the photo library holds an optional suspension assertion.
    // Without a reply from the assertion service SBS waits indefinitely
    // on the UI thread. Decline this short-lived self assertion only.
    userland_hle_.register_function(
        "/SpringBoardServices.framework/SpringBoardServices",
        "_SBSProcessAssertionCreateForPID", [](UserlandHleCall& call) {
            if (call.argument(1) == call.process_id() && call.argument(2) == 1 &&
                call.argument(3) == 4 && call.objc_string_argument(4, 64) ==
                    "com.apple.mobileslideshow.loaddatabase") {
                call.set_return(0);
                return;
            }
            call.resume_original_persistently();
        });
    userland_hle_.register_function(
        "/BackBoardServices.framework/BackBoardServices",
        "_BKSHIDServicesSetDeviceInterfaceOrientation",
        [record_system_interface_orientation](UserlandHleCall& call) {
            record_system_interface_orientation(call, call.argument(0));
        });
    userland_hle_.register_objc_instance_method(
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
        "SpringBoard", "noteInterfaceOrientationChanged:",
        "-[SpringBoard noteInterfaceOrientationChanged:]",
        [record_system_interface_orientation](UserlandHleCall& call) {
            record_system_interface_orientation(call, call.argument(2));
        });
    if (supports_gt_racing_status_bar_sync(
            device_model_, shared_state_->darwin_kernel_identity))
        register_gt_racing_status_bar_sync(userland_hle_);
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
    // Each task retains its own handlers. Release vector growth slack on
    // both backends once registration is complete, before installing images.
    userland_hle_.compact_registrations();
    userland_hle_.set_pending_call_observer([this](std::size_t slot, bool pending) {
        publish_wait(slot, pending_call_bit, pending);
    });
    thread_ports_.emplace(0, process_.thread_port);
    if (!parent) {
        if (!mach_task_identity::initialize_root(*shared_state_, process_)) {
            throw std::runtime_error {
                "failed to initialize root Mach task identity"
            };
        }
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        KernelSharedState::ProcessRecord record { };
        record.parent_pid = process_.parent_pid;
        record.membership = process_.membership;
        record.uid = process_.uid;
        record.effective_uid = process_.effective_uid;
        record.gid = process_.gid;
        record.effective_gid = process_.effective_gid;
        record.groups = process_.groups;
        record.persona = process_.persona;
        record.nice_value = process_.nice_value;
        record.exit_status = process_.exit_status;
        record.termination_signal = process_.termination_signal;
        record.exited = process_.exited;
        record.command = "launchd";
        record.executable_path = "/sbin/launchd";
        record.arguments = { "/sbin/launchd" };
        record.environment = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME=/var/root", "SHELL=/bin/sh" };
        record.execution_policy = process_.execution_policy;
        process_.execution_policy->importance()->set_donor(true);
        record.memory_status =
            darwin::memorystatus::initial_state(shared_state_->darwin_version);
        record.syscall_counters = task_syscalls_;
        record.vm_events = task_vm_events_;
        userland_hle_.set_process_incarnation(record.incarnation);
        shared_state_->processes.insert_or_assign(
            process_.pid, std::move(record));
    }
    memory_.set_task_vm_events(task_vm_events_);
    const bool inherited = parent && topology == ChildTopology::Inherit;
    if (parent)
        virtual_processor_count_ = parent->virtual_processor_count_;
    install_commpage(inherited);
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
            KernelSharedState::MachMessage message;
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
    const bool unchanged = virtual_processor_count_ == processor_count;
    virtual_processor_count_ = static_cast<std::uint32_t>(processor_count);
    install_commpage(unchanged);
    return true;
}

void CompatibilityKernel::enqueue_baseband_input(
    std::span<const std::byte> bytes)
{
    shared_state_->baseband_device_state.enqueue_receive(bytes);
    shared_state_->note_io_event_transition();
}

void CompatibilityKernel::set_baseband_receive_eof(bool eof)
{
    shared_state_->baseband_device_state.set_receive_eof(eof);
    shared_state_->note_io_event_transition();
}

bool CompatibilityKernel::enqueue_text_input(std::string_view utf8)
{
    if (!display_powered_on())
        return false;
    const auto queued = graphics_services_input::enqueue_text(
        *shared_state_, utf8, scene_coordinator_.get());
    if (queued)
        wake_graphics_input_receivers();
    return queued;
}

void CompatibilityKernel::enqueue_touch_input(const TouchInput& input,
    std::optional<std::uint64_t> timestamp)
{
    const PerformanceLatencyScope latency { PerfLatencyKind::InputEnqueue };
    performance_counters().discard_pending_vsync_callbacks();
    std::uint64_t input_sequence = 0;
    const auto queued =
        hid_event_system_hle_.enqueue_touch(input, timestamp, &input_sequence);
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
    if (output_.enabled("[input]"))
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
    const auto* port = shared_state_->mach_port_objects.find(service->second);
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
            const auto queue = shared_state_->mach_queues.find(object);
            if (queue == shared_state_->mach_queues.end() || queue->second.empty() ||
                !std::any_of(queue->second.begin(), queue->second.end(), [](const auto& message) {
                    return message.graphics_input_sequence != 0U &&
                           message.graphics_input_kind !=
                               KernelSharedState::MachMessage::GraphicsInputKind::
                                   None;
                })) {
                candidate = candidates.erase(candidate);
                continue;
            }
            ++candidate;
            const auto* port = shared_state_->mach_port_objects.find(object);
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
    if (ringer_switch_state_->set_active(active))
        publish_ringer_switch_change(active);
}

void CompatibilityKernel::toggle_ringer_switch()
{
    publish_ringer_switch_change(ringer_switch_state_->toggle());
}

void CompatibilityKernel::publish_ringer_switch_change(bool active)
{
    performance_counters().discard_pending_vsync_callbacks();
    darwin_notify_state_hle_.publish(ringer_switch_notification_name);
    darwin_notify_state_hle_.publish(
        springboard_ringer_switch_notification_name);
    const auto queued = hid_event_system_hle_.enqueue_ringer_switch(active);
    output_.write(
        "[input] ringer-switch=" + std::string { active ? "ring" : "silent" } +
        (queued ? " queued\n" : " state saved (no HID receiver)\n"));
}

bool CompatibilityKernel::display_powered_on() const
{
    return shared_state_->display_powered_on_atomic.load(std::memory_order_acquire);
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
    if (!poll_gate_.attached())
        invalidate_event_poll();
    // Retained readbacks have no worker callback. Arm their owner on
    // admission and keep it dirty until completion or cancellation.
    const auto refresh = [&] {
        const auto refreshed = core_surface_hle_.refresh_default_scanout(memory_, process_.pid);
        if (poll_gate_.attached() && core_surface_hle_.default_scanout_pending())
            invalidate_event_poll();
        return refreshed;
    };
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
    // Layer bindings can be empty during sleep or belong to another process.
    // Once SwapEnd owns the panel, polling the default surface can publish
    // pre-lock pixels as a new frame. Match CoreSurface unlock and MBX swap.
    if (mobile_framebuffer_hle_.has_active_layers() ||
        presentation_tracker_->has_presented_frame()) {
        core_surface_hle_.discard_default_scanout();
        display_state_->set_powered_on(true);
        return false;
    }

    // Stage any completed legacy scanout while the panel is still dark.
    // If the backing has not changed, DisplayState stays black until the
    // next guest presentation.
    if (waking) {
        const auto refreshed = refresh();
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
    const auto refreshed = refresh();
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

std::optional<std::uint32_t> CompatibilityKernel::display_scanout_producer() const
{
    static_assert(SurfaceStore::default_scanout_id == iokit_abi::mobile_framebuffer_default_surface_id);
    if (const auto pid = surface_store_->default_scanout_producer())
        return pid;
    const auto backing = surface_store_->shared_mapping(
        iokit_abi::mobile_framebuffer_default_surface_id);
    if (!backing)
        return std::nullopt;
    return backing->metadata.provenance.producer_process_id;
}

void CompatibilityKernel::prepare_exec(std::size_t processor_id)
{
    clear_display_observations();
    process_.execution_policy->importance()->reset_legacy();
    abandon_file_io();
    signal_state_.exec(processor_id);
    signal_sender_ = { };
    note_timer_deadline_transition();
    release_close_on_exec_descriptors();
    std::erase_if(thread_working_directories_, [processor_id](const auto& entry) {
        return entry.first != processor_id;
    });
    install_commpage();
    hid_event_system_hle_.reset(process_.pid);
    iokit_method_hle_.reset();
    // The probe belongs to the replaced address space. In particular,
    // xpcproxy may already have mapped the shared region before exec.
    dyld_shared_cache_attempted_ = false;
    dyld_shared_cache_path_.clear();
    dyld_shared_cache_.reset();
    userland_hle_.reset_mappings();
    darwin_notify_state_hle_.reset();
    core_audio_hle_.reset();
    userland_hle_.record_loaded_image(process_image_);
    apple80211_layouts_.reset();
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
    if (kqueues_.erase(darwin::kqueue::workqueue_descriptor))
        note_descriptor_topology_changed();
    reset_workqueue_entry();
    apply_psynch_mutex_qos(shared_state_->psynch_runtime->clear_process(process_.pid));
    process_.waiting_for_events = false;
    const auto current_thread_port =
        thread_ports_.find(processor_id) != thread_ports_.end()
            ? thread_ports_.at(processor_id)
            : process_.thread_port;
    std::optional<std::uint32_t> surviving_thread_object;
    std::optional<std::uint32_t> surviving_thread_policy;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        shared_state_->pending_bootstrap_retries.erase(process_.pid);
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
    pending_waits_.clear();
    pending_bsd_entries_.clear();
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        for (const auto& [processor, pending] : pending_semaphore_waits_) {
            const auto waiter = std::pair {
                process_.pid, static_cast<std::uint32_t>(processor) };
            if (auto* semaphore = pending_semaphore_state_locked(pending))
                std::erase(semaphore->waiters, waiter);
            shared_state_->semaphore_wakeups.erase(waiter);
            shared_state_->semaphore_terminations.erase(waiter);
        }
        pending_semaphore_waits_.clear();
        shared_state_->cancel_mach_sends_locked(process_.pid);
        shared_state_->cancel_mach_receives_locked(process_.pid);
        // Drop the old image's reverse links while retaining the runtime's
        // notifier for the next set of waits.
        auto& queues = shared_state_->mach_queue_generation;
        if (!pending_mach_subscription_.mask.none())
            queues.update_subscription(pending_mach_subscription_, { });
        if (!workqueue_mach_subscription_.mask.none())
            queues.update_subscription(workqueue_mach_subscription_, { });
    }
    if (poll_gate_.attached())
        shared_state_->io_object_generation->subscribe(io_subscription_, { });
    exception_delivery_.clear(*shared_state_);
    synchronous_exceptions_.clear();
    pending_mach_sends_.clear();
    pending_mach_receives_.clear();
    pending_kevents_.clear();
    pending_recvmsgs_.clear();
    pending_socket_reads_.clear();
    pending_host_connects_.clear();
    pending_host_accepts_.clear();
    pending_host_writes_.clear();
    pending_host_readiness_.clear();
    host_socket_watches_.clear();
    socket_watch_stamps_.clear();
    workqueue_socket_watch_stamp_ = {};
    closed_host_socket_waits_.clear();
    pending_file_renames_.clear();
    pending_filesystem_dispatches_.clear();
    pending_file_mappings_.clear();
    pending_file_page_faults_.clear();
    pending_process_images_.clear();
    pending_baseband_writes_.clear();
    pending_unix_accepts_.clear();
    pending_flocks_.clear();
    pending_record_locks_.clear();
    pending_polls_.clear();
    pending_selects_.clear();
    pending_timers_.clear();
    pending_psynch_waits_.clear();
    pending_lane_qos_.clear();
    clear_ulock_waits();
    pending_signal_suspends_.clear();
    pending_signal_waits_.clear();
    scheduler_yields_.clear();
    scheduler_handoffs_.clear();
    aio_completions_.clear();

    pending_io_poll_cache_.clear();
    pending_io_deadline_cache_.clear();
    pending_event_processors_.clear();
    ++pending_event_topology_generation_;
    pending_event_mach_candidates_.clear();
    pending_event_mach_mask_.reset();
    pending_event_mach_dependencies_.clear();
    pending_event_mach_snapshot_valid_ = false;
    pending_event_mach_snapshot_receiver_generation_ = 0;
    workqueue_mach_poll_cache_.reset();
    workqueue_timer_snapshot_.reset();
    workqueue_kevent_redrive_ = false;
    workqueue_reuse_pending_ = false;
    pending_event_poll_observed_ = false;
    pending_event_poll_topology_generation_ = 0;
    pending_event_poll_io_generation_ = 0;
    pending_event_poll_hid_generation_ = 0;
    pending_event_poll_mach_generation_ = 0;
    pending_graphics_generation_ = 0;
    graphics_waits_.clear();
    pending_event_poll_deadline_.reset();
    pending_event_host_probe_ = std::chrono::steady_clock::time_point::max();
    local_timer_deadline_cache_.reset();
    local_timer_deadline_cache_valid_ = false;
    local_device_timer_deadlines_ = { };
    local_device_timer_generation_ = 0;
    ++local_device_timer_state_generation_;
    shared_state_->note_local_device_timer_transition();
    shared_timer_deadline_snapshot_.reset();
    invalidate_event_poll();
}

std::size_t CompatibilityKernel::install_mapped_user_image(Cpu& cpu,
    const std::filesystem::path& image_path, std::uint32_t mapping_address,
    std::uint32_t mapping_size, std::uint64_t file_offset,
    bool shared_cache_mapping, std::shared_ptr<const MachOImage> prepared_image,
    int descriptor)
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
            const auto path = logical_image_path;
            if (path.ends_with(legacy_system_image) &&
                architecture == ArmArchitectureVersion::Armv6K &&
                userland_hle_.routine_policy() ==
                    UserlandHleRegistry::RoutinePolicy::PreferFirmware) {
                const auto entry = userland_hle_.symbol_address(legacy_spin_lock);
                if (entry && *entry >= mapping_address &&
                    std::uint64_t { *entry } + legacy_spin_routines.size <=
                        std::uint64_t { mapping_address } + mapping_size) {
                    memory_.set_native_release_store(*entry,
                        legacy_spin_routines, legacy_unlock_store_offset);
                }
                return;
            }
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
                const auto keyboard_profile =
                    GraphicsServicesKeyboard::detect(*image);
                std::lock_guard mach_lock { shared_state_->mach_mutex };
                if (const auto process =
                        shared_state_->processes.find(process_.pid);
                    process != shared_state_->processes.end()) {
                    process->second.keyboard_wire_profile = keyboard_profile;
                }
                if (!profile)
                    return;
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
    // A shared-region transaction already validated and pinned this entire
    // generation, including split members. Ordinary mmap still revalidates.
    const auto* cache = shared_cache_mapping ? dyld_shared_cache_.get()
                                             : dyld_shared_cache_for(image_path, descriptor);
    const auto& signatures = execution::native_fast_trap_signatures;
    // The last slot belongs to dyld's private copy of _mach_absolute_time.
    constexpr std::uint8_t dyld_kind = std::size(signatures) - 1;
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
        const auto images = cache->installation_images(
            source_file_index, file_offset, mapping_size);
        if (!images->empty()) {
            using Sites = std::vector<execution::NativeFastTrapSite>;
            using SiteKey = std::tuple<ContentIdentity, std::uint32_t, std::uint64_t,
                std::uint32_t, std::uint32_t>;
            const SiteKey key { cache->generation_identity(), mapping_address,
                file_offset, source_file_index, mapping_size };
            static std::mutex sites_mutex;
            static std::map<SiteKey, Sites> discovered;
            auto sites = [&]() -> Sites {
                std::lock_guard lock { sites_mutex };
                if (const auto found = discovered.find(key); found != discovered.end())
                    return found->second;

                Sites result;
                const auto view = cache->immutable_file_view_at(source_file_index);
                if (!view)
                    return result;
                std::array<bool, dyld_kind> found {};
                for (const auto& image : *images) {
                    if (image.path != "/usr/lib/system/libsystem_c.dylib" &&
                        image.path != "/usr/lib/system/libsystem_kernel.dylib" &&
                        image.path != legacy_system_image)
                        continue;
                    const auto parsed = cache->parse_image(image.index, architecture);
                    if (!parsed)
                        continue;
                    const auto ranges = cache->images()[image.index].executable_ranges;
                    for (std::uint8_t kind = 0; kind < dyld_kind; ++kind) {
                        if (found[kind])
                            continue;
                        const auto& signature = signatures[kind];
                        const auto* symbol = parsed->find_symbol(signature.symbol);
                        if (!symbol && signature.symbol == "___gettid")
                            symbol = parsed->find_symbol("_pthread_getugid_np");
                        if (!symbol || symbol->thumb_definition() || (symbol->value & 3U))
                            continue;
                        // Newer libsystem has a counter fast path before the SVC.
                        const auto last = signature.symbol == "_mach_absolute_time" ? 0x80U : 0U;
                        for (const auto& range : ranges) {
                            if (range.file_index != source_file_index ||
                                symbol->value < range.address ||
                                symbol->value - range.address >= range.size)
                                continue;
                            const auto start = range.file_offset + (symbol->value - range.address);
                            for (unsigned delta = 0; delta <= last; delta += 4) {
                                const auto offset = start + delta;
                                if (offset >= range.file_offset + range.size)
                                    break;
                                if (offset < file_offset || offset >= file_offset + mapping_size)
                                    continue;
                                const auto address = mapping_address +
                                    static_cast<std::uint32_t>(offset - file_offset);
                                const auto room = execution::native_page_size -
                                    address % execution::native_page_size;
                                const auto size = std::min<std::uint64_t>({ room,
                                    file_offset + mapping_size - offset,
                                    range.file_offset + range.size - offset });
                                if ((address & 3U) || room < 8)
                                    continue;
                                const auto* match = execution::match_native_fast_trap(
                                    kind, view->range(offset, size));
                                if (!match)
                                    continue;
                                result.push_back({ address, kind, match->svc_offset,
                                    match->tail_offset, 0 });
                                found[kind] = true;
                                break;
                            }
                            break;
                        }
                    }
                }
                discovered.emplace(key, result);
                return result;
            }();
            if (!sites.empty())
                memory_.set_native_fast_traps(std::move(sites));
        }
        const auto source = *source_file;
        const auto installation = userland_hle_.prepare_installation(*cache,
            source_file_index, mapping_address, mapping_size, file_offset, architecture);
        const auto count = installation ? installation->actions.size() : images->size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto& image = (*images)[installation ? installation->actions[i] : i];
            const auto profile_relevant =
                image.path.ends_with(graphics_services_image) ||
                image.path.ends_with(quartz_core_image) ||
                image.path.ends_with(ioaccelerator_image);
            std::shared_ptr<const MachOImage> parsed_image;
            if (profile_relevant)
                parsed_image = cache->parse_image(image.index, architecture);
            installed += userland_hle_.install_mapped_shared_cache_image(cpu,
                process_.pid, image.path, image_path,
                image.header_offset, mapping_address, mapping_size, file_offset,
                source.content_identity, architecture, parsed_image,
                source_file_index, image.index);
            apply_image_abi(image.path,
                image_path, image.header_offset,
                source.content_identity, std::move(parsed_image));
        }
    } else if (!shared_cache_mapping) {
        if (prepared_image && image_path.filename() == "dyld" &&
            file_offset <= prepared_image->file_size() &&
            mapping_size <= prepared_image->file_size() - file_offset &&
            std::ranges::any_of(prepared_image->segments(), [&](const auto& segment) {
                // dyld's guest slide need not equal its preferred VM address.
                return segment.file_offset == file_offset && segment.file_size &&
                    (segment.initial_protection & 4) != 0;
            })) {
            using SiteKey = std::tuple<ContentIdentity, std::uint32_t, std::uint64_t, std::uint32_t>;
            static std::mutex sites_mutex;
            static std::map<SiteKey, std::optional<std::uint32_t>> discovered;
            const auto& signature = signatures[dyld_kind];
            const auto address = [&] {
                std::lock_guard lock { sites_mutex };
                auto [it, inserted] = discovered.try_emplace(SiteKey {
                    prepared_image->content_identity(), mapping_address, file_offset, mapping_size });
                if (inserted) {
                    const auto bytes = prepared_image->byte_span().subspan(file_offset, mapping_size);
                    const auto* symbol = prepared_image->find_symbol(signature.symbol);
                    std::size_t first = 0, limit = bytes.size();
                    if (symbol && symbol->value) {
                        const auto segment = std::ranges::find_if(prepared_image->segments(),
                            [&](const auto& item) {
                                return item.file_offset == file_offset && (item.initial_protection & 4) &&
                                    symbol->value >= item.vm_address &&
                                    symbol->value - item.vm_address < item.file_size;
                            });
                        if (segment == prepared_image->segments().end() ||
                            symbol->thumb_definition() || (symbol->value & 3U))
                            return it->second;
                        first = symbol->value - segment->vm_address;
                        limit = std::min(limit, first + 0x80U + 12U);
                    }
                    for (std::size_t offset = first; offset + 12 <= limit; offset += 4) {
                        const auto pc = mapping_address + static_cast<std::uint32_t>(offset);
                        // The mirror rechecks all three words on the patch page.
                        if (!(pc & 3U) && pc % execution::native_page_size <= execution::native_page_size - 12 &&
                            signature.matches(bytes.subspan(offset))) {
                            it->second = pc;
                            break;
                        }
                    }
                }
                return it->second;
            }();
            if (address)
                memory_.set_native_fast_traps({ { *address, dyld_kind,
                    signature.svc_offset, signature.tail_offset, 0 } });
        }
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

void CompatibilityKernel::install_loaded_image_hle(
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
    if (guest_path.ends_with(gt_racing_executable) && executable &&
        supports_gt_racing_status_bar_sync(
            device_model_, shared_state_->darwin_kernel_identity) &&
        matches_gt_racing_status_bar_sync(*executable)) {
        userland_hle_.register_guest_function(
            "/QuartzCore.framework/QuartzCore",
            std::string { ca_transaction_flush });
    }
    if (guest_path == "/System/Library/CoreServices/SpringBoard.app/SpringBoard") {
        const auto version = shared_state_->darwin_version;
        if (version == DarwinGeneration::Ios7) {
            for (const auto name : { "_objc_getClass", "_sel_registerName", "_objc_msgSend" })
                userland_hle_.register_guest_function("/libobjc.A.dylib", name);
        }
        if (version == DarwinGeneration::Ios5 || version == DarwinGeneration::Ios6) {
            userland_hle_.register_guest_function(
                "/CoreFoundation", "_CFURLCreateFromFileSystemRepresentation");
            userland_hle_.register_guest_function("/CoreFoundation", "_CFRelease");
            userland_hle_.register_guest_function("/MobileCoreServices", "_LSRegisterURL");
        }
        if (version < DarwinGeneration::Ios6) {
            for (const auto library : { "/libSystem.B.dylib", "/libnotify.dylib",
                     "/libsystem_notify.dylib" })
                userland_hle_.register_guest_function(library, "_notify_post");
            userland_hle_.register_guest_function(
                "/MobileInstallation", "__MobileInstallationRebuildMap");
            for (const auto name : { "_kCFBooleanTrue", "_kCFBooleanFalse" })
                userland_hle_.register_guest_data_symbol("/CoreFoundation", name);
        }
    }
    process_image_ = guest_path;
    system_ui_process_ = process_image_.ends_with("/SpringBoard") ||
        process_image_.ends_with("/backboardd") ||
        process_image_ == "/AppleInternal/Applications/SwitchBoard.app/SwitchBoard";
    auto name = std::filesystem::path { guest_path }.filename().string();
    if (name.empty())
        name = "unknown";
    if (name.size() > 16)
        name.resize(16);
    // Image parsing and filesystem probes belong to the control owner.
    // Finish them before publishing the process record under mach_mutex.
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
    const auto bundle = application_display_metadata(rootfs_, guest_path);
    const auto orientation = bundle.orientation;
    const auto display = bundle.profile(shared_state_->user_interface_geometry);
    // The loader maps dyld at its preferred address. Publish the live native
    // section, which dyld itself fills as images are loaded and unloaded.
    std::uint32_t dyld_address = 0;
    std::uint32_t dyld_size = 0;
    if (dynamic_linker != nullptr) {
        for (const auto& segment : dynamic_linker->segments()) {
            for (const auto& section : segment.sections) {
                if (section.segment == "__DATA" &&
                    section.name == "__all_image_info") {
                    dyld_address = section.address;
                    dyld_size = section.size;
                }
            }
        }
    }
    std::uint32_t signing_flags = 0;
    std::string signing_identity;
    if (const auto signature = executable ? executable->code_signature() : std::nullopt;
        signature && shared_state_->platform_trust_cache->contains(signature->hash)) {
        // XNU kern_exec propagates executable policy flags, not arbitrary
        // process-status bits from the on-disk CodeDirectory.
        constexpr std::uint32_t executable_policy_mask = 0x00703b00U;
        signing_flags = 0x04000001U |
            (signature->flags & executable_policy_mask);
        signing_identity = signature->identifier;
    }
    std::vector<std::byte> entitlements(
        code_signature_entitlements.begin(), code_signature_entitlements.end());
    std::unique_lock process_lock { shared_state_->mach_mutex };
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
        userland_hle_.set_process_incarnation(record.incarnation);
        record.pid_suspended = false;
        record.signal_stopped = false;
        record.child_wait_status = { };
        record.child_wait_generation = 0;
        record.voluntary_context_switches = 0;
        // A reused PID denotes a new task. Ordinary exec retains its history.
        if (record.exited) {
            task_vm_events_ = std::make_shared<TaskVmEvents>();
        }
        record.vm_events = task_vm_events_;
        record.children_resource_usage = { };
        record.exit_resource_usage = { };
    }
    record.exited = false;
    record.in_vfork = false;
    record.has_executed = true;
    record.executable_uuid = executable && executable->uuid()
        ? *executable->uuid() : std::array<std::byte, 16> { };
    record.audit_identity_version = shared_state_->next_audit_identity_version++;
    record.exit_status = 0;
    record.termination_signal = 0;
    record.command = std::move(name);
    record.executable_path = std::string { guest_path };
    record.dyld_all_image_info_address = dyld_address;
    record.dyld_all_image_info_size = dyld_size;
    record.code_signing_flags = signing_flags;
    record.code_signing_identity = std::move(signing_identity);
    record.code_signature_entitlements = std::move(entitlements);
    record.display_orientation = orientation;
    record.application_display = display;
    record.graphics_input_abi =
        KernelSharedState::GraphicsInputAbi::LegacyMouse;
    record.keyboard_wire_profile = KeyboardWireProfile::Unavailable;
    if (record.arguments.empty())
        record.arguments.push_back(record.executable_path);
    {
        auto& events = shared_state_->process_kevent_states[process_.pid];
        ++events.exec_generation;
        if (events.exec_generation == 0U)
            events.exec_generation = 1U;
        shared_state_->note_process_kevent_change_locked();
        shared_state_->note_process_event_transition();
    }
    process_lock.unlock();
    if (display.kind !=
        ApplicationDisplayMode::Native) {
        output_.write("[display] application profile=iphone-compatibility-1x "
                      "pid=" + std::to_string(process_.pid) + "\n");
    }
    if (orientation != DisplayOrientation::Portrait) {
        output_.write("[display] application orientation=" +
                      std::string { display_orientation_name(
                          orientation) } +
                      " pid=" + std::to_string(process_.pid) + "\n");
    }
    if (new_process_incarnation)
        memory_.set_task_vm_events(task_vm_events_);
    if (!poll_gate_.attached())
        shared_state_->note_io_event_transition();
}

void CompatibilityKernel::set_process_arguments(
    const std::vector<std::string>& arguments,
    const std::vector<std::string>& environment)
{
    std::lock_guard process_lock { shared_state_->mach_mutex };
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
    if (const auto stream = fsevent_descriptors_.find(fd);
        stream != fsevent_descriptors_.end())
        transfer.fsevent_subscription = stream->second;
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
    if (const auto reset = bluetooth_reset_open_descriptions_.find(fd);
        reset != bluetooth_reset_open_descriptions_.end())
        transfer.bluetooth_reset_open_description = reset->second;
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
        if (transfer.fsevent_subscription)
            fsevent_descriptors_[*fd] = transfer.fsevent_subscription;
        if (transfer.posix_semaphore) {
            posix_semaphore_descriptors_[*fd] = transfer.posix_semaphore;
        }
        file_status_flags_[*fd] = transfer.file_status_flags;
        if (transfer.baseband_open_description) {
            baseband_open_descriptions_[*fd] =
                transfer.baseband_open_description;
        }
        if (transfer.bluetooth_reset_open_description)
            bluetooth_reset_open_descriptions_[*fd] =
                transfer.bluetooth_reset_open_description;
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
            ++host_sockets_generation_;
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

bool CompatibilityKernel::deliver_pending_io(Cpu& cpu)
{
    std::lock_guard lock { mutex_ };
    if (exception_delivery_.waiting(cpu.processor_id())) {
        const auto completion = exception_delivery_.poll(*shared_state_, process_, cpu);
        return complete_cpu_exception(cpu, completion);
    }
    if (deliver_pending_signal(cpu))
        return true;
    auto delivered = deliver_pending_io_locked(cpu);
    if (delivered) {
        pending_io_poll_cache_.erase(cpu.processor_id());
        note_timer_deadline_transition();
        if (signal_state_.ready(cpu.processor_id()) &&
            process_pending_signals(cpu.processor_id()))
            cpu.request_guest_preemption();
        if (process_.exited)
            cpu.halt(Dynarmic::HaltReason::UserDefined1);
        delivered = deliver_pending_signal(cpu) || delivered;
    }
    refresh_pending_event_processor_locked(cpu.processor_id());
    return delivered;
}

EventDelivery CompatibilityKernel::deliver_pending_event_outcome(Cpu& cpu)
{
    const PerformanceLatencyScope latency { PerfLatencyKind::KernelEventDelivery,
        performance_counters().cpu_source_diagnostics_enabled() };
    std::lock_guard lock { mutex_ };
    const auto outcome = deliver_pending_event_locked(cpu);
    if (jit_delivery_)
        record_delivery_locked(cpu.processor_id(), outcome);
    return outcome;
}

EventDelivery CompatibilityKernel::deliver_pending_event_locked(Cpu& cpu)
{
    const auto processor = cpu.processor_id();
    if (exception_delivery_.waiting(processor)) {
        const auto completion = exception_delivery_.poll(*shared_state_, process_, cpu);
        return complete_cpu_exception(cpu, completion) ? EventDelivery::CompletedRunnable
                                                      : EventDelivery::ProducerRace;
    }
    if (caught_signals_ && deliver_pending_signal(cpu))
        return EventDelivery::CompletedRunnable;
    // Only the timer and topology bookkeeping for retiring this candidate
    // can wait for the batch. Nested wakeups still invalidate immediately.
    const bool deferred = jit_delivery_.has_value();
    if (pending_call_locked(processor)) {
        if (processor < graphics_waits_.size())
            graphics_waits_[processor].reset();
        const auto outcome = process_.exited ? EventDelivery::TopologyChanged
            : userland_hle_.complete_pending_call(cpu, process_.pid, deferred);
        if (deferred && (outcome == EventDelivery::CompletedRunnable ||
                outcome == EventDelivery::AdvancedReparked)) {
            jit_delivery_->advanced_hle = true;
            if (outcome == EventDelivery::AdvancedReparked)
                jit_delivery_->reparked.push_back(processor);
        }
        const bool completed = outcome == EventDelivery::CompletedRunnable;
        if (completed) {
            if (!pending_thread_aborts_.empty())
                static_cast<void>(complete_thread_abort(cpu));
            if (signal_state_.ready(processor))
                static_cast<void>(process_pending_signals(processor));
            if (caught_signals_)
                static_cast<void>(deliver_pending_signal(cpu));
        }
        refresh_pending_event_processor_locked(processor, nullptr, deferred && completed);
        return outcome;
    }
    bool delivered = false;
    auto unready = EventDelivery::TopologyChanged;
    bool check_hid = false;
    const auto waits = wait_mask(processor);
    if (waits & pending_mach_sends_.bit) {
        delivered = complete_pending_mach_send(cpu);
        note_timer_deadline_transition(!deferred);
    } else if (const auto pending = pending_mach_receives_.find(processor);
        pending != pending_mach_receives_.end() && pending->second.hid_callback_allowed &&
        [&] {
            auto& receive = pending->second;
            // A register-state replacement can make a parked trap unsafe
            // to replay. Never promote a send/receive RPC into a retry.
            if (!HidEventSystemHle::can_retry_receive(cpu)) {
                receive.hid_callback_allowed = false;
                note_timer_deadline_transition();
                return false;
            }
            // Without a report or sensor consumer there is no callback
            // to arbitrate. The ordinary receive checks the ticket under
            // mach_mutex, so skip a separate lock and ticket lookup.
            check_hid = hid_event_system_hle_.has_pending_or_consumer(process_.pid, processor);
            if (!check_hid || !mach_receive_poll_required_locked(receive,
                    receive.deadline ? shared_state_->clock.now() : 0))
                return false;
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            const auto* ticket = shared_state_->mach_receive_waiters.find(
                receive.wait_queue_sequence);
            return ticket && ticket->state != KernelSharedState::MachReceiveWaiters::State::Waiting &&
                   deliver_pending_mach_locked(cpu, true);
        }()) {
        // Post has already selected this receiver. Complete that invocation
        // before a firmware callback can retire or retry its receive boundary.
        note_timer_deadline_transition(!deferred);
        delivered = true;
    } else if (check_hid && hid_event_system_hle_.prepare_pending_event(
            memory_, cpu, process_.pid, 0x80U) &&
        userland_hle_.dispatch(cpu, process_.pid, 0x80U)) {
        // The firmware callback returns through a continuation that retries
        // this receive boundary. Retire the old blocked receive before making
        // the callback runnable so it cannot consume an unrelated message.
        {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            shared_state_->cancel_mach_receives_locked(process_.pid,
                static_cast<std::uint32_t>(processor));
        }
        pending_mach_receives_.erase(processor);
        process_.waiting_for_events = !pending_mach_receives_.empty();
        cpu.clear_halt();
        pending_io_poll_cache_.erase(processor);
        note_timer_deadline_transition(!deferred);
        delivered = true;
    } else if (pending != pending_mach_receives_.end()) {
        delivered = deliver_pending_mach_if_ready_locked(cpu, true);
        if (delivered)
            note_timer_deadline_transition(!deferred);
        else if (const auto* receive = pending_mach_receives_.lookup(processor);
            receive && !mach_receive_poll_required_locked(*receive,
                receive->deadline ? shared_state_->clock.now() : 0)) {
            // A competing receiver can empty the queue between scan and copyout.
            unready = EventDelivery::NegativeCached;
            if (!deferred)
                pending_event_mach_snapshot_valid_ = false;
        }
    } else if (waits && pending_io_poll_required_locked(processor)) {
        // Host writes can retain a socket beyond close. Keep their watches
        // live even after the last descriptor has gone away.
        if (!host_sockets_.empty() || !host_socket_watches_.empty() || !pending_host_writes_.empty())
            HostSocketEvents::instance().commit();
        const auto before = poll_gate_.attached() ? sample_io_locked() : IoSample { };
        const auto io_generation = poll_gate_.attached()
            ? before.scoped(EventPollGate::SharedIo) + before.objects
            : io_event_generation_snapshot_locked();
        const auto mach_generation =
            shared_state_->mach_queue_generation_snapshot();
        delivered = deliver_pending_io_locked(cpu);
        if (delivered) {
            pending_io_poll_cache_.erase(processor);
            note_timer_deadline_transition(!deferred);
        } else {
            remember_pending_io_not_ready_locked(
                processor, io_generation, mach_generation, before);
            unready = pending_io_poll_cache_.find(processor) ? EventDelivery::NegativeCached
                                                            : EventDelivery::ProducerRace;
        }
    } else if (deferred && waits && pending_io_poll_cache_.find(processor)) {
        // A sibling may have refreshed this wait after candidate selection.
        // retain_negative_locked revalidates its dependencies before reuse.
        unready = EventDelivery::NegativeCached;
    }
    if (!pending_thread_aborts_.empty())
        delivered = complete_thread_abort(cpu) || delivered;
    if (delivered && signal_state_.ready(processor) &&
        process_pending_signals(processor))
        cpu.request_guest_preemption();
    if (process_.exited)
        cpu.halt(Dynarmic::HaltReason::UserDefined1);
    if (caught_signals_)
        delivered = deliver_pending_signal(cpu) || delivered;
    refresh_pending_event_processor_locked(processor, nullptr, deferred && delivered);
    return delivered ? EventDelivery::CompletedRunnable : unready;
}

void CompatibilityKernel::service_due_wifi_driver_events_locked()
{
    bool timer_topology_changed = false;
    for (auto event = scheduled_wifi_driver_events_.begin();
        event != scheduled_wifi_driver_events_.end();) {
        if (shared_state_->clock.now() < event->first)
            break;
        inject_wifi_driver_event(event->second);
        event = scheduled_wifi_driver_events_.erase(event);
        timer_topology_changed = true;
    }
    if (timer_topology_changed)
        note_timer_deadline_transition();
}

void CompatibilityKernel::attach_event_poll_signal(
    const std::shared_ptr<EventPollGate::DirtySet>& dirty)
{
    auto signal = std::make_shared<EventPollGate::Signal>(dirty);
    std::lock_guard lock { mutex_ };
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    if (!shared_state_->io_object_generation) {
        auto events = std::make_shared<IoObjectGeneration>();
        shared_state_->advisory_file_locks->set_change_notifier(
            [events](std::uint32_t file) { events->note_enqueue(file); });
        shared_state_->guest_file_generation_registry->set_watch_notifier(
            [events](std::uint32_t id) { events->note_enqueue(id); });
        shared_state_->baseband_device_state.set_sink_error_notifier(
            [generations = shared_state_->io_generations] {
                generations->io.fetch_add(1, std::memory_order_release);
            });
        shared_state_->network_policy_clients->events = events;
        shared_state_->io_object_generation = std::move(events);
    }
    io_subscription_.set_notifier(signal);
    pending_mach_subscription_.set_notifier(signal);
    workqueue_mach_subscription_.set_notifier(signal);
    process_.execution_policy->set_policy_dirty_flag({ dirty, &dirty->policy_changed });
    hid_event_system_hle_.set_interactive_counter({ dirty, &dirty->interactive_callbacks });
    userland_hle_.set_pending_call_wake([this, signal](std::size_t processor) {
        // A core-side release can satisfy a lease without a worker edge.
        if (processor < graphics_waits_.size())
            graphics_waits_[processor].reset();
        signal->notify();
    });
    if (auto record = shared_state_->processes.find(process_.pid); record != shared_state_->processes.end())
        record->second.poll_signal = signal;
    poll_gate_.attach(signal);
}

void CompatibilityKernel::enable_graphics_fast_paths()
{
    surface_store_->enable_incremental_imports();
    opengles_hle_.enable_fast_draws();
}

CompatibilityKernel::PollEpoch CompatibilityKernel::poll_epoch() const
{
    // kernel_event_generation changes on every syscall. Local timer changes
    // already invalidate their owner. Shared sources run once per pass.
    if (poll_gate_.attached())
        return { shared_state_->descriptor_generation(),
            shared_state_->hid_poll_generation(),
            shared_state_->hid_event_queue.receiver_generation_snapshot(),
            shared_state_->io_generations->file.load(std::memory_order_acquire) +
                poll_gate_.signal()->dirty->page_completions.load(std::memory_order_acquire),
            shared_state_->guest_file_generation_registry->mutation_generation(),
            shared_state_->io_generations->process.load(std::memory_order_acquire),
            shared_state_->fsevents.generation(), gles_completion_generation() };
    return { shared_state_->io_event_generation_snapshot(),
        shared_state_->hid_poll_generation(),
        shared_state_->hid_event_queue.receiver_generation_snapshot(),
        shared_state_->io_generations->file.load(std::memory_order_acquire) };
}

void CompatibilityKernel::service_shared_events()
{
    if (const auto deadline = shared_state_->fsevents.next_deadline()) {
        const auto now = shared_state_->clock.now();
        if (now >= *deadline && shared_state_->fsevents.service(now))
            shared_state_->note_kernel_event_transition();
    }
    HostSocketEvents::instance().commit();
    // Writeback may have blocked submission before a worker existed to
    // signal the owner. Resume that FIFO head once per indexed pass.
    auto& files = shared_state_->file_io;
    if (poll_gate_.attached() && !files.empty() && !shared_state_->shared_file_writer->pending())
        files.start_ready();
    // Rename publication also applies task-local descriptor effects. Avoid
    // locking the initial task on the common path without shared renames.
    const bool renames = shared_state_->filesystem_renames_pending.load(
        std::memory_order_acquire) != 0;
    // An exited task may have lost its scheduler slot before its last
    // request finished. Abandoned heads may be retired by any kernel.
    if (renames || (!files.empty() && files.abandoned_head())) {
        std::lock_guard lock { mutex_ };
        if (renames)
            service_completed_file_renames();
        if (!files.empty() && files.abandoned_head())
            service_file_io();
    }
}

bool CompatibilityKernel::graphics_poll_pending_locked() const
{
    return core_surface_hle_.default_scanout_pending() || opengles_hle_.needs_background_poll() ||
        mbx2d_hle_.needs_completion_poll() || mobile_framebuffer_hle_.needs_completion_poll();
}

bool CompatibilityKernel::file_poll_pending_locked() const
{
    constexpr auto files = decltype(pending_file_mappings_)::bit | decltype(pending_file_renames_)::bit |
        decltype(pending_filesystem_dispatches_)::bit | decltype(pending_file_page_faults_)::bit |
        decltype(pending_file_ios_)::bit | decltype(pending_aio_suspends_)::bit;
    return (non_empty_wait_maps_ & files) || !file_rename_effects_.empty();
}

EventPublication CompatibilityKernel::pending_event_poll_candidates(
    std::vector<std::size_t>& processors, PollMode mode, bool file_changed)
{
    processors.clear();
    const auto diagnostics_enabled =
        performance_counters().cpu_source_diagnostics_enabled();
    std::optional<PerformanceLatencyScope> latency;
    if (diagnostics_enabled) [[unlikely]]
        latency.emplace(PerfLatencyKind::KernelEventPoll);
    std::lock_guard lock { mutex_ };
    const bool file_wait = mode == PollMode::Indexed && file_poll_pending_locked();
    // A mapping, rename or FIFO drain can unblock a cached negative wait
    // without a local commit. The session sampled this epoch before polling.
    if (file_changed && file_wait)
        ++local_io_event_generation_;
    // The final interest can change during service. Capture each source
    // before probing and project that sample onto the final mask below.
    IoSample before { };
    if (diagnostics_enabled && EventPollDiagnostics::sample(event_poll_samples_)) [[unlikely]]
        poll_candidates_locked<true>(processors, mode, before);
    else
        poll_candidates_locked<false>(processors, mode, before);
    if (mode == PollMode::Indexed) {
        if (process_.exited) {
            // A zombie has no guest continuations or local timers. Only
            // retained graphics completions can need another owner visit.
            processors.clear();
            poll_gate_.publish(EventPollGate::never, EventPollGate::no_probe,
                graphics_poll_pending_locked() ? EventPollGate::Graphics : 0);
            return {};
        }
        // Only a clean hit keeps the previous publication valid. Its
        // original watermarks remain the inputs to post-arm validation.
        if (published_io_valid_)
            return publish_event_poll_locked(mode, previous_poll_io_, file_wait);
        previous_poll_io_ = before;
        if (!processors.empty()) {
            // Leave begin() outstanding. Never clear a producer's dirty bit
            // or restart the gate between the readiness scan and delivery.
            published_io_valid_ = false;
            jit_delivery_.emplace();
            return { };
        }
    }
    if (mode == PollMode::Shared || !processors.empty()) {
        published_io_valid_ = false;
        invalidate_event_poll();
        return { EventDelivery::TopologyChanged, EventDelivery::TopologyChanged };
    }
    return publish_event_poll_locked(mode, before, file_wait);
}

bool CompatibilityKernel::probe_pending_call_locked(std::size_t processor,
    std::chrono::steady_clock::time_point& host_probe, bool known_unready)
{
    const bool graphics = userland_hle_.pending_call_uses_host_wake(processor);
    const auto ticket = graphics ? userland_hle_.pending_call_ticket(processor) : HostCompletionTicket { };
    if (ticket && processor < graphics_waits_.size()) {
        const auto& watch = graphics_waits_[processor];
        if (watch && watch->ticket == ticket && !watch->fired.load(std::memory_order_acquire))
            return false;
    }
    if (!known_unready && userland_hle_.pending_call_ready(processor))
        return true;
    if (!graphics) {
        host_probe = std::min(host_probe,
            std::chrono::steady_clock::now() + std::chrono::milliseconds { 3 });
        return false;
    }
    if (ticket) {
        if (processor >= graphics_waits_.size())
            graphics_waits_.resize(processor + 1);
        auto watch = std::make_shared<GraphicsWait>(ticket, poll_gate_.signal());
        const auto source = ticket.source.lock();
        const bool registered = source && source->watch(ticket.sequence, watch);
        // Recheck the retained level after registration, including when the
        // owner has gone away. Composite leases may still need another edge.
        graphics_waits_[processor].reset();
        if (userland_hle_.pending_call_ready(processor))
            return true;
        if (registered) {
            graphics_waits_[processor] = std::move(watch);
            return false;
        }
    }
    snapshot_io_interest_ |= EventPollGate::Graphics;
    return false;
}

bool CompatibilityKernel::retain_negative_locked(std::size_t processor)
{
    // Candidates were excluded from the snapshot. Add back only this wait's
    // newly proven dependencies, retaining the original pre-scan watermarks.
    if (caught_signal_ready(processor))
        return false;
    const auto* receive = pending_mach_receives_.lookup(processor);
    if (receive) {
        const auto& wait = *receive;
        const auto now = wait.deadline || wait.hid_callback_allowed ? shared_state_->clock.now() : 0;
        if (mach_receive_poll_required_locked(wait, now) ||
            (wait.hid_callback_allowed &&
                hid_event_system_hle_.pending_event_ready(process_.pid, processor, now)))
            return false;
        pending_event_mach_mask_.set(wait.queue_bucket);
    } else {
        const auto cached = pending_io_poll_cache_.find(processor);
        if (!cached || !cached->mach_cached ||
            cached->local_io_generation != local_io_event_generation_ ||
            cached->descriptor_generation != descriptor_source_generation())
            return false;
        snapshot_io_interest_ |= cached->interest;
        snapshot_io_objects_.merge(cached->io_objects);
        pending_event_host_probe_ = std::min(pending_event_host_probe_, cached->next_host_probe);
        if (cached->mach_untracked)
            snapshot_io_interest_ |= EventPollGate::Mach;
        else
            for (const auto& dependency : cached->mach_dependencies)
                pending_event_mach_mask_.set(dependency.bucket);
    }
    const auto deadline = receive && processor < wait_slot_count && !wait_maps_by_slot_[processor] &&
        scheduled_wifi_driver_events_.empty() ? receive->deadline : pending_io_deadline_locked(processor);
    if (deadline && (!pending_event_poll_deadline_ || *deadline < *pending_event_poll_deadline_))
        pending_event_poll_deadline_ = deadline;
    return true;
}

bool CompatibilityKernel::visit_delivery_candidate_locked(std::size_t processor)
{
    auto& batch = *jit_delivery_;
    const auto& candidates = pending_event_mach_candidates_;
    if (batch.visited >= candidates.size() || candidates[batch.visited++] != processor) {
        batch.outcome = EventDelivery::TopologyChanged;
        return false;
    }
    return true;
}

bool CompatibilityKernel::defer_process_image_delivery(std::size_t processor,
    std::chrono::steady_clock::time_point deadline)
{
    const std::lock_guard lock { mutex_ };
    // An abort forces an immediate retry at batch close. Let it finish now.
    if (!jit_delivery_ || !pending_thread_aborts_.empty() || !pending_process_images_.contains(processor))
        return false;
    // The ready image has no further producer edge. Keep its processor parked
    // and publish the age limit alongside any earlier sibling host probe.
    if (visit_delivery_candidate_locked(processor)) {
        pending_event_host_probe_ = std::min(pending_event_host_probe_, deadline);
        if (jit_delivery_->outcome == EventDelivery::CompletedRunnable)
            jit_delivery_->outcome = EventDelivery::NegativeCached;
    }
    return true;
}

void CompatibilityKernel::record_delivery_locked(std::size_t processor, EventDelivery outcome)
{
    if (!visit_delivery_candidate_locked(processor))
        return;
    auto& batch = *jit_delivery_;
    const bool retained = pending_event_processors_.contains(processor);
    if (outcome == EventDelivery::CompletedRunnable) {
        if (retained)
            batch.outcome = EventDelivery::TopologyChanged;
        else
            ++batch.retired;
        return;
    }
    if (!retained || outcome == EventDelivery::TopologyChanged) {
        batch.outcome = EventDelivery::TopologyChanged;
        return;
    }
    if (batch.outcome == EventDelivery::TopologyChanged || batch.outcome == EventDelivery::ProducerRace)
        return;
    if (outcome == EventDelivery::ProducerRace) {
        batch.outcome = outcome;
        return;
    }
    if (!pending_call_locked(processor) &&
        (outcome != EventDelivery::NegativeCached || !retain_negative_locked(processor))) {
        batch.outcome = EventDelivery::ProducerRace;
        return;
    }
    if (batch.outcome == EventDelivery::CompletedRunnable || outcome == EventDelivery::AdvancedReparked)
        batch.outcome = outcome;
}

EventPublication CompatibilityKernel::finish_event_poll_delivery()
{
    std::lock_guard lock { mutex_ };
    const auto batch = std::exchange(jit_delivery_, std::nullopt);
    if (!batch)
        return { EventDelivery::TopologyChanged };

    // A lease released by the last continuation may satisfy an earlier
    // repark or a previously negative sibling. Probe survivors once, even
    // when a separate invalidation already requires rebuilding the snapshot.
    std::optional<EventDelivery> ready_cause;
    if (batch->advanced_hle) {
        auto candidate = pending_event_mach_candidates_.begin();
        auto repark = batch->reparked.begin();
        userland_hle_.visit_pending_calls([&](std::size_t slot, bool ready) {
            // Both the scan and the pending-call map visit slots in order.
            while (candidate != pending_event_mach_candidates_.end() && *candidate < slot)
                ++candidate;
            while (repark != batch->reparked.end() && *repark < slot)
                ++repark;
            const bool delivered = candidate != pending_event_mach_candidates_.end() && *candidate == slot;
            if (!ready && delivered)
                ready = probe_pending_call_locked(slot, pending_event_host_probe_, true);
            if (!ready)
                return;
            if (slot < graphics_waits_.size()) {
                auto& watch = graphics_waits_[slot];
                // A retained sibling's worker has already committed to
                // notifying the next pass. Preserve that producer-owned edge.
                if (!delivered && watch && watch->fired.load(std::memory_order_acquire))
                    return;
                watch.reset();
            }
            if (!ready_cause)
                ready_cause = repark != batch->reparked.end() && *repark == slot
                    ? EventDelivery::AdvancedReparked : EventDelivery::NegativeCached;
        });
    }

    const auto retry = [&](EventDelivery reason) {
        pending_event_poll_observed_ = false;
        invalidate_event_poll();
        return EventPublication { reason, reason };
    };
    if (!pending_event_poll_observed_ || !pending_event_mach_snapshot_valid_ ||
        batch->outcome == EventDelivery::ProducerRace)
        return retry(EventDelivery::ProducerRace);
    if (batch->outcome == EventDelivery::TopologyChanged ||
        batch->visited != pending_event_mach_candidates_.size() ||
        pending_event_topology_generation_ - pending_event_poll_topology_generation_ != batch->retired ||
        !pending_thread_aborts_.empty() || process_.exited)
        return retry(EventDelivery::TopologyChanged);
    if (poll_gate_.due(0, 0)) {
        pending_event_poll_observed_ = false;
        return { EventDelivery::ProducerRace };
    }
    if (ready_cause)
        return retry(*ready_cause);

    if (batch->retired != batch->visited) {
        if (!batch->advanced_hle && userland_hle_.has_pending_calls())
            for (const auto processor : pending_event_mach_candidates_)
                if (pending_call_locked(processor) &&
                    probe_pending_call_locked(processor, pending_event_host_probe_))
                    return retry(EventDelivery::NegativeCached);
        snapshot_io_generation_ = previous_poll_io_.scoped(snapshot_io_interest_);
    }
    // With no surviving waiter a local delivery cannot obsolete a
    // sibling's negative observation. Retain every shared epoch.
    if (pending_event_processors_.empty())
        previous_poll_io_.local = local_io_event_generation_;
    pending_event_mach_candidates_.clear();
    pending_event_poll_topology_generation_ = pending_event_topology_generation_;
    if (!pending_event_processors_.empty()) {
        if (!snapshot_io_current_locked())
            return retry(EventDelivery::ProducerRace);
        subscribe_pending_mach_locked(true);
    }
    // Match service_bsd_workqueue's admission exactly, without consuming
    // the item or changing limit flags. Blocking and returning workers
    // redrive the queue under this same task lock. A queued kevent collects
    // live levels on dispatch, so its intentionally stale observation can
    // use the indexed subscriptions and bounded probe below.
    if ((!workqueue_kevent_queued_ && !workqueue_poll_clean_locked()) ||
        (pthread_runtime_.has_pending_workitems() &&
            pthread_runtime_.take_workitem(workqueue_active_workers(),
                std::nullopt, !pthread_runtime_.idle_worker(), /*peek=*/true))) {
        // Worker eligibility or a newly exposed Mach head still needs an
        // owner pass. We already retired the candidates and subscribed all
        // surviving waits. Keep their pre-scan watermarks for that pass.
        invalidate_event_poll();
        return { EventDelivery::TopologyChanged, EventDelivery::TopologyChanged };
    }
    auto publication = publish_event_poll_locked(PollMode::Indexed, previous_poll_io_, file_poll_pending_locked());
    if (!publication.retry && publication.outcome != EventDelivery::ProducerRace)
        publication.outcome = batch->outcome;
    return publication;
}

EventPublication CompatibilityKernel::publish_event_poll_locked(
    PollMode mode, const IoSample& before, bool file_wait)
{
    const auto& queue = shared_state_->file_io;
    const bool owns_file_io = queue.owns(process_.pid);
    const bool indexed = mode == PollMode::Indexed;
    // Indexed publication validates producer stamps after arming. Check the
    // task-owned shape here, but avoid reading the same subscription twice.
    if (!(indexed ? mach_poll_snapshot_valid_locked() : mach_poll_clean_locked()) ||
        (!indexed && (!pending_thread_aborts_.empty() || !pending_file_page_faults_.empty() ||
            !file_rename_effects_.empty() || owns_file_io || !workqueue_poll_clean_locked() ||
            pending_event_host_probe_ != std::chrono::steady_clock::time_point::max() ||
            userland_hle_.has_pending_calls() || graphics_poll_pending_locked()))) {
        published_io_valid_ = false;
        invalidate_event_poll();
        return { EventDelivery::ProducerRace, EventDelivery::ProducerRace };
    }
    const bool parked = !pending_event_processors_.empty();
    // Commit the same task-local minimum used by the non-indexed idle
    // walk, including device timers with no parked processor. The shared
    // snapshot belongs to the session and must never stick to a task.
    auto next = indexed ? local_timer_deadline_locked().value_or(EventPollGate::never)
        : parked ? pending_event_poll_deadline_.value_or(EventPollGate::never) : EventPollGate::never;
    const auto sample = pending_hid_sample_deadline();
    if (sample)
        next = std::min(next, *sample);
    if (!indexed && !scheduled_wifi_driver_events_.empty())
        next = std::min(next, scheduled_wifi_driver_events_.begin()->first);
    auto host = parked ? EventPollGate::host_ns(pending_event_host_probe_)
                       : EventPollGate::no_probe;
    std::uint8_t interest = EventPollGate::All;
    if (mode == PollMode::Indexed) {
        // Retire obsolete reverse links when the last waiter or workqueue
        // disappears. No lock is needed on subsequent empty passes.
        const auto workqueue_entry = workqueue_entry_locked();
        const bool drop_waits = !parked && !pending_mach_subscription_.mask.none();
        const bool no_knotes = workqueue_entry == kqueues_.end() || workqueue_entry->second.empty() ||
            !pthread_runtime_.workqueue_open();
        const bool drop_workqueue = no_knotes && !workqueue_mach_subscription_.mask.none();
        if (no_knotes)
            workqueue_mach_poll_cache_.reset();
        if (drop_waits || drop_workqueue) {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            auto& queues = shared_state_->mach_queue_generation;
            if (drop_waits)
                queues.update_subscription(pending_mach_subscription_, { });
            if (drop_workqueue)
                queues.update_subscription(workqueue_mach_subscription_, { });
        }
        // A clean snapshot already contains the union of parked interests.
        // Reuse it even when the gate was invalidated by another wake source.
        IoObjectGeneration::Mask objects;
        interest = 0;
        const bool reuse_objects = published_io_valid_;
        if (parked) {
            interest = snapshot_io_interest_;
            if (!reuse_objects)
                objects = snapshot_io_objects_;
        }
        if (sample)
            interest |= EventPollGate::Hid;
        auto sampled_host = std::chrono::steady_clock::time_point::min();
        const auto probe_after = [&](auto interval) {
            if (sampled_host == std::chrono::steady_clock::time_point::min())
                sampled_host = std::chrono::steady_clock::now();
            host = std::min(host, EventPollGate::host_ns(sampled_host + interval));
        };
        if (graphics_poll_pending_locked())
            interest |= EventPollGate::Graphics;
        // The task snapshot above also refreshed workqueue timer eligibility.
        const bool deferred = workqueue_kevent_queued_ && workqueue_kevent_deferred_redrive_ &&
            !workqueue_kevent_redrive_ &&
            workqueue_socket_watch_stamp_ == std::pair { socket_watch_generation(), host_sockets_generation_ };
        // Assignment scans live levels and consumes the deferred redrive.
        // Keep the admission retry, parked interests and any Mach donations.
        const bool needs_probe = !(deferred && queued_workqueue_needs_no_boost_locked()) &&
            !workqueue_poll_clean_locked(workqueue_entry);
        if (deferred || needs_probe)
            probe_after(std::chrono::milliseconds { 3 });
        if (needs_probe) {
            const auto& cache = workqueue_mach_poll_cache_;
            const bool same_queue = cache && cache->matches(workqueue_entry->second, workqueue_observation_generation_);
            // A queued upcall leaves the readiness stamp dirty. Its QoS
            // pass can still certify the donation links, so unrelated IPC
            // need not wake it. Keep the bounded retry in either case.
            const bool queued_links = workqueue_kevent_queued_ && !workqueue_kevent_redrive_ &&
                ((workqueue_kevent_deferred_redrive_ && queued_workqueue_needs_no_boost_locked()) ||
                    (same_queue && cache->queued_qos_generation &&
                        !shared_state_->mach_queue_generation.dirty_since(
                            workqueue_mach_subscription_, cache->queued_qos_generation)));
            // A worker redrive changes eligibility, not direct receive
            // bindings. Keep the live reverse links when their observation
            // is still clean. Nested queues can gain dependencies when an
            // excluded bucket becomes eligible, so re-evaluate those.
            const bool direct_links = same_queue && !cache->indirect_descriptors &&
                !cache->nested_mach && !workqueue_mach_dirty_locked(*cache);
            if (!queued_links && !direct_links && !subscribe_workqueue_sources_locked())
                interest |= EventPollGate::Mach;
            // A Mach enqueue invalidates readiness, but does not change
            // which descriptors the queue observes. Keep the Mach wake
            // and bounded retry even when reusing the descriptor mask.
            if (!deferred && same_queue) {
                interest |= cache->interest;
                if (!reuse_objects)
                    objects.merge(cache->io_objects);
            } else if (!deferred) {
                interest |= descriptor_interest_locked(darwin::kqueue::workqueue_descriptor, objects);
            }
        } else if (!deferred && workqueue_mach_poll_cache_) {
            interest |= workqueue_mach_poll_cache_->interest;
            if (!reuse_objects)
                objects.merge(workqueue_mach_poll_cache_->io_objects);
            host = std::min(host, EventPollGate::host_ns(workqueue_mach_poll_cache_->host_probe));
        }
        if (owns_file_io || file_wait)
            interest |= EventPollGate::File;
        if (workqueue_reuse_pending_)
            probe_after(std::chrono::milliseconds { 3 });
        if (!file_rename_effects_.empty())
            probe_after(std::chrono::milliseconds { 1 });
        if (owns_file_io && (queue.requires_host_poll() || queue.needs_service(process_.pid)))
            probe_after(std::chrono::microseconds { 100 });
        // The idle path must compare the same subset as the index. Otherwise
        // an unrelated mutation could keep a sleeping descriptor task busy
        // forever, since it will never be selected to update its aggregate.
        published_io_interest_ = interest & EventPollGate::SharedIo;
        published_io_generation_ = before.scoped(published_io_interest_);
        published_object_generation_ = before.objects;
        if (!reuse_objects && (!objects.none() || !io_subscription_.mask.none()))
            shared_state_->io_object_generation->subscribe(io_subscription_, objects);
    }
    poll_gate_.publish(next, host, interest);
    // Validate after arming. A later producer owns a dirty bit or an epoch
    // newer than the scheduler's pre-service sample, even on first subscribe.
    if (indexed && (!mach_poll_sources_current_locked() || !published_io_current_locked() ||
            ((interest & EventPollGate::Hid) &&
                pending_event_poll_hid_generation_ != shared_state_->hid_poll_generation()))) {
        invalidate_event_poll();
        published_io_valid_ = false;
        return { EventDelivery::ProducerRace, EventDelivery::ProducerRace };
    }
    published_io_valid_ = indexed && !poll_gate_.due(0, 0);
    if (next == 0 && poll_gate_.attached())
        return { EventDelivery::CompletedRunnable, EventDelivery::CompletedRunnable };
    return { indexed && !published_io_valid_ ? EventDelivery::ProducerRace : EventDelivery::CompletedRunnable };
}

template<bool Sampled>
void CompatibilityKernel::poll_candidates_locked(
    std::vector<std::size_t>& processors, PollMode mode, IoSample& before)
{
    std::conditional_t<Sampled, EventPollDiagnostics, EventPollDiagnostics::Disabled>
        poll_diagnostics { output_, event_poll_samples_ };
    if (mode == PollMode::Shared) {
        if (shared_state_->fsevents.next_deadline() &&
            shared_state_->fsevents.service(shared_state_->clock.now()))
            shared_state_->note_kernel_event_transition();
        HostSocketEvents::instance().commit();
    }
    // Publish due Wi-Fi events before the I/O snapshot, even when the
    // issuer has no local waiter. Other tasks may be watching PF_SYSTEM
    // or a shared event stream. Scheduling already arms the guest timer.
    if (!scheduled_wifi_driver_events_.empty())
        service_due_wifi_driver_events_locked();
    const bool indexed = mode == PollMode::Indexed;
    if (mode == PollMode::Shared || !file_rename_effects_.empty())
        service_completed_file_renames();
    if (indexed ? shared_state_->file_io.owns(process_.pid) : !shared_state_->file_io.empty())
        service_file_io();
    if (opengles_hle_.needs_completion_poll())
        opengles_hle_.service_graphics_completions(!process_.exited);
    if (mbx2d_hle_.needs_completion_poll())
        mbx2d_hle_.service_graphics_completions();
    if (mobile_framebuffer_hle_.needs_completion_poll())
        mobile_framebuffer_hle_.service_graphics_completions();
    // Host scanout has no guest HLE observer. Consume its retained completion
    // at the same serial boundary even when no guest thread is runnable.
    if (!process_.exited && core_surface_hle_.default_scanout_pending() &&
        core_surface_hle_.default_scanout_ready()) {
        if (owns_display_scanout())
            static_cast<void>(refresh_display_scanout());
        else
            core_surface_hle_.discard_default_scanout();
    }
    // Start the observation after service. File completion may itself
    // invalidate the gate. All readiness probes and producer samples follow
    // begin(), so a later producer still defeats the publication CAS.
    if (poll_gate_.begin())
        published_io_valid_ = false;
    if (indexed && process_.exited)
        return;
    if (!pending_lane_qos_.empty())
        publish_lane_qos_locked();
    if (std::exchange(workqueue_reuse_pending_, false) && pthread_runtime_.has_pending_workitems()) {
        // A successful service can still leave the item queued if all
        // slots are occupied. Retain its retry until actual assignment.
        if (!service_bsd_workqueue(nullptr) || workqueue_kevent_queued_)
            workqueue_reuse_pending_ = true;
    }
    const auto queue = workqueue_entry_locked();
    const bool has_workqueue = queue != kqueues_.end() &&
        (!indexed || (!queue->second.empty() && pthread_runtime_.workqueue_open()));
    // libpthread retains an empty private kqueue. Retire stale watches
    // once, then use the same idle path as a task without a kqueue.
    if (indexed && !has_workqueue && queue != kqueues_.end() &&
        (workqueue_kevent_redrive_ || workqueue_socket_watch_stamp_ !=
            std::pair { socket_watch_generation(), host_sockets_generation_ }))
        static_cast<void>(request_workqueue_kevents(nullptr));
    if (indexed && pending_event_processors_.empty() && !has_workqueue && pending_mach_receives_.empty()) {
        // No descriptor, workqueue or HID observer. Publication still retires
        // old subscriptions and arms file, graphics and scheduled Wi-Fi work.
        published_io_valid_ = false;
        before.local = local_io_event_generation_;
        pending_event_poll_observed_ = false;
        pending_event_mach_snapshot_valid_ = false;
        pending_event_poll_deadline_.reset();
        pending_event_host_probe_ = std::chrono::steady_clock::time_point::max();
        return;
    }
    // A published negative needs only its subscribed sources. Keep the
    // original watermarks on a hit. Sample all potential new sources before
    // probing if the negative no longer holds.
    const bool reuse_publication = indexed && published_io_valid_;
    const auto sample = [&] {
        if (!indexed)
            return io_event_generation_snapshot_locked();
        if (!non_empty_wait_maps_ && !has_workqueue) {
            before.local = local_io_event_generation_;
            before.io = shared_state_->descriptor_generation();
            before.objects = shared_state_->io_object_generation->snapshot();
        } else {
            before = sample_io_locked(true);
        }
        return before.scoped(EventPollGate::SharedIo) + before.objects;
    };
    auto io_generation = reuse_publication ? 0 : sample();
    // Retire graphics/file completions even for exited producers. A clean
    // task needs no global Mach sample and never consumes a racing enqueue.
    PollClockSample times;
    auto& sampled_guest_time = times.guest;
    const auto guest_time = [&] {
        if (!sampled_guest_time)
            sampled_guest_time = shared_state_->clock.now();
        return *sampled_guest_time;
    };
    using HostClock = std::chrono::steady_clock;
    constexpr auto no_host_probe = HostClock::time_point::max();
    const auto host_time = [&] {
        if (times.host == no_host_probe)
            times.host = HostClock::now();
        return times.host;
    };
    const auto& workqueue = workqueue_mach_poll_cache_;
    const bool workqueue_probe_due = indexed && has_workqueue && workqueue && workqueue->host_probe != no_host_probe &&
        (workqueue->host_probe == HostClock::time_point::min() || host_time() >= workqueue->host_probe);
    std::optional<bool> workqueue_io_current;
    const auto workqueue_io_clean = [&] {
        // All callers precede redrive and use the same pre-probe sample.
        // A publication hit uses its own stamps until sample() runs.
        if (!workqueue_io_current)
            workqueue_io_current = !has_workqueue || !workqueue || workqueue_io_current_locked(*workqueue, before);
        return *workqueue_io_current;
    };
    const auto io_clean = [&] {
        if (!indexed)
            return pending_event_poll_io_generation_ == io_generation;
        // Project the pre-probe sample here. Publication validates live
        // producers after arming the gate.
        if (reuse_publication)
            return published_io_current_locked();
        if (!pending_event_processors_.empty() &&
            (!pending_event_mach_snapshot_valid_ ||
                before.scoped(snapshot_io_interest_) != snapshot_io_generation_ ||
                (before.objects != snapshot_object_generation_ && !snapshot_io_objects_.none() &&
                    shared_state_->io_object_generation->latest(snapshot_io_objects_) >
                        snapshot_object_generation_)))
            return false;
        return workqueue_io_clean();
    };
    const auto future = [&](const std::optional<std::uint64_t>& deadline) {
        return !deadline || (indexed && guest_time() < *deadline);
    };
    const auto workqueue_deadline = has_workqueue ? workqueue_kevent_deadline() : std::nullopt;
    // Reuse the indexed shape and dirty check for eligibility, the quiet
    // path and redrive. Publication checks producers again after arming.
    // A queued upcall drains live levels and already owes an eligibility
    // pass on assignment. With nobody to boost, producer edges cannot do
    // anything more here. Keep socket retirement and the bounded retry.
    const bool deferred_workqueue = indexed && has_workqueue && !workqueue_probe_due &&
        workqueue_kevent_deferred_redrive_ && !workqueue_kevent_redrive_ && queued_workqueue_needs_no_boost_locked() &&
        workqueue_socket_watch_stamp_ == std::pair { socket_watch_generation(), host_sockets_generation_ };
    const bool rebuild_workqueue = indexed && has_workqueue && !deferred_workqueue &&
        (!workqueue || !workqueue->matches(queue->second, workqueue_observation_generation_));
    const bool mach_edge = indexed && has_workqueue && !deferred_workqueue &&
        workqueue && workqueue_mach_dirty_locked(*workqueue);
    // Let request_workqueue_kevents consume redrives after checking live
    // worker eligibility and any outstanding donations.
    const bool workqueue_clean = !has_workqueue || (indexed ?
        !workqueue_kevent_redrive_ && !rebuild_workqueue && !mach_edge : workqueue_poll_clean_locked(queue));
    // Defer the sensor query until after a known redrive. A receiver
    // change still invalidates the Mach snapshot, even for tasks with
    // no HID interest in the previous scan.
    bool refresh_sample = !workqueue_clean || workqueue_probe_due;
    auto sample_deadline = refresh_sample ? std::nullopt : pending_hid_sample_deadline();
    // Image completions publish only to this task, without advancing a
    // shared I/O epoch. Check the retained level before either cache hit.
    const bool image_ready = !pending_process_images_.empty() &&
        std::ranges::any_of(pending_process_images_, [](const auto& pending) {
            return pending.second.preparation->ready();
        });
    if (workqueue_clean && !workqueue_probe_due && !image_ready && !userland_hle_.has_pending_calls() &&
        pending_file_page_faults_.empty() &&
        future(pending_event_poll_deadline_) &&
        (!indexed || future(workqueue_deadline)) &&
        (pending_event_host_probe_ == no_host_probe ||
            (indexed && host_time() < pending_event_host_probe_)) &&
        ((indexed && !sample_deadline && !(snapshot_io_interest_ & EventPollGate::Hid) &&
            pending_event_mach_snapshot_receiver_generation_ ==
                shared_state_->hid_event_queue.receiver_generation_snapshot()) ||
            pending_event_poll_hid_generation_ == shared_state_->hid_poll_generation()) &&
        future(sample_deadline) &&
        mach_poll_clean_locked() && io_clean())
        return;
    if (reuse_publication) {
        published_io_valid_ = false;
        io_generation = sample();
    }
    const auto mach_generation = shared_state_->mach_queue_generation_snapshot();
    poll_diagnostics.checkpoint(EventPollDiagnostics::Phase::Deadline);
    const auto workqueue_timer_due =
        workqueue_deadline && guest_time() >= *workqueue_deadline;
    // A Mach message can be enqueued by another task after every workqueue
    // worker has parked. Redrive the process-private kqueue on that transition
    // so EVFILT_MACHPORT can schedule its libpthread event worker.
    // Each filter retains its own wake source. Unrelated IPC need not rescan
    // unchanged I/O filters; timers are independently driven by their deadline.
    poll_diagnostics.checkpoint(EventPollDiagnostics::Phase::Probe);
    // A parked waiter's observation may be newer than the workqueue's.
    // Compare the workqueue's own marks even when the outer epoch matches.
    if (has_workqueue && !deferred_workqueue &&
        (workqueue_kevent_redrive_ || workqueue_timer_due || workqueue_probe_due || rebuild_workqueue ||
            (indexed ? !workqueue_io_clean() : pending_event_poll_io_generation_ != io_generation) ||
            (indexed ? mach_edge : pending_event_poll_mach_generation_ != mach_generation))) {
        const auto io_changed =
            pending_event_poll_io_generation_ != io_generation;

        // A changed receive bucket needs live QoS. Probe it once in the
        // request, which shares ready names with its zero-capacity scan.
        // A last-message drain need not advance the producer generation,
        // so never carry a positive observation between polls.
        if (workqueue_kevent_redrive_ || workqueue_timer_due || workqueue_probe_due || mach_edge ||
            workqueue_kevent_queued_ || workqueue_kevent_poll_required(
                queue->second, sampled_guest_time, indexed ? before.scoped(EventPollGate::SharedIo)
                                                          : io_generation, io_changed)) {
            poll_diagnostics.checkpoint(EventPollDiagnostics::Phase::Redrive);
            poll_diagnostics.redriven();
            // This pass already owns the timer wake. Refresh eligibility
            // without posting another dirty signal to the gate in service.
            if (workqueue_timer_due)
                workqueue_timer_snapshot_.reset();
            // A due device invalidates its level, not the knote indices.
            // Queued upcalls do not rearm, so retain their bounded retry.
            if (workqueue_probe_due) {
                if (workqueue_kevent_queued_)
                    workqueue_mach_poll_cache_.reset();
                else
                    workqueue_mach_poll_cache_->host_probe = HostClock::time_point::min();
            }
            if (!request_workqueue_kevents(nullptr, &times) && indexed && native_thread_execution_) {
                // An admitted lane change cannot be replayed. Keep the
                // source dirty or retry the already requeued upcall.
                if (workqueue_kevent_queued_)
                    workqueue_reuse_pending_ = true;
                else
                    workqueue_kevent_redrive_ = true;
            }
            refresh_sample = true;
        }
    }
    if (refresh_sample)
        sample_deadline = pending_hid_sample_deadline();
    // Redrive can update task-local descriptor state under mutex_. No
    // pending waiter has been probed yet. Never resample shared producers.
    if (indexed && before.local != local_io_event_generation_) {
        before.local = local_io_event_generation_;
        io_generation = before.scoped(EventPollGate::SharedIo) + before.objects;
    }
    poll_diagnostics.checkpoint(EventPollDiagnostics::Phase::Cache);
    if (pending_event_processors_.empty()) {
        // Workqueue redrive still needs its producer generations. The next
        // parked thread will build a fresh readiness and deadline snapshot.
        if (indexed) {
            pending_event_poll_deadline_.reset();
            pending_event_host_probe_ = no_host_probe;
            pending_event_poll_hid_generation_ =
                shared_state_->hid_poll_generation();
        }
        pending_event_poll_io_generation_ = io_generation;
        pending_event_poll_mach_generation_ = mach_generation;
        pending_event_poll_observed_ = false;
        pending_event_mach_snapshot_valid_ = false;
        return;
    }
    // Host graphics waits park HLE calls. Unrelated processes keep their own
    // Mach/I/O generations and deadlines instead of walking every waiter.
    // A selected task may have received a local continuation wake (audio
    // return, chained HLE or cancellation) without a renderer generation.
    const bool has_hle_waits = userland_hle_.has_pending_calls();
    bool graphics_changed = has_hle_waits;
    if (!indexed && has_hle_waits) {
        const auto generation = gles_completion_generation();
        graphics_changed &= generation != pending_graphics_generation_;
        pending_graphics_generation_ = generation;
    }
    // Delivery may have rejected a positive candidate and cached a negative
    // descriptor probe. Rebuild its dependencies once, even in a quiet system.
    const bool rebuild_negative = mode == PollMode::Indexed &&
        !pending_event_mach_snapshot_valid_ && !pending_event_mach_candidates_.empty();
    const auto topology_changed = rebuild_negative || !pending_event_poll_observed_ ||
        pending_event_poll_topology_generation_ != pending_event_topology_generation_;
    // A producer publishes the subscription before the global epoch.
    // A dirty subscription must reach the slot scan even in that window.
    const auto& queues = shared_state_->mach_queue_generation;
    const bool mach_changed = !pending_event_poll_observed_ ||
        pending_event_poll_mach_generation_ != mach_generation ||
        (!pending_event_mach_mask_.none() &&
            queues.dirty_since(pending_mach_subscription_, pending_event_poll_mach_generation_));
    const auto io_changed = !pending_event_poll_observed_ ||
        (indexed && pending_event_mach_snapshot_valid_ ? !snapshot_io_current_locked()
            : pending_event_poll_io_generation_ != io_generation);
    const auto hid_generation =
        shared_state_->hid_poll_generation();
    // Registration can move a queued report to a newly eligible task even
    // without a delivery, Mach enqueue or descriptor transition.
    const auto receiver_generation = shared_state_->hid_event_queue.receiver_generation_snapshot();
    const bool known_receivers = indexed && parked_hid_receiver_.topology == pending_event_topology_generation_ &&
        parked_hid_receiver_.receivers == receiver_generation;
    const auto hid_changed = (indexed && pending_event_mach_snapshot_receiver_generation_ !=
        receiver_generation) || (known_receivers
            ? parked_hid_receiver_.present && pending_event_poll_hid_generation_ != hid_generation
            : pending_hid_poll_required_locked(hid_generation));
    pending_event_poll_hid_generation_ = hid_generation;
    // A rescan already forced by another source cannot reuse a negative
    // Mach snapshot. In particular, avoid walking dependencies twice.
    const auto mach_snapshot_current = !graphics_changed && !topology_changed &&
        !hid_changed && (mach_changed || io_changed) && !(indexed && io_changed) &&
        pending_mach_poll_snapshot_current_locked(io_generation, indexed);
    const auto readiness_changed =
        (mach_changed || io_changed) && !mach_snapshot_current;
    const auto deadline_due = pending_event_poll_deadline_ &&
                              guest_time() >= *pending_event_poll_deadline_;
    const auto sample_due = sample_deadline && guest_time() >= *sample_deadline;
    const bool host_probe_due = pending_event_host_probe_ != no_host_probe &&
        host_time() >= pending_event_host_probe_;
    // Page input publishes readiness before waking the host wait. Only its
    // owning process needs to revisit a cached negative observation.
    const auto file_page_ready = !pending_file_page_faults_.empty() &&
        std::any_of(pending_file_page_faults_.begin(), pending_file_page_faults_.end(),
            [](const auto& pending) { return pending.second.read->ready(); });
    if (!image_ready && !file_page_ready && !graphics_changed && !topology_changed &&
        !readiness_changed && !hid_changed && !deadline_due && !sample_due &&
        !host_probe_due) {
        // Keep the captured outer generation, not a later producer snapshot.
        // A racing enqueue will still differ on the next scheduler pass.
        if (mach_snapshot_current) {
            pending_event_poll_io_generation_ = io_generation;
            pending_event_poll_mach_generation_ = mach_generation;
            processors.assign(pending_event_mach_candidates_.begin(),
                pending_event_mach_candidates_.end());
        }
        return;
    }

    poll_diagnostics.checkpoint(EventPollDiagnostics::Phase::Scan);
    poll_diagnostics.scanned();
    pending_event_poll_observed_ = true;
    pending_event_poll_topology_generation_ =
        pending_event_topology_generation_;
    pending_event_poll_io_generation_ = io_generation;
    pending_event_poll_mach_generation_ = mach_generation;

    const auto append_processor = [&](std::size_t processor) {
        // The session retains this output across tasks. A single ready
        // port should not grow it to the size of a large parked pool.
        if (!processors.capacity())
            processors.reserve(8);
        processors.push_back(processor);
    };
    std::optional<std::uint64_t> next_deadline;
    auto next_host_probe = no_host_probe;
    bool needs_periodic_probe = false;
    bool mach_snapshot_valid = indexed || pending_thread_aborts_.empty();
    // Untimed waits only inspect readiness. Share one clock sample across
    // timed waits, including any workqueue or sensor check above.
    const auto time_for = [&](const std::optional<std::uint64_t>& deadline) {
        return deadline ? guest_time() : 0;
    };
    pending_event_mach_mask_.reset();
    pending_event_mach_dependencies_.clear();
    pending_event_mach_snapshot_receiver_generation_ = receiver_generation;
    if (indexed) {
        snapshot_io_objects_.reset();
        // Eligibility depends only on the parked slots and HID registration.
        // A racing registration still defeats publication via mach_poll_clean_locked.
        if (!known_receivers) {
            parked_hid_receiver_ = { pending_event_topology_generation_, receiver_generation,
                shared_state_->hid_event_queue.has_receiver(process_.pid, pending_event_processors_) };
        }
        // Report enqueue/redrive and ambient schedule changes publish Hid.
        // Motion has a guest deadline. Receiver changes independently
        // invalidate the snapshot, including first registration.
        snapshot_io_interest_ = parked_hid_receiver_.present ? EventPollGate::Hid : 0;
    }
    const auto wifi_deadline = scheduled_wifi_driver_events_.empty() ? std::nullopt :
        std::optional { scheduled_wifi_driver_events_.begin()->first };
    const bool probe_hid = !indexed || sample_due ||
        (parked_hid_receiver_.present && shared_state_->hid_event_queue.has_pending_events());
    const auto receive_topology = indexed && !pending_mach_receives_.empty() ? queues.topology_snapshot() : 0U;
    pending_event_processors_.visit([&](std::size_t processor) {
        if (has_hle_waits && pending_call_locked(processor)) {
            if (indexed ? probe_pending_call_locked(processor, next_host_probe)
                    : userland_hle_.pending_call_ready(processor))
                append_processor(processor);
            else if (!indexed)
                mach_snapshot_valid = false;
            return;
        }
        // Slot-local waits are immutable until a WaitMap mutation. Receive
        // replacement and scheduled Wi-Fi retain their independent lifetimes.
        const auto waits = wait_mask(processor);
        const auto slot = waits ? wait_deadline_locked(processor, waits) : PendingIoDeadlineCache {};
        const auto* send = slot.send;
        const auto* receive = pending_mach_receives_.lookup(processor);
        const bool mach_only = receive ? !waits : waits == pending_mach_sends_.bit;
        const auto* timer = receive ? nullptr : slot.timer;
        const bool clock_wait = indexed && timer && !timer->bootstrap_retry;
        const bool page_fault = indexed && (waits & pending_file_page_faults_.bit);
        auto deadline = slot.deadline;
        if (receive && receive->deadline && (!deadline || *receive->deadline < *deadline))
            deadline = receive->deadline;
        if (wifi_deadline && (!deadline || *wifi_deadline < *deadline))
            deadline = wifi_deadline;
        const bool future_deadline = deadline && *deadline > guest_time();
        // HID callbacks enter independently of the Mach queue, but registration
        // alone does not make a parked receiver ready. Queued reports and
        // periodic sensor deadlines are independent wake sources.
        const auto hid_ready = probe_hid && receive && receive->hid_callback_allowed &&
            hid_event_system_hle_.pending_event_ready(
                process_.pid, processor, time_for(sample_deadline));
        const auto exception_waiting = exception_delivery_.waiting(processor);
        const auto cached = waits ? pending_io_poll_cache_.find(processor) : nullptr;
        const auto io_ready = [&] {
            const PendingIoScan scan { cached, waits, io_generation, mach_generation,
                sampled_guest_time.value_or(0),
                cached && cached->host_probe_required ? host_time() : no_host_probe,
                deadline && !future_deadline, timer };
            return pending_io_poll_required_locked(processor, &scan);
        };
        const auto receive_ready = [&] {
            if (!indexed)
                return mach_receive_poll_required_locked(*receive, time_for(receive->deadline));
            // All indexed receivers share the pre-scan topology. A racing
            // topology change or enqueue defeats publication after arming.
            if (!receive->receive_object || (receive->deadline && guest_time() >= *receive->deadline))
                return true;
            return !queues.bucket_current(receive->queue_bucket, receive_topology,
                receive->observed_queue_generation);
        };
        if (caught_signal_ready(processor) ||
            (exception_waiting ? exception_delivery_.ready(*shared_state_, processor) :
            send ? send->ready(time_for(send->deadline)) :
            receive ? hid_ready || receive_ready() : io_ready())) {
            append_processor(processor);
            // Delivery merges retained candidates back into this snapshot.
            // Start with only the unaffected siblings' dependencies.
            if (indexed)
                return;
        } else if (mach_snapshot_valid) {
            if (exception_waiting || send) {
                if (indexed) {
                    const auto object = exception_waiting ? exception_delivery_.reply_object(processor)
                        : send->destination;
                    // The subscription is validated against mach_generation
                    // from before the probe, never a later grant or reply.
                    pending_event_mach_mask_.set(queues.bucket(object));
                } else
                    mach_snapshot_valid = false;
            } else if (receive) {
                // Reuse the negative receive observation above. The captured
                // outer generation leaves a racing enqueue visible next pass.
                // An unresolved right is always a positive candidate above
                // and completes with receive_port_changed under mach_mutex.
                if (indexed)
                    pending_event_mach_mask_.set(receive->queue_bucket);
                else
                    pending_event_mach_dependencies_.emplace_back(*receive);
            } else {
                // A negative clock wait remains valid across unrelated I/O.
                // Its deadline below is independent of the descriptor cache.
                if (!clock_wait && !page_fault &&
                    !append_pending_io_mach_dependencies_locked(processor, io_generation, cached)) {
                    // An unknown dependency is different from an empty set.
                    // Keep collecting other threads' exact reverse links.
                    if (indexed)
                        snapshot_io_interest_ |= EventPollGate::Mach;
                    else
                        mach_snapshot_valid = false;
                }
            }
        }
        if (future_deadline && (!next_deadline || *deadline < *next_deadline))
            next_deadline = deadline;
        if (indexed && !receive && !clock_wait && !exception_waiting && !send && !page_fault) {
            if (cached) {
                snapshot_io_interest_ |= cached->interest;
                snapshot_io_objects_.merge(cached->io_objects);
            } else {
                bool host_possible;
                snapshot_io_interest_ |= wait_interest_locked(processor, snapshot_io_objects_, host_possible);
            }
        }
        // Preserve each wait's actual host deadline across unrelated IPC.
        // Only unclassified waits still need a provisional periodic probe.
        if ((!cached && mach_only) || (clock_wait && waits == pending_timers_.bit))
            return;
        if (cached && cached->io_generation == io_generation) {
            next_host_probe = std::min(next_host_probe, cached->next_host_probe);
        } else if (!needs_periodic_probe) {
            if (cached && cached->descriptor_only_wait &&
                cached->local_io_generation == local_io_event_generation_ &&
                cached->descriptor_generation == descriptor_source_generation() &&
                pending_file_page_faults_.empty()) {
                next_host_probe = std::min(next_host_probe, cached->next_host_probe);
            } else {
                if (indexed)
                    next_host_probe = std::min(next_host_probe,
                        pending_io_host_probe_deadline_locked(processor));
                else
                    needs_periodic_probe = pending_io_requires_host_poll_locked(processor);
            }
        }
    });
    pending_event_poll_deadline_ = next_deadline;
    if (needs_periodic_probe) {
        next_host_probe = std::min(next_host_probe,
            host_time() + std::chrono::milliseconds { 1 });
    }
    pending_event_host_probe_ = next_host_probe;
    pending_event_mach_snapshot_valid_ = false;
    pending_event_mach_candidates_.clear();
    if (indexed && mach_snapshot_valid) {
        snapshot_io_generation_ = before.scoped(snapshot_io_interest_);
        snapshot_object_generation_ = before.objects;
        if (!snapshot_io_current_locked()) {
            // Never acknowledge a publication between sampling and probing.
            pending_event_poll_observed_ = false;
            return;
        }
    }
    if (mach_snapshot_valid) {
        // An indexed batch has not armed the gate yet. Install its final
        // union once, after delivery has merged back any negative candidates.
        if (!indexed || processors.empty())
            subscribe_pending_mach_locked(indexed);
        pending_event_mach_candidates_.assign(processors.begin(), processors.end());
        pending_event_mach_snapshot_valid_ = true;
    }
}

void CompatibilityKernel::subscribe_pending_mach_locked(bool indexed)
{
    auto& mask = pending_event_mach_mask_;
    for (const auto& dependency : pending_event_mach_dependencies_)
        mask.set(dependency.bucket);
    if (indexed && mask.none() && pending_mach_subscription_.mask.none())
        return;
    auto& generation = shared_state_->mach_queue_generation;
    if (generation.subscribed(pending_mach_subscription_, mask))
        return;
    // Cover enqueues since the pre-scan sample, including during delivery.
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    generation.update_subscription(pending_mach_subscription_, mask,
        indexed ? generation.latest(mask) : generation.snapshot());
}

std::optional<std::uint64_t> CompatibilityKernel::pending_hid_sample_deadline() const
{
    if (pending_mach_receives_.empty())
        return std::nullopt;
    const auto deadline = hid_event_system_hle_.next_sample_deadline();
    if (!deadline)
        return std::nullopt;
    // A sensor can only interrupt a parked, retryable mach_msg receive.
    // While the consumer is busy or blocked elsewhere a past deadline would
    // spin the entire scheduler. Keep the sample due: the next eligible trap
    // checks it directly before parking, including after a synchronous IPC.
    const auto consumer = shared_state_->hid_event_queue.consumer();
    if (!consumer || consumer->process != process_.pid)
        return std::nullopt;
    const auto* receive = pending_mach_receives_.lookup(consumer->processor);
    if (!receive || !receive->hid_callback_allowed ||
        pending_call_locked(consumer->processor))
        return std::nullopt;
    return deadline;
}

bool CompatibilityKernel::pending_hid_poll_required_locked(
    std::uint64_t delivery_generation) const
{
    return pending_event_poll_hid_generation_ != delivery_generation &&
        shared_state_->hid_event_queue.has_receiver(process_.pid, pending_event_processors_);
}

bool CompatibilityKernel::mach_poll_snapshot_valid_locked() const
{
    return pending_event_processors_.empty() ||
        (pending_event_poll_observed_ && pending_event_mach_snapshot_valid_ &&
            pending_event_mach_candidates_.empty() &&
            pending_event_poll_topology_generation_ == pending_event_topology_generation_ &&
            (poll_gate_.attached() || pending_thread_aborts_.empty()));
}

bool CompatibilityKernel::mach_poll_sources_current_locked() const
{
    if (pending_event_processors_.empty())
        return true;
    // An adapter without a resolved object keeps the Mach epoch, while
    // tracked siblings continue to receive exact dirty notifications.
    if (pending_event_mach_snapshot_receiver_generation_ !=
            shared_state_->hid_event_queue.receiver_generation_snapshot() ||
        ((snapshot_io_interest_ & EventPollGate::Mach) &&
            pending_event_poll_mach_generation_ != shared_state_->mach_queue_generation_snapshot()))
        return false;
    // A timer or descriptor-only snapshot has no reverse links to validate.
    // Unresolved adapters have already checked the broad epoch above.
    return (poll_gate_.attached() && pending_event_mach_mask_.none()) ||
        !shared_state_->mach_queue_generation.dirty_since(
            pending_mach_subscription_, pending_event_poll_mach_generation_);
}

bool CompatibilityKernel::mach_poll_clean_locked() const
{
    return mach_poll_snapshot_valid_locked() && mach_poll_sources_current_locked();
}

bool CompatibilityKernel::workqueue_poll_clean_locked(KqueueTable::const_iterator queue) const
{
    // workq_open explicitly requests a fresh eligibility and source pass.
    // Until then request_workqueue_kevents only maintains socket watches.
    if (queue == kqueues_.end() || !pthread_runtime_.workqueue_open())
        return true;
    if (workqueue_kevent_redrive_)
        return false;
    if (poll_gate_.attached() && queue->second.empty())
        return workqueue_socket_watch_stamp_ == std::pair { socket_watch_generation(), host_sockets_generation_ };
    const auto& cache = workqueue_mach_poll_cache_;
    // A child timer can be consumed during delivery. Indexed publication
    // computes the live minimum again, so losing just that memoized value
    // is not a topology change. Legacy polling cannot arm a deadline.
    if (poll_gate_.attached())
        return cache && cache->matches(queue->second, workqueue_observation_generation_) &&
            !workqueue_mach_dirty_locked(*cache);
    return workqueue_timer_snapshot_ && !workqueue_timer_snapshot_->deadline &&
        workqueue_timer_snapshot_->generation == workqueue_observation_generation_ &&
        cache && cache->registrations == queue->second.data() && cache->registration_count == queue->second.size() &&
        workqueue_other_indices_.empty() && !workqueue_mach_dirty_locked(*cache);
}

bool CompatibilityKernel::pending_mach_poll_snapshot_current_locked(
    std::uint64_t io_generation, bool indexed) const
{
    // The caller already rejected topology changes and, for indexed polls,
    // any change to the receiver or I/O snapshot. Publication rechecks
    // live producers after arming, so do not walk the object mask twice.
    if (!pending_event_mach_snapshot_valid_ ||
        (!indexed && ((!poll_gate_.attached() && !pending_thread_aborts_.empty()) ||
            pending_event_mach_snapshot_receiver_generation_ !=
                shared_state_->hid_event_queue.receiver_generation_snapshot())) ||
        ((snapshot_io_interest_ & EventPollGate::Mach) &&
            (indexed || pending_event_poll_mach_generation_ != shared_state_->mach_queue_generation_snapshot())))
        return false;
    if (!indexed && poll_gate_.attached()) {
        if (!snapshot_io_current_locked())
            return false;
    } else if (!indexed && pending_event_poll_io_generation_ != io_generation) {
        // Only ordinary Mach receivers can ignore the aggregate I/O epoch.
        bool receivers_only = true;
        pending_event_processors_.visit([&](std::size_t slot) {
            receivers_only = receivers_only && pending_mach_receives_.contains(slot) &&
                !pending_call_locked(slot) && !exception_delivery_.waiting(slot) && !caught_signal_ready(slot);
        });
        if (!receivers_only || shared_state_->hid_event_queue.has_receiver(process_.pid, pending_event_processors_))
            return false;
    }
    // The task's dirty stamp cannot overflow a bounded journal. A dirty
    // bucket still gets the exact same physical-queue checks as before.
    const auto& queues = shared_state_->mach_queue_generation;
    if (pending_event_mach_mask_.none() || !queues.dirty_since(
            pending_mach_subscription_, pending_event_poll_mach_generation_))
        return true;
    // An armed indexed subscription has already checked the complete
    // dependency union. Go straight to the slot scan on a hit instead of
    // loading the same bucket stamps twice. Legacy scans can have positives.
    if (indexed || poll_gate_.attached())
        return false;
    const auto topology = queues.topology_snapshot();
    return std::all_of(pending_event_mach_dependencies_.begin(),
        pending_event_mach_dependencies_.end(), [&](const auto& dependency) {
            return dependency.generation ==
                queues.bucket_snapshot(dependency.bucket, topology);
        });
}

bool CompatibilityKernel::append_pending_io_mach_dependencies_locked(
    std::size_t processor, std::uint64_t io_generation, const PendingIoPollCache* cached)
{
    if (!cached || (!poll_gate_.attached() && cached->io_generation != io_generation))
        return false;
    if (poll_gate_.attached() && cached->mach_cached) {
        if (!cached->tracks_mach(local_io_event_generation_))
            return false;
        for (const auto& dependency : cached->mach_dependencies)
            pending_event_mach_mask_.set(dependency.bucket);
        return true;
    }
    return pending_io_mach_observation_current_locked(processor,
        cached->mach_generation, &pending_event_mach_dependencies_);
}

std::chrono::steady_clock::time_point CompatibilityKernel::next_file_poll_deadline(
    std::chrono::steady_clock::time_point now) const
{
    // Only the two FIFO heads can make progress. Include abandoned entries
    // even after their owning task has been removed from the poll index.
    const auto& files = shared_state_->file_io;
    if (!files.empty()) {
        if (files.requires_host_poll())
            return now + std::chrono::microseconds { 100 };
        if (const auto head = files.front(); head && files.needs_service(head->owner))
            return now;
        if (const auto admission = files.admission(); admission && files.admissible(admission->owner))
            return now;
    }
    return std::chrono::steady_clock::time_point::max();
}

std::optional<std::chrono::steady_clock::time_point>
CompatibilityKernel::next_host_event_poll_deadline(bool use_poll_interest)
{
    std::lock_guard lock { mutex_ };
    const auto& queue = shared_state_->file_io;
    // Indexed service_shared_events drains abandoned heads before the per-task
    // poll gates. Keep that pass reachable after the owner's exit, even if
    // the worker's last wake arrived while shared writeback blocked commit.
    if (queue.owns(process_.pid) || (use_poll_interest && !queue.empty() && queue.abandoned_head())) {
        if (queue.requires_host_poll())
            return std::chrono::steady_clock::now() + std::chrono::microseconds { 100 };
        if (use_poll_interest && queue.needs_service(process_.pid))
            return std::chrono::steady_clock::now();
    }
    const auto workqueue_probe = use_poll_interest && workqueue_mach_poll_cache_
        ? workqueue_mach_poll_cache_->host_probe : std::chrono::steady_clock::time_point::max();
    const bool indexed = use_poll_interest && poll_gate_.attached();
    // Include auxiliary probes even without a parked CPU (e.g. workqueue,
    // asynchronous file service). A pending dirty word must precede sleep.
    if (indexed) {
        const auto slot = poll_gate_.slot();
        if (poll_gate_.due(0, 0) ||
            (slot < EventPollGate::DirtySet::capacity &&
                (poll_gate_.signal()->dirty->words[slot / 64].load(std::memory_order_acquire) &
                    (std::uint64_t { 1 } << (slot % 64)))))
            return std::chrono::steady_clock::now();
    }
    if (indexed && (!pending_event_processors_.empty() || workqueue_mach_poll_cache_)) {
        if (published_io_valid_ ? !published_io_current_locked()
                : pending_event_poll_io_generation_ != io_event_generation_snapshot_locked())
            return std::chrono::steady_clock::now();
    }
    if (indexed && published_io_valid_) {
        if (!mach_poll_clean_locked() || (poll_gate_.interested(EventPollGate::Hid) &&
                pending_event_poll_hid_generation_ != shared_state_->hid_poll_generation()))
            return std::chrono::steady_clock::now();
        const auto host = poll_gate_.host_deadline();
        return host == std::chrono::steady_clock::time_point::max()
            ? std::nullopt : std::optional { host };
    }
    if (pending_event_processors_.empty())
        return workqueue_probe == std::chrono::steady_clock::time_point::max()
            ? std::nullopt : std::optional { workqueue_probe };
    // A syscall or another task can change readiness after the last poll.
    // Revisit it before sleeping, including a newly blocked host operation.
    if (!pending_event_poll_observed_ ||
        pending_event_poll_topology_generation_ !=
            pending_event_topology_generation_ ||
        ((!indexed || (published_io_valid_ && poll_gate_.due(0, 0))) &&
            pending_event_poll_io_generation_ != io_event_generation_snapshot_locked()) ||
        pending_hid_poll_required_locked(
            shared_state_->hid_poll_generation()) ||
        ((indexed || pending_event_poll_mach_generation_ != shared_state_->mach_queue_generation_snapshot()) &&
            !mach_poll_clean_locked())) {
        return std::chrono::steady_clock::now();
    }
    const auto probe = std::min(pending_event_host_probe_, workqueue_probe);
    if (probe == std::chrono::steady_clock::time_point::max())
        return std::nullopt;
    return probe;
}

bool CompatibilityKernel::has_pending_event(std::size_t processor) const
{
    const TaskEntryLock lock { mutex_ };
    return has_pending_event_locked(processor) || caught_signal_ready(processor);
}

bool CompatibilityKernel::has_pending_event_locked(
    std::size_t processor) const
{
    return wait_mask(processor) || pending_mach_receives_.contains(processor) ||
        pending_call_locked(processor) || exception_delivery_.waiting(processor);
}

void CompatibilityKernel::update_wait_slot(std::size_t slot, std::uint32_t bit, bool pending)
{
    auto& mask = slot < wait_slot_count ? wait_maps_by_slot_[slot] : overflow_wait_maps_[slot];
    const auto previous = mask;
    mask = pending ? mask | bit : mask & ~bit;
    if (pending && bit == pending_process_images_.bit && poll_gate_.attached()) {
        // A cancelled request can finish after exec or retirement. Keep
        // only its reindexable signal, never a pointer to the task or VM.
        pending_process_images_.at(slot).preparation->watch(
            [signal = poll_gate_.signal()] { signal->notify(); });
    }
    if (!previous || !mask)
        pending_io_processors_.set(slot, mask != 0);
    if (slot >= wait_slot_count && !mask)
        overflow_wait_maps_.erase(slot);
    // A replacement can keep exactly the same mask. Only this slot loses
    // its negative observation and its borrowed timer/send references.
    if (slot < pending_io_deadline_cache_.size())
        pending_io_deadline_cache_[slot].generation = 0;
    pending_io_poll_cache_.erase(slot);
}

void CompatibilityKernel::refresh_pending_event_processor_locked(
    std::size_t processor, const BsdSyscallContext* entry, bool retiring_candidate)
{
    // A removed descriptor may still have a watch to retire.
    constexpr auto socket_waits = decltype(pending_host_connects_)::bit | decltype(pending_host_accepts_)::bit |
        decltype(pending_host_writes_)::bit | decltype(pending_socket_reads_)::bit | decltype(pending_recvmsgs_)::bit |
        decltype(pending_kevents_)::bit | decltype(pending_polls_)::bit | decltype(pending_selects_)::bit;
    const auto waits = wait_mask(processor);
    if ((!host_sockets_.empty() && (waits & socket_waits)) ||
        (!host_socket_watches_.empty() && host_socket_watches_.contains(processor)))
        refresh_host_socket_watches(processor);
    const bool event = waits || pending_mach_receives_.contains(processor) ||
        pending_call_locked(processor) || exception_delivery_.waiting(processor);
    // Reuse the continuation walk: ordinary BSD calls retain no snapshot or
    // heap allocation. Preserve the outer entry before syscall(0) shifts its
    // arguments or a blocking handler publishes a provisional return value.
    if (entry || !pending_bsd_entries_.empty()) {
        const bool blocked = event || (!pending_waits_.empty() && pending_waits_.contains(processor));
        if (entry && blocked)
            pending_bsd_entries_.insert_or_assign(processor, *entry);
        else if (!blocked && !pending_bsd_entries_.empty())
            pending_bsd_entries_.erase(processor);
    }
    const auto pending = event || caught_signal_ready(processor);
    if (processor < graphics_waits_.size() && graphics_waits_[processor] &&
        (!event || !pending_call_locked(processor)))
        graphics_waits_[processor].reset();
    if (!pending_event_processors_.set(processor, pending))
        return;
    ++pending_event_topology_generation_;
    if (pending || !retiring_candidate)
        invalidate_event_poll();
}

std::uint64_t CompatibilityKernel::io_event_generation_snapshot_locked() const
{
    if (poll_gate_.attached())
        return scoped_io_generation_locked(EventPollGate::SharedIo) +
            shared_state_->io_object_generation->snapshot();
    return shared_state_->io_event_generation_snapshot() +
           local_io_event_generation_;
}

std::uint64_t CompatibilityKernel::scoped_io_generation_locked(std::uint8_t interest) const
{
    auto generation = local_io_event_generation_;
    if (interest & EventPollGate::Io)
        generation += shared_state_->descriptor_generation();
    if (interest & EventPollGate::Vnode)
        generation += shared_state_->guest_file_generation_registry->mutation_generation();
    if (interest & EventPollGate::Process)
        generation += shared_state_->io_generations->process.load(std::memory_order_acquire);
    if (interest & EventPollGate::Fsevents)
        generation += shared_state_->fsevents.generation();
    return generation;
}

CompatibilityKernel::IoSample CompatibilityKernel::sample_io_locked(bool sample_objects) const
{
    return { local_io_event_generation_, shared_state_->descriptor_generation(),
        shared_state_->guest_file_generation_registry->mutation_generation(),
        shared_state_->io_generations->process.load(std::memory_order_acquire),
        shared_state_->fsevents.generation(), sample_objects ? shared_state_->io_object_generation->snapshot() : 0 };
}

std::uint64_t CompatibilityKernel::IoSample::scoped(std::uint8_t interest) const
{
    return local + ((interest & EventPollGate::Io) ? io : 0U) +
        ((interest & EventPollGate::Vnode) ? vnode : 0U) +
        ((interest & EventPollGate::Process) ? process : 0U) +
        ((interest & EventPollGate::Fsevents) ? fsevents : 0U);
}

bool CompatibilityKernel::snapshot_io_current_locked() const
{
    return snapshot_io_generation_ == scoped_io_generation_locked(snapshot_io_interest_) &&
        (snapshot_io_objects_.none() ||
            shared_state_->io_object_generation->snapshot() == snapshot_object_generation_ ||
            shared_state_->io_object_generation->latest(snapshot_io_objects_) <= snapshot_object_generation_);
}

bool CompatibilityKernel::published_io_current_locked() const
{
    return published_io_generation_ == scoped_io_generation_locked(published_io_interest_) &&
        !shared_state_->io_object_generation->dirty_since(
            io_subscription_, published_object_generation_);
}

std::uint32_t CompatibilityKernel::socket_io_object_locked(std::uint32_t fd) const
{
    auto& lookup = socket_lookups_[fd % socket_lookups_.size()];
    if (const auto pair = find_socket_entry(socket_pair_endpoints_, fd, lookup.pair);
        pair != socket_pair_endpoints_.end())
        return pair->second.io_object_id();
    if (const auto options = find_socket_entry(socket_options_, fd, lookup.options);
        options != socket_options_.end())
        return options->second->unix_io_object_id;
    return 0;
}

std::uint8_t CompatibilityKernel::descriptor_interest_locked(std::uint32_t fd,
    IoObjectGeneration::Mask& objects) const
{
    const auto& sources = descriptor_sources_locked(fd);
    objects.merge(sources.objects);
    return sources.sources;
}

const CompatibilityKernel::DescriptorInterest&
CompatibilityKernel::descriptor_sources_locked(std::uint32_t fd) const
{
    using namespace darwin::kqueue;
    const bool workqueue = fd == workqueue_descriptor;
    const auto generation = descriptor_source_generation();
    auto& slot = workqueue ? workqueue_interest_ : descriptor_interests_[fd % descriptor_interests_.size()];
    if (slot.generation == generation && slot.fd == fd &&
        (!workqueue || workqueue_interest_generation_ == workqueue_observation_generation_))
        return slot;
    // The traversal runs under mutex_ and never calls a descriptor backend.
    // Keep spill storage across wide/deep queues, including alias cycles.
    auto& pending = descriptor_pending_;
    auto& visited = descriptor_visited_;
    visited.clear();
    pending.push_back(fd);
    auto& dependencies = slot.objects;
    dependencies.reset();
    slot.workqueue_descriptors = false;
    slot.workqueue_indirect = false;
    slot.host_probe_possible = false;
    std::uint8_t interest = 0;
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto& child = current == workqueue_descriptor ? workqueue_interest_
            : descriptor_interests_[current % descriptor_interests_.size()];
        if (&child != &slot && child.fd == current && child.generation == generation &&
            (current != workqueue_descriptor || workqueue_interest_generation_ == workqueue_observation_generation_)) {
            // A cached subtree has no traversal below to classify its root.
            if (workqueue && !slot.workqueue_indirect)
                slot.workqueue_indirect = (kqueues_.size() > 1U && kqueues_.contains(current)) ||
                    (!duplicated_descriptors_.empty() && duplicated_descriptors_.contains(current));
            slot.host_probe_possible |= child.host_probe_possible;
            dependencies.merge(child.objects);
            interest |= child.sources;
            continue;
        }
        const auto queue = current == workqueue_descriptor ? workqueue_entry_locked()
                                                          : find_descriptor(kqueues_, current);
        if (queue == kqueues_.end()) {
            auto& lookup = socket_lookups_[current % socket_lookups_.size()];
            std::uint32_t pair_object = 0;
            if (const auto pair = find_socket_entry(socket_pair_endpoints_, current, lookup.pair);
                pair != socket_pair_endpoints_.end())
                pair_object = pair->second.io_object_id();
            std::uint32_t unix_object = 0;
            if (const auto options = find_socket_entry(socket_options_, current, lookup.options);
                options != socket_options_.end())
                unix_object = options->second->unix_io_object_id;
            const auto dup = find_descriptor(duplicated_descriptors_, current);
            // Indexed host sockets have watches. Only delayed device reads
            // and cycles need a clock probe. Ordinary aliases contribute
            // their target below. Keep aliases with independent object
            // watches conservative since the deadline walk follows them.
            bool fixed_level = false;
            if (dup != duplicated_descriptors_.end()) {
                slot.workqueue_indirect |= workqueue;
                slot.host_probe_possible |= pair_object || unix_object ||
                    (!fsevent_descriptors_.empty() && fsevent_descriptors_.contains(current));
            } else if (!pair_object) {
                const auto kind = find_descriptor(virtual_descriptors_, current);
                slot.host_probe_possible |= kind != virtual_descriptors_.end() &&
                    (kind->second == CompassDevice::descriptor_kind ||
                        kind->second == bsd::baseband_device::descriptor_kind);
                // These backends return constant read/write levels and
                // counts. Close, replacement and dup invalidate topology.
                fixed_level = kind != virtual_descriptors_.end()
                    ? kind->second == bsd::null_device::descriptor_kind || kind->second == "random"
                    : file_descriptors_.contains(current);
            }
            if (pair_object || unix_object) {
                if (pair_object)
                    IoObjectGeneration::add_dependency(dependencies, pair_object);
                // A pre-connect alias shares terminal state, but not the pair.
                if (unix_object && unix_object != pair_object)
                    IoObjectGeneration::add_dependency(dependencies, unix_object);
            } else if (!fsevent_descriptors_.empty() &&
                       fsevent_descriptors_.contains(current)) {
                interest |= EventPollGate::Fsevents;
            } else if (dup != duplicated_descriptors_.end()) {
                if (visited.insert(current).second)
                    pending.push_back(dup->second);
                else
                    slot.host_probe_possible = true; // Possible alias cycle.
            } else if (!fixed_level) {
                interest |= EventPollGate::Io;
            }
            continue;
        }
        if (current != fd && !visited.insert(current).second) {
            slot.host_probe_possible = true; // Possible back edge.
            continue;
        }
        if (workqueue && current != fd)
            slot.workqueue_indirect = true;
        for (const auto& event : queue->second) {
            if (!event.enabled && !event.workqueue_servicer)
                continue;
            const auto ident = static_cast<std::uint32_t>(event.ident);
            switch (event.filter) {
            case filter_read:
            case filter_write:
                if (workqueue && current == fd) {
                    slot.workqueue_descriptors = true;
                    slot.workqueue_indirect |= ident == fd;
                }
                // NECP knotes see initial results only at attach/touch.
                // Drains cannot create a new edge. A refresh publishes
                // this object even when it precedes first subscription.
                if (!network_policy_descriptors_.empty() && network_policy_descriptors_.contains(ident) &&
                    shared_state_->network_policy_clients->events) {
                    if (event.filter == filter_read)
                        IoObjectGeneration::add_dependency(dependencies, shared_state_->network_policy_clients->object);
                    break;
                }
                slot.host_probe_possible |= ident == fd;
                if (ident != fd && (pending.empty() || pending.back() != ident))
                    pending.push_back(ident);
                break;
            case filter_vnode:
                if (!fsevent_descriptors_.empty() && fsevent_descriptors_.contains(ident))
                    interest |= EventPollGate::Fsevents;
                else if (event.vnode_watch) {
                    if (const auto object = event.vnode_watch->io_object_id())
                        IoObjectGeneration::add_dependency(dependencies, object);
                    else
                        interest |= EventPollGate::Vnode;
                }
                break;
            case filter_process:
                interest |= EventPollGate::Process;
                break;
            case filter_mach_port:
            case filter_timer:
            case filter_user:
            case filter_signal:
                break; // Object subscription, deadline or local invalidation.
            case filter_filesystem:
            case filter_vm:
                // ARM32 has no asynchronous FS/VM source. Changes and
                // deferred deletes already invalidate the local queue.
                break;
            default:
                // The ARM32 source switch returns a constant inactive
                // level for unsupported filters. Only local edits can
                // enable one of the asynchronous filters handled above.
                break;
            }
        }
    }
    slot.generation = generation;
    slot.fd = fd;
    slot.sources = interest;
    if (workqueue)
        workqueue_interest_generation_ = workqueue_observation_generation_;
    return slot;
}

std::uint8_t CompatibilityKernel::wait_interest_locked(std::size_t processor,
    IoObjectGeneration::Mask& objects, bool& host_probe_possible) const
{
    // A compound wait can have an independent host completion.
    host_probe_possible = !std::has_single_bit(wait_mask(processor));
    const auto descriptor = [&](std::uint32_t fd) {
        const auto& source = descriptor_sources_locked(fd);
        host_probe_possible |= source.host_probe_possible;
        objects.merge(source.objects);
        return source.sources;
    };
    if (const auto wait = pending_kevents_.find(processor); wait != pending_kevents_.end())
        return descriptor(wait->second.queue_fd);
    if (const auto wait = pending_selects_.find(processor); wait != pending_selects_.end()) {
        const auto& select = wait->second;
        std::uint8_t interest = 0;
        for (std::size_t word = 0; word < select.read_words.size(); ++word) {
            auto bits = select.read_words[word] | select.write_words[word];
            for (; bits; bits &= bits - 1U) {
                const auto fd = static_cast<std::uint32_t>(word * 32U) +
                    static_cast<std::uint32_t>(std::countr_zero(bits));
                if (fd < select.descriptor_count)
                    interest |= descriptor(fd);
            }
        }
        return interest;
    }
    if (const auto wait = pending_polls_.find(processor); wait != pending_polls_.end()) {
        std::uint8_t interest = 0;
        for (const auto& entry : wait->second.entries)
            if (entry.fd >= 0)
                interest |= descriptor(static_cast<std::uint32_t>(entry.fd));
        return interest;
    }
    if (const auto read = pending_socket_reads_.find(processor); read != pending_socket_reads_.end())
        return read->second.fsevent_read ? std::uint8_t { EventPollGate::Fsevents }
                                         : descriptor(read->second.fd);
    if (const auto msg = pending_recvmsgs_.find(processor); msg != pending_recvmsgs_.end())
        return descriptor(msg->second.fd);
    // File service, baseband writes and other non-descriptor waits
    // have independent completion policies.
    host_probe_possible = true;
    if (const auto accept = pending_unix_accepts_.find(processor); accept != pending_unix_accepts_.end())
        return descriptor_interest_locked(accept->second.fd, objects);
    // ulock wakes only this task's wait table. psynch supports shared queues.
    if (pending_ulock_waits_.contains(processor))
        return 0;
    if (const auto wait = pending_psynch_waits_.find(processor); wait != pending_psynch_waits_.end())
        return wait->second.process_shared ? EventPollGate::Io : 0;
    if (const auto wait = pending_semaphore_waits_.find(processor); wait != pending_semaphore_waits_.end()) {
        if (!poll_gate_.attached())
            return EventPollGate::Io;
        if (const auto& posix = wait->second.posix_semaphore)
            IoObjectGeneration::add_dependency(objects, posix->io_object_id);
        return 0;
    }
    // The lock registry reports conversions, explicit unlock, final close
    // and process exit against the same permanent file identity.
    if (const auto wait = pending_record_locks_.find(processor); wait != pending_record_locks_.end()) {
        IoObjectGeneration::add_dependency(objects, wait->second.permanent_file_id);
        return 0;
    }
    if (const auto wait = pending_flocks_.find(processor); wait != pending_flocks_.end()) {
        IoObjectGeneration::add_dependency(objects, wait->second.description->permanent_file_id());
        return 0;
    }
    if (pending_signal_waits_.contains(processor) || pending_signal_suspends_.contains(processor))
        return 0;
    if (pending_host_readiness_.contains(processor) || pending_host_connects_.contains(processor) ||
        pending_host_accepts_.contains(processor) || pending_host_writes_.contains(processor) ||
        pending_baseband_writes_.contains(processor))
        return EventPollGate::Io;
    if (const auto timer = pending_timers_.find(processor); timer != pending_timers_.end()) {
        // Ordinary sleeps wake on the retained deadline or on a local
        // interrupt. A bootstrap retry also observes service publication.
        return timer->second.bootstrap_retry || pending_thread_aborts_.contains(processor)
            ? EventPollGate::Io : 0;
    }
    if (pending_file_ios_.contains(processor) || pending_aio_suspends_.contains(processor) ||
        pending_file_mappings_.contains(processor) || pending_file_renames_.contains(processor) ||
        pending_filesystem_dispatches_.contains(processor) || pending_process_images_.contains(processor))
        return EventPollGate::File;
    return EventPollGate::SharedIo;
}

void CompatibilityKernel::note_descriptor_topology_changed(bool namespace_only) noexcept
{
    ++descriptor_topology_generation_;
    // A parked descriptor wait may now resolve to a different producer
    // without any shared I/O edge. A mix of timers, process and Mach
    // knotes can keep its index and deadline across unrelated fd churn.
    const auto& cache = workqueue_mach_poll_cache_;
    if (!cache || cache->local_generation != workqueue_observation_generation_ || cache->watches_descriptors) {
        ++workqueue_observation_generation_;
        workqueue_timer_snapshot_.reset();
    }
    // apply_kevent_change routes read/write membership edits through
    // this path. Ordinary fd table operations cannot insert knotes.
    if (namespace_only)
        note_wait_deadline_transition(false);
    else
        note_queue_deadline_transition(false);
    if (!pending_event_processors_.empty() || !kqueues_.empty())
        note_local_io_event_transition_locked();
}

void CompatibilityKernel::note_local_io_event_transition_locked(bool descriptors_changed) noexcept
{
    ++local_io_event_generation_;
    if (descriptors_changed) {
        note_wait_deadline_transition(false);
        ++workqueue_observation_generation_;
    }
    invalidate_event_poll();
}

bool CompatibilityKernel::pending_io_mach_observation_current_locked(
    std::size_t processor, std::uint64_t observed,
    MachPollDependencies* dependencies) const
{
    if (const auto kevent = pending_kevents_.find(processor);
        kevent != pending_kevents_.end()) {
        const auto fd = kevent->second.queue_fd;
        if (!poll_gate_.attached() || !dependencies)
            return !kevent_mach_poll_required(fd, dependencies);
        // A flat, already probed queue needs only the negative stamps.
        // A missing name can bind without a message, so arm a namespace
        // wake under the very lock used to verify the failed lookup.
        const auto queue = kqueues_.find(fd);
        if (queue == kqueues_.end())
            return false;
        const auto& queues = shared_state_->mach_queue_generation;
        auto topology = queues.topology_snapshot();
        std::unique_lock lock { shared_state_->mach_mutex, std::defer_lock };
        MachKeventSnapshot snapshot {};
        for (const auto& note : queue->second) {
            if (!note.enabled)
                continue;
            if (note.filter == darwin::kqueue::filter_read || note.filter == darwin::kqueue::filter_write) {
                const auto child = static_cast<std::uint32_t>(note.ident);
                if ((kqueues_.size() == 1U ? child == fd : kqueues_.contains(child)) ||
                    (!duplicated_descriptors_.empty() && duplicated_descriptors_.contains(child))) {
                    if (lock.owns_lock())
                        lock.unlock();
                    dependencies->clear();
                    return !kevent_mach_poll_required(fd, dependencies);
                }
                continue;
            }
            if (note.filter != darwin::kqueue::filter_mach_port)
                continue;
            if (!mach_kevent_observation_current_with_topology(note, topology)) {
                if (!lock.owns_lock()) {
                    lock.lock();
                    snapshot = mach_kevent_snapshot_locked();
                    topology = snapshot.topology;
                }
                if (probe_mach_kevent_locked(note, nullptr, snapshot) ||
                    (!note.empty_mach_queue_generation && !observe_missing_mach_name_locked(note, snapshot)))
                    return false;
            }
            dependencies->emplace_back(note.empty_mach_queue_object, note.empty_mach_queue_generation);
        }
        return true;
    }
    const auto select = pending_selects_.find(processor);
    if (select != pending_selects_.end()) {
        if (kqueues_.empty() && duplicated_descriptors_.empty())
            return true;
        for (std::size_t word = 0; word < select->second.read_words.size(); ++word) {
            auto bits = select->second.read_words[word];
            while (bits != 0U) {
                const auto fd = static_cast<std::uint32_t>(word * 32U) +
                    static_cast<std::uint32_t>(std::countr_zero(bits));
                if (fd < select->second.descriptor_count &&
                    (kqueues_.contains(fd) || duplicated_descriptors_.contains(fd)) &&
                    kevent_mach_poll_required(fd, dependencies))
                    return false;
                bits &= bits - 1U;
            }
        }
        return true;
    }
    if (poll_gate_.attached()) {
        if (const auto poll = pending_polls_.find(processor); poll != pending_polls_.end()) {
            if (kqueues_.empty() && duplicated_descriptors_.empty())
                return true;
            for (const auto& entry : poll->second.entries) {
                if (entry.fd < 0 || !(entry.events & (darwin::poll::in |
                        darwin::poll::read_normal | darwin::poll::read_band)))
                    continue;
                const auto fd = static_cast<std::uint32_t>(entry.fd);
                if ((kqueues_.contains(fd) || duplicated_descriptors_.contains(fd)) &&
                    kevent_mach_poll_required(fd, dependencies))
                    return false;
            }
            return true;
        }
    }
    // These waits have no Mach input. They are driven by a local change,
    // an object, a committed host snapshot, the file epoch or a timed probe.
    if (poll_gate_.attached() && (pending_record_locks_.contains(processor) ||
            pending_flocks_.contains(processor) || pending_signal_waits_.contains(processor) ||
            pending_signal_suspends_.contains(processor) || pending_host_readiness_.contains(processor) ||
            pending_host_connects_.contains(processor) || pending_host_accepts_.contains(processor) ||
            pending_host_writes_.contains(processor) || pending_baseband_writes_.contains(processor) ||
            pending_file_renames_.contains(processor) || pending_process_images_.contains(processor) ||
            pending_file_ios_.contains(processor) || pending_aio_suspends_.contains(processor) ||
            pending_file_mappings_.contains(processor) || pending_filesystem_dispatches_.contains(processor) ||
            pending_timers_.contains(processor)))
        return true;
    // Signals publish I/O readiness. Both explicit destruction and owner
    // exit terminate the semaphore port after recording the wait results.
    // Its bucket and the global snapshot share one monotonic sequence.
    if (poll_gate_.attached() ||
        (native_thread_execution_ && !pending_thread_aborts_.contains(processor))) {
        if (const auto wait = pending_semaphore_waits_.find(processor);
            wait != pending_semaphore_waits_.end()) {
            if (wait->second.posix_semaphore)
                return poll_gate_.attached();
            const auto object = wait->second.semaphore;
            const auto generation =
                shared_state_->mach_receive_generation_snapshot(object);
            if (generation > observed)
                return false;
            if (dependencies)
                dependencies->push_back({ object, generation });
            return true;
        }
    }
    // Indexed file waits are driven by the file epoch, local commit and the
    // retained host probe when the adapter cannot promise a wake.
    if (poll_gate_.attached() &&
        !pending_thread_aborts_.contains(processor) &&
        (pending_file_ios_.contains(processor) || pending_aio_suspends_.contains(processor) ||
            pending_file_mappings_.contains(processor) ||
            pending_filesystem_dispatches_.contains(processor)))
        return true;
    // Descriptor receives use I/O generations, host probes and deadlines,
    // independently of Mach queues. Pthread/user-lock wakes publish I/O
    // readiness before scheduler callbacks.
    // Ordinary clock waits depend only on their retained deadline. JIT
    // bootstrap retries above also subscribe to service registration.
    if (pending_socket_reads_.contains(processor) ||
        (poll_gate_.attached() && pending_unix_accepts_.contains(processor)) ||
        pending_recvmsgs_.contains(processor) ||
        pending_psynch_waits_.contains(processor) ||
        pending_ulock_waits_.contains(processor))
        return true;
    const auto timer = pending_timers_.find(processor);
    return timer != pending_timers_.end() && !timer->second.bootstrap_retry;
}

void CompatibilityKernel::set_host_file_completion_wake(
    std::function<void()> wake, bool reliable)
{
    const std::lock_guard lock { shared_state_->filesystem_mutex };
    reliable = reliable && static_cast<bool>(wake);
    // Keep the adapter wake and its ordering. Only file consumers need to
    // revisit readiness until the serial commit publishes a shared mutation.
    const auto& generations = shared_state_->io_generations;
    auto& counter = poll_gate_.attached()
        ? generations->file : generations->io;
    const std::shared_ptr<std::atomic_uint64_t> generation { generations, &counter };
    const auto publish = [generation, wake = std::move(wake)] {
        generation->fetch_add(1, std::memory_order_release);
        if (wake)
            wake();
    };
    shared_state_->file_io.set_completion_wake(publish, reliable);
    if (shared_state_->file_mapping_preparer)
        shared_state_->file_mapping_preparer->set_completion_wake(publish, reliable);
}

bool CompatibilityKernel::pending_io_poll_required_locked(
    std::size_t processor, const PendingIoScan* scan)
{
    const auto waits = scan ? scan->waits : wait_mask(processor);
    if ((waits & pending_process_images_.bit) &&
        pending_process_images_.selected(processor)->preparation->ready())
        return true;
    if (waits & (pending_file_page_faults_.bit | pending_file_ios_.bit | pending_file_mappings_.bit)) {
        if (const auto fault = pending_file_page_faults_.find(processor);
            fault != pending_file_page_faults_.end())
            return fault->second.read->ready();
        // Only the FIFO head can commit. Its retirement publishes File.
        if (const auto file = pending_file_ios_.find(processor);
            file != pending_file_ios_.end() &&
            (file->second->committed ||
                (file->second->ready() && (!poll_gate_.attached() ||
                    shared_state_->file_io.completed(process_.pid) == file->second)) ||
                (file->second->mapping_sync && file->second->mapping_sync->ready())))
            return true;
        if (const auto mapping = pending_file_mappings_.find(processor);
            mapping != pending_file_mappings_.end() &&
            mapping->second.preparation && mapping->second.preparation->ready()) {
            if (!poll_gate_.attached() || !shared_state_->shared_file_writer->pending())
                return true;
            const auto result = mapping->second.preparation->result();
            if (!(mapping->second.arguments[3] & darwin::map_flag::fixed) &&
                (!result || !*result || !mapping->second.cache->pending_writeback(
                    (*result)->io_state->file_descriptor)))
                return true;
        }
    }
    const auto cached = scan ? scan->cached : pending_io_poll_cache_.find(processor);
    if (!cached)
        return true;
    // A scan may only acknowledge its original aggregate. The outer gate's
    // post-probe checks still use live generations, including on first arm.
    const auto sampled = scan ? scan->io_generation : io_event_generation_snapshot_locked();
    if (cached->io_generation != sampled) {
        // Ordinary clock waits depend on time, not unrelated device I/O.
        // Bootstrap retries and deferred aborts also have non-timer wakes.
        const bool aborting = !pending_thread_aborts_.empty() && pending_thread_aborts_.contains(processor);
        const auto* timer = scan ? scan->timer :
            (waits & pending_timers_.bit) ? pending_timers_.selected(processor) : nullptr;
        if (timer && !timer->bootstrap_retry && !aborting)
            return (scan ? scan->guest_now : shared_state_->clock.now()) >= timer->deadline;
        if (!poll_gate_.attached() || aborting ||
            cached->scoped_generation != scoped_io_generation_locked(cached->interest) ||
            shared_state_->io_object_generation->latest(cached->io_objects) >
                cached->object_generation)
            return true;
        // Only unrelated sources changed. Acknowledge the earlier aggregate,
        // never a later sample that might include an unexamined publication.
        cached->io_generation = sampled;
    }
    const auto mach_generation = scan ? scan->mach_generation
                                      : shared_state_->mach_queue_generation_snapshot();
    if (cached->mach_generation != mach_generation) {
        if (poll_gate_.attached() && cached->mach_cached) {
            if (!cached->tracks_mach(local_io_event_generation_))
                return true;
            if (!cached->mach_dependencies.empty()) {
                const auto& queues = shared_state_->mach_queue_generation;
                const auto topology = queues.topology_snapshot();
                for (const auto& dependency : cached->mach_dependencies)
                    if (!queues.bucket_current(dependency.bucket, topology, dependency.generation))
                        return true;
            }
        } else if (!pending_io_mach_observation_current_locked(processor, cached->mach_generation)) {
            return true;
        }
        // The scoped observations also cover this unrelated IPC generation.
        // Retain the pre-check snapshot so a racing enqueue stays visible.
        cached->mach_generation = mach_generation;
    }
    if (scan)
        return scan->deadline_due || (cached->host_probe_required &&
            scan->host_now >= cached->next_host_probe);
    if (const auto deadline = pending_io_deadline_locked(processor);
        deadline && shared_state_->clock.now() >= *deadline) {
        return true;
    }
    return cached->host_probe_required &&
           std::chrono::steady_clock::now() >=
               cached->next_host_probe;
}

void CompatibilityKernel::remember_pending_io_not_ready_locked(
    std::size_t processor, std::uint64_t io_generation,
    std::uint64_t mach_generation, const IoSample& before)
{
    // Rebuild the negative dependencies after a previously eligible I/O wait
    // observes no readiness. An always-eligible HID receive keeps its cadence.
    if (!jit_delivery_ && pending_event_mach_snapshot_valid_ &&
        std::binary_search(pending_event_mach_candidates_.begin(),
            pending_event_mach_candidates_.end(), processor))
        pending_event_mach_snapshot_valid_ = false;
    // The descriptor graph is stable under mutex_. Validate the newly
    // discovered subset against the sample from before the readiness walk.
    const auto* cached = pending_io_poll_cache_.find(processor);
    IoObjectGeneration::Mask objects;
    std::uint8_t interest = EventPollGate::SharedIo;
    bool host_probe_possible = true;
    if (poll_gate_.attached()) {
        // A new producer sample does not change the descriptor graph.
        // WaitMap replacement has already retired the old observation.
        if (cached && cached->descriptor_generation == descriptor_source_generation() &&
            cached->local_io_generation == local_io_event_generation_) {
            objects = cached->io_objects;
            interest = cached->interest;
            host_probe_possible = cached->host_probe_possible;
        } else {
            interest = wait_interest_locked(processor, objects, host_probe_possible);
        }
    }
    const auto scoped = poll_gate_.attached() ? scoped_io_generation_locked(interest) : 0;
    // Check buckets even before the first reverse subscription is installed.
    const bool io_raced = poll_gate_.attached()
        ? before.scoped(interest) != scoped ||
            shared_state_->io_object_generation->latest(objects) > before.objects
        : io_generation != io_event_generation_snapshot_locked();
    if (io_raced || (!poll_gate_.attached() &&
            mach_generation != shared_state_->mach_queue_generation_snapshot())) {
        pending_io_poll_cache_.erase(processor);
        return;
    }
    constexpr auto host_probe_interval = std::chrono::milliseconds { 1 };
    // A due host probe can still find the same wait unready. Pure descriptor
    // classifications also remain valid across unrelated cross-process I/O
    // until this task mutates its own descriptors, kqueues, or wait set.
    const bool descriptor_only_wait =
        is_descriptor_only_io_wait_locked(processor);
    const bool reuse_host_probe =
        !poll_gate_.attached() && cached &&
        (cached->io_generation == io_generation ||
            (descriptor_only_wait && cached->descriptor_only_wait &&
                cached->local_io_generation == local_io_event_generation_ &&
                cached->descriptor_generation == descriptor_source_generation()));
    constexpr auto never = std::chrono::steady_clock::time_point::max();
    auto next_host_probe = never;
    if (poll_gate_.attached()) {
        if (host_probe_possible)
            next_host_probe = pending_io_host_probe_deadline_locked(processor);
    } else if (reuse_host_probe ? cached->host_probe_required
                                : pending_io_requires_host_poll_locked(processor)) {
        // A direct baseband read consumes every due reply before parking.
        // Later writes, incoming bytes, EOF and threshold changes all publish
        // I/O transitions. Mixed descriptor trees keep their periodic probe.
        const auto read = pending_socket_reads_.find(processor);
        const auto endpoint = read != pending_socket_reads_.end()
            ? baseband_open_description(read->second.fd) : nullptr;
        next_host_probe = endpoint ? endpoint->next_receive_deadline(/* respect_minimum */ false)
                                   : std::chrono::steady_clock::now() + host_probe_interval;
    }
    pending_event_host_probe_ = std::min(pending_event_host_probe_, next_host_probe);
    auto& observation = pending_io_poll_cache_.emplace(processor,
        io_generation, mach_generation, local_io_event_generation_,
        descriptor_source_generation(),
        next_host_probe, next_host_probe != never, descriptor_only_wait, interest, scoped,
        objects, before.objects, host_probe_possible);
    if (poll_gate_.attached()) {
        observation.mach_untracked = !pending_io_mach_observation_current_locked(
            processor, mach_generation, &observation.mach_dependencies);
        observation.mach_cached = true;
        // The saved generation predates delivery. Recheck only dependencies
        // actually probed, including a first subscription racing a producer.
        // Missing observations keep a Mach epoch and a bounded retry.
        if (observation.mach_untracked) {
            observation.host_probe_required = true;
            observation.next_host_probe = std::min(next_host_probe,
                std::chrono::steady_clock::now() + std::chrono::milliseconds { 3 });
        }
    }
}

std::span<const std::size_t> CompatibilityKernel::queue_deadline_indices_locked(
    KqueueTable::const_iterator queue) const
{
    const auto& [fd, entries] = *queue;
    auto& slot = fd == darwin::kqueue::workqueue_descriptor ? workqueue_deadline_index_
        : queue_deadline_indices_[fd % queue_deadline_indices_.size()];
    // Detach, EV_ONESHOT and deferred delete can shrink the vector.
    // Every insertion changes the generation even at unchanged final size.
    if (slot.generation != kqueue_deadline_topology_generation_ || slot.fd != fd ||
        slot.registration_count != entries.size()) {
        slot.indices.clear();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto& event = entries[i];
            if (event.timer || (event.filter == darwin::kqueue::filter_read &&
                    kqueues_.size() > 1 && event.ident != fd &&
                    kqueues_.contains(static_cast<std::uint32_t>(event.ident))))
                slot.indices.push_back(i);
        }
        slot.fd = fd;
        slot.registration_count = entries.size();
        slot.generation = kqueue_deadline_topology_generation_;
    }
    return { slot.indices.data(), slot.indices.size() };
}

void CompatibilityKernel::consider_queue_deadline_locked(
    std::uint32_t fd, std::optional<std::uint64_t>& deadline) const
{
    const auto root = find_descriptor(kqueues_, fd);
    if (root == kqueues_.end())
        return;
    const auto indices = queue_deadline_indices_locked(root);
    if (indices.empty())
        return;
    // Only readable kqueues expose their child timers. Walk each queue
    // once, without growing the native stack for deep or cyclic graphs.
    DescriptorPollVisited seen;
    boost::container::small_vector<KqueueTable::const_iterator, 8> pending;
    const auto visit = [&](const auto& registrations, std::span<const std::size_t> sources) {
        for (const auto index : sources) {
            const auto& event = registrations[index];
            if (!event.enabled)
                continue;
            if (event.timer) {
                const auto next = event.timer->deadline();
                if (next && (!deadline || *next < *deadline))
                    deadline = next;
                continue;
            }
            if (event.deferred_delete ||
                (event.clear_delivered && (event.flags & darwin::kqueue::event_clear)))
                continue;
            const auto child = static_cast<std::uint32_t>(event.ident);
            if (child != fd && seen.try_emplace(child, true).second)
                pending.push_back(kqueues_.find(child));
        }
    };
    visit(root->second, indices);
    while (!pending.empty()) {
        const auto child = pending.back();
        pending.pop_back();
        visit(child->second, queue_deadline_indices_locked(child));
    }
}

std::optional<std::uint64_t>
CompatibilityKernel::pending_io_deadline_locked(std::size_t processor) const
{
    const auto waits = wait_mask(processor);
    auto deadline = waits ? wait_deadline_locked(processor, waits).deadline : std::nullopt;
    if (const auto* receive = pending_mach_receives_.lookup(processor);
        receive && receive->deadline && (!deadline || *receive->deadline < *deadline))
        deadline = receive->deadline;
    if (!scheduled_wifi_driver_events_.empty() && (!deadline || scheduled_wifi_driver_events_.begin()->first < *deadline))
        deadline = scheduled_wifi_driver_events_.begin()->first;
    return deadline;
}

CompatibilityKernel::PendingIoDeadlineCache CompatibilityKernel::wait_deadline_locked(
    std::size_t processor, std::uint32_t waits) const
{
    constexpr auto queues = decltype(pending_kevents_)::bit | decltype(pending_selects_)::bit |
        decltype(pending_polls_)::bit;
    constexpr auto timed = queues | decltype(pending_aio_suspends_)::bit | decltype(pending_timers_)::bit |
        decltype(pending_semaphore_waits_)::bit | decltype(pending_record_locks_)::bit |
        decltype(pending_psynch_waits_)::bit | decltype(pending_ulock_waits_)::bit |
        decltype(pending_socket_reads_)::bit | decltype(pending_mach_sends_)::bit;
    waits &= timed;
    if (!waits)
        return {};
    // Only a descriptor graph can change deadline without a slot mutation.
    // Map nodes and send tickets stay put across unrelated inserts/erases.
    const auto generation = (waits & queues) ? queue_deadline_generation_ : 1;
    if (processor < pending_io_deadline_cache_.size() &&
        pending_io_deadline_cache_[processor].generation == generation)
        return pending_io_deadline_cache_[processor];

    PendingIoDeadlineCache result { generation, std::nullopt };
    auto& deadline = result.deadline;
    const auto consider = [&deadline](std::optional<std::uint64_t> candidate) {
        if (candidate && (!deadline || *candidate < *deadline))
            deadline = candidate;
    };
    const auto consider_queue = [&](std::uint32_t fd) {
        consider_queue_deadline_locked(fd, deadline);
    };
    const auto consider_wait = [&](const auto& map) {
        consider(map.selected(processor)->deadline);
    };
    do {
        const auto index = std::countr_zero(waits);
        waits &= waits - 1U;
        switch (index) {
        case decltype(pending_mach_sends_)::index:
            result.send = pending_mach_sends_.selected(processor)->ticket.get();
            consider(result.send->deadline);
            break;
        case decltype(pending_record_locks_)::index: consider_wait(pending_record_locks_); break;
        case decltype(pending_aio_suspends_)::index: consider_wait(pending_aio_suspends_); break;
        case decltype(pending_semaphore_waits_)::index: consider_wait(pending_semaphore_waits_); break;
        case decltype(pending_psynch_waits_)::index: consider_wait(pending_psynch_waits_); break;
        case decltype(pending_ulock_waits_)::index: consider_wait(pending_ulock_waits_); break;
        case decltype(pending_timers_)::index:
            result.timer = pending_timers_.selected(processor);
            consider(result.timer->deadline);
            break;
        case decltype(pending_socket_reads_)::index: consider_wait(pending_socket_reads_); break;
        case decltype(pending_kevents_)::index:
            if (const auto* wait = pending_kevents_.selected(processor)) {
                consider(wait->deadline);
                consider_queue(wait->queue_fd);
            }
            break;
        case decltype(pending_selects_)::index:
            if (const auto* wait = pending_selects_.selected(processor)) {
                consider(wait->deadline);
                if (kqueues_.empty())
                    break;
                for (std::size_t word = 0; word < wait->read_words.size(); ++word) {
                    for (auto bits = wait->read_words[word]; bits; bits &= bits - 1U) {
                        const auto fd = static_cast<std::uint32_t>(word * 32U) +
                            static_cast<std::uint32_t>(std::countr_zero(bits));
                        if (fd < wait->descriptor_count)
                            consider_queue(fd);
                    }
                }
            }
            break;
        case decltype(pending_polls_)::index:
            if (const auto* wait = pending_polls_.selected(processor)) {
                consider(wait->deadline);
                if (kqueues_.empty())
                    break;
                for (const auto& entry : wait->entries) {
                    if (entry.fd >= 0 && (entry.events & (darwin::poll::in |
                            darwin::poll::read_normal | darwin::poll::read_band)) != 0U)
                        consider_queue(static_cast<std::uint32_t>(entry.fd));
                }
            }
            break;
        }
    } while (waits);
    if (processor < wait_slot_count) {
        if (processor >= pending_io_deadline_cache_.size())
            pending_io_deadline_cache_.resize(processor + 1);
        pending_io_deadline_cache_[processor] = result;
    }
    return result;
}

bool CompatibilityKernel::is_descriptor_only_io_wait_locked(
    std::size_t processor) const noexcept
{
    return baseband_open_descriptions_.empty() &&
        !pending_file_ios_.contains(processor) && !pending_aio_suspends_.contains(processor) &&
        !pending_file_mappings_.contains(processor) && !pending_process_images_.contains(processor) &&
        !pending_file_renames_.contains(processor) && !pending_filesystem_dispatches_.contains(processor) &&
        !pending_baseband_writes_.contains(processor) && !pending_file_page_faults_.contains(processor);
}

std::chrono::steady_clock::time_point
CompatibilityKernel::pending_io_host_probe_deadline_locked(std::size_t processor) const
{
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::time_point::max();
    // Provisional and mixed waits can reach this path before a negative
    // wait record exists. Only descend into subtrees with a timed source.
    const auto probe = [&](std::uint32_t fd, bool read, bool write) {
        return descriptor_sources_locked(fd).host_probe_possible
            ? descriptor_host_probe_deadline_locked(fd, read, write) : Clock::time_point::max();
    };
    if (const auto read = pending_socket_reads_.find(processor); read != pending_socket_reads_.end())
        return probe(read->second.fd, true, false);
    if (const auto msg = pending_recvmsgs_.find(processor); msg != pending_recvmsgs_.end())
        return probe(msg->second.fd, true, false);
    if (const auto wait = pending_kevents_.find(processor); wait != pending_kevents_.end())
        return probe(wait->second.queue_fd, true, false);
    if (const auto poll = pending_polls_.find(processor); poll != pending_polls_.end()) {
        for (const auto& entry : poll->second.entries)
            if (entry.fd >= 0)
                deadline = std::min(deadline, probe(
                    static_cast<std::uint32_t>(entry.fd),
                    (entry.events & (darwin::poll::in | darwin::poll::read_normal |
                        darwin::poll::read_band)) != 0,
                    (entry.events & (darwin::poll::out | darwin::poll::write_normal |
                        darwin::poll::write_band)) != 0));
    } else if (const auto wait = pending_selects_.find(processor); wait != pending_selects_.end()) {
        const auto& select = wait->second;
        for (std::size_t word = 0; word < select.read_words.size(); ++word) {
            auto bits = select.read_words[word] | select.write_words[word];
            for (; bits; bits &= bits - 1U) {
                const auto fd = static_cast<std::uint32_t>(word * 32U) +
                    static_cast<std::uint32_t>(std::countr_zero(bits));
                if (fd < select.descriptor_count)
                    deadline = std::min(deadline, probe(fd,
                        (select.read_words[word] & (1U << (fd % 32U))) != 0,
                        (select.write_words[word] & (1U << (fd % 32U))) != 0));
            }
        }
    } else if (pending_io_requires_host_poll_locked(processor)) {
        return Clock::now() + std::chrono::milliseconds { 1 };
    }
    return deadline;
}

bool CompatibilityKernel::pending_io_requires_host_poll_locked(
    std::size_t processor) const
{
    if (const auto file = pending_file_ios_.find(processor);
        file != pending_file_ios_.end())
        return file->second->mapping_sync ||
               shared_state_->file_io.requires_host_poll();
    if (pending_aio_suspends_.contains(processor))
        return shared_state_->file_io.requires_host_poll();
    if (pending_file_mappings_.contains(processor))
        return shared_state_->shared_file_writer->pending() ||
               !shared_state_->file_mapping_preparer ||
               !shared_state_->file_mapping_preparer->has_reliable_completion_wake();
    if (pending_process_images_.contains(processor))
        return !poll_gate_.attached() || !process_image_preparer_ ||
            !process_image_preparer_->has_reliable_completion_wake();
    if (pending_file_renames_.contains(processor) ||
        pending_filesystem_dispatches_.contains(processor) ||
        pending_baseband_writes_.contains(processor)) {
        return true;
    }
    if (const auto page = pending_file_page_faults_.find(processor);
        page != pending_file_page_faults_.end() &&
        !page->second.read->has_reliable_completion_wake()) {
        return true;
    }
    if (const auto found = pending_socket_reads_.find(processor);
        found != pending_socket_reads_.end()) {
        return descriptor_requires_host_poll(found->second.fd);
    }
    if (const auto found = pending_recvmsgs_.find(processor);
        found != pending_recvmsgs_.end()) {
        return descriptor_requires_host_poll(found->second.fd);
    }
    if (const auto found = pending_kevents_.find(processor);
        found != pending_kevents_.end()) {
        return descriptor_requires_host_poll(found->second.queue_fd);
    }
    if (const auto found = pending_polls_.find(processor);
        found != pending_polls_.end()) {
        return std::any_of(found->second.entries.begin(),
            found->second.entries.end(), [this](const auto& entry) {
                return entry.fd >= 0 && descriptor_requires_host_poll(
                                            static_cast<std::uint32_t>(
                                                entry.fd));
            });
    }
    if (const auto found = pending_selects_.find(processor);
        found != pending_selects_.end()) {
        for (std::size_t word = 0; word < found->second.read_words.size();
            ++word) {
            auto requested = found->second.read_words[word] |
                             found->second.write_words[word];
            while (requested != 0U) {
                const auto bit = static_cast<std::uint32_t>(
                    std::countr_zero(requested));
                requested &= requested - 1U;
                const auto descriptor =
                    static_cast<std::uint32_t>(word * 32U + bit);
                if (descriptor >= found->second.descriptor_count)
                    break;
                if (descriptor_requires_host_poll(descriptor)) {
                    return true;
                }
            }
        }
    }
    return false;
}

std::optional<CompatibilityKernel::GraphicsInputWake>
CompatibilityKernel::take_last_delivered_graphics_input(std::size_t processor)
{
    std::lock_guard lock { mutex_ };
    const auto found = last_delivered_graphics_inputs_.find(processor);
    if (found == last_delivered_graphics_inputs_.end())
        return std::nullopt;
    const auto wake = found->second;
    last_delivered_graphics_inputs_.erase(found);
    return wake;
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

bool CompatibilityKernel::deliver_pending_io_locked(Cpu& cpu)
{
    const auto slot = cpu.processor_id();
    const auto waits = wait_mask(slot);
    if (waits & pending_host_readiness_.bit) {
        if (const auto result = deliver_host_readiness(cpu))
            return *result;
    }
    if (!closed_host_socket_waits_.empty() && closed_host_socket_waits_.erase(cpu.processor_id())) {
        const auto processor = cpu.processor_id();
        pending_host_connects_.erase(processor);
        pending_host_accepts_.erase(processor);
        pending_socket_reads_.erase(processor);
        pending_recvmsgs_.erase(processor);
        bsd_error(cpu, 9U);
        cpu.clear_halt();
        process_.waiting_for_events = false;
        return true;
    }
    // Another guest thread can change a watched kqueue or consume a shared
    // socket before this waiter is selected. Subscribe to its current resource
    // versions before allowing readiness or a timeout to complete the wait.
    if (!host_sockets_.empty() || !host_socket_watches_.empty()) {
        refresh_host_socket_watches(cpu.processor_id());
        if (const auto watches = host_socket_watches_.find(cpu.processor_id());
            watches != host_socket_watches_.end() &&
            !std::all_of(watches->second.begin(), watches->second.end(),
                [](const auto& watch) { return watch.subscription->sampled(); }))
            return false;
    }
    if (!scheduled_wifi_driver_events_.empty())
        service_due_wifi_driver_events_locked();
    // Retain the normal priority order for overlapping continuations.
    if (waits == pending_kevents_.bit)
        return deliver_pending_kevent_locked(cpu);
    if (pending_signal_waits_.contains(cpu.processor_id()))
        return complete_signal_wait(cpu);
    if (const auto pending = pending_signal_suspends_.find(cpu.processor_id());
        pending != pending_signal_suspends_.end() &&
        pending->second.interrupted) {
        bsd_error(cpu, darwin::error::interrupted);
        signal_state_.resume(cpu.processor_id());
        pending_signal_suspends_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    // Bits below semaphore waits cover file, socket and lock continuations.
    if (waits & (pending_semaphore_waits_.bit - 1U)) {
        if (const auto result = deliver_pending_resource_wait_locked(cpu))
            return *result;
    }
    if (waits & (pending_semaphore_waits_.bit | pending_psynch_waits_.bit |
            pending_ulock_waits_.bit | pending_timers_.bit)) {
        if (const auto result = deliver_pending_thread_wait_locked(cpu))
            return *result;
    }
    if (!(waits & (pending_selects_.bit | pending_polls_.bit | pending_socket_reads_.bit |
            pending_recvmsgs_.bit | pending_kevents_.bit)))
        return false;
    return deliver_pending_descriptor_wait_locked(cpu);
}

std::optional<bool> CompatibilityKernel::deliver_pending_resource_wait_locked(Cpu& cpu)
{
    if (const auto pending = pending_record_locks_.find(cpu.processor_id());
        pending != pending_record_locks_.end()) {
        const auto acquired = shared_state_->advisory_file_locks->try_set_record_lock(
            pending->second.permanent_file_id, pending->second.owner,
            pending->second.range);
        const auto expired = pending->second.deadline &&
            shared_state_->clock.now() >= *pending->second.deadline;
        if (!acquired && !expired)
            return false;
        if (acquired) {
            output_.write(
                "[vfs] fcntl lock wake pid=" + std::to_string(process_.pid) +
                " fd=" + std::to_string(pending->second.fd) + "\n");
            bsd_success(cpu, 0);
        } else {
            bsd_error(cpu, 60U); // ETIMEDOUT
        }
        pending_record_locks_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_flocks_.find(cpu.processor_id());
        pending != pending_flocks_.end()) {
        if (!shared_state_->advisory_file_locks->try_acquire(
                *pending->second.description, pending->second.kind)) {
            return false;
        }
        output_.write("[vfs] flock wake pid=" + std::to_string(process_.pid) +
                      " fd=" + std::to_string(pending->second.fd) + "\n");
        bsd_success(cpu, 0);
        pending_flocks_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_host_connects_.find(cpu.processor_id());
        pending != pending_host_connects_.end()) {
        const auto host = host_sockets_.find(pending->second.fd);
        if (host == host_sockets_.end()) {
            bsd_error(cpu, ebadf);
        } else {
            if (!host->second->writable())
                return false;
            const auto completed = host->second->finish_connect();
            if (completed.status == HostSocketStatus::WouldBlock)
                return false;
            if (completed.status == HostSocketStatus::Error) {
                bsd_error(cpu, completed.darwin_error);
            } else {
                note_descriptor_topology_changed();
                bsd_success(cpu, 0);
            }
        }
        pending_host_connects_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_host_accepts_.find(cpu.processor_id());
        pending != pending_host_accepts_.end()) {
        if (const auto host = host_sockets_.find(pending->second.fd);
            host != host_sockets_.end() && !socket_defunct(pending->second.fd) &&
            !host->second->readable())
            return false;
        if (!complete_host_accept(cpu, pending->second.fd, pending->second.output))
            return false;
        pending_host_accepts_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (pending_file_ios_.contains(cpu.processor_id()))
        return deliver_pending_file_io(cpu);
    if (pending_aio_suspends_.contains(cpu.processor_id()))
        return deliver_pending_aio_suspend(cpu);
    if (pending_process_images_.contains(cpu.processor_id()))
        return deliver_pending_process_image(cpu);
    if (const auto pending = pending_file_page_faults_.find(cpu.processor_id());
        pending != pending_file_page_faults_.end()) {
        if (!pending->second.read->ready())
            return false;
        cpu.complete_file_page_fault(pending->second);
        pending_file_page_faults_.erase(pending);
        process_.waiting_for_events = false;
        return true;
    }
    if (pending_file_mappings_.contains(cpu.processor_id()))
        return deliver_pending_file_mapping(cpu);
    if (pending_filesystem_dispatches_.contains(cpu.processor_id()))
        return deliver_pending_filesystem_dispatch(cpu);
    if (pending_file_renames_.contains(cpu.processor_id()))
        return deliver_pending_file_rename(cpu);
    if (const auto pending = pending_host_writes_.find(cpu.processor_id());
        pending != pending_host_writes_.end()) {
        const auto options = pending->second.options;
        std::uint32_t error = 0;
        if (!pending->second.socket) {
            error = ebadf;
        } else if (options && options->defunct()) {
            error = darwin::error::broken_pipe;
        } else {
            if (!pending->second.socket->writable())
                return false;
            const auto sent = pending->second.socket->send(
                pending->second.bytes, pending->second.destination);
            if (sent.status == HostSocketStatus::WouldBlock)
                return false;
            if (sent.status == HostSocketStatus::Error) {
                error = sent.darwin_error;
            } else {
                bsd_success(cpu, static_cast<std::uint32_t>(sent.transferred));
                output_.write(
                    "[network] write wake pid=" + std::to_string(process_.pid) +
                    " fd=" + std::to_string(pending->second.fd) +
                    " bytes=" + std::to_string(sent.transferred) + "\n");
            }
        }
        if (error != 0)
            bsd_error(cpu, error);
        pending_host_writes_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        // Release the pending operation before psignal can terminate the
        // process. Its retained socket options survive fd closure/reuse.
        signal_socket_write_error(error, options.get());
        return true;
    }
    if (const auto pending = pending_baseband_writes_.find(cpu.processor_id());
        pending != pending_baseband_writes_.end()) {
        const auto endpoint = baseband_open_description(pending->second.fd);
        if (!endpoint || !endpoint->writable()) {
            bsd_error(cpu, darwin::error::no_such_device_or_address);
            pending_baseband_writes_.erase(pending);
            process_.waiting_for_events = false;
            cpu.clear_halt();
            return true;
        }
        const auto descriptor = virtual_descriptors_.find(pending->second.fd);
        if (descriptor == virtual_descriptors_.end() ||
            descriptor->second != bsd::baseband_device::descriptor_kind) {
            bsd_error(cpu, ebadf);
        } else {
            const auto written = endpoint->write(pending->second.bytes);
            if (written != pending->second.bytes.size()) {
                bsd_error(cpu, darwin::error::io);
            } else {
                bsd_success(cpu, static_cast<std::uint32_t>(written));
                shared_state_->note_io_event_transition();
                output_.write("[baseband] write wake pid=" +
                              std::to_string(process_.pid) +
                              " fd=" + std::to_string(pending->second.fd) +
                              " bytes=" + std::to_string(written) + "\n");
            }
        }
        pending_baseband_writes_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_unix_accepts_.find(cpu.processor_id());
        pending != pending_unix_accepts_.end()) {
        if (!complete_unix_accept(cpu, pending->second.fd,
                pending->second.output)) {
            return false;
        }
        pending_unix_accepts_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    return std::nullopt;
}

std::optional<bool> CompatibilityKernel::deliver_pending_thread_wait_locked(Cpu& cpu)
{
    if (const auto pending = pending_semaphore_waits_.find(cpu.processor_id());
        pending != pending_semaphore_waits_.end()) {
        const auto waiter = std::pair { process_.pid,
            static_cast<std::uint32_t>(cpu.processor_id()) };
        bool awakened = false;
        bool terminated = false;
        bool timed_out = false;
        {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            terminated =
                shared_state_->semaphore_terminations.erase(waiter) != 0;
            awakened = !terminated &&
                       shared_state_->semaphore_wakeups.erase(waiter) != 0;
            timed_out = !terminated && !awakened && pending->second.deadline &&
                        shared_state_->clock.now() >= *pending->second.deadline;
            if (timed_out) {
                if (auto* semaphore = pending_semaphore_state_locked(pending->second)) {
                    std::erase(semaphore->waiters, waiter);
                }
            }
        }
        if (!terminated && !awakened && !timed_out)
            return false;
        if (pending->second.bsd_result) {
            if (terminated)
                bsd_error(cpu, darwin::error::invalid_argument);
            else if (timed_out)
                bsd_error(cpu, 60); // ETIMEDOUT
            else
                bsd_success(cpu, 0);
        } else {
            cpu.registers()[0] = terminated  ? darwin::mach::terminated
                                 : timed_out ? darwin::mach::operation_timed_out
                                             : darwin::mach::success;
        }
        if (mach_transport::flow_for_process(*shared_state_, process_.pid)) {
            output_.line("[perf] semaphore-flow phase=complete pid=" + std::to_string(process_.pid) +
                " cpu=" + std::to_string(cpu.processor_id()) +
                " object=" + std::to_string(pending->second.semaphore) +
                " time-ns=" + std::to_string(mach_transport::flow_timestamp()) +
                " awakened=" + std::to_string(awakened) +
                " timed-out=" + std::to_string(timed_out) + " terminated=" + std::to_string(terminated));
        }
        pending_semaphore_waits_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_psynch_waits_.find(cpu.processor_id());
        pending != pending_psynch_waits_.end()) {
        const DarwinPsynchThread thread { process_.pid,
            static_cast<std::uint32_t>(cpu.processor_id()) };
        const auto result = shared_state_->psynch_runtime->take_result(thread);
        const auto timed_out = !result && pending->second.deadline &&
                               shared_state_->clock.now() >=
                                   *pending->second.deadline;
        if (!result && !timed_out)
            return false;
        if (timed_out) {
            apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(thread));
            bsd_error(cpu, 60U); // ETIMEDOUT
        } else {
            bsd_success(cpu, *result);
        }
        pending_psynch_waits_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_ulock_waits_.find(cpu.processor_id());
        pending != pending_ulock_waits_.end()) {
        const auto timed_out = !pending->second.awakened &&
            pending->second.deadline &&
            shared_state_->clock.now() >= *pending->second.deadline;
        if (!pending->second.awakened && !timed_out)
            return false;
        const auto flags = pending->second.flags;
        const auto remaining = finish_ulock_wait(cpu.processor_id());
        if (timed_out) {
            if ((flags & 0x01000000U) != 0U)
                bsd_success(cpu, 0U - 60U); // ETIMEDOUT, ULF_NO_ERRNO.
            else
                bsd_error(cpu, 60U);
        } else {
            bsd_success(cpu, static_cast<std::uint32_t>(remaining));
        }
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto timer = pending_timers_.find(cpu.processor_id());
        timer != pending_timers_.end()) {
        bool bootstrap_ready = false;
        if (timer->second.bootstrap_retry) {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            const auto generation =
                shared_state_->bootstrap_service_generations.find(
                    timer->second.bootstrap_retry->service_name);
            bootstrap_ready =
                generation !=
                    shared_state_->bootstrap_service_generations.end() &&
                generation->second >
                    timer->second.bootstrap_retry->observed_generation;
        }
        if (shared_state_->clock.now() < timer->second.deadline &&
            !bootstrap_ready) {
            return false;
        }
        const auto pending = timer->second;
        pending_timers_.erase(timer);
        process_.waiting_for_events = false;
        if (bootstrap_ready) {
            output_.write("[timer] bootstrap-retry-ready pid=" +
                          std::to_string(process_.pid) + " service=" +
                          pending.bootstrap_retry->service_name + "\n");
        }
        complete_timer(cpu, pending, darwin::mach::success);
        return true;
    }
    return std::nullopt;
}

bool CompatibilityKernel::deliver_pending_descriptor_wait_locked(Cpu& cpu)
{
    if (const auto pending = pending_selects_.find(cpu.processor_id());
        pending != pending_selects_.end()) {
        std::uint32_t ready_count = 0;
        auto& ready_read_words = select_read_scratch_;
        auto& ready_write_words = select_write_scratch_;
        // The first resize zeroes every word, including on pure timeouts.
        ready_read_words.clear();
        ready_write_words.clear();
        const auto prepare_ready_words = [&] {
            ready_read_words.resize(pending->second.read_words.size());
            ready_write_words.resize(pending->second.write_words.size());
        };
        for (std::size_t word_index = 0;
            word_index < pending->second.read_words.size(); ++word_index) {
            auto requested = pending->second.read_words[word_index] |
                pending->second.write_words[word_index];
            while (requested != 0U) {
                const auto bit = static_cast<std::uint32_t>(
                    std::countr_zero(requested));
                requested &= requested - 1U;
                const auto fd =
                    static_cast<std::uint32_t>(word_index * 32U + bit);
                if (fd >= pending->second.descriptor_count)
                    continue;
                if (!descriptor_valid(fd)) {
                    bsd_error(cpu, ebadf);
                    if (pending->second.temporary_mask)
                        signal_state_.resume(cpu.processor_id());
                    pending_selects_.erase(pending);
                    process_.waiting_for_events = false;
                    cpu.clear_halt();
                    return true;
                }
                if ((pending->second.read_words[word_index] & (1U << bit)) !=
                        0 &&
                    descriptor_readable(fd)) {
                    if (ready_count == 0U)
                        prepare_ready_words();
                    ready_read_words[word_index] |= 1U << bit;
                    ++ready_count;
                }
                if ((pending->second.write_words[word_index] & (1U << bit)) !=
                        0 &&
                    descriptor_writable(fd)) {
                    if (ready_count == 0U)
                        prepare_ready_words();
                    ready_write_words[word_index] |= 1U << bit;
                    ++ready_count;
                }
            }
        }
        if (ready_count == 0 && (!pending->second.deadline ||
                shared_state_->clock.now() < *pending->second.deadline))
            return false;
        // A pure timeout still copies all-zero fd sets through the original path.
        prepare_ready_words();
        bool copied = true;
        for (std::size_t index = 0; index < ready_read_words.size(); ++index) {
            if (pending->second.read_address != 0) {
                copied =
                    copied &&
                    memory_.write32(pending->second.read_address +
                                        static_cast<std::uint32_t>(index * 4U),
                        ready_read_words[index]);
            }
            if (pending->second.write_address != 0) {
                copied =
                    copied &&
                    memory_.write32(pending->second.write_address +
                                        static_cast<std::uint32_t>(index * 4U),
                        ready_write_words[index]);
            }
            if (pending->second.exception_address != 0) {
                copied =
                    copied &&
                    memory_.write32(pending->second.exception_address +
                                        static_cast<std::uint32_t>(index * 4U),
                        0);
            }
        }
        if (copied)
            bsd_success(cpu, ready_count);
        else
            bsd_error(cpu, efault);
        if (pending->second.temporary_mask)
            signal_state_.resume(cpu.processor_id());
        pending_selects_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_polls_.find(cpu.processor_id());
        pending != pending_polls_.end()) {
        std::uint32_t ready_count = 0;
        auto& revents = poll_revents_scratch_;
        revents.resize(pending->second.entries.size());
        for (std::size_t index = 0; index < pending->second.entries.size();
            ++index) {
            revents[index] =
                descriptor_poll_revents(pending->second.entries[index].fd,
                    pending->second.entries[index].events);
            if (revents[index] != 0)
                ++ready_count;
        }
        if (ready_count == 0 && (!pending->second.deadline ||
                shared_state_->clock.now() < *pending->second.deadline))
            return false;
        bool copied = true;
        for (std::size_t index = 0; index < revents.size(); ++index) {
            copied = copied &&
                     memory_.write16(pending->second.address +
                                         static_cast<std::uint32_t>(
                                             index * darwin::poll::pollfd_size +
                                             darwin::poll::revents_offset),
                         revents[index]);
        }
        if (copied)
            bsd_success(cpu, ready_count);
        else
            bsd_error(cpu, efault);
        pending_polls_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_socket_reads_.find(cpu.processor_id());
        pending != pending_socket_reads_.end()) {
        if (pending->second.fsevent_read) {
            if (!read_fsevents(cpu, pending->second.fsevent_read,
                    pending->second.address, pending->second.size,
                    pending->second.vectors))
                return false;
            pending_socket_reads_.erase(pending);
            process_.waiting_for_events = false;
            cpu.clear_halt();
            return true;
        }
        if (const auto descriptor =
                virtual_descriptors_.find(pending->second.fd);
            descriptor != virtual_descriptors_.end() &&
            descriptor->second == bsd::offline_serial_device::descriptor_kind) {
            if (auto bytes = shared_state_->offline_serial->read(pending->second.size);
                !bytes.empty()) {
                if (!GuestReadBuffer {pending->second.address, pending->second.vectors}.copy(memory_, bytes)) {
                    bsd_error(cpu, efault);
                } else {
                    bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
                }
                pending_socket_reads_.erase(pending);
                process_.waiting_for_events = false;
                cpu.clear_halt();
                return true;
            }
            if (!pending->second.deadline ||
                shared_state_->clock.now() < *pending->second.deadline) {
                return false;
            }
            bsd_success(cpu, 0);
            pending_socket_reads_.erase(pending);
            process_.waiting_for_events = false;
            cpu.clear_halt();
            return true;
        }
        if (const auto host = host_sockets_.find(pending->second.fd);
            host != host_sockets_.end() && !socket_defunct(pending->second.fd) &&
            !host->second->readable())
            return false;
        if (!receive_socket_bytes(cpu, pending->second.fd,
                pending->second.address, pending->second.size,
                pending->second.source, pending->second.vectors,
                pending->second.peek)) {
            return false;
        }
        pending_socket_reads_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    if (const auto pending = pending_recvmsgs_.find(cpu.processor_id());
        pending != pending_recvmsgs_.end()) {
        if (const auto host = host_sockets_.find(pending->second.fd);
            host != host_sockets_.end() && !socket_defunct(pending->second.fd) &&
            !host->second->readable())
            return false;
        if (!receive_socket_message(
                cpu, pending->second.fd, pending->second.message)) {
            return false;
        }
        pending_recvmsgs_.erase(pending);
        process_.waiting_for_events = false;
        cpu.clear_halt();
        return true;
    }
    return deliver_pending_kevent_locked(cpu);
}

bool CompatibilityKernel::deliver_pending_kevent_locked(Cpu& cpu)
{
    const auto processor = cpu.processor_id();
    const auto pending_kevent = pending_kevents_.find(processor);
    if (pending_kevent == pending_kevents_.end())
        return false;
    const auto& wait = pending_kevent->second;
    const auto queue = find_descriptor(kqueues_, wait.queue_fd);
    std::optional<std::uint64_t> now;
    const auto ready = collect_ready_kevents(processor, queue, wait.event_address,
        wait.event_count, wait.format, true, nullptr, nullptr, std::nullopt, &now);
    if (!ready) {
        bsd_error(cpu, queue == kqueues_.end() ? ebadf : efault);
    } else if (*ready != 0) {
        bsd_success(cpu, *ready);
    } else if (wait.deadline &&
        ((now && *now >= *wait.deadline) || shared_state_->clock.now() >= *wait.deadline)) {
        bsd_success(cpu, 0);
    } else {
        return false;
    }
    pending_kevents_.erase(pending_kevent);
    process_.waiting_for_events = false;
    cpu.clear_halt();
    return true;
}

std::string CompatibilityKernel::wait_reason(std::size_t processor) const
{
    if (const auto sequence = userland_hle_.pending_call_sequence(processor))
        return "graphics-hle(sequence=" + std::to_string(*sequence) + ")";
    if (const auto pending = pending_file_ios_.find(processor); pending != pending_file_ios_.end())
        return "file-io(fd=" + std::to_string(pending->second->descriptor) + ")";
    if (pending_aio_suspends_.contains(processor))
        return "aio_suspend";
    if (pending_file_renames_.contains(processor))
        return "rename";
    if (pending_filesystem_dispatches_.contains(processor))
        return "filesystem namespace";
    if (pending_process_images_.contains(processor))
        return "process-image";
    if (const auto pending = pending_file_page_faults_.find(processor);
        pending != pending_file_page_faults_.end())
        return "file-page(address=" + std::to_string(pending->second.address) + ")";
    if (const auto pending = pending_file_mappings_.find(processor);
        pending != pending_file_mappings_.end()) {
        return "mmap(fd=" + std::to_string(pending->second.arguments[4]) + ")";
    }
    if (const auto pending = pending_flocks_.find(processor);
        pending != pending_flocks_.end()) {
        return "flock(fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (const auto pending = pending_record_locks_.find(processor);
        pending != pending_record_locks_.end()) {
        const auto& wait = pending->second;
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
    if (const auto pending = pending_host_connects_.find(processor);
        pending != pending_host_connects_.end()) {
        return "connect(fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (const auto pending = pending_host_accepts_.find(processor);
        pending != pending_host_accepts_.end()) {
        return "accept(fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (const auto pending = pending_host_writes_.find(processor);
        pending != pending_host_writes_.end()) {
        return "write(fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (const auto pending = pending_baseband_writes_.find(processor);
        pending != pending_baseband_writes_.end()) {
        return "write(baseband fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (const auto pending = pending_unix_accepts_.find(processor);
        pending != pending_unix_accepts_.end()) {
        return "accept(fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (pending_signal_suspends_.contains(processor))
        return "sigsuspend";
    if (pending_signal_waits_.contains(processor))
        return "sigwait";
    if (const auto pending = pending_semaphore_waits_.find(processor);
        pending != pending_semaphore_waits_.end()) {
        return "semaphore(port=" + std::to_string(pending->second.semaphore) +
               ")";
    }
    if (const auto pending = pending_psynch_waits_.find(processor);
        pending != pending_psynch_waits_.end()) {
        const auto kind = [&] {
            switch (pending->second.kind) {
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
               std::to_string(pending->second.address) + ")";
    }
    if (const auto pending = pending_ulock_waits_.find(processor);
        pending != pending_ulock_waits_.end()) {
        return "ulock(address=" + std::to_string(pending->second.address) + ")";
    }
    if (const auto timer = pending_timers_.find(processor);
        timer != pending_timers_.end()) {
        const auto operation = [&] {
            switch (timer->second.kind) {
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
               "(deadline=" + std::to_string(timer->second.deadline) + ")";
    }
    if (const auto pending = pending_selects_.find(processor);
        pending != pending_selects_.end()) {
        return "select(nfds=" +
               std::to_string(pending->second.descriptor_count) + ")";
    }
    if (const auto pending = pending_polls_.find(processor);
        pending != pending_polls_.end()) {
        return "poll(nfds=" + std::to_string(pending->second.entries.size()) +
               ")";
    }
    if (const auto pending = pending_recvmsgs_.find(processor);
        pending != pending_recvmsgs_.end()) {
        return "recvmsg(fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (const auto pending = pending_socket_reads_.find(processor);
        pending != pending_socket_reads_.end()) {
        return "read(fd=" + std::to_string(pending->second.fd) + ")";
    }
    if (const auto pending = pending_kevents_.find(processor);
        pending != pending_kevents_.end()) {
        const auto queue = kqueues_.find(pending->second.queue_fd);
        const auto registrations =
            queue == kqueues_.end() ? 0U : queue->second.size();
        std::string reason = "kevent(fd=" + std::to_string(pending->second.queue_fd) +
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
                    for (const auto member : members->second)
                        reason += std::to_string(member) + "/";
                }
            }
        }
        for (const auto& named : shared_state_->mach_namespaces.entries(process_.pid)) {
            const auto messages = shared_state_->mach_queues.find(named.entry.object);
            if (messages == shared_state_->mach_queues.end() || messages->second.empty())
                continue;
            reason += ";queued-name=" + std::to_string(named.name) +
                ",object=" + std::to_string(named.entry.object) +
                ",rights=" + std::to_string(named.entry.type) +
                ",depth=" + std::to_string(messages->second.size());
        }
        return reason + ")";
    }
    if (const auto send = pending_mach_sends_.find(processor); send != pending_mach_sends_.end())
        return std::string { "mach_msg_send(object=" } + std::to_string(send->second.ticket->destination) + ")";
    if (const auto pending = pending_mach_receives_.find(processor);
        pending != pending_mach_receives_.end()) {
        std::string reason =
            "mach_msg(port=" + std::to_string(pending->second.receive_name);
        const std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (const auto object = shared_state_->mach_namespaces.resolve(
                process_.pid, pending->second.receive_name)) {
            reason += ",object=" + std::to_string(*object);
            if (const auto members =
                    shared_state_->mach_port_sets.find(*object);
                members != shared_state_->mach_port_sets.end()) {
                reason += ",members=" + std::to_string(members->second.size());
                for (const auto member : members->second)
                    reason += "/" + std::to_string(member);
            }
        }
        return reason + ")";
    }
    if (const auto pending = pending_waits_.find(processor);
        pending != pending_waits_.end()) {
        return "wait4(target=" + std::to_string(pending->second.target_pid) +
               ")";
    }
    return process_.waiting_for_events ? "generic-event" : "none";
}

std::optional<std::uint64_t> CompatibilityKernel::next_timer_deadline() const
{
    return timer_deadline_snapshot().deadline;
}

void CompatibilityKernel::note_timer_deadline_transition(bool poll) noexcept
{
    if (poll)
        invalidate_event_poll();
    local_timer_deadline_cache_valid_ = false;
}

void CompatibilityKernel::note_local_device_timer_transition() noexcept
{
    ++local_device_timer_state_generation_;
    local_timer_deadline_cache_valid_ = false;
    invalidate_event_poll();
    shared_state_->note_local_device_timer_transition();
}

CompatibilityKernel::LocalDeviceTimerDeadlines
CompatibilityKernel::local_device_timer_deadlines() const
{
    if (local_device_timer_generation_ != local_device_timer_state_generation_) {
        local_device_timer_deadlines_ = {
            core_audio_hle_.next_io_proc_deadline(),
            kernel_bsd::interval_timer::next_deadline(*shared_state_, process_.pid)
        };
        local_device_timer_generation_ = local_device_timer_state_generation_;
    }
    return local_device_timer_deadlines_;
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
    auto deadline = local_timer_deadline_locked();
    if (const auto hid = pending_hid_sample_deadline(); hid && (!deadline || *hid < *deadline))
        deadline = hid;
    if (shared.deadline && (!deadline || *shared.deadline < *deadline))
        deadline = shared.deadline;
    return TimerDeadlineSnapshot { shared.generation, deadline };
}

std::optional<std::uint64_t> CompatibilityKernel::local_timer_deadline_locked() const
{
    const auto consider = [](std::optional<std::uint64_t>& deadline,
                              std::optional<std::uint64_t> candidate) {
        if (candidate && (!deadline || *candidate < *deadline))
            deadline = candidate;
    };

    if (!local_timer_deadline_cache_valid_) {
        std::optional<std::uint64_t> local_deadline;
        pending_io_processors_.visit([&](std::size_t processor) {
            consider(local_deadline, wait_deadline_locked(processor, wait_mask(processor)).deadline);
        });
        if (!scheduled_wifi_driver_events_.empty())
            consider(local_deadline, scheduled_wifi_driver_events_.begin()->first);
        consider(local_deadline, pending_mach_receives_.next_deadline());
        const auto device_deadlines = local_device_timer_deadlines();
        consider(local_deadline, device_deadlines.audio);
        consider(local_deadline, device_deadlines.interval);
        local_timer_deadline_cache_ = local_deadline;
        local_timer_deadline_cache_valid_ = true;
    }

    auto deadline = local_timer_deadline_cache_;
    consider(deadline, workqueue_kevent_deadline());
    return deadline;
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
                    shared_state_->fsevents.next_deadline());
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
    const auto deadline = shared_state_->next_display_vsync_deadline_ns.load(std::memory_order_acquire);
    return deadline == UINT64_MAX ? std::nullopt : std::optional { deadline };
}

void CompatibilityKernel::set_panel_cadence(
    std::uint64_t period, std::uint64_t anchor)
{
    if (period < 16'000'000 || period > 17'200'000)
        return;
    auto& state = *shared_state_;
    {
        std::lock_guard lock { state.mach_mutex };
        const auto now = state.clock.now();
        // A scheduled edge is immutable, even across a period change. All
        // registrations share that edge. Only subsequent intervals change.
        const bool active = !state.iokit_display_vsync_deadlines.empty();
        if (active && period != state.display_period_ns)
            kernel_iokit::display::deliver_due_vsync_locked(state, now, display_content_owner_process_id());
        // An unchanged period can still drift against the physical display.
        // Expiring the sample stops phase correction without moving a pulse.
        state.panel_phase = anchor ? std::optional { anchor % period } : std::nullopt;
        if (active && period == state.display_period_ns)
            return;
        // Selector-off can be transient. Keep even a disabled client's
        // pending future edge, so rapid re-enable cannot get a second pulse.
        state.display_anchor_ns = anchor % period;
        for (const auto& [object, registration] : state.iokit_display_vsync) {
            if (registration.next_deadline && *registration.next_deadline > now) {
                state.display_anchor_ns = *registration.next_deadline;
                break;
            }
        }
        state.display_period_ns = period;
    }
    display_state_->set_nominal_period(std::chrono::nanoseconds { period });
}

void CompatibilityKernel::advance_absolute_time(std::uint64_t deadline)
{
    shared_state_->clock.advance_to(deadline);
    if (const auto shared_deadline = shared_timer_deadline_snapshot().deadline;
        shared_deadline && *shared_deadline <= deadline) {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        mach_timer::deliver_due_locked(*shared_state_, deadline, output_);
        deliver_due_clock_alarms_locked(*shared_state_, deadline);
        kernel_iokit::display::deliver_due_vsync_locked(
            *shared_state_, deadline, shared_state_->iokit_display_vsync_deadlines.empty() ||
                shared_state_->iokit_display_vsync_deadlines.begin()->first > deadline
                ? 0U : display_content_owner_process_id());
    }
    service_time_dependent_devices(deadline);
}

void CompatibilityKernel::service_time_dependent_devices(std::uint64_t deadline)
{
    const auto shared_deadline = shared_timer_deadline_snapshot().deadline;
    if (shared_deadline && *shared_deadline <= deadline)
        service_shared_devices(deadline);

    const auto device_deadlines = local_device_timer_deadlines();
    // Interval signals and audio callbacks can mutate live thread state.
    if (device_quiesce_ && ((device_deadlines.interval && *device_deadlines.interval <= deadline) ||
            (device_deadlines.audio && *device_deadlines.audio <= deadline)))
        device_quiesce_(process_.pid);
    if (device_deadlines.interval && *device_deadlines.interval <= deadline &&
        kernel_bsd::interval_timer::service_due(
            *shared_state_, process_.pid, deadline)) {
        static_cast<void>(
            deliver_signal(kernel_bsd::interval_timer::expiration_signal));
        note_local_device_timer_transition();
        note_timer_deadline_transition();
    }
    if (device_deadlines.audio && *device_deadlines.audio <= deadline) {
        schedule_due_audio_io(deadline);
        // Taking a due callback can also stop an invalid registration.
        note_local_device_timer_transition();
        note_timer_deadline_transition();
    }
}

void CompatibilityKernel::service_shared_devices(std::uint64_t deadline)
{
    if (shared_state_->fsevents.service(deadline))
        shared_state_->note_kernel_event_transition();
    std::optional<std::vector<std::uint32_t>> console_pixels;
    // The display orientation resolver takes mach_mutex under the display
    // lock, so sample the guest scanout sequence before taking mach_mutex.
    const auto scanout = display_state_->presented_frames();
    std::optional<PanelBacklight::Update> backlight;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        const auto backlight_deadline =
            shared_state_->panel_backlight.next_deadline();
        if (backlight_deadline && *backlight_deadline <= deadline) {
            backlight = shared_state_->panel_backlight.advance(deadline,
                shared_state_->display_period_ns,
                display_state_->submitted_backlight_level(), scanout);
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
    if (backlight)
        display_state_->set_backlight_level(backlight->level, backlight->defer_refresh);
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
            *shared_state_, deadline, shared_state_->iokit_display_vsync_deadlines.empty() ||
                shared_state_->iokit_display_vsync_deadlines.begin()->first > deadline
                ? 0U : display_content_owner_process_id());
    }
    if (device_quiesce_) {
        const auto due = [&] {
            std::lock_guard lock { shared_state_->mach_mutex };
            return kernel_iokit::camera::next_capture_deadline_locked(*shared_state_);
        }();
        if (due && *due <= deadline)
            device_quiesce_(process_.pid);
    }
    kernel_iokit::camera::service_due_captures(
        *shared_state_, process_.pid, memory_, *surface_store_, deadline);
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
    // As with a firmware HAL's real-time I/O thread, the emulated device must
    // be able to start a buffer and complete its render RPC within one period.
    // The audio client may already receive real-time priority from the guest.
    if (thread_policy_handler_ && callback->period_nanoseconds >= 50'000U) {
        const auto period = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(callback->period_nanoseconds,
                std::numeric_limits<std::uint32_t>::max()));
        const auto computation = std::clamp(period / 4U, 50'000U, 50'000'000U);
        const std::array<std::uint32_t, 4> policy { period, computation,
            period, 1U };
        if (!thread_policy_handler_(process_.pid,
                static_cast<std::uint32_t>(*processor),
                darwin::mach::thread_policy::time_constraint_policy, policy)) {
            output_.write("[coreaudio-device] io-proc realtime policy failed pid=" +
                          std::to_string(process_.pid) + "\n");
        }
    }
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
    if (!inherit_fork_state)
        userland_hle_.inherit_prepared_cache(parent.userland_hle_);
    // The child constructor already bound these services and HLE clients.
    // Retain the independent-root entry path for callers joining a boot here.
    if (shared_state_ != parent.shared_state_) {
        shared_state_ = parent.shared_state_;
        thread_identities_ = {};
        entry_routes_ = parent.entry_routes_;
        hfs_metadata_ = parent.hfs_metadata_;
        memory_.share_file_page_cache(parent.memory_);
        display_state_ = parent.display_state_;
        presentation_tracker_ = parent.presentation_tracker_;
        scene_coordinator_ = parent.scene_coordinator_;
        wifi_state_ = parent.wifi_state_;
        audio_service_ = parent.audio_service_;
        ringer_switch_state_ = parent.ringer_switch_state_;
        core_audio_hle_.set_service(audio_service_);
        core_audio_hle_.set_output_gain(shared_state_->audio_output_gain);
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
    }
    shared_timer_deadline_snapshot_.reset();
    // Fork's CoreSurfaceHle::inherit_state copies the registry and backing
    // references together. Spawn only needs the global transport namespace.
    if (!inherit_fork_state)
        surface_store_->share_registry(*parent.surface_store_);
    if (inherit_fork_state)
        darwin_notify_state_hle_.inherit_state(parent.darwin_notify_state_hle_);
    pthread_runtime_.inherit_from(parent.pthread_runtime_, inherit_fork_state);
    configure_darwin_notify_state();
    if (inherit_fork_state) {
        userland_hle_.inherit_mappings(parent.userland_hle_);
        // MBX and CoreSurface use the same SurfaceStore. Inherit the local
        // handles before copying its backing maps and reference counts once.
        mbx2d_hle_.inherit_client_state(parent.mbx2d_hle_, memory_);
        core_surface_hle_.inherit_state(parent.core_surface_hle_);
        opengles_hle_.inherit_state(
            parent.opengles_hle_, parent.process_.pid, child_pid,
            parent_processor, memory_);
        mobile_framebuffer_hle_.inherit_state(parent.mobile_framebuffer_hle_);
    }
    guest_working_directory_ = parent.working_directory(parent_processor);
    thread_working_directories_.clear();
    if (inherit_fork_state) {
        process_image_ = parent.process_image_;
        system_ui_process_ = parent.system_ui_process_;
    }
    process_ = parent.process_;
    process_.membership = std::make_shared<ProcessMembership>(*parent.process_.membership);
    process_.execution_policy = std::make_shared<ProcessExecutionPolicy>();
    const auto& inherited_policy = *parent.process_.execution_policy;
    auto inherited_type = inherited_policy.type();
    if (inherit_fork_state && inherited_type == DarwinProcessType::AdaptiveDaemon)
        inherited_type = inherited_policy.importance()->boosted()
            ? DarwinProcessType::InteractiveDaemon : DarwinProcessType::BackgroundDaemon;
    process_.execution_policy->set_spawn_policy(
        inherited_type, inherited_policy.qos_policy().clamp, shared_state_->darwin_version);
    process_.execution_policy->importance()->inherit_traits_from(
        *inherited_policy.importance());
    process_.parent_pid = parent.process_.pid;
    process_.pid = child_pid;
    process_.exited = false;
    process_.waiting_for_events = false;
    process_.exit_status = 0;
    process_.termination_signal = 0;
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
    fsevent_descriptors_ = parent.fsevent_descriptors_;
    nexus_controllers_ = parent.nexus_controllers_;
    posix_semaphore_descriptors_ = parent.posix_semaphore_descriptors_;
    baseband_open_descriptions_ = parent.baseband_open_descriptions_;
    wifi_driver_event_streams_ = parent.wifi_driver_event_streams_;
    bluetooth_reset_open_descriptions_ = parent.bluetooth_reset_open_descriptions_;
    bpf_descriptors_ = parent.bpf_descriptors_;
    host_sockets_ = parent.host_sockets_;
    ++host_sockets_generation_;
    virtual_udp_sockets_ = parent.virtual_udp_sockets_;
    isolated_stream_sockets_ = parent.isolated_stream_sockets_;
    kernel_control_endpoints_ = parent.kernel_control_endpoints_;
    host_network_policy_ = parent.host_network_policy_;
    bound_socket_names_ = parent.bound_socket_names_;
    listening_sockets_ = parent.listening_sockets_;
    unix_listener_states_ = parent.unix_listener_states_;
    socket_options_ = parent.socket_options_;
    duplicated_descriptors_ = parent.duplicated_descriptors_;
    system_event_sockets_ = parent.system_event_sockets_;
    route_socket_states_ = parent.route_socket_states_;
    socket_pair_endpoints_ = parent.socket_pair_endpoints_;
    if (inherit_fork_state) {
        vm_purgable_states_ = parent.vm_purgable_states_;
    }
    // A fresh spawn address space still inherits signal state; explicit
    // spawn attributes override it after exec has reset caught handlers.
    signal_actions_ = parent.signal_actions_;
    caught_signals_ = parent.caught_signals_;
    signal_state_.reset(0, parent.signal_state_.inherited_mask(parent_processor));
    // Never clone the parent's process-private workqueue and its knotes.
    // Ordinary descriptors remain independent, including their EV_CLEAR state.
    kqueues_.clear();
    reset_workqueue_entry();
    for (const auto& entry : parent.kqueues_) {
        if (entry.first != darwin::kqueue::workqueue_descriptor)
            kqueues_.emplace(entry);
    }
    // Descriptors with FD_CLOFORK close in the child. Other guarded
    // descriptors inherit their guard along with the descriptor.
    descriptor_guards_ = parent.descriptor_guards_;
    boost::container::small_vector<std::uint32_t, 4> close_on_fork_descriptors;
    for (const auto& [fd, flags] : descriptor_flags_) {
        if ((flags & DarwinFileGuard::descriptor_close_on_fork) != 0U)
            close_on_fork_descriptors.push_back(fd);
    }
    for (const auto fd : close_on_fork_descriptors)
        static_cast<void>(release_file_descriptor(fd));
    random_state_ = parent.random_state_ ^ child_pid;
    thread_ports_.erase(thread_ports_.upper_bound(0), thread_ports_.end());
    thread_ports_.insert_or_assign(0, process_.thread_port);
    alternate_signal_stacks_.clear();
    // Publish the namespace and the matching process record together.
    std::unique_lock process_lock { shared_state_->mach_mutex };
    if (!mach_task_identity::inherit_child(
            *shared_state_, parent.process_, process_, true)) {
        throw std::runtime_error { "failed to inherit child Mach task identity" };
    }
    const auto parent_record =
        shared_state_->processes.find(parent.process_.pid);
    auto child_record = parent_record != shared_state_->processes.end()
                            ? parent_record->second
                            : KernelSharedState::ProcessRecord { };
    child_record.poll_signal.reset();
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
    child_record.child_wait_generation = 0;
    child_record.voluntary_context_switches = 0;
    child_record.children_resource_usage = { };
    child_record.exit_resource_usage = { };
    child_record.incarnation = shared_state_->next_process_incarnation++;
    child_record.parent_incarnation = parent_record != shared_state_->processes.end()
        ? parent_record->second.incarnation : shared_state_->processes[parent.process_.pid].incarnation;
    child_record.start_wall_nanoseconds = shared_state_->clock.wall_time();
    child_record.audit_identity_version = shared_state_->next_audit_identity_version++;
    if (child_record.incarnation == 0U)
        child_record.incarnation = shared_state_->next_process_incarnation++;
    if (child_record.command.empty())
        child_record.command = "unknown";
    userland_hle_.set_process_incarnation(child_record.incarnation);
    shared_state_->processes.insert_or_assign(child_pid, std::move(child_record));
    process_lock.unlock();
    if (parent.poll_gate_.attached())
        shared_state_->note_process_event_transition();
    if (shared_state_->sandbox_extensions)
        shared_state_->sandbox_extensions->fork_process(parent.process_.pid, child_pid);
}

bool CompatibilityKernel::can_batch_svc(const Cpu& cpu) const
{
    return cpu.accepts_svc_offers() && can_continue_thread(cpu);
}

bool CompatibilityKernel::can_continue_thread(const Cpu& cpu, bool check_io) const
{
    const auto processor = cpu.processor_id();
    // Leave one full runner watchdog interval before a periodic PC sample.
    // An enabled sampler need not exclude the entire one-second period.
    constexpr std::chrono::nanoseconds watchdog = execution::NativeDispatch::max_watchdog;
    return !signal_state_.ready(processor) &&
        pending_thread_aborts_.empty() && (!check_io || !shared_state_->file_io.owns_concurrent(process_.pid)) &&
        !userland_hle_.has_deferred_guest_calls() &&
        (!shared_state_->microstackshots.sample_due_within(
             shared_state_->clock.last_sampled_now(), 2 * watchdog.count()) ||
            !shared_state_->microstackshots.sample_due_within(shared_state_->clock.now(), watchdog.count()));
}

std::uint32_t CompatibilityKernel::cached_thread_object_locked(std::size_t slot) const
{
    // Only the owner or the serialized task entry can update this cache.
    // A concurrent slot mutation publishes its generation after rebinding.
    auto& identity = thread_identities_[slot % thread_identities_.size()];
    const auto generation = shared_state_->task_thread_port_objects.thread_objects_generation.load(
        std::memory_order_acquire);
    if (identity.generation != generation || identity.task != process_.pid || identity.slot != slot)
        identity = { generation, slot, process_.pid, thread_object_for_processor(slot).value_or(0) };
    return identity.object;
}

void CompatibilityKernel::prepare_thread_entry(const Cpu& cpu, execution::KernelEntry& entry)
{
    const TaskEntryLock task_lock { mutex_ };
    prepare_thread_entry_locked(cpu, entry);
}

// Immediate dispatch already owns the task lock. Only immutable values
// may escape the transaction into the runner's view.
void CompatibilityKernel::prepare_thread_entry_locked(const Cpu& cpu,
    execution::KernelEntry& entry) const
{
    entry.view.reset();
    entry.file_service_only = false;
    if (cpu.guest_debugging_enabled() || performance_counters().cpu_source_diagnostics_enabled() ||
        !can_continue_thread(cpu, false))
        return;
    if (shared_state_->file_io.owns_concurrent(process_.pid)) {
        entry.file_service_only = !pending_file_ios_.contains(cpu.processor_id()) &&
            !pending_filesystem_dispatches_.contains(cpu.processor_id());
        return;
    }
    auto& view = entry.view.emplace(kernel_bsd::identity_view(process_));
    view.kdebug_disabled = entry_routes_.kdebug;
    if (entry_routes_.thread_self_id)
        view.thread_self_id = cached_thread_object_locked(cpu.processor_id());
    if (entry_routes_.signal_mask) {
        view.has_signal_mask = ILEMU_THREAD_SIGNAL_MASK;
        if (entry_routes_.cancel_query)
            view.has_signal_mask |= ILEMU_THREAD_CANCEL_QUERY;
        if (entry_routes_.downgrade_stub)
            view.has_signal_mask |= ILEMU_THREAD_RW_DOWNGRADE_STUB;
        if (entry_routes_.upgrade_stub)
            view.has_signal_mask |= ILEMU_THREAD_RW_UPGRADE_STUB;
    }
    view.signal_mask = signal_state_.mask(cpu.processor_id());
    // A clock advanced beyond host time must keep its monotonic floor.
    // Only cache the translation once the host has caught up with it.
    const auto& clock = shared_state_->clock;
    const auto origin = clock.counter_origin();
    if (!origin || origin->host_ns < origin->value_ns)
        return;
    if (origin->host_ns > clock.last_verified_host_ns() &&
        origin->host_ns > clock.sample_host_ns())
        return;
    view.boot_host_ns = origin->host_ns - origin->value_ns;
    // boot_time reads the calendar offset directly. The runner saturates
    // the sum. A clamped negative offset still needs the owner.
    const auto offset = clock.boot_time();
    if (offset || clock.wall_time_origin()) {
        view.register_timeofday = shared_state_->darwin_version < DarwinGeneration::Ios10
            ? ILEMU_TIMEOFDAY_REGISTERS : ILEMU_TIMEOFDAY_COPYOUT;
        view.wall_offset_ns = offset;
    }
}

void CompatibilityKernel::charge_thread_entry(execution::KernelEntry& entry)
{
    if (entry.unix_calls != entry.charged) {
        task_syscalls_->record_unix(entry.unix_calls - entry.charged);
        entry.charged = entry.unix_calls;
    }
}

bool CompatibilityKernel::can_dispatch_parallel(const Cpu& cpu) const
{
    return !process_.exited && can_continue_thread(cpu) &&
        !hid_event_system_hle_.has_pending_or_consumer(process_.pid, cpu.processor_id());
}

bool CompatibilityKernel::try_parallel_jit_svc(Cpu& cpu, std::uint32_t immediate,
    std::optional<XnuThreadQosPolicy> requested_qos)
{
    if (FilePageFaultScope::suspended())
        return false;
    // Pure HLE has its own ARM/Thumb immediates. A deferred guest call on
    // 0x80 must reach serial dispatch before any ordinary syscall.
    if (immediate != 0x80U) {
        const TaskEntryLock task_lock { mutex_, std::try_to_lock };
        if (!task_lock.owns_lock() || !can_dispatch_parallel(cpu) ||
            !userland_hle_.try_dispatch_parallel(cpu, process_.pid, immediate))
            return false;
    } else if (!try_thread_dispatch(cpu, immediate, requested_qos, false)) {
        return false;
    }
    if (FilePageFaultScope::suspended())
        return false;
    performance_counters().record_parallel_fast_svc();
    return true;
}

// Inline handlers must never lease a VM, fault in pages, wait for a guest object,
// or invoke a scheduler or lifetime callback. A native worker may end its
// own slice by returning to the idle pool. The coordinator
// pins the task and Cpu until the channel returns. Lock order is task, then
// mach_mutex or filesystem_mutex. No lock is held while running guest code.
bool CompatibilityKernel::try_thread_dispatch(Cpu& cpu, std::uint32_t immediate,
    std::optional<XnuThreadQosPolicy> requested_qos, bool allow_vm_mutations,
    const std::atomic_bool* policy_changed)
{
    if (immediate != 0x80U)
        return false;
    const auto number = cpu.registers()[12]; // Workqueue reuse can replace the entire frame.
    const bool handled = dispatch_on_lane(cpu, number, requested_qos, allow_vm_mutations, policy_changed);
    if (allow_vm_mutations)
        execution::native_traps.record_lane(number, handled);
    return handled;
}

bool CompatibilityKernel::dispatch_on_lane(Cpu& cpu, std::uint32_t number,
    std::optional<XnuThreadQosPolicy> requested_qos, bool allow_vm_mutations,
    const std::atomic_bool* policy_changed)
{
    auto* lane_entry = execution::KernelEntryScope::current();
    const auto charge_mach = [&] {
        if (lane_entry)
            charge_thread_entry(*lane_entry);
        task_syscalls_->record_mach();
    };
    const bool concurrent_io = lane_entry && lane_entry->file_service_only;
    // Preserve cheap rejection of unsupported native entries. The JIT must
    // validate continuation under the same lock as the successful operation.
    std::optional<TaskEntryLock> task_lock;
    const auto enter_task = [&] {
        // Native fallback needs a coordinator round trip. Give a sibling
        // finishing a short SVC a few more relax instructions, without
        // waiting on the mutex or changing JIT entry behavior.
        const bool backoff = allow_vm_mutations && (number == 336U ||
            number == 0U - 31U || number == 0U - 32U);
        task_lock.emplace(mutex_, std::try_to_lock, allow_vm_mutations ? 16U : 3U, backoff);
        if (!task_lock->owns_lock())
            return false;
        // A peer's outstanding I/O suppresses runner shortcuts. Revalidate
        // the caller before any independent operation in this restricted view.
        if (concurrent_io && (process_.exited || !can_continue_thread(cpu, false) ||
                pending_file_ios_.contains(cpu.processor_id()) ||
                pending_filesystem_dispatches_.contains(cpu.processor_id())))
            return false;
        return allow_vm_mutations || can_dispatch_parallel(cpu);
    };
    // All inline copyouts require private data pages, even on native entries.
    const auto data_output = [&](std::uint32_t address, std::uint32_t size) {
        return memory_.writable_private_data_range(address, size);
    };
    if (!number) {
        // syscall(0) shifts six register arguments. Workqueue reuse
        // replaces the frame with r12 already zero, as in the outer call.
        auto& r = cpu.registers();
        const auto inner = r[0];
        switch (inner) {
        case 3: case 4: case 5: case 6: case 10: case 20: case 24: case 25: case 33:
        case 39: case 43: case 47: case 52: case 58: case 73: case 92: case 116:
        case 153: case 157: case 158: case 169: case 170: case 188: case 189: case 190: case 199:
        case 202: case 220: case 274: case 301: case 302: case 303: case 304: case 305:
        case 327: case 333: case 334: case 336: case 349:
        case 338: case 339: case 340: case 341: case 342: case 343: case 344:
        case 345: case 346: case 355: case 362: case 363: case 367: case 368: case 369: case 372:
        case 374: case 396: case 397: case 398: case 399: case 406: case 414:
        case 417: case 470: case 478: case 483: case 486: case 500: case 515: case 516:
        case CredentialGroups::get_syscall: case darwin::syscall::get_priority:
        case darwin::syscall::get_resource_usage: case darwin::syscall::get_resource_limit:
        case darwin::syscall::get_thread_identity: case darwin::syscall::kdebug_trace:
        case darwin::syscall::get_descriptor_table_size: case darwin::syscall::poll:
            break;
        default:
            return false;
        }
        if (!shared_state_->bsd_dispatch_table.has_direct_handler(number))
            return false;
        const auto saved = r;
        const auto cpsr = cpu.cpsr();
        std::copy_n(saved.begin() + 1, 6, r.begin());
        r[6] = 0;
        r[12] = inner;
        // The inner adapter checks the firmware binding and charges one entry.
        if (!dispatch_on_lane(cpu, inner, requested_qos, allow_vm_mutations, policy_changed)) {
            r = saved;
            cpu.set_cpsr(cpsr);
            return false;
        }
        r[12] = number;
        return true;
    }
    if (!allow_vm_mutations && number == darwin::arm_fast_trap::syscall_number) {
        // Only the thread-pointer operations are local to the live CPU.
        // Cache maintenance must wait until Dynarmic returns.
        const auto operation = cpu.registers()[3];
        if ((operation != darwin::arm_fast_trap::thread_set_cthread_self &&
                operation != darwin::arm_fast_trap::thread_get_cthread_self) || !enter_task())
            return false;
        dispatch_arm_fast_trap(cpu);
        return true;
    }
    const auto trap = 0U - number;
    if (concurrent_io) {
        // These traps touch no fileglob, device provider or file-backed VM
        // mapping. Keep descriptor mutations and VM-changing RPCs excluded.
        const bool independent = (trap >= 33U && trap <= 39U) || trap == 93U || trap == 94U ||
            trap == 18U || trap == 19U || trap == 25U || number == 367U || number == 368U || number == 478U ||
            (number >= 301U && number <= 305U) || number == 334U || number == 336U ||
            number == 349U || number == 486U || number == 169U || number == 170U ||
            (number == 374U && native_thread_execution_ && poll_gate_.attached()) ||
            trap == 31U || trap == 32U;
        if (number == darwin::syscall::fcntl || number == 406U) {
            switch (cpu.registers()[1]) {
            case darwin::fcntl_command::get_path:
            case darwin::fcntl_command::duplicate_descriptor:
            case darwin::fcntl_command::duplicate_descriptor_close_on_exec:
            case darwin::fcntl_command::get_descriptor_flags:
            case darwin::fcntl_command::set_descriptor_flags:
            case darwin::fcntl_command::get_status_flags:
            case darwin::fcntl_command::set_status_flags:
            case darwin::fcntl_command::get_record_lock:
            case darwin::fcntl_command::set_record_lock:
            case darwin::fcntl_command::set_record_lock_wait:
            case darwin::fcntl_command::get_ofd_lock:
            case darwin::fcntl_command::set_ofd_lock:
            case darwin::fcntl_command::set_ofd_lock_wait:
            case darwin::fcntl_command::set_ofd_lock_timeout:
            case 10U: // F_SETLKWTIMEOUT
            case darwin::fcntl_command::set_no_sigpipe:
            case darwin::fcntl_command::get_no_sigpipe:
            case darwin::fcntl_command::set_read_ahead:
            case darwin::fcntl_command::set_no_cache:
            case darwin::fcntl_command::add_file_signatures_return:
            case darwin::fcntl_command::add_file_signatures:
            case darwin::fcntl_command::add_detached_signatures:
            case 44U: case 51U:
            case darwin::fcntl_command::preallocate:
            case darwin::fcntl_command::static_content:
            case darwin::fcntl_command::single_writer:
                break;
            default:
                return false;
            }
        } else if (!independent && number != 3U && number != 396U && number != 5U &&
            number != 6U && number != 399U && number != 153U && number != 414U && number != 197U &&
            number != 189U && number != 343U &&
            number != 338U && number != 339U && number != 340U) {
            return false;
        }
    }
    switch (trap) {
    case 3: { // ARM fast trap bypasses the ordinary Mach entry count.
        if (!enter_task())
            return false;
        const auto now = shared_state_->clock.now();
        cpu.registers()[0] = static_cast<std::uint32_t>(now);
        cpu.registers()[1] = static_cast<std::uint32_t>(now >> 32U);
        return true;
    }
    case 11: case 13: // Wide VM slots return KERN_INVALID_ARGUMENT.
    case 15: // Wide mach_vm_map returns the table's MIG retry result.
        // Older profiles can route these numbers to real VM handlers.
        if (shared_state_->darwin_version < DarwinGeneration::Ios7 ||
            shared_state_->mach_dispatch_table.has_handler(trap))
            return false;
        break;
    // The dispatch table resolves 41 to legacy init_process or guard.
    // Guard/unguard only change port metadata under mach_mutex. Activity
    // IDs and pid_for_task likewise reserve/read under that lock and copy
    // a fixed result to the preflighted buffer below. No rights are dropped.
    // task[_name]_for_pid validate credentials, look up the live target
    // and install its send right in one mach_mutex critical section.
    case 41: case 42: case 43: case 44: case 45: case 46:
    // Cancel only removes a deadline under mach_mutex. The timer helper
    // release-publishes the new epoch to the scheduler's acquire snapshot.
    // Arming earlier deadlines and destroying receive rights stay serial.
    case 94:
    case 89:
        if (!shared_state_->mach_dispatch_table.has_handler(trap))
            return false;
        break;
    case 10: case 12: case 14:
        if (!allow_vm_mutations && !memory_.owns_exclusive_access())
            return false;
        [[fallthrough]];
    case 16: case 17: case 18: case 19: case 21: case 24: case 25: {
        if (!shared_state_->mach_dispatch_table.has_handler(trap))
            return false;
        if (!enter_task())
            return false;
        const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
        const auto& r = cpu.registers();
        if ((trap == 10U && !data_output(r[1], 8U)) ||
            (trap == 16U && !data_output(r[2], 4U)) ||
            (trap == 24U && !data_output(r[4], 4U)))
            return false;
        if (!allow_vm_mutations) {
            if (trap == 12U && (r[2] || r[4] ||
                    !memory_.private_anonymous_range(r[1], r[3]) ||
                    memory_.has_executable_pages(r[1], r[3])))
                return false;
            if (trap == 14U && (r[2] || r[4] || (r[6] & 4U) ||
                    !memory_.private_anonymous_range(r[1], r[3]) ||
                    memory_.has_executable_pages(r[1], r[3])))
                return false;
        }
        const bool handled = trap < 16
            ? dispatch_mach_vm_kernel_rpc_trap(cpu, trap, true)
            : dispatch_mach_port_kernel_rpc_trap(cpu, trap, true);
        if (!handled) {
            const bool send_refs = trap == 19U && r[2] == static_cast<std::uint32_t>(xnu::ipc::Right::Send);
            if ((trap != 18U && trap != 25U && !send_refs) ||
                !native_thread_execution_ || !poll_gate_.attached())
                return false;
            // Re-resolve after the RPC guard dropped mach_mutex. Never
            // carry a namespace entry or port borrow across that boundary.
            using xnu::ipc::Right;
            auto& state = *shared_state_;
            std::unique_lock lock { state.mach_mutex };
            if (mach_support::target_task_for_port(state, process_.pid, r[0]) != process_.pid) {
                cpu.registers()[0] = darwin::mach_message::send_invalid_destination;
                charge_mach();
                return true;
            }
            const auto* entry = state.mach_namespaces.lookup_ptr(process_.pid, r[1]);
            if (!entry)
                return false;
            const auto object = entry->object;
            const auto retained_send = [&] {
                const auto inflight = state.mach_inflight_send_rights.find(object);
                if (inflight != state.mach_inflight_send_rights.end() && inflight->second)
                    return true;
                const auto held = state.mach_kernel_send_rights.find(object);
                return held != state.mach_kernel_send_rights.end() && held->second;
            };
            if (trap == 25U) {
                const auto* port = state.mach_port_objects.find(object);
                const auto guard = r[3] | (std::uint64_t { r[4] } << 32U);
                const auto delta = std::bit_cast<std::int32_t>(r[2]);
                // Guard and right errors precede any mutation. Also allow
                // idle importance ports with no propagation or watch binding.
                const bool valid = (entry->type & xnu::ipc::type_mask(Right::Receive)) && port &&
                    (!port->guard || *port->guard == guard) && delta <= 0;
                if (valid && (!port->importance_receiver || port->kernel_owned ||
                        port->receive_owner != process_.pid || port->transit_destination ||
                        port->importance->assertions() || state.mach_importance_watch_tasks.contains(object) ||
                        port->send_once_rights || retained_send() || state.task_resume_port_pids.contains(object) ||
                        state.mach_namespaces.right_reference_count(object, Right::Send) !=
                            entry->user_references[static_cast<std::size_t>(Right::Send)] ||
                        state.mach_dead_name_notifications.contains({ process_.pid, r[1] }) ||
                        state.notifications_by_target.contains(object) ||
                        state.mach_notifications.contains({ object, mach_support::mach_notify_port_destroyed }) ||
                        state.mach_notifications.contains({ object, mach_support::mach_notify_no_senders }) ||
                        state.host_calendar_notifications.contains(object) ||
                        state.mach_port_set_links_by_member.contains(object) ||
                        state.mach_receive_waiters.first(object) || state.mach_send_waiters.contains(object) ||
                        state.mach_send_possible_armed_destinations.contains(object) ||
                        !mach_support::receive_queue_empty_locked(state, object) ||
                        state.iokit_connections.contains(object) || state.iokit_display_vsync.contains(object) ||
                        state.surface_transport_port_leases.contains(object) || state.mach_fileports.contains(object) ||
                        state.mach_vouchers.contains(object) || state.task_port_pids.contains(object) ||
                        state.mach_semaphores.contains(object) || state.mach_timers.contains(object) ||
                        state.mach_memory_entries.contains(object)))
                    return false;
                cpu.registers()[0] = GuardedPorts::change_locked(state, process_.pid, r[1],
                    GuardedPorts::Operation::Destruct, guard, delta);
                lock.unlock();
                charge_mach();
                return true;
            }
            // A composite send/receive name survives its last send uref,
            // leaving the dead-name request installed on the receive name.
            if ((!(entry->type & xnu::ipc::type_mask(Right::Receive)) &&
                    state.mach_dead_name_notifications.contains({ process_.pid, r[1] })) ||
                state.task_resume_port_pids.contains(object))
                return false;
            if (entry->type & xnu::ipc::type_mask(Right::Send)) {
                // An in-flight or kernel-held send prevents all last-sender
                // work. A standalone voucher has no device or VM provider.
                const bool retained = retained_send();
                const auto* port = !retained && state.mach_vouchers.contains(object)
                    ? state.mach_port_objects.find(object) : nullptr;
                if (!retained && (!port || !port->kernel_owned ||
                        port->send_once_rights || !mach_support::receive_queue_empty_locked(state, object) ||
                        state.mach_receive_waiters.first(object) || state.mach_send_waiters.contains(object) ||
                        state.mach_notifications.contains({ object, mach_support::mach_notify_no_senders }) ||
                        state.mach_notifications.contains({ object, mach_support::mach_notify_port_destroyed }) ||
                        state.notifications_by_target.contains(object) ||
                        state.mach_send_possible_armed_destinations.contains(object)))
                    return false;
                cpu.registers()[0] = mach_support::modify_port_references_locked(
                    state, process_.pid, r[1], Right::Send,
                    send_refs ? std::bit_cast<std::int32_t>(r[3]) : -1);
                lock.unlock();
                charge_mach();
                return true;
            }
            if (send_refs || entry->type != xnu::ipc::type_mask(Right::SendOnce))
                return false;
            // A discarded send-once right can complete an indexed receive.
            const auto* waiter = state.preferred_mach_receive_waiter_locked(object);
            const auto* port = waiter ? state.mach_port_objects.find(object) : nullptr;
            if (!port || port->kernel_owned || waiter->task != port->receive_owner ||
                state.task_resume_port_pids.contains(object) || state.mach_send_waiters.contains(object) ||
                state.mach_send_possible_armed_destinations.contains(object))
                return false;
            const auto task = state.processes.find(waiter->task);
            if (task == state.processes.end() || task->second.exited)
                return false;
            const auto wake = task->second.poll_signal.lock();
            if (!wake)
                return false;
            cpu.registers()[0] = mach_support::modify_port_references_locked(
                state, process_.pid, r[1], Right::SendOnce, -1);
            lock.unlock();
            wake->notify();
            cpu.request_host_checkpoint();
        }
        charge_mach();
        return true;
    }
    case 70: case 72: {
        if (!shared_state_->mach_dispatch_table.has_handler(trap))
            return false;
        if (!enter_task())
            return false;
        const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
        const auto& r = cpu.registers();
        if (!data_output(r[3], 4))
            return false;
        std::optional<std::uint32_t> capacity;
        if (trap == 72) {
            capacity = memory_.read_resident_u32(r[3]);
            // Oversize recipes return MIG_ARRAY_TOO_LARGE before touching r2.
            if (!capacity || (*capacity && *capacity <= 5120U && !data_output(r[2], *capacity)))
                return false;
        } else if (r[2] && !memory_.private_anonymous_range(r[1], r[2])) {
            return false;
        }
        dispatch_mach_voucher_trap(cpu, trap, capacity);
        charge_mach();
        return true;
    }
    case darwin::mach::scheduler::swtch_pri_trap:
    case darwin::mach::scheduler::swtch_trap:
        if (!shared_state_->mach_dispatch_table.has_handler(trap) || !enter_task() ||
            scheduler_runnable_query_)
            return false;
        cpu.registers()[0] = 0;
        charge_mach();
        return true;
    case 0U - darwin::syscall::semaphore_wait_signal:
    case 33: case 34: case 35:
    case 36: case 37: case 38: case 39: {
        const bool bsd = number == darwin::syscall::semaphore_wait_signal;
        if (bsd ? !shared_state_->bsd_dispatch_table.has_direct_handler(number)
                : !shared_state_->mach_dispatch_table.has_handler(trap))
            return false;
        if (!enter_task())
            return false;
        auto& r = cpu.registers();
        std::shared_ptr<EventPollGate::Signal> wake;
        const auto result = [&]() -> std::optional<std::uint32_t> {
            const bool paired = bsd || trap == 37U || trap == 39U;
            bool expired = false;
            if (bsd && r[2]) {
                // __semwait_signal clamps wide seconds before validating
                // nanoseconds. Absolute timeouts use the wall clock.
                const bool wide = shared_state_->darwin_version >= DarwinGeneration::Ios4;
                const bool clamped = wide && r[5];
                const auto seconds = clamped ? UINT32_MAX : r[4];
                const auto nanos = clamped ? 0U : r[wide ? 6U : 5U];
                if (nanos >= 1'000'000'000U)
                    return darwin::mach::invalid_argument;
                const auto requested = std::uint64_t { seconds } * 1'000'000'000U + nanos;
                expired = r[3] ? !requested : requested <= shared_state_->clock.wall_time();
            } else if (trap == 38U || trap == 39U) {
                const auto seconds = paired ? 2U : 1U;
                if (r[seconds + 1U] >= 1'000'000'000U)
                    return darwin::mach::invalid_argument;
                expired = !r[seconds] && !r[seconds + 1U];
            }
            const std::lock_guard lock { shared_state_->mach_mutex };
            const auto resolve = [&](std::uint32_t name) -> SemaphoreState* {
                const auto object = mach_support::resolve_name_with_right(
                    *shared_state_, process_.pid, name, xnu::ipc::Right::Send);
                if (!object)
                    return nullptr;
                const auto found = shared_state_->mach_semaphores.find(*object);
                return found == shared_state_->mach_semaphores.end() ? nullptr : &found->second;
            };
            auto* semaphore = resolve(r[0]);
            if (!semaphore)
                return darwin::mach::invalid_argument;
            // An indexed native waiter consumes its recorded result in
            // deliver_pending_thread_wait_locked. Publish the object epoch
            // under mach_mutex and explicitly dirty its task, including the
            // interval before the first subscription has been installed.
            const auto can_signal = [&](const SemaphoreState& target) {
                if (target.waiters.empty())
                    return true;
                if (!native_thread_execution_ || !poll_gate_.attached() ||
                    !shared_state_->io_object_generation || shared_state_->task_wait_handler)
                    return false;
                const auto task = shared_state_->processes.find_ipc(target.waiters.front().first);
                if (task == shared_state_->processes.end() || task->second.exited)
                    return false;
                wake = task->second.poll_signal.lock();
                return wake != nullptr;
            };
            if (trap <= 35U) {
                if (trap == 33U && !semaphore->waiters.empty()) {
                    if (!can_signal(*semaphore))
                        return {};
                    return signal_semaphore_locked(r[0], false, true);
                }
                if (!semaphore->waiters.empty())
                    return {};
                if (trap == 35U)
                    return signal_semaphore_thread_locked(r[0], r[1], nullptr);
                return signal_semaphore_state_locked(*semaphore, trap == 34U, trap == 33U);
            }
            // Only the signal side can wake a peer. The wait side tests
            // count first, even for an expired timeout or a nonempty FIFO.
            SemaphoreState* signal = nullptr;
            if (paired && r[1]) {
                signal = r[1] == r[0] ? semaphore : resolve(r[1]);
                if (!signal)
                    return darwin::mach::invalid_argument;
                if (!can_signal(*signal))
                    return {};
            }
            const bool acquired = semaphore->count > 0;
            if (!acquired && !expired)
                return {};
            if (acquired)
                --semaphore->count;
            if (signal)
                static_cast<void>(signal_semaphore_locked(r[1], false, true));
            return acquired ? darwin::mach::success : darwin::mach::operation_timed_out;
        }();
        if (!result)
            return false;
        if (wake) {
            if (wake == poll_gate_.signal())
                note_local_io_event_transition_locked();
            else {
                // signal_semaphore_object_locked already posted the Mach
                // bucket under mach_mutex. Cover the first arm explicitly
                // without waking unrelated descriptor observers.
                wake->notify();
            }
            cpu.request_host_checkpoint();
        }
        if (bsd) {
            if (*result == darwin::mach::success)
                bsd_success(cpu, 0);
            else
                bsd_error(cpu, *result == darwin::mach::operation_timed_out
                        ? 60U : darwin::error::invalid_argument);
            if (lane_entry)
                charge_thread_entry(*lane_entry);
            task_syscalls_->record_unix();
        } else {
            r[0] = *result;
            charge_mach();
        }
        return true;
    }
    case 93: {
        if (!shared_state_->mach_dispatch_table.has_handler(trap) || !enter_task())
            return false;
        auto& r = cpu.registers();
        const auto deadline = std::uint64_t { r[1] } | (std::uint64_t { r[2] } << 32U);
        auto& state = *shared_state_;
        {
            const std::lock_guard lock { state.mach_mutex };
            // An earlier shared deadline already guarantees a scheduler
            // poll. Only trust the device cache for its published epoch.
            const auto earliest = state.mach_timer_deadlines.next_deadline();
            const bool covered = (earliest && *earliest <= deadline) ||
                (state.shared_timer_deadline_cache_valid && state.shared_timer_deadline_cache &&
                    *state.shared_timer_deadline_cache <= deadline &&
                    state.shared_timer_deadline_cache_generation == state.kernel_event_generation_snapshot());
            if (!covered) {
                const auto object = mach_support::resolve_name_with_right(
                    state, process_.pid, r[0], xnu::ipc::Right::Receive);
                if (object && state.mach_timers.contains(*object))
                    return false;
                r[0] = darwin::mach::invalid_argument;
            } else {
                const auto result = mach_timer::arm_locked(state, process_.pid, r[0], deadline, deadline, output_);
                r[0] = result == darwin::mach::success ? result : darwin::mach::invalid_argument;
            }
        }
        charge_mach();
        return true;
    }
    case 90: { // An elapsed mach_wait_until cannot park or consume a bootstrap retry.
        if (!shared_state_->mach_dispatch_table.has_handler(trap) || !enter_task())
            return false;
        auto& r = cpu.registers();
        const auto deadline = std::uint64_t { r[0] } | (std::uint64_t { r[1] } << 32U);
        if (deadline > shared_state_->clock.now())
            return false;
        charge_mach();
        r[0] = darwin::mach::success;
        return true;
    }
    case 31: case 32: { // mach_msg / mach_msg_overwrite, immediate delivery
        using namespace darwin::mach_message;
        constexpr auto poll = option_receive | option_receive_timeout;
        auto& r = cpu.registers();
        if (!shared_state_->mach_dispatch_table.has_handler(trap))
            return false;
        if (r[1] & option_send) {
            if (!enter_task())
                return false;
            const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
            if (!try_lane_mach_send(cpu, trap, allow_vm_mutations, concurrent_io))
                return false;
            charge_mach();
            return true;
        }
        // Neither operation requested. The ordinary adapter only returns
        // success and never reads the header, ports or timeout.
        if (!(r[1] & option_receive))
            break;
        // Match begin_mach_receive: a receive-only retry can retain send
        // flags. Pass all options to the ordinary trailer and copyout code.
        // Interrupt and sync-wait hints cannot affect an immediate result.
        if (!enter_task())
            return false;
        const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
        // A pending callback can replace the syscall, and a previously
        // claimed message need no longer appear in its destination queue.
        if (pending_mach_receives_.contains(cpu.processor_id()) ||
            pending_mach_sends_.contains(cpu.processor_id()) ||
            (HidEventSystemHle::can_retry_receive(cpu) &&
                hid_event_system_hle_.has_pending_or_consumer(process_.pid, cpu.processor_id()) &&
                hid_event_system_hle_.pending_event_ready(
                    process_.pid, cpu.processor_id(), shared_state_->clock.now())))
            return false;
        {
            std::unique_lock lock { shared_state_->mach_mutex };
            const auto object = mach_support::resolve_receive_object(*shared_state_, process_.pid, r[4]);
            if (!object) {
                lock.unlock();
                charge_mach();
                r[0] = receive_invalid_name;
                return true;
            }
            auto& state = *shared_state_;
            auto selected = state.mach_queues.find(*object);
            const bool direct = selected != state.mach_queues.end() && !selected->second.empty();
            const auto posts = direct ? state.mach_port_set_preposts.end()
                                      : state.mach_port_set_preposts.find(*object);
            const bool is_set = posts != state.mach_port_set_preposts.end() && state.mach_port_sets.contains(*object);
            KernelSharedState::MachPreposts::iterator prepost;
            if (is_set) {
                // Hold mach_mutex continuously through selection and dequeue.
                // A reserved send slot counts against the limit but does not
                // contain a message. Match the first visible preposted member.
                auto& members = posts.value();
                for (prepost = members.begin(); prepost != members.end(); ++prepost) {
                    selected = state.mach_queues.find(*prepost);
                    if (selected != state.mach_queues.end() && !selected->second.empty())
                        break;
                }
            }
            if (selected != state.mach_queues.end() && !selected->second.empty()) {
                if (direct && state.mach_port_sets.contains(*object))
                    return false;
                const auto member = selected->first;
                // A prepost must not bypass a direct or compound FIFO waiter.
                if (state.preferred_mach_receive_waiter_locked(member) ||
                    (is_set && state.preferred_mach_receive_waiter_locked(*object)) ||
                    preferred_pending_mach_receiver_locked(member, false))
                    return false;
                const auto address = trap == 32 && r[8] ? r[8] : r[0];
                PendingMachReceive receive { address, r[3], r[4], r[1], cpu.processor_id(),
                    0, object, is_set, HidEventSystemHle::can_retry_receive(cpu), 0, 0 };
                if (!lane_mach_receive_safe_locked(receive, member, selected->second.front(),
                        allow_vm_mutations && !concurrent_io))
                    return false;
                // Commit only after every lane check. No name or queue can
                // change between this selection and the ordinary copyout.
                if (is_set)
                    state.rotate_mach_prepost_locked(*object, posts.value(), prepost);
                const auto result = receive_mach_message_locked(
                    receive, false, false, &selected->second, member);
                if (!result)
                    return false;
                lock.unlock();
                charge_mach();
                if (pending_event_processors_.empty())
                    process_.waiting_for_events = false;
                r[0] = result->status;
                // Neither immediate path parked. Clearing the executor's
                // stop here could consume a concurrent interrupt.
                return true;
            }
        }
        if ((r[1] & poll) != poll || r[5])
            return false;
        if (lane_entry) {
            charge_thread_entry(*lane_entry);
            ++lane_entry->empty_polls;
        }
        task_syscalls_->record_mach();
        if (pending_event_processors_.empty())
            process_.waiting_for_events = false;
        r[0] = receive_timed_out;
        return true;
    }
    case 20: case 22: case 23: // move/insert/extract port set member
    case 26: case 27: case 28: case 29: // reply port and self rights
        if (!shared_state_->mach_dispatch_table.has_handler(trap))
            return false;
        break;
    default:
        switch (number) {
        case 73: case 74: case 197:
            if (!allow_vm_mutations && !memory_.owns_exclusive_access())
                return false;
            [[fallthrough]];
        case darwin::syscall::memory_advise: case darwin::syscall::memory_lock:
        case darwin::syscall::memory_unlock: case darwin::syscall::get_descriptor_table_size:
        case darwin::syscall::file_descriptor_path_configuration:
        case darwin::syscall::read: case 396: case 153: case 414:
        case darwin::syscall::write: case 397: case darwin::syscall::open: case 398:
        case 41: case darwin::syscall::duplicate_to:
        case 58: case 470:
        case 6: case 399: case 10: case 33: case 338: case 340: case 199: case 336: case 349: case 381:
        case 157: case 158: case 220: case 344: case 345: case 346:
        case 188: case 189: case 190: case 339: case 341: case 342: case 343:
        case darwin::syscall::poll: case 417:
        case darwin::syscall::posix_semaphore_wait: case 420:
        case darwin::syscall::posix_semaphore_try_wait:
        case darwin::syscall::posix_semaphore_post:
        case 202: case darwin::syscall::posix_semaphore_get_value:
        case 46: case 48: case 329: case 500: case 515: case 516:
        case darwin::syscall::code_signing_operations: case darwin::syscall::code_signing_audit_operations:
        case 458: case 486:
        case darwin::syscall::fcntl: case 406:
        case 297: case 298: case 299: case 300: case 301: case 302:
        case 303: case 304: case 305: case 306: case 307: case 308: case 309: case 312: {
            // Check both the firmware alias and its canonical handler.
            const auto canonical = number == 396 ? darwin::syscall::read
                : number == 397 ? darwin::syscall::write : number == 398 ? darwin::syscall::open
                : number == 414 ? 153U : number == 399 ? 6U
                : number == 406 ? darwin::syscall::fcntl
                : number == 417 ? darwin::syscall::poll
                : number == 420 ? darwin::syscall::posix_semaphore_wait : number;
            if (!shared_state_->bsd_dispatch_table.has_direct_handler(canonical) ||
                (number != canonical && !shared_state_->bsd_dispatch_table.has_direct_handler(number, canonical)))
                return false;
            if (!enter_task())
                return false;
            const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
            const auto& r = cpu.registers();
            if (concurrent_io) {
                // Read-only opens validate the resolved vnode in try_lane_filesystem.
                // The inline mmap case accepts private, non-replacing anonymous memory only.
                if (number == 5U) {
                    const auto path = memory_.read_resident_c_string(r[0]);
                    if (r[1] || !path || path->empty() || path->front() != '/' || path->starts_with("/dev/"))
                        return false;
                } else if (canonical != darwin::syscall::read && canonical != darwin::syscall::fcntl && canonical != 6U &&
                    number != 189U && number != 339U && number != 343U && number != 336U &&
                    number != 197U && number != 338U && number != 340U &&
                    !(number >= 301U && number <= 305U) && number != 349U && number != 486U &&
                    number != 169U && number != 170U) {
                    const auto dup = duplicated_descriptors_.find(r[0]);
                    const auto fd = dup == duplicated_descriptors_.end() ? r[0] : dup->second;
                    if (!regular_file_open_descriptions_.contains(fd) || virtual_descriptors_.contains(fd) ||
                        virtual_block_descriptors_.contains(fd))
                        return false;
                }
            }
            switch (number) {
            case darwin::syscall::poll: case 417:
                if (!dispatch_bsd_poll(cpu, true))
                    return false;
                break;
            case darwin::syscall::posix_semaphore_wait: case 420:
            case darwin::syscall::posix_semaphore_try_wait:
            case darwin::syscall::posix_semaphore_post:
                if (!dispatch_bsd_semaphore_operation(cpu, canonical, true))
                    return false;
                break;
            case darwin::syscall::write: case 397: {
                // The null sink validates only the size. It never reads the
                // user buffer, including when the caller passes a null pointer.
                const auto device = virtual_descriptors_.find(r[0]);
                if (device == virtual_descriptors_.end() || device->second != bsd::null_device::descriptor_kind ||
                    descriptor_guards_.contains(r[0]) || duplicated_descriptors_.contains(r[0]))
                    return false;
                if (r[2] > bsd_support::maximum_io)
                    bsd_error(cpu, bsd_support::invalid_argument);
                else
                    bsd_success(cpu, r[2]);
                break;
            }
            case darwin::syscall::read: case 396: case 153: case 414: {
                const auto duplicate = duplicated_descriptors_.find(r[0]);
                const auto fd = duplicate == duplicated_descriptors_.end() ? r[0] : duplicate->second;
                if (const auto pair = socket_pair_endpoints_.find(fd);
                    canonical == darwin::syscall::read && pair != socket_pair_endpoints_.end()) {
                    if (descriptor_guards_.contains(r[0]) || descriptor_guards_.contains(fd) ||
                        fsevent_descriptors_.contains(fd) || host_sockets_.contains(fd) ||
                        virtual_udp_sockets_.contains(fd) || kernel_control_endpoints_.contains(fd) ||
                        bpf_descriptors_.contains(fd) || !pair->second.description)
                        return false;
                    if (r[2] > bsd_support::maximum_io) {
                        bsd_error(cpu, bsd_support::invalid_argument);
                        break;
                    }
                    if (socket_defunct(fd)) {
                        bsd_error(cpu, bsd_support::not_connected);
                        break;
                    }
                    if (!r[2]) {
                        bsd_success(cpu, 0);
                        break;
                    }
                    // Pin the stream through both preflight and consumption.
                    // A concurrent SCM_RIGHTS arrival must never turn this
                    // into a descriptor import or last-close on a lane.
                    const std::unique_lock lock { shared_state_->socket_mutex, std::try_to_lock };
                    if (!lock)
                        return false;
                    const auto& endpoint = pair->second;
                    auto& queue = endpoint.receive_queue();
                    const auto count = std::min<std::size_t>(r[2], queue.bytes.size());
                    if (!queue.ancillary.empty() || count > 65536U ||
                        (count && !data_output(r[1], static_cast<std::uint32_t>(count))))
                        return false;
                    const auto result = LocalSocketReceive::read(queue.bytes, queue.ancillary,
                        queue.read_offset, r[2], !endpoint.local_read_open() || !endpoint.peer_write_open(),
                        [&](std::span<const std::byte> bytes, std::size_t) {
                            return bytes.empty() || memory_.copy_to_user(r[1], bytes);
                        }, [](const auto&) { return bsd_support::invalid_argument; });
                    if (!result.ready) {
                        const auto flags = file_status_flags_.find(fd);
                        if (flags == file_status_flags_.end() || !(flags->second & darwin::open_flag::non_block))
                            return false;
                        bsd_error(cpu, bsd_support::would_block);
                    } else if (result.error) {
                        bsd_error(cpu, result.error);
                    } else {
                        if (result.transferred) {
                            ++endpoint.description->lifetime->readiness_generation;
                            if (poll_gate_.attached())
                                shared_state_->note_io_object_transition(endpoint.io_object_id());
                        }
                        bsd_success(cpu, static_cast<std::uint32_t>(result.transferred));
                    }
                    break;
                }
                if (file_descriptors_.contains(fd) || (duplicate != duplicated_descriptors_.end() &&
                        (canonical == 153U || !virtual_descriptors_.contains(fd)))) {
                    if (!try_lane_filesystem(cpu, canonical))
                        return false;
                    break;
                }
                const auto device = virtual_descriptors_.find(fd);
                if (descriptor_guards_.contains(r[0]) || descriptor_guards_.contains(fd) ||
                    fsevent_descriptors_.contains(fd) || socket_options_.contains(fd) ||
                    socket_pair_endpoints_.contains(fd) || host_sockets_.contains(fd) ||
                    virtual_udp_sockets_.contains(fd) || bpf_descriptors_.contains(fd) ||
                    kernel_control_endpoints_.contains(fd) || socket_defunct(fd))
                    return false;
                if (canonical == darwin::syscall::read) {
                    if (r[2] > bsd_support::maximum_io) {
                        bsd_error(cpu, bsd_support::invalid_argument);
                        break;
                    }
                    if (device == virtual_descriptors_.end()) {
                        if (fd == 0U)
                            bsd_success(cpu, 0);
                        else
                            bsd_error(cpu, bsd_support::bad_file_descriptor);
                        break;
                    }
                    if (device->second == "console" || device->second == bsd::null_device::descriptor_kind) {
                        bsd_success(cpu, 0);
                        break;
                    }
                    if (device->second == "nexus" || device->second == "fsevents-device") {
                        dispatch_bsd_descriptor_memory(cpu, canonical, true);
                        break;
                    }
                }
                if (device == virtual_descriptors_.end() ||
                    (device->second != "random" && (canonical == 153U || device->second != "resolver-config")) ||
                    (canonical == 153U && shared_state_->shared_file_writer->pending()) ||
                    r[2] > 65536U || (r[2] && !data_output(r[1], r[2])))
                    return false;
                // The random device ignores pread's offset and uses the
                // same task-local generator and copyout as read.
                dispatch_bsd_descriptor_memory(cpu, darwin::syscall::read, true);
                break;
            }
            case 6: case 399: {
                const auto fd = r[0];
                if (fd == darwin::kqueue::workqueue_descriptor && !descriptor_guards_.contains(fd)) {
                    bsd_error(cpu, bsd_support::bad_file_descriptor);
                    break;
                }
                // These slots have no vnode, record locks or provider to
                // retire. Release still detaches knotes and publishes edges.
                const auto device = virtual_descriptors_.find(fd);
                if (device != virtual_descriptors_.end() &&
                    (device->second == "kqueue" || device->second == "console" ||
                        device->second == "random" || device->second == "resolver-config" ||
                        device->second == bsd::null_device::descriptor_kind) &&
                    !descriptor_guards_.contains(fd) && !duplicated_descriptors_.contains(fd) &&
                    !file_descriptors_.contains(fd) && !regular_file_open_descriptions_.contains(fd) &&
                    !virtual_block_descriptors_.contains(fd) && !fsevent_descriptors_.contains(fd) &&
                    !socket_options_.contains(fd) && !host_sockets_.contains(fd)) {
                    if (release_file_descriptor(fd))
                        bsd_success(cpu, 0);
                    else
                        bsd_error(cpu, bsd_support::bad_file_descriptor);
                    break;
                }
                if (!try_lane_filesystem(cpu, canonical))
                    return false;
                break;
            }
            case darwin::syscall::open: case 398:
            case 10: case 58: case 470:
            case 157: case 158: case 220: case 344: case 345: case 346: case 188: case 190: case 341: case 342:
            case 33: case 338: case 340: case 199:
                if (!try_lane_filesystem(cpu, canonical))
                    return false;
                break;
            case 349: // __pthread_fchdir(-1) only clears this uthread's override.
                if (r[0] == UINT32_MAX)
                    static_cast<void>(dispatch_bsd_directory(cpu, number));
                else if (!try_lane_filesystem(cpu, number))
                    return false;
                break;
            case 336: {
                using namespace darwin::proc_info;
                // Fixed-size flavors ignore excess capacity. ARM32 returns
                // EINVAL without copyout for unsupported libproc selectors.
                if (r[0] == call_pid_info) {
                    std::uint32_t size = 0;
                    switch (r[2]) {
                    case flavor_pid_short_bsd_info: size = short_bsd_info_size; break;
                    case flavor_pid_bsd_info: size = bsd_info_size; break;
                    case flavor_pid_bsd_info_with_identity: size = bsd_info_size + unique_identifier_info_size; break;
                    case flavor_pid_unique_identifier_info: size = unique_identifier_info_size; break;
                    case flavor_pid_path_info:
                        if (r[6] >= path_info_size && r[6] <= path_info_max_size)
                            size = r[6];
                        break;
                    }
                    if (size && r[6] >= size && r[5] && !data_output(r[5], size)) {
                        // Lookup and path length errors precede copyout. Decide
                        // them under the same lock as the serial encoder, even
                        // for an output mapping the lane cannot write.
                        const std::lock_guard lock { shared_state_->mach_mutex };
                        const auto target = shared_state_->processes.find_ipc(r[1]);
                        const bool path = r[2] == flavor_pid_path_info;
                        if (static_cast<std::int32_t>(r[1]) <= 0 || target == shared_state_->processes.end() ||
                            (target->second.exited && r[2] != flavor_pid_short_bsd_info) ||
                            (path && target->second.executable_path.empty()))
                            bsd_error(cpu, darwin::error::no_such_process);
                        else if (path && target->second.executable_path.size() >= size)
                            bsd_error(cpu, darwin::error::no_memory);
                        else
                            return false; // Preserve partial copyout and VM faults.
                        break;
                    }
                }
                // All remaining selectors reach the same ARM32 EINVAL path
                // without reading the output buffer or querying the scheduler.
                // Only clearing our own dirty bit can signal a terminating
                // process. Keep its check and transition in one critical section.
                if (r[0] == call_dirty_control && r[2] == dirty_control_set &&
                    r[1] == process_.pid && !r[3]) {
                    const std::lock_guard lock { shared_state_->mach_mutex };
                    // Private process-information flag, never part of the GET result.
                    constexpr std::uint32_t dirty_termination_requested = 0x8000'0000U;
                    const auto target = shared_state_->processes.find_ipc(process_.pid);
                    if (target == shared_state_->processes.end() || target->second.exited)
                        bsd_error(cpu, darwin::error::no_such_process);
                    else if (process_.effective_uid && target->second.effective_uid != process_.effective_uid &&
                        target->second.effective_uid != process_.uid)
                        bsd_error(cpu, darwin::error::operation_not_permitted);
                    else if (!(target->second.dirty_tracking_flags & dirty_track))
                        bsd_error(cpu, darwin::error::invalid_argument);
                    else if (!target->second.dirty_self)
                        bsd_error(cpu, darwin::error::already_in_progress);
                    else if (target->second.dirty_tracking_flags & dirty_termination_requested)
                        return false;
                    else {
                        target->second.dirty_self = false;
                        bsd_success(cpu, 0);
                    }
                    break;
                }
                if (!dispatch_bsd_process_information(cpu, number))
                    return false;
                break;
            }
            case darwin::syscall::code_signing_operations:
            case darwin::syscall::code_signing_audit_operations: {
                const bool audit = number == darwin::syscall::code_signing_audit_operations;
                if (audit && r[4] && (!memory_.private_anonymous_range(r[4], 32U) ||
                        !memory_.accessible(r[4], 32U, MemoryPermission::Read)))
                    return false;
                // STATUS ignores usersize. Identity and entitlements return
                // either the size header or a blob bounded by usersize.
                if (r[1] == 0U && r[2] && !data_output(r[2], 4U))
                    return false;
                if ((r[1] == 7U || r[1] == 11U) && r[3] >= 8U &&
                    (r[3] > 65536U || !data_output(r[2], r[3])))
                    return false;
                dispatch_bsd_code_signing(cpu, audit);
                break;
            }
            case 458: // coalition_create allocates under the coalition mutex.
                if (r[0] != 1U || !data_output(r[1], 8U))
                    return false;
                dispatch_bsd_coalition(cpu);
                break;
            case 486: { // guarded_pwrite_np
                // A successful write enters the shared dispatch FIFO, can
                // charge quota and always parks. Only finish validation
                // failures here. Never re-read the guard after checking it.
                if (!memory_.private_anonymous_range(r[1], 8U))
                    return false;
                const auto guard = memory_.read64(r[1]);
                if (!guard)
                    return false;
                const auto found = descriptor_guards_.find(r[0]);
                if (found == descriptor_guards_.end()) {
                    bsd_error(cpu, descriptor_valid(r[0]) ? darwin::error::invalid_argument
                                                         : darwin::error::bad_file_descriptor);
                } else if (found->second.identifier != *guard) {
                    bsd_error(cpu, darwin::error::permission_denied);
                } else {
                    // Match guarded_file's argument shift only on commit.
                    const auto dup = duplicated_descriptors_.find(r[0]);
                    const auto fd = dup == duplicated_descriptors_.end() ? r[0] : dup->second;
                    const auto flags = file_status_flags_.find(fd);
                    const auto error = r[3] > bsd_support::maximum_io || r[5] > INT32_MAX
                        ? darwin::error::invalid_argument
                        : !file_descriptors_.contains(fd) || flags == file_status_flags_.end() ||
                            (flags->second & darwin::open_flag::access_mode) == darwin::open_flag::read_only
                        ? darwin::error::bad_file_descriptor
                        : virtual_block_descriptors_.contains(fd) ? darwin::error::not_supported : 0U;
                    if (!error)
                        return false;
                    auto& regs = cpu.registers();
                    for (std::size_t i = 1; i <= 4; ++i)
                        regs[i] = regs[i + 1];
                    bsd_error(cpu, error);
                }
                break;
            }
            case 381:
                if (!dispatch_bsd_security(cpu, number, true))
                    return false;
                break;
            case darwin::syscall::memory_lock: case darwin::syscall::memory_unlock:
            case darwin::syscall::file_descriptor_path_configuration:
                if (!shared_state_->file_io.empty() ||
                    shared_state_->filesystem_renames_pending.load(std::memory_order_acquire))
                    return false;
                [[fallthrough]];
            case darwin::syscall::memory_advise: case darwin::syscall::get_descriptor_table_size:
                // Advisory and wiring calls only validate mapping metadata.
                dispatch_bsd_descriptor_memory(cpu, number, true);
                break;
            case 73: case 74:
                if (r[1] && !memory_.private_anonymous_range(r[0], r[1]))
                    return false;
                if (!allow_vm_mutations &&
                    (memory_.has_executable_pages(r[0], r[1]) ||
                        (number == 74 && (r[2] & 4U))))
                    return false;
                if (number == 73U) {
                    // The VM helper still invalidates executable ranges.
                    // Private data unmaps need no translated-code flush.
                    if (r[1] && unmap_memory(cpu, r[0], r[1], true))
                        bsd_success(cpu, 0);
                    else
                        bsd_error(cpu, bsd_support::invalid_argument);
                } else {
                    dispatch_bsd_descriptor_memory(cpu, number, true);
                }
                break;
            case 197: {
                // Later libc also passes a VM memory tag in the high byte
                // of the anonymous descriptor. MappingOptions validates it.
                constexpr auto mode = darwin::map_flag::anonymous | darwin::map_flag::private_copy;
                constexpr auto mask = mode | darwin::map_flag::fixed | darwin::map_flag::shared;
                if ((r[3] & mask) != mode ||
                    ((r[3] != mode || r[4] != UINT32_MAX || !allow_vm_mutations) && (r[2] & 4U)))
                    return false;
                PendingFileMapping mapping;
                std::copy_n(r.begin(), mapping.arguments.size(), mapping.arguments.begin());
                complete_bsd_mapping(cpu, std::move(mapping));
                break;
            }
            case 202: case darwin::syscall::posix_semaphore_get_value: {
                using namespace darwin::sysctl;
                const bool named = number != 202U;
                // Slot 274 is sem_getvalue before iOS 8. Resolve a bounded
                // snapshot once, then use the same immutable-leaf allowlist
                // and captured capacity as numeric __sysctl. No setters.
                constexpr std::size_t maximum_lane_name = 128U;
                if (named ? (shared_state_->darwin_version < DarwinGeneration::Ios8 ||
                        r[4] || r[5] || !r[1] || r[1] > maximum_lane_name)
                          : (r[1] < 2U || r[1] > 4U))
                    return false;
                if (r[3] && !data_output(r[3], 4U))
                    return false;
                // libc often passes constants from a mapped image. Only use
                // resident bytes there. Stack names need not be terminated.
                const auto read_name = [&](std::uint32_t address, std::uint32_t length)
                    -> std::optional<std::string> {
                    if (!memory_.accessible(address, length, MemoryPermission::Read))
                        return std::nullopt;
                    if (!memory_.private_anonymous_range(address, length))
                        return memory_.read_resident_c_string(address, length + 1U);
                    std::string name(length, '\0');
                    if (!memory_.copy_out(address, std::as_writable_bytes(std::span { name })))
                        return std::nullopt;
                    if (const auto end = name.find('\0'); end != std::string::npos)
                        name.resize(end);
                    return name;
                };
                LaneSysctl snapshot;
                auto& mib = snapshot.mib;
                if (named) {
                    const auto name = read_name(r[0], r[1]);
                    if (!name)
                        return false;
                    const auto oid = resolve_name(*name);
                    if (!oid || oid->size != 2U)
                        return false;
                    snapshot.mib_count = 2U;
                    std::copy_n(oid->components.begin(), 2U, mib.begin());
                } else {
                    snapshot.mib_count = r[1];
                    if (r[0] > UINT32_MAX - (4U * r[1] - 1U))
                        return false;
                    for (std::uint32_t i = 0; i < r[1]; ++i) {
                        const auto word = memory_.read_resident_u32(r[0] + i * 4U);
                        if (!word)
                            return false;
                        mib[i] = *word;
                    }
                }
                const auto node = mib[0];
                const auto leaf = mib[1];
                const auto size = r[3] ? memory_.read32(r[3]) : std::optional { 0U };
                if (!size || (r[2] && *size && (*size > 65536U || !data_output(r[2], *size))))
                    return false;
                snapshot.size = *size;
                const bool name_to_oid = node == control_unspecified &&
                    leaf == operation_name_to_oid && snapshot.mib_count == 2U &&
                    r[4] && r[5] && r[5] < 1024U;
                std::optional<std::string> oid_name;
                if (name_to_oid) {
                    oid_name = read_name(r[4], r[5]);
                    if (!oid_name)
                        return false;
                    snapshot.oid_name = *oid_name;
                }
                const bool oid_metadata = node == control_unspecified &&
                    (leaf == operation_oid_to_name || leaf == operation_oid_format) &&
                    snapshot.mib_count == 4U && !r[4] && !r[5];
                const bool vfs = node == control_vfs && leaf == vfs_generic &&
                    ((snapshot.mib_count == 3U && mib[2] == vfs_max_type_number) ||
                        (snapshot.mib_count == 4U && mib[2] == vfs_conf));
                if ((r[4] || r[5]) && !name_to_oid)
                    return false;
                const bool hardware = node == control_hardware &&
                    snapshot.mib_count == 2U &&
                    ((leaf >= 1 && leaf <= 7) || leaf == 11 || leaf == 13 ||
                        (leaf >= hardware_cache_line && leaf <= hardware_l3_cache_size) ||
                        leaf == hardware_memory_size || is_hardware_cpu_count_selector(leaf) ||
                        leaf == hardware_target_type);
                const bool kernel = node == control_kernel &&
                    snapshot.mib_count == 2U &&
                    ((leaf >= kernel_operating_system_type && leaf <= kernel_version) ||
                        (leaf >= 6 && leaf <= 8) || leaf == 35U || leaf == kernel_clock_rate ||
                        leaf == kernel_build_version || leaf == kernel_maximum_files_per_process ||
                        leaf == kernel_boot_arguments || leaf == kernel_boot_session_uuid ||
                        leaf == kernel_monotonic_clock_usecs || leaf == kernel_boot_time ||
                        leaf == kernel_netboot || leaf == kernel_safeboot ||
                        leaf == kernel_security_level || leaf == 54U);
                // KERN_PROC snapshots records under mach_mutex and bounds
                // copyout by the validated capacity, including filtered queries.
                const bool processes = node == control_kernel &&
                    ((leaf == kernel_process && snapshot.mib_count >= 3U) ||
                        (snapshot.mib_count == 3U && (leaf == kernel_process_arguments ||
                            leaf == kernel_process_arguments2)));
                if (!hardware && !kernel && !processes && !name_to_oid && !oid_metadata && !vfs)
                    return false;
                dispatch_bsd_events(cpu, number, snapshot);
                break;
            }
            case 189: case 339: case 343: {
                // mutex_ pins the resolved descriptor. Virtual metadata is
                // task-local. Regular files must be pinned and free of
                // conflicting mutations. Never lazily open under this lock.
                const auto fd = r[0];
                const auto duplicate = duplicated_descriptors_.find(fd);
                const auto target = duplicate == duplicated_descriptors_.end()
                    ? fd : duplicate->second;
                const bool virtual_fd = kqueues_.contains(target) ||
                    virtual_descriptors_.contains(target) ||
                    virtual_block_descriptors_.contains(target) || bpf_descriptors_.contains(target);
                if (fsevent_descriptors_.contains(fd) || (!virtual_fd && !file_descriptors_.contains(target))) {
                    bsd_error(cpu, bsd_support::bad_file_descriptor);
                    break;
                }
                if ((number == 343U && (r[2] || r[3])) ||
                    !data_output(r[1], number == 189U ? 96U : 108U))
                    return false;
                if (!virtual_fd) {
                    const auto file = regular_file_open_descriptions_.find(target);
                    if (file == regular_file_open_descriptions_.end() ||
                        file->second->posix_shared_memory || !file_rename_effects_.empty())
                        return false;
                    const std::shared_lock filesystem_lock { shared_state_->filesystem_mutex, std::try_to_lock };
                    if (!filesystem_lock ||
                        shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) ||
                        (shared_state_->shared_file_writer->pending() &&
                            shared_state_->shared_mapping_page_cache->pending_writeback(
                                file->second->host_descriptor())))
                        return false;
                    if (!shared_state_->file_io.empty()) {
                        const std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
                        if (!admission || shared_state_->file_io.conflicts_with_read(file->second->host_descriptor()))
                            return false;
                    }
                    dispatch_bsd_fstat(cpu, number, true);
                } else {
                    dispatch_bsd_fstat(cpu, number, false);
                }
                break;
            }
            case 46:
                if ((r[2] && !data_output(r[2], 12)) ||
                    (r[1] && (!memory_.private_anonymous_range(r[1], 16) ||
                        !memory_.accessible(r[1], 16, MemoryPermission::Read))))
                    return false;
                dispatch_bsd_process(cpu, number);
                break;
            case 48: case 329:
                if (number == 48 && r[1] && !memory_.owns_exclusive_access())
                    return false;
                if ((r[1] && (signal_state_.has_pending() ||
                        !memory_.private_anonymous_range(r[1], 4) ||
                        !memory_.accessible(r[1], 4, MemoryPermission::Read))) ||
                    (r[2] && !data_output(r[2], 4)))
                    return false;
                dispatch_bsd_signal_mask(cpu, number);
                if (lane_entry && lane_entry->view)
                    lane_entry->view->signal_mask = signal_state_.mask(cpu.processor_id());
                break;
            case 500:
                if (r[1] && r[1] <= 256 && !data_output(r[0], r[1]))
                    return false;
                dispatch_bsd_getentropy(cpu);
                break;
            case 515:
                if (!try_ulock_wait_mismatch(cpu))
                    return false;
                break;
            case 516:
                if (ulocks_.contains(r[1]))
                    return false;
                dispatch_bsd_ulock(cpu, number);
                break;
            case 41: case darwin::syscall::duplicate_to:
            case darwin::syscall::fcntl: case 406:
                // Guard violations can terminate the process. Record locks
                // and fileglob flags do not duplicate or close a descriptor.
                if (descriptor_guards_.contains(r[0]) &&
                    (canonical != darwin::syscall::fcntl ||
                        r[1] == darwin::fcntl_command::duplicate_descriptor ||
                        r[1] == darwin::fcntl_command::duplicate_descriptor_close_on_exec ||
                        (r[1] == darwin::fcntl_command::set_descriptor_flags && !(r[2] & 1U))))
                    return false;
                if (canonical != darwin::syscall::fcntl ||
                    r[1] == darwin::fcntl_command::duplicate_descriptor ||
                    r[1] == darwin::fcntl_command::duplicate_descriptor_close_on_exec) {
                    // Duplicating into an unused slot only retains existing
                    // descriptions. Replacing a live fd can release locks,
                    // retire watches or invoke a last-close callback.
                    if (!shared_state_->file_io.empty()) {
                        const std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
                        if (!admission || canonical != darwin::syscall::fcntl ||
                            !regular_file_open_descriptions_.contains(r[0]) || !shared_state_->file_io.only_reads())
                            return false;
                    }
                    if (!file_rename_effects_.empty() ||
                        shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) ||
                        duplicated_descriptors_.contains(r[0]) || kqueues_.contains(r[0]) ||
                        (canonical == darwin::syscall::duplicate_to && r[0] != r[1] &&
                            (r[1] < 3 || descriptor_guards_.contains(r[1]) ||
                                file_descriptors_.contains(r[1]) || virtual_descriptors_.contains(r[1]) ||
                                duplicated_descriptors_.contains(r[1]))))
                        return false;
                    ++host_poll_descriptor_generation_;
                    dispatch_bsd_descriptor_memory(cpu, canonical, true);
                    break;
                }
                switch (r[1]) {
                case darwin::fcntl_command::get_path: {
                    // F_GETPATH only reads the pinned lexical path. Exclude
                    // renames through copyout, independent of other file I/O.
                    const std::shared_lock lock { shared_state_->filesystem_mutex, std::try_to_lock };
                    if (!lock || !file_rename_effects_.empty() ||
                        shared_state_->filesystem_renames_pending.load(std::memory_order_acquire))
                        return false;
                    const auto dup = duplicated_descriptors_.find(r[0]);
                    const auto fd = dup == duplicated_descriptors_.end() ? r[0] : dup->second;
                    const auto path = file_descriptors_.find(fd);
                    if (path != file_descriptors_.end() && !rootfs_.empty() &&
                        (path->second.native().size() > UINT32_MAX - 2U ||
                            !data_output(r[2], static_cast<std::uint32_t>(path->second.native().size()) + 2U))) {
                        const auto relative = path->second.lexically_normal().lexically_relative(rootfs_.lexically_normal());
                        // The host root is not part of the guest path. A
                        // descriptor outside the root returns ENOENT.
                        if (!relative.empty() && *relative.begin() != "..") {
                            const auto length = relative == "." ? 0U : relative.generic_string().size();
                            if (length > UINT32_MAX - 2U || !data_output(r[2], static_cast<std::uint32_t>(length) + 2U))
                                return false;
                        }
                    }
                    dispatch_bsd_descriptor_memory(cpu, canonical, true);
                    break;
                }
                case darwin::fcntl_command::get_record_lock:
                case darwin::fcntl_command::get_ofd_lock:
                case darwin::fcntl_command::set_record_lock:
                case darwin::fcntl_command::set_record_lock_wait:
                case darwin::fcntl_command::set_ofd_lock:
                case darwin::fcntl_command::set_ofd_lock_wait:
                case darwin::fcntl_command::set_ofd_lock_timeout:
                case 10U: // F_SETLKWTIMEOUT
                    if (!try_lane_filesystem(cpu, canonical))
                        return false;
                    break;
                case darwin::fcntl_command::add_file_signatures_return: {
                    // Only use the existing generation-keyed result. A
                    // cold signature may need a large positional host read.
                    if ((!file_descriptors_.contains(r[0]) && !duplicated_descriptors_.contains(r[0])) ||
                        !memory_.private_anonymous_range(r[2], 16U) || !data_output(r[2], 8U) ||
                        !file_rename_effects_.empty())
                        return false;
                    const std::shared_lock lock { shared_state_->filesystem_mutex, std::try_to_lock };
                    if (!lock || shared_state_->filesystem_renames_pending.load(std::memory_order_acquire))
                        return false;
                    const auto dup = duplicated_descriptors_.find(r[0]);
                    const auto fd = dup == duplicated_descriptors_.end() ? r[0] : dup->second;
                    const auto file = regular_file_open_descriptions_.find(fd);
                    if (file == regular_file_open_descriptions_.end())
                        return false;
                    const auto host = file->second->host_descriptor();
                    if (shared_state_->shared_file_writer->pending() &&
                        shared_state_->shared_mapping_page_cache->pending_writeback(host))
                        return false;
                    if (!shared_state_->file_io.empty()) {
                        const std::unique_lock admission { shared_state_->file_io_mutex, std::try_to_lock };
                        if (!admission || shared_state_->file_io.conflicts_with_read(host))
                            return false;
                    }
                    if (!dispatch_file_signature_coverage(cpu, true))
                        return false;
                    break;
                }
                case darwin::fcntl_command::get_protection_class:
                    // Command 63 is a setter on early iOS 4. The metadata
                    // handler takes its own shared filesystem lock.
                    if (shared_state_->darwin_version < DarwinGeneration::Ios5 ||
                        !regular_file_open_descriptions_.contains(r[0]) ||
                        !shared_state_->file_io.empty() ||
                        shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) ||
                        !file_rename_effects_.empty() || shared_state_->shared_file_writer->pending())
                        return false;
                    [[fallthrough]];
                case darwin::fcntl_command::set_status_flags:
                case darwin::fcntl_command::set_no_sigpipe:
                case darwin::fcntl_command::set_no_cache:
                case darwin::fcntl_command::set_read_ahead:
                case darwin::fcntl_command::get_no_sigpipe:
                case darwin::fcntl_command::add_detached_signatures:
                case darwin::fcntl_command::add_file_signatures:
                case darwin::fcntl_command::static_content:
                case darwin::fcntl_command::single_writer:
                case 44U: // F_RDADVISE and F_FULLFSYNC return EINVAL on ARM32.
                case 51U:
                case darwin::fcntl_command::preallocate: // Unsupported on ARM32, preserve EINVAL.
                case darwin::fcntl_command::get_descriptor_flags:
                case darwin::fcntl_command::set_descriptor_flags:
                case darwin::fcntl_command::get_status_flags:
                    // mutex_ pins the slot. Shared open flags use a masked
                    // CAS, and socket options use their own locked update.
                    dispatch_bsd_descriptor_memory(cpu, canonical, true);
                    break;
                case darwin::fcntl_command::set_protection_class:
                case darwin::fcntl_command::get_protection_class_ios4:
                    return false;
                default:
                    // Every record-lock operation and data-protection setter
                    // is handled above. Preserve EBADF before unsupported EINVAL.
                    dispatch_bsd_descriptor_memory(cpu, canonical, true);
                    break;
                }
                break;
            case 299: case 300: // Legacy firmware assigns these to shared region calls.
                if (shared_state_->darwin_version < DarwinGeneration::Ios4)
                    return false;
                bsd_success(cpu, 0);
                break;
            case 305: { // psynch_cvwait, no mutex drop or scheduler transition
                if (r[13] > UINT32_MAX - 43U)
                    return false;
                // Validate all four overflow arguments before consuming anything.
                const auto flags = memory_.read_resident_u32(r[13] + 28U);
                const auto low = memory_.read_resident_u32(r[13] + 32U);
                const auto high = memory_.read_resident_u32(r[13] + 36U);
                const auto nanos = memory_.read_resident_u32(r[13] + 40U);
                if (!flags || !low || !high || !nanos)
                    return false;
                if (*high > INT32_MAX || *nanos >= 1'000'000'000U) {
                    bsd_error(cpu, darwin::error::invalid_argument);
                    break;
                }
                if (r[4] || (*flags & DarwinPsynchRuntime::process_shared_flag))
                    return false;
                const auto result = shared_state_->psynch_runtime->try_immediate_wait(
                    { process_.pid, static_cast<std::uint32_t>(cpu.processor_id()) }, 0,
                    DarwinPsynchWaitKind::Condition, r[0], r[1], r[3], *flags);
                if (!result)
                    return false;
                bsd_success(cpu, *result);
                break;
            }
            case 312: // Clearing private preposts never wakes a waiter.
                if (r[6] & DarwinPsynchRuntime::process_shared_flag)
                    return false;
                dispatch_bsd_psynch(cpu, number);
                break;
            case 297: case 298: case 301: case 306: case 307: {
                const auto flags = number == 301 ? r[5] : r[4];
                if (flags & DarwinPsynchRuntime::process_shared_flag) {
                    // Shared identity resolution can fault or detach a COW
                    // page. Its unmapped-address error is metadata-only.
                    if (memory_.accessible(r[0], 1U, MemoryPermission::None))
                        return false;
                    bsd_error(cpu, bsd_support::bad_address);
                    break;
                }
                const auto kind = number == 301 ? DarwinPsynchWaitKind::Mutex :
                    (number == 297 || number == 306) ? DarwinPsynchWaitKind::ReadLock :
                        DarwinPsynchWaitKind::WriteLock;
                // Resolve identity before entering the psynch lock. A private
                // prepost with no contenders needs no scheduler QoS query.
                const auto slot = cpu.processor_id();
                const auto id = number == 301 ? cached_thread_object_locked(slot) : 0U;
                const auto result = shared_state_->psynch_runtime->try_immediate_wait(
                    { process_.pid, static_cast<std::uint32_t>(slot) }, id, kind, r[0], r[1], r[3], flags);
                if (!result)
                    return false;
                bsd_success(cpu, *result);
                break;
            }
            default: {
                auto flags = (number == 302 || number == 303) ? r[5] : r[4];
                if (number == 304) {
                    if (r[13] > UINT32_MAX - 43U)
                        return false;
                    const auto word = memory_.read_resident_u32(r[13] + 40);
                    if (!word)
                        return false;
                    flags = *word;
                }
                const bool local_wake = allow_vm_mutations && native_thread_execution_ &&
                    poll_gate_.attached() && !(flags & DarwinPsynchRuntime::process_shared_flag);
                if (local_wake && (number == 303U || number == 304U)) {
                    // Resolve a directed signal exactly as the serial adapter
                    // does, releasing mach_mutex before taking the psynch lock.
                    std::optional<DarwinPsynchThread> target;
                    if (number == 304U && r[4]) {
                        const std::lock_guard lock { shared_state_->mach_mutex };
                        if (const auto object = mach_support::resolve_name_with_right(
                                *shared_state_, process_.pid, r[4], xnu::ipc::Right::Send)) {
                            if (const auto owner = mach_support::find_thread_owner(*shared_state_, *object))
                                target = DarwinPsynchThread { owner->first, owner->second };
                        }
                        if (!target) {
                            bsd_error(cpu, darwin::error::no_such_process);
                            break;
                        }
                    }
                    const auto generation = r[1] | (std::uint64_t { r[2] } << 32U);
                    const DarwinPsynchObject condition { r[0], std::nullopt };
                    auto& runtime = *shared_state_->psynch_runtime;
                    const auto outcome = number == 303U
                        ? runtime.broadcast_condition(process_.pid, condition, generation,
                              r[3] | (std::uint64_t { r[4] } << 32U), flags)
                        : runtime.signal_condition(process_.pid, condition, generation, r[3], flags, target);
                    // Only a waiter in this PID's private queue can complete,
                    // including the runtime's bounded directed-signal fallback.
                    if (!outcome.woken_threads.empty()) {
                        note_local_io_event_transition_locked();
                        cpu.request_host_checkpoint();
                    }
                    bsd_success(cpu, outcome.result);
                    break;
                }
                if (number == 304U && r[4])
                    return false;
                if (number == 302U && local_wake) {
                    // The private queue key includes this task's PID. The
                    // runtime commits grants before releasing its own lock.
                    // Local I/O invalidation drives the waiting continuation.
                    const auto outcome = shared_state_->psynch_runtime->drop_mutex(
                        process_.pid, { r[0], std::nullopt }, r[1], r[2], flags);
                    for (const auto& update : outcome.mutex_qos_updates) {
                        const auto processor = update.thread.processor;
                        auto resources = pthread_runtime_.resource_qos_overrides(processor);
                        resources.set_mutex(static_cast<std::uint32_t>(update.address), update.priority);
                        pthread_runtime_.set_resource_qos_overrides(processor, std::move(resources));
                        if (thread_qos_override_handler_)
                            pending_lane_qos_.insert(processor);
                    }
                    if (!outcome.woken_threads.empty() || !outcome.mutex_qos_updates.empty()) {
                        note_local_io_event_transition_locked();
                        cpu.request_host_checkpoint();
                    }
                    bsd_success(cpu, outcome.result);
                    break;
                }
                const auto result = shared_state_->psynch_runtime->try_uncontended_wake(
                    process_.pid, number, r[0], r[1], r[2], r[3], flags);
                if (!result)
                    return false;
                bsd_success(cpu, *result);
                break;
            }
            }
            if (lane_entry)
                charge_thread_entry(*lane_entry);
            task_syscalls_->record_unix();
            return true;
        }
        case 363: case 367: case 368: case 369: case 374: case 478: {
            if (!shared_state_->bsd_dispatch_table.has_direct_handler(number))
                return false;
            if (!enter_task())
                return false;
            const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
            if (number == 478 || number == 367 || number == 368) {
                if (policy_changed && (number == 368U || number == 478U) &&
                    policy_changed->load(std::memory_order_acquire))
                    requested_qos.reset();
                if (!dispatch_bsd_pthread(cpu, number, true, requested_qos))
                    return false;
                if (number == 368 && lane_entry && lane_entry->view)
                    lane_entry->view->signal_mask = signal_state_.mask(cpu.processor_id());
            } else if (!try_lane_kevent(cpu, number)) {
                return false;
            }
            if (lane_entry)
                charge_thread_entry(*lane_entry);
            task_syscalls_->record_unix();
            return true;
        }
        case 20: case 24: case 25: case 43: case 47: // process and credential IDs
        case CredentialGroups::get_syscall: case 355: // getgroups, getaudit
        case darwin::syscall::get_priority: case darwin::syscall::get_resource_usage:
        case kernel_bsd::interval_timer::get_syscall:
        case 52: case darwin::syscall::alternate_signal_stack:
        case 483: // csrctl
        case 362: // kqueue
        case 327: // issetugid
        case 116: // gettimeofday
        case darwin::syscall::kdebug_trace:
        case darwin::syscall::get_resource_limit:
        case 333: // __pthread_canceled
        case darwin::syscall::get_thread_identity:
        case 39: // getppid
        case darwin::syscall::get_process_group:
        case darwin::syscall::get_process_group_id:
        case darwin::syscall::get_session_id:
        case 372: // thread_selfid
            if (!shared_state_->bsd_dispatch_table.has_direct_handler(number))
                return false;
            break;
        default:
            return false;
        }
    }
    if (!enter_task())
        return false;
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    const auto& args = cpu.registers();
    if ((trap == 43U && !data_output(args[2], 8U)) ||
        ((trap == 44U || trap == 45U) && !data_output(args[2], 4U)) ||
        (trap == 46U && !data_output(args[1], 4U)) ||
        (trap == 94U && args[1] && !data_output(args[1], 8U)))
        return false;
    // mutex_ serializes the credential array, audit session, per-thread
    // signal state and descriptor table. No signal mask or stack is changed.
    // getpriority reads other process records under mach_mutex, as do
    // getitimer and RUSAGE_CHILDREN. RUSAGE_SELF calls into the scheduler.
    switch (number) {
    case CredentialGroups::get_syscall:
        if (args[0] && !data_output(args[1], process_.groups.count() * 4U))
            return false;
        break;
    case 355:
        if (!data_output(args[0], 24U))
            return false;
        break;
    case 52:
        if (args[0] && !data_output(args[0], 4U))
            return false;
        break;
    case darwin::syscall::alternate_signal_stack:
        if (args[0] || (args[1] && !data_output(args[1], 12U)))
            return false;
        break;
    case kernel_bsd::interval_timer::get_syscall:
        if (!data_output(args[1], 16U))
            return false;
        break;
    case darwin::syscall::get_resource_usage:
        if (args[0] != darwin::resource::rusage_children ||
            !data_output(args[1], darwin::resource::rusage_arm32_size))
            return false;
        break;
    case 483: // csrctl checks a mask or returns an immutable boot configuration.
        if (args[0] > 1U || args[2] != 4U ||
            (args[0] ? !data_output(args[1], 4U) :
                (!memory_.private_anonymous_range(args[1], 4U) ||
                    !memory_.accessible(args[1], 4U, MemoryPermission::Read))))
            return false;
        break;
    case 362:
        // An empty kqueue cannot schedule a worker. Invalidate descriptor
        // classifications just as dispatch_bsd does on a serial entry.
        ++host_poll_descriptor_generation_;
        break;
    default:
        break;
    }
    if (trap == 89 && !data_output(args[0], 8U))
        return false;
    if (number == darwin::syscall::get_resource_limit &&
        !data_output(args[1], darwin::resource::arm32_limit_size))
        return false;
    // The older ABI returns seconds and microseconds in r0/r1. Validate
    // all newer copyouts before dispatch can perform its first store.
    if (number == 116 && shared_state_->darwin_version >= DarwinGeneration::Ios10)
        for (const auto address : { args[0], args[1], args[2] })
            if (address && (address > UINT32_MAX - 8U || !data_output(address, 8U)))
                return false;
    if (lane_entry)
        charge_thread_entry(*lane_entry);
    if (number > INT32_MAX) {
        task_syscalls_->record_mach();
        dispatch_mach(cpu, trap);
    } else {
        task_syscalls_->record_unix();
        shared_state_->bsd_dispatch_table.dispatch(*this, cpu, number);
    }
    return true;
}

void CompatibilityKernel::dispatch(Cpu& cpu, std::uint32_t svc_immediate)
{
    const SvcDispatchDiagnostics diagnostics { output_, process_.pid, cpu,
        svc_immediate };
    execution::RegisterCallBatch* calls = nullptr;
    std::optional<BsdSyscallContext> bsd_entry;
    // A sibling may be executing with a cached credential or signal mask.
    // Drain before taking the task lock, including indirect syscall(0) entries.
    if (device_quiesce_ && svc_immediate == 0x80U) {
        const auto& r = cpu.registers();
        auto number = r[12];
        unsigned arg = 0;
        while (!number && arg < 7)
            number = r[arg++];
        if (is_credential_setter(number) || (number == 48 && arg < 6 && r[arg + 1]))
            device_quiesce_(process_.pid);
    }
    TaskEntryLock dispatch_lock { mutex_ };
    if (!pending_lane_qos_.empty())
        publish_lane_qos_locked();
    auto* entry = execution::KernelEntryScope::current();
    if (entry)
        charge_thread_entry(*entry);
    if (shared_state_->microstackshots.sample_due_within(
            shared_state_->clock.last_sampled_now(), 1'000'000)) {
        const auto sample_time = shared_state_->clock.now();
        if (shared_state_->microstackshots.claim_sample(sample_time))
            sample_microstackshot(cpu, sample_time);
    }
    static_cast<void>(hid_event_system_hle_.prepare_pending_event(
        memory_, cpu, process_.pid, svc_immediate));
    if (userland_hle_.dispatch(cpu, process_.pid, svc_immediate,
            cpu.accepts_svc_offers() ? &calls : nullptr)) {
        reap_stopped_audio_threads();
        if (calls && can_batch_svc(cpu)) {
            cpu.offer_register_calls(*calls, [this, &cpu](std::uint32_t count) {
                const std::lock_guard lock { mutex_ };
                userland_hle_.replay_register_calls(cpu, process_.pid, count);
            });
        }
    } else if (svc_immediate != 0x80) {
        trace_unknown(cpu, "SVC", svc_immediate);
        // An unexpected SVC immediate is an invalid instruction encoding for
        // the supported ARM userspace ABI, rather than an unimplemented kernel
        // entry. Keep that fatal policy explicit and separate from unknown-ABI
        // tracing.
        cpu.halt(Dynarmic::HaltReason::UserDefined4);
    } else if (cpu.registers()[12] == darwin::arm_fast_trap::syscall_number) {
        dispatch_arm_fast_trap(cpu);
    } else {
        const auto number = static_cast<std::int32_t>(cpu.registers()[12]);
        if (number < 0) {
            // ARM mach_absolute_time bypasses the ordinary trap entry counter.
            if (number != -3)
                task_syscalls_->record_mach();
            dispatch_mach(cpu,
                static_cast<std::uint32_t>(
                    -static_cast<std::int64_t>(number)));
        } else {
            // Count the outer entry only; syscall(0) redispatches internally.
            task_syscalls_->record_unix();
            bsd_entry = BsdSyscallContext { cpu.registers(), cpu.cpsr() };
            dispatch_bsd(cpu, static_cast<std::uint32_t>(number));
            // Only this task can change its own credentials. Any setter,
            // fork, exec, or return to the scheduler ends the snapshot.
            // Parent PID and process group can change externally.
            if (can_batch_svc(cpu)) {
                execution::SvcBatch::Results results;
                results.fixed = { { { 20, process_.pid }, { 24, process_.uid },
                    { 25, process_.effective_uid }, { 43, process_.effective_gid },
                    { 47, process_.gid } } };
                // Earlier ARM wrappers receive the time in registers. Later
                // kernels copy it to user pointers, so keep those on dispatch.
                if (shared_state_->darwin_version < DarwinGeneration::Ios10) {
                    results.sample = { 116, [this] {
                        return bsd_support::get_time_of_day(shared_state_->clock);
                    }, shared_state_->clock.wall_time_origin() };
                }
                cpu.offer_svc_results(std::move(results), [this](std::uint32_t count) {
                    const std::lock_guard lock { mutex_ };
                    task_syscalls_->record_unix(count);
                });
            }
        }
    }
    refresh_pending_event_processor_locked(cpu.processor_id(),
        bsd_entry ? &*bsd_entry : nullptr);
    // Wait membership, knotes, signals and descriptors publish at mutation.
    // A graphics submission can create asynchronous work without parking a
    // thread. Arm it once, including work submitted from an immediate SVC.
    if (poll_gate_.attached() &&
        ((!poll_gate_.interested(EventPollGate::Graphics) && graphics_poll_pending_locked()) ||
            (!poll_gate_.interested(EventPollGate::File) && shared_state_->file_io.owns(process_.pid))))
        invalidate_event_poll();
    if (!pending_thread_aborts_.empty())
        static_cast<void>(complete_thread_abort(cpu));
    if (signal_state_.ready(cpu.processor_id()) &&
        process_pending_signals(cpu.processor_id()))
        cpu.request_guest_preemption();
    static_cast<void>(deliver_pending_signal(cpu));
    if (process_.exited)
        cpu.halt(Dynarmic::HaltReason::UserDefined1);
    if (entry) {
        if (cpu.accepts_svc_offers())
            prepare_thread_entry_locked(cpu, *entry);
        else {
            entry->view.reset();
            entry->file_service_only = false;
        }
    }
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
    const hfs::Metadata& metadata)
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

    put32(0, metadata.device_number); // st_dev
    put32(4, metadata.permanent_id); // st_ino
    put16(8, static_cast<std::uint16_t>(metadata.mode)); // st_mode
    put16(10, static_cast<std::uint16_t>(std::min(metadata.link_count,
                  static_cast<std::uint32_t>(
                      std::numeric_limits<std::uint16_t>::max()))));
    put32(12, metadata.owner); // st_uid
    put32(16, metadata.group); // st_gid
    put32(20, 0); // st_rdev
    put32(24, static_cast<std::uint32_t>(metadata.access_time.seconds));
    put32(28, static_cast<std::uint32_t>(metadata.access_time.nanoseconds));
    put32(32, static_cast<std::uint32_t>(metadata.modification_time.seconds));
    put32(36,
        static_cast<std::uint32_t>(metadata.modification_time.nanoseconds));
    put32(40, static_cast<std::uint32_t>(metadata.change_time.seconds));
    put32(44, static_cast<std::uint32_t>(metadata.change_time.nanoseconds));
    put64(48, metadata.data_length); // st_size
    put64(56, (metadata.data_allocation_size + 511U) / 512U); // st_blocks
    put32(64, AddressSpace::page_size); // st_blksize
    put32(68, metadata.flags); // st_flags
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_device_stat(
    std::uint32_t address, std::uint32_t minor, bool character_device,
    std::uint16_t permissions)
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
                 (character_device ? 0020000U : 0060000U) | permissions));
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
    const hfs::Metadata& metadata)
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


    put32(0, metadata.device_number); // st_dev
    put16(4, static_cast<std::uint16_t>(metadata.mode)); // st_mode
    put16(6, static_cast<std::uint16_t>(std::min(metadata.link_count,
                 static_cast<std::uint32_t>(
                     std::numeric_limits<std::uint16_t>::max()))));
    put64(8, metadata.permanent_id); // st_ino
    put32(16, metadata.owner);
    put32(20, metadata.group);
    put32(24, 0); // st_rdev
    put_time(28, metadata.access_time);
    put_time(36, metadata.modification_time);
    put_time(44, metadata.change_time);
    put_time(52, metadata.creation_time);
    put64(60, metadata.data_length);
    put64(68, (metadata.data_allocation_size + 511U) / 512U);
    put32(76, AddressSpace::page_size);
    put32(80, metadata.flags);
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_device_stat64(
    std::uint32_t address, std::uint32_t minor, bool character_device,
    std::uint16_t permissions)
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
                 (character_device ? 0020000U : 0060000U) | permissions));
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
    put32(32, volume.device_number); // fsid[0]
    put32(36, volume.filesystem_type); // fsid[1]
    put32(48, volume.mount_flags);
    put_string(60, 15, "hfs");
    put_string(75, 90, volume.mount_point);
    put_string(165, 90, volume.mounted_device);
    return memory_.copy_in(address, bytes);
}

bool CompatibilityKernel::write_guest_statfs64(
    std::uint32_t address, const hfs::VolumeMetadata& volume)
{
    return memory_.copy_in(address, hfs::pack_statfs64(volume));
}

std::filesystem::path CompatibilityKernel::resolve_guest_path(
    const std::string& path, bool follow_final_symlink,
    std::optional<std::size_t> processor) const
{
    return bsd_support::resolve_guest_path(
        path_resolver_, working_directory(processor), path, follow_final_symlink);
}

std::optional<hfs::Metadata> CompatibilityKernel::query_hfs_metadata(
    const std::filesystem::path& path, bool follow_symlink,
    bool include_directory_entry_count, int host_descriptor,
    hfs::MetadataQueryFields fields) const
{
    auto metadata = hfs_metadata_.query(
        path, follow_symlink, include_directory_entry_count, host_descriptor, fields);
    if (!metadata)
        return std::nullopt;
    const std::shared_lock filesystem_lock { shared_state_->filesystem_mutex };
    apply_volume_metadata_locked(*metadata);
    return metadata;
}

void CompatibilityKernel::apply_volume_metadata_locked(hfs::Metadata& metadata) const
{
    kernel_bsd::set_volume_identity(metadata,
        kernel_bsd::mounted_volume_for_host_path(
            hfs_volumes_, rootfs_, shared_state_->mounts, metadata.host_path));
    if (const auto override =
            shared_state_->hfs_metadata_overrides.find(metadata.host_identity);
        override != shared_state_->hfs_metadata_overrides.end()) {
        hfs::MetadataProvider::apply_override(metadata, override->second);
    }
}

std::optional<std::vector<std::byte>>
CompatibilityKernel::query_hfs_named_attribute(
    const hfs::Metadata& metadata, bool follow_symlink, std::string_view name) const
{
    {
        const std::shared_lock filesystem_lock {
            shared_state_->filesystem_mutex
        };
        if (const auto inode =
                shared_state_->hfs_named_attribute_overrides.find(
                    metadata.host_identity);
            inode != shared_state_->hfs_named_attribute_overrides.end()) {
            if (const auto attribute = inode->second.find(std::string { name });
                attribute != inode->second.end()) {
                return attribute->second;
            }
        }
    }
    return hfs_metadata_.named_attribute(
        metadata.host_path, name, follow_symlink, metadata.host_descriptor);
}

std::vector<std::string> CompatibilityKernel::query_hfs_named_attributes(
    const hfs::Metadata& metadata, bool follow_symlink) const
{
    std::set<std::string> names;
    for (auto& name :
        hfs_metadata_.named_attributes(metadata.host_path, follow_symlink, metadata.host_descriptor)) {
        names.emplace(std::move(name));
    }
    {
        const std::shared_lock filesystem_lock {
            shared_state_->filesystem_mutex
        };
        if (const auto inode =
                shared_state_->hfs_named_attribute_overrides.find(
                    metadata.host_identity);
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
            note_descriptor_topology_changed();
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
