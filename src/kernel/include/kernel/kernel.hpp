// SPDX-License-Identifier: GPL-3.0-or-later
//
// Dispatch guest kernel calls and coordinate process, memory, device
// and IPC services.

#pragma once
#include "kernel/event_poll_gate.hpp"
#include "kernel/task_memory_statistics.hpp"

#include "kernel/darwin_file_guard.hpp"
#include "kernel/darwin_signal_state.hpp"
#include "kernel/persona_registry.hpp"
#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>
#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "device_state/darwin_configuration.hpp"
#include "device_state/lockdown_state.hpp"
#include "filesystem/hfs_metadata.hpp"
#include "filesystem/hfs_volume_layout.hpp"
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/darwin_notify_state_hle.hpp"
#include "foundation/device_model.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/output.hpp"
#include "foundation/host_process_image.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/scene_coordinator.hpp"
#include "foundation/system_button_input.hpp"
#include "foundation/touch_input.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/display.hpp"
#include "graphics/presentation_tracker.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/core_surface_hle.hpp"
#include "kernel/darwin_bpf_abi.hpp"
#include "kernel/darwin_pthread_runtime.hpp"
#include "kernel/darwin_tty_abi.hpp"
#include "kernel/hid_event_system_hle.hpp"
#include "kernel/iokit_method_hle.hpp"
#include "kernel/kernel_iokit_battery.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/mach_arm_thread_abi.hpp"
#include "kernel/mach_exception_delivery.hpp"
#include "kernel/mbx2d_hle.hpp"
#include "kernel/mobile_framebuffer_hle.hpp"
#include "kernel/offline_serial_device.hpp"
#include "kernel/opengles_hle.hpp"
#include "kernel/process_snapshot.hpp"
#include "kernel/ringer_switch_state.hpp"
#include "mach/xnu_scheduler.hpp"
#include "media/audio.hpp"
#include "media/audio_toolbox_hle.hpp"
#include "media/core_audio_hle.hpp"
#include "media/core_media_hle.hpp"
#include "network/apple80211_event_stream.hpp"
#include "network/apple80211_layout.hpp"
#include "network/host_network.hpp"
#include "network/system_configuration_hle.hpp"
#include "network/virtual_udp.hpp"
#include "network/wifi_state.hpp"

namespace ilemu {

namespace execution { struct KernelEntry; }
class MachOImage;
struct InstalledApplication;
struct KeventValue;
class WorkqueueQosProbe;

// Diagnostic sampling runs under the same task lock as the observed
// polls. Per-task counters avoid dynamic TLS lookups on Android lanes.
struct EventPollSampleBatch {
    std::uint64_t random { 1 }, samples {}, scans {}, redrives {};
    std::array<std::uint64_t, 6> nanoseconds {};
};
struct KeventProbeSampleBatch {
    std::uint64_t random { 1 }, samples {}, mach_batches {};
    std::array<std::uint64_t, 9> calls {}, misses {}, nanoseconds {};
};

class CompatibilityKernel {
public:
    enum class ProcessInheritance : std::uint8_t {
        Fork,
        SpawnExec,
    };

    struct TimerDeadlineSnapshot {
        std::uint64_t generation { };
        std::optional<std::uint64_t> deadline;
    };

    struct SchedulerYieldRequest {
        bool depress { };
        std::uint32_t duration_milliseconds { };
    };
    struct ChildStatus {
        enum class Kind { Exit, Stop };
        Kind kind;
        std::uint32_t pid, uid, status;
    };
    using ChildStatusHandler =
        std::function<void(std::uint32_t, const ChildStatus&)>;
    using ThreadCreateHandler = std::function<std::optional<std::size_t>(
        const std::array<std::uint32_t, 16>&, std::uint32_t)>;
    using ThreadTerminateHandler =
        std::function<bool(std::uint32_t, std::size_t)>;
    using ThreadStateQuery =
        std::function<bool(std::uint32_t, std::uint32_t, std::uint32_t,
            std::span<std::uint32_t>)>;
    using ThreadStateUpdateHandler = std::function<bool(
        std::uint32_t, std::uint32_t, std::uint32_t,
        std::span<const std::uint32_t>)>;
    using ThreadPointerUpdateHandler = std::function<bool(
        std::uint32_t, std::uint32_t, std::optional<std::uint32_t>)>;
    using ThreadAbortHandler =
        std::function<bool(std::uint32_t, std::uint32_t, bool)>;
    using ThreadRunnableHandler =
        std::function<bool(std::uint32_t, std::uint32_t, bool)>;
    using ProcessRunnableHandler =
        std::function<void(std::uint32_t, bool)>;
    using ProcessSocketsShutdownHandler =
        std::function<void(std::uint32_t, std::uint32_t)>;
    using ThreadWakeHandler =
        std::function<XnuThreadWakeResult(std::uint32_t, std::uint32_t)>;
    using ThreadSchedulingStateQuery = std::function<std::optional<XnuThreadState>(
        std::uint32_t, std::uint32_t)>;
    using ThreadStatisticsQuery = std::function<std::optional<XnuThreadStatistics>(
        std::uint32_t, std::uint32_t)>;
    using MachMessageWakeHandler =
        std::function<XnuThreadWakeResult(std::uint32_t, std::uint32_t)>;
    using ForkHandler = std::function<std::optional<std::uint32_t>(Cpu&)>;
    using SpawnCreateHandler =
        std::function<std::optional<std::uint32_t>(Cpu&)>;
    using ExecHandler = std::function<bool(
        Cpu&, PreparedProcessImage, std::vector<std::string>)>;
    struct SpawnAttributes {
        std::optional<std::uint32_t> mask;
        std::uint32_t defaults { };
        DarwinProcessType process_type { };
        XnuQosTier qos_clamp { };
        std::optional<DarwinProcessRole> role;
        std::optional<PersonaCredentials> persona;
    };
    using SpawnExecHandler = std::function<bool(std::uint32_t, PreparedProcessImage,
        std::vector<std::string>, bool,
        const SpawnAttributes&)>;
    using SchedulerRunnableQuery = std::function<bool(std::size_t)>;
    using LegacyThreadPolicyHandler =
        std::function<bool(std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t)>;
    using ThreadPolicyHandler = std::function<bool(std::uint32_t,
        std::uint32_t, std::uint32_t, std::span<const std::uint32_t>)>;
    enum class LegacyDaemonThreadAction { Background, Restore, SaveImportance };
    // SaveImportance returns false when the thread is no longer backgrounded,
    // so the caller applies its ordinary scheduling attributes instead.
    using LegacyDaemonThreadPolicyHandler = std::function<bool(std::size_t,
        LegacyDaemonThreadAction, std::int32_t)>;
    using ThreadQosOverrideHandler =
        std::function<bool(std::size_t, std::optional<std::int32_t>)>;
    using ThreadUserPromotionHandler = std::function<bool(std::size_t,
        std::size_t, XnuUserPromotionToken&, XnuUserPromotionAction)>;
    using TaskPriorityHandler = std::function<void(std::int32_t)>;
    using SchedulerPreemptionQuery = std::function<bool(std::size_t)>;
    using SignalDeliveryHandler =
        std::function<std::uint32_t(std::uint32_t, std::uint32_t)>;
    using TaskMemoryRegionQuery =
        std::function<std::optional<AddressSpace::MappingRegion>(
            std::uint32_t, std::uint32_t)>;
    using SharedTaskMemoryRange = AddressSpace::SharedMapping;
    using TaskMemoryShareQuery =
        std::function<std::optional<SharedTaskMemoryRange>(
            std::uint32_t, std::uint32_t, std::uint32_t)>;
    using MappedExecutableHandler =
        std::function<void(const std::filesystem::path&, std::uint32_t,
            std::uint32_t, std::uint64_t)>;

    CompatibilityKernel(AddressSpace& memory, Output& output,
        std::filesystem::path rootfs = { },
        DeviceModel device = DeviceModel::default_model(),
        std::optional<bool> activated = std::nullopt,
        LockdownCapabilities lockdown_capabilities = { },
        std::optional<DarwinConfiguration> configuration = std::nullopt,
        std::shared_ptr<DisplayState> display = { },
        UserlandHleRegistry::RoutinePolicy routine_policy =
            UserlandHleRegistry::RoutinePolicy::AllowHostAcceleration);

    // A child joins the existing boot's device namespace; it does not boot
    // another filesystem, display or audio service before inheriting it.
    enum class ChildTopology { Fresh, Inherit };
    CompatibilityKernel(AddressSpace& memory, const CompatibilityKernel& parent,
        std::optional<bool> activated = std::nullopt,
        LockdownCapabilities lockdown_capabilities = { },
        ChildTopology topology = ChildTopology::Inherit);

    void attach(Cpu& cpu);
    void set_key_store(std::shared_ptr<KeyStore> key_store)
    {
        shared_state_->key_store = std::move(key_store);
    }
    void set_simulated_screen_brightness_enabled(bool enabled)
    {
        shared_state_->panel_backlight.set_enabled(enabled);
    }
    void dispatch(Cpu& cpu, std::uint32_t svc_immediate);
    void set_device_quiesce_handler(std::function<void(std::uint32_t)> handler)
    {
        device_quiesce_ = std::move(handler);
    }
    void prepare_thread_entry(const Cpu&, execution::KernelEntry&);
    void charge_thread_entry(execution::KernelEntry&);
    [[nodiscard]] bool try_thread_dispatch(Cpu&, std::uint32_t immediate,
        std::optional<XnuThreadQosPolicy> requested_qos = {}, bool allow_vm_mutations = true,
        const std::atomic_bool* policy_changed = nullptr);
    [[nodiscard]] bool try_parallel_jit_svc(Cpu&, std::uint32_t immediate,
        std::optional<XnuThreadQosPolicy> requested_qos = {});
    // The host scheduler calls this only after committing a guest thread to
    // Waiting. Darwin workqueues use that transition to remove a blocked
    // worker from their active-concurrency count and start queued work on a
    // replacement worker when needed.
    void notify_thread_blocked(std::size_t processor);

    [[nodiscard]] ProcessContext& process() { return process_; }
    [[nodiscard]] const ProcessContext& process() const { return process_; }
    [[nodiscard]] std::vector<ProcessSnapshot> process_snapshots() const;
    [[nodiscard]] std::shared_ptr<GuestFileGenerationRegistry>
    guest_file_generation_registry() const
    {
        return shared_state_->guest_file_generation_registry;
    }
    [[nodiscard]] bool guest_file_mutations_pending() const noexcept
    {
        return shared_state_->guest_file_generation_registry->mutations_pending();
    }
    [[nodiscard]] std::vector<GuestFileMutationEvent> take_guest_file_mutations(
        std::size_t maximum_events);
    void clear_thread_io_policy(std::size_t processor_id);
    void exit_process(std::uint32_t status, std::uint32_t signal = 0);
    void notify_orphaned_process_groups(std::span<const std::uint32_t> targets);
    void notify_child_status(const ChildStatus& status);
    void set_child_status_handler(ChildStatusHandler handler)
    {
        child_status_handler_ = std::move(handler);
    }
    void set_thread_create_handler(ThreadCreateHandler handler)
    {
        thread_create_handler_ = std::move(handler);
    }
    void set_thread_terminate_handler(ThreadTerminateHandler handler)
    {
        thread_terminate_handler_ = std::move(handler);
    }
    void set_thread_state_query(ThreadStateQuery query)
    {
        thread_state_query_ = std::move(query);
    }
    void set_thread_state_update_handler(ThreadStateUpdateHandler handler)
    {
        thread_state_update_handler_ = std::move(handler);
    }
    void set_thread_pointer_update_handler(ThreadPointerUpdateHandler handler)
    {
        thread_pointer_update_handler_ = std::move(handler);
    }
    void set_thread_abort_handler(ThreadAbortHandler handler)
    {
        thread_abort_handler_ = std::move(handler);
    }
    void set_thread_runnable_handler(ThreadRunnableHandler handler)
    {
        thread_runnable_handler_ = std::move(handler);
    }
    void set_process_runnable_handler(ProcessRunnableHandler handler)
    {
        shared_state_->task_runnable_handler = handler;
        process_runnable_handler_ = std::move(handler);
    }
    void set_process_sockets_shutdown_handler(ProcessSocketsShutdownHandler handler)
    {
        process_sockets_shutdown_handler_ = std::move(handler);
    }
    void shutdown_process_sockets(std::uint32_t level);
    void shutdown_peer_sockets(std::uint32_t level);
    void set_thread_wake_handler(ThreadWakeHandler handler)
    {
        thread_wake_handler_ = std::move(handler);
    }
    void set_thread_scheduling_state_query(ThreadSchedulingStateQuery query)
    {
        thread_scheduling_state_query_ = std::move(query);
    }
    void set_task_statistics_query(TaskStatisticsQuery query)
    {
        task_statistics_query_ = std::move(query);
    }
    void set_thread_statistics_query(ThreadStatisticsQuery query)
    {
        thread_statistics_query_ = std::move(query);
    }
    void wait_for_file_page(Cpu& cpu, FilePageFault fault);
    [[nodiscard]] bool thread_wait_uninterruptible(std::size_t processor) const
    {
        return processor < uninterruptible_wait_slots_.size() &&
            uninterruptible_wait_slots_[processor].load() != 0;
    }
    [[nodiscard]] bool thread_awaits_host(std::size_t processor) const
    {
        return userland_hle_.pending_host_continuation(processor);
    }
    [[nodiscard]] HostCompletionTicket host_wait_ticket(std::size_t processor) const
    {
        return userland_hle_.pending_call_ticket(processor);
    }
    [[nodiscard]] std::uint64_t host_wait_sequence(std::size_t processor) const
    {
        return userland_hle_.pending_call_sequence(processor).value_or(0);
    }
    void set_mach_message_wake_handler(MachMessageWakeHandler handler)
    {
        mach_message_wake_handler_ = std::move(handler);
    }
    void set_fork_handler(ForkHandler handler)
    {
        fork_handler_ = std::move(handler);
    }
    void set_spawn_create_handler(SpawnCreateHandler handler)
    {
        spawn_create_handler_ = std::move(handler);
    }
    void set_process_image_preparer(std::shared_ptr<HostProcessImagePreparer> preparer)
    {
        process_image_preparer_ = std::move(preparer);
    }
    void set_exec_handler(ExecHandler handler)
    {
        exec_handler_ = std::move(handler);
    }
    void set_spawn_exec_handler(SpawnExecHandler handler)
    {
        spawn_exec_handler_ = std::move(handler);
    }
    void set_mapped_executable_handler(MappedExecutableHandler handler)
    {
        mapped_executable_handler_ = std::move(handler);
    }
    void set_scheduler_runnable_query(SchedulerRunnableQuery query)
    {
        scheduler_runnable_query_ = std::move(query);
    }
    void set_legacy_thread_policy_handler(LegacyThreadPolicyHandler handler)
    {
        legacy_thread_policy_handler_ = std::move(handler);
    }
    void set_thread_qos_override_handler(ThreadQosOverrideHandler handler)
    {
        thread_qos_override_handler_ = std::move(handler);
    }
    void clear_thread_pthread_state(std::size_t processor);
    void set_thread_user_promotion_handler(ThreadUserPromotionHandler handler)
    {
        thread_user_promotion_handler_ = std::move(handler);
    }
    // Called by serialized kernel/runtime lifecycle paths before slot reuse.
    void retire_thread_continuations(std::size_t processor);
    // Caller owns serial kernel dispatch, as for thread retirement.
    bool abort_thread(Cpu& cpu, bool safely, bool kernel_entry_pending);

    void set_thread_policy_handler(ThreadPolicyHandler handler)
    {
        thread_policy_handler_ = std::move(handler);
    }
    void set_legacy_daemon_thread_policy_handler(
        LegacyDaemonThreadPolicyHandler handler)
    {
        legacy_daemon_thread_policy_handler_ = std::move(handler);
    }
    void set_task_priority_handler(TaskPriorityHandler handler)
    {
        task_priority_handler_ = std::move(handler);
    }
    void set_scheduler_preemption_query(SchedulerPreemptionQuery query)
    {
        scheduler_preemption_query_ = std::move(query);
    }
    void set_signal_delivery_handler(SignalDeliveryHandler handler)
    {
        signal_delivery_handler_ = std::move(handler);
    }
    void set_task_memory_statistics_query(TaskMemoryStatisticsQuery query)
    {
        task_memory_statistics_query_ = std::move(query);
    }
    void set_task_memory_region_query(TaskMemoryRegionQuery query)
    {
        task_memory_region_query_ = std::move(query);
    }
    void set_task_memory_share_query(TaskMemoryShareQuery query)
    {
        task_memory_share_query_ = std::move(query);
    }
    [[nodiscard]] std::uint32_t deliver_signal(std::uint32_t signal,
        std::uint32_t sender_pid = 0, std::uint32_t sender_uid = 0);
    [[nodiscard]] std::optional<SchedulerYieldRequest> consume_scheduler_yield(
        std::size_t processor_id);
    [[nodiscard]] std::optional<XnuThreadId> consume_scheduler_handoff(
        std::size_t processor_id);
    void set_display_presenter(DisplayState::Presenter presenter)
    {
        display_state_->set_presenter(std::move(presenter));
    }
    void set_audio_sink(std::shared_ptr<AudioSink> sink)
    {
        audio_service_->set_sink(std::move(sink));
    }
    void set_audio_input(std::shared_ptr<AudioInput> input)
    {
        shared_state_->audio_input = std::move(input);
    }
    void set_camera_input(std::shared_ptr<CameraInput> input)
    {
        shared_state_->camera_input = std::move(input);
    }
    void set_sensor_input(std::shared_ptr<SensorInput> input)
    {
        shared_state_->sensors = std::move(input);
    }
    void set_battery_input(std::shared_ptr<BatteryInput> input)
    {
        shared_state_->battery = std::move(input);
    }
    void sync_battery()
    {
        if (!shared_state_->battery)
            return;
        const std::lock_guard lock { shared_state_->mach_mutex };
        kernel_iokit::battery::sync_locked(*shared_state_);
    }
    void set_audio_decoder(std::shared_ptr<AudioDecoder> decoder)
    {
        audio_service_->set_decoder(std::move(decoder));
    }
    [[nodiscard]] DisplayFrame capture_display_frame() const
    {
        return display_state_->capture_frame();
    }
    [[nodiscard]] std::uint64_t display_submitted_frames() const
    {
        return display_state_->presented_frames();
    }
    [[nodiscard]] std::uint64_t display_content_revision() const
    {
        return display_state_->content_revision();
    }
    [[nodiscard]] std::uint32_t display_content_owner_process_id() const
    {
        return display_state_->content_owner_process_id();
    }
    [[nodiscard]] std::uint64_t display_vsync_pulse_count() const
    {
        return shared_state_->display_vsync_pulse_count;
    }
    [[nodiscard]] std::optional<KernelSharedState::ForegroundTransitionSnapshot>
    foreground_transition_snapshot() const
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        return shared_state_->foreground_transition_snapshot;
    }
    void note_foreground_transition_content_change(
        std::uint32_t process_id, std::uint64_t content_revision)
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->note_foreground_transition_content_change_locked(
            process_id, content_revision);
    }
    void record_foreground_transition_display_submission(
        std::uint32_t process_id, std::uint64_t frame_sequence)
    {
        if (process_id == 0U)
            return;
        const auto content_revision = display_state_->content_revision();
        std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->mark_foreground_transition_locked(
            KernelSharedState::ForegroundTransitionMilestone::
                DestinationFirstFrame,
            process_id, frame_sequence);
        shared_state_->note_foreground_transition_content_change_locked(
            process_id, content_revision);
    }
    void mark_foreground_transition_input_complete()
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->mark_foreground_transition_input_complete_locked();
    }
    void mark_foreground_transition_stable()
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->mark_foreground_transition_stable_locked();
    }
    [[nodiscard]] std::optional<std::uint32_t> active_client_process_id() const
    {
        const auto pid = scene_coordinator_->active_client_pid();
        return pid ? std::optional { pid } : std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint32_t> foreground_application_process_id() const
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        return shared_state_->foreground_application_attempt_process_id;
    }
    struct ForegroundActivity {
        std::optional<std::uint32_t> process;
        bool launching { };
        bool transitioning { };
        std::uint64_t transition_generation { };
    };
    [[nodiscard]] ForegroundActivity foreground_activity() const
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto process = shared_state_->foreground_application_attempt_process_id;
        const auto& transition = shared_state_->foreground_transition_snapshot;
        const auto& attempts = shared_state_->application_launch_attempts;
        const auto attempt = process ? attempts.find(*process) : attempts.end();
        const bool launching = attempt != attempts.end() &&
            attempt->second.phase == KernelSharedState::ApplicationLaunchPhase::Launching;
        const bool pending = transition && transition->terminal_state ==
            KernelSharedState::ForegroundTransitionTerminalState::Pending;
        return { process, launching, launching || pending, pending ? transition->generation : 0U };
    }
    [[nodiscard]] bool system_ui_process() const noexcept
    {
        return system_ui_process_;
    }
    [[nodiscard]] std::optional<std::uint32_t> launching_application_process_id() const
    {
        const auto activity = foreground_activity();
        return activity.launching ? activity.process : std::nullopt;
    }
    void set_absolute_time_source(VirtualClock::CounterSource source,
        std::optional<execution::ClockOrigin> origin = std::nullopt)
    {
        shared_state_->clock.set_counter_source(std::move(source), origin);
    }
    [[nodiscard]] std::chrono::steady_clock::time_point sample_host_time() const
    {
        return std::chrono::steady_clock::time_point {
            std::chrono::nanoseconds { shared_state_->clock.sample_host_ns() } };
    }
    [[nodiscard]] std::uint64_t last_absolute_time() const
    {
        return shared_state_->clock.last_sampled_now();
    }
    [[nodiscard]] std::uint64_t current_absolute_time() const
    {
        return shared_state_->clock.now();
    }
    [[nodiscard]] std::uint64_t current_wall_time() const
    {
        return shared_state_->clock.wall_time();
    }
    [[nodiscard]] std::size_t bootstrap_checked_in_service_count() const;
    void set_wall_time(std::uint64_t unix_time_nanoseconds)
    {
        shared_state_->clock.set_wall_time(unix_time_nanoseconds);
    }
    void synchronize_wall_time(std::uint64_t unix_time_nanoseconds)
    {
        set_wall_time(unix_time_nanoseconds);
    }
    // Refreshes the process-local firmware framebuffer into the shared host
    // display. Most processes have no scanout surface and return immediately.
    bool refresh_display_scanout();
    // The default scanout may be imported into several task-local stores. Its
    // publishing task remains the owner whose address space drives scanout.
    [[nodiscard]] bool owns_display_scanout() const;
    [[nodiscard]] std::optional<std::uint32_t> display_scanout_producer() const;
    bool set_virtual_processor_count(std::size_t processor_count);
    void initialize_wifi(
        std::vector<std::string> preferred_networks, bool powered);
    // Keep the network stack and Wi-Fi driver available while hiding the
    // simulator access point from guest scans.
    void disable_wifi_network();
    // The runtime supplies its mandatory I/O executor. Embedded synchronous
    // callers retain their existing dispatch contract when none is installed.
    void set_file_mapping_preparer(std::shared_ptr<HostFileMappingPreparer> preparer)
    {
        const std::lock_guard lock { shared_state_->filesystem_mutex };
        shared_state_->file_mapping_preparer = std::move(preparer);
    }
    void set_host_file_completion_wake(std::function<void()> wake, bool reliable);
    void set_host_network_policy(HostNetworkPolicy policy)
    {
        host_network_policy_ = policy;
    }
    // Set before publishing the commpage or caching blocked waits.
    void set_native_thread_execution(bool enabled)
    {
        native_thread_execution_ = enabled;
    }
    [[nodiscard]] WifiSnapshot wifi_snapshot() const
    {
        return wifi_state_->snapshot();
    }
    [[nodiscard]] std::optional<darwin::network::InterfaceSnapshot>
    network_interface_snapshot(std::string_view name) const;
    [[nodiscard]] std::vector<darwin::route::Entry> route_snapshot() const;
    void enqueue_baseband_input(std::span<const std::byte> bytes);
    void set_baseband_receive_eof(bool eof);
    void set_baseband_capture_enabled(bool enabled);
    void set_baseband_transmit_sink(
        bsd::baseband_device::State::TransmitSink sink);
    [[nodiscard]] bool enqueue_text_input(std::string_view utf8);
    void enqueue_touch_input(const TouchInput& input,
        std::optional<std::uint64_t> timestamp = std::nullopt);
    void enqueue_system_button(const SystemButtonInput& input);
    // Returns the live receive owner of the firmware's hardware-input service.
    // Host scheduling may use this identity as a bounded dependency hint; the
    // Guest still owns event routing, thread state, and priority.
    [[nodiscard]] std::optional<std::uint32_t>
    graphics_input_receiver_process_id() const;
    void set_ringer_switch_active(bool active);
    void toggle_ringer_switch();
    [[nodiscard]] bool can_register_application() const;
    [[nodiscard]] bool register_installed_application(
        const InstalledApplication& app, std::function<void(bool)> completion);
    [[nodiscard]] bool display_powered_on() const;
    [[nodiscard]] std::uint8_t display_backlight_level() const;
    [[nodiscard]] std::vector<std::byte> take_baseband_output();
    void inherit_process_state(const CompatibilityKernel& parent,
        std::uint32_t child_pid,
        ProcessInheritance inheritance = ProcessInheritance::Fork,
        std::size_t parent_processor = 0);
    void prepare_exec(std::size_t processor_id);
    void apply_spawn_attributes(const SpawnAttributes& attributes);
    void install_loaded_image_hle(
        Cpu& cpu, std::shared_ptr<const MachOImage> image);
    void set_process_image(std::string_view guest_path,
        std::span<const std::byte> code_signature_entitlements = { },
        const MachOImage* dynamic_linker = nullptr,
        const MachOImage* executable = nullptr);
    void set_process_arguments(const std::vector<std::string>& arguments,
        const std::vector<std::string>& environment);
    [[nodiscard]] const std::map<std::size_t, PendingWait>&
    pending_waits() const
    {
        return pending_waits_;
    }
    bool complete_wait(Cpu& cpu);
    bool deliver_pending_mach(Cpu& cpu);
    bool deliver_pending_io(Cpu& cpu);
    [[nodiscard]] std::optional<std::size_t> pending_mach_receiver_processor(
        std::uint32_t object);
    [[nodiscard]] std::vector<std::uint32_t> queued_mach_dependency_providers();
    void queued_mach_dependency_providers(std::vector<std::uint32_t>& providers);
    void collect_foreground_ipc_boosts(std::chrono::steady_clock::time_point now,
        std::vector<std::uint32_t>& out) const;
    // Scheduler-facing event dispatch. A guest thread can block in only one
    // syscall at a time, so this avoids probing every unrelated pending table.
    [[nodiscard]] bool has_pending_event(std::size_t processor) const;
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    deferrable_process_image_deadline(std::size_t processor,
        std::chrono::steady_clock::time_point now,
        std::chrono::milliseconds max_defer = std::chrono::milliseconds { 1200 }) const;
    // Account for a retained image in scan order without completing its syscall.
    [[nodiscard]] bool defer_process_image_delivery(std::size_t processor,
        std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] EventDelivery deliver_pending_event_outcome(Cpu& cpu);
    [[nodiscard]] bool deliver_pending_event(Cpu& cpu)
    {
        return deliver_pending_event_outcome(cpu) == EventDelivery::CompletedRunnable;
    }
    bool handle_cpu_exception(Cpu& cpu, const CpuRunResult& result);
    [[nodiscard]] bool cpu_exception_pending(std::size_t slot) const
    { return exception_delivery_.waiting(slot); }
    // Collect only blocked CPU contexts whose readiness may have changed. The
    // kernel owns the topology/generation/deadline gate so an idle frontend has
    // an O(1) fast path and never rediscovers wait state by scanning CPUs.
    // Caller storage retains capacity and remains independent of kernel state
    // while delivering candidates changes the pending wait topology.
    using PollEpoch = EventPollGate::Epoch;
    [[nodiscard]] PollEpoch poll_epoch() const;
    [[nodiscard]] std::uint64_t indexed_io_generation() const
    {
        return shared_state_->descriptor_generation();
    }
    [[nodiscard]] std::uint64_t indexed_file_generation() const
    {
        return shared_state_->io_generations->file.load(std::memory_order_acquire) +
            poll_gate_.signal()->dirty->page_completions.load(std::memory_order_acquire);
    }
    // The serial poll owner samples reverse links before releasing the VM.
    [[nodiscard]] bool has_mach_poll_subscriptions() const noexcept
    {
        return !pending_mach_subscription_.mask.none() || !workqueue_mach_subscription_.mask.none();
    }
    void service_shared_events();
    // Attach once during runtime configuration, before any guest dispatch.
    void attach_event_poll_signal(const std::shared_ptr<EventPollGate::DirtySet>& dirty);
    void enable_graphics_fast_paths();
    void set_event_poll_slot(std::size_t slot) noexcept { poll_gate_.reindex(slot); }
    [[nodiscard]] std::size_t event_poll_slot() const noexcept { return poll_gate_.slot(); }
    [[nodiscard]] const EventPollGate& event_poll_gate() const noexcept { return poll_gate_; }
    void invalidate_event_poll() noexcept { poll_gate_.invalidate(); }
    [[nodiscard]] bool needs_event_poll(std::uint64_t now, std::int64_t host_ns) const noexcept
    {
        return poll_gate_.due(now, host_ns);
    }
    [[nodiscard]] bool poll_interested_in_io() const noexcept
    {
        return poll_gate_.interested(EventPollGate::Io);
    }
    [[nodiscard]] bool poll_interested_in_hid() const noexcept
    {
        return poll_gate_.interested(EventPollGate::Hid);
    }
    [[nodiscard]] bool mach_topology_changed_since(std::uint64_t observed) const noexcept
    {
        return shared_state_->mach_queue_generation.topology_changed_since(observed);
    }
    [[nodiscard]] bool mach_notification_complete_for(std::uint64_t sampled) const noexcept
    {
        return shared_state_->mach_queue_generation.notification_complete_for(sampled);
    }
    enum class PollMode { Local, Shared, Indexed };
    EventPublication pending_event_poll_candidates(std::vector<std::size_t>& processors,
        PollMode mode, bool file_changed);
    // Complete each nonempty JIT batch before recording the gate in the index.
    [[nodiscard]] EventPublication finish_event_poll_delivery();
    // Bound frontend sleeps while host work is pending, independently of
    // guest timer deadlines. Reuse the indexed readiness/polling state.
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    next_host_event_poll_deadline(bool use_poll_interest = false);
    [[nodiscard]] std::chrono::steady_clock::time_point next_file_poll_deadline(
        std::chrono::steady_clock::time_point now) const;
    [[nodiscard]] std::uint64_t mach_message_generation() const
    {
        return shared_state_->mach_queue_generation_snapshot();
    }
    // The wake is consumed once. Only host-tagged events carry a physical
    // sequence for latency attribution. A firmware relay has none.
    struct GraphicsInputWake {
        std::optional<std::uint64_t> physical_sequence;
    };
    [[nodiscard]] std::optional<GraphicsInputWake>
    take_last_delivered_graphics_input(std::size_t processor);
    // Native physical-input callbacks remain interactive through their guest
    // continuations; periodic sensor samples do not carry this preference.
    void visit_interactive_input_processors(
        const std::function<void(std::size_t)>& visitor)
    {
        std::lock_guard lock { mutex_ };
        hid_event_system_hle_.visit_interactive_processors(process_.pid, visitor);
    }
    [[nodiscard]] const HidEventQueue& hid_event_queue() const
    {
        return shared_state_->hid_event_queue;
    }
    [[nodiscard]] std::optional<std::uint64_t> next_timer_deadline() const;
    [[nodiscard]] TimerDeadlineSnapshot timer_deadline_snapshot() const;
    // Capture shared device/IPC timers once for a scheduler batch; each task
    // still contributes its own wait and workqueue deadlines.
    [[nodiscard]] TimerDeadlineSnapshot shared_timer_deadline_snapshot() const;
    [[nodiscard]] TimerDeadlineSnapshot timer_deadline_snapshot(
        const TimerDeadlineSnapshot& shared) const;
    [[nodiscard]] std::optional<std::uint64_t>
    next_display_vsync_deadline() const;
    void set_panel_cadence(std::uint64_t period, std::uint64_t anchor);
    // Owner of the earliest registered pulse, independent of this kernel task.
    [[nodiscard]] std::optional<std::uint32_t> next_display_vsync_process() const;
    [[nodiscard]] std::optional<std::size_t> display_vsync_receiver_processor();
    [[nodiscard]] std::optional<std::size_t> display_vsync_callback_processor();
    void clear_display_observations()
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        shared_state_->clear_display_observations_locked(process_.pid);
    }
    struct DisplayVSyncSchedulingSnapshot {
        // Blocked receive, bounded unread continuation, or delivered receiver
        // awaiting the real firmware NotifyFunc boundary.
        std::optional<std::size_t> dependency;
        // Earlier queued notification on the same edge. Fall back to
        // dependency if its last receiver is no longer runnable.
        std::optional<std::size_t> preceding_receiver;
        // Last processor observed at NotifyFunc, resolved when a callback is pending.
        std::optional<std::size_t> callback;
        using Pulse = KernelSharedState::IOKitDisplayVSync::Pulse;
        Pulse pending_pulse {};
        // NotifyFunc has begun but SwapEnd has not retired its sequence.
        struct Inflight {
            std::size_t processor;
            std::uint64_t sequence, registration;
            std::uint32_t connection, thread_object;
            std::uint64_t image_epoch;
            std::chrono::steady_clock::time_point started;
            Pulse pulse {};
            bool operator==(const Inflight&) const = default;
        };
        boost::container::small_vector<Inflight, 1> inflight;
        bool callback_pending { };
        std::optional<std::chrono::steady_clock::time_point> queued_at;
    };
    // Read the related host scheduling hints under one ownership boundary.
    // Reuse only until Guest execution or event delivery can change them.
    [[nodiscard]] DisplayVSyncSchedulingSnapshot
    display_vsync_scheduling_snapshot();
    void advance_absolute_time(std::uint64_t deadline);
    void advance_time_by(std::uint64_t interval);
    // The clock is shared by every process, while device registrations are
    // process-local. The boot scheduler calls this for sibling kernels after
    // advancing the shared clock through one representative kernel.
    void service_time_dependent_devices(std::uint64_t deadline);
    [[nodiscard]] std::uint64_t local_device_timer_generation_snapshot() const noexcept
    {
        return shared_state_->local_device_timer_generation_snapshot();
    }
    [[nodiscard]] std::optional<std::uint64_t> next_local_device_timer_deadline() const
    {
        const auto local = local_device_timer_deadlines();
        if (local.interval && local.audio)
            return std::min(*local.interval, *local.audio);
        return local.interval ? local.interval : local.audio;
    }
    // The control owner shares one snapshot across siblings. A local
    // timer mutation or a shared publication still takes the full path.
    // Returns this sibling's earliest next local device deadline (interval/audio).
    [[nodiscard]] std::optional<std::uint64_t> service_sibling_devices_if_due(
        std::uint64_t now, TimerDeadlineSnapshot& shared)
    {
        if (shared.generation != shared_state_->kernel_event_generation_snapshot())
            shared = shared_timer_deadline_snapshot();
        const auto local = next_local_device_timer_deadline();
        if ((shared.deadline && *shared.deadline <= now) || (local && *local <= now)) {
            service_time_dependent_devices(now);
            return next_local_device_timer_deadline();
        }
        return local;
    }
    [[nodiscard]] std::string wait_reason(std::size_t processor) const;

private:
    CompatibilityKernel(AddressSpace& memory, Output& output,
        std::filesystem::path rootfs, DeviceModel device,
        std::optional<bool> activated, LockdownCapabilities lockdown_capabilities,
        std::optional<DarwinConfiguration> configuration,
        std::shared_ptr<DisplayState> display,
        const CompatibilityKernel* parent,
        UserlandHleRegistry::RoutinePolicy routine_policy,
        ChildTopology topology = ChildTopology::Fresh);

    friend class BsdDispatchTable;
    friend class MachDispatchTable;
    struct CreatedGuestThread {
        std::size_t processor { };
        std::uint32_t port_name { };
    };

    void enqueue_system_button_impl(
        const SystemButtonInput& input, bool force_home_transition);
    // Host-originated graphics events are published directly into the shared
    // Mach queues. Unlike a guest mach_msg send, that path has no sender CPU
    // from which to wake the receiver, so notify each owning runtime after
    // publishing the queue entry.
    void wake_graphics_input_receivers();
    void publish_ringer_switch_change(bool active);

    struct MachMessageRequest {
        std::uint32_t address { };
        std::uint32_t bits { };
        std::uint32_t remote_port { };
        std::uint32_t local_port { };
        std::uint32_t identifier { };
    };

    struct AioCompletion {
        std::uint32_t descriptor { };
        std::shared_ptr<FileIoOperation> operation;
    };

    struct DirectoryEntry {
        std::string name;
        std::uint8_t type { };
        std::uint32_t catalog_id { };
    };

    void prepare_thread_entry_locked(const Cpu&, execution::KernelEntry&) const;
    static bool is_credential_setter(std::uint32_t number);
    void dispatch_arm_fast_trap(Cpu& cpu);
    [[nodiscard]] bool can_batch_svc(const Cpu& cpu) const;
    [[nodiscard]] bool can_dispatch_parallel(const Cpu&) const;
    [[nodiscard]] bool can_continue_thread(const Cpu& cpu, bool check_io = true) const;
    void dispatch_bsd(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_process_sockets(Cpu& cpu);
    [[nodiscard]] bool dispatch_bsd_pthread(Cpu& cpu, std::uint32_t number,
        bool thread_only = false, std::optional<XnuThreadQosPolicy> requested_qos = {});
    void dispatch_bsd_psynch(Cpu& cpu, std::uint32_t number);
    void apply_psynch_mutex_qos(DarwinPsynchRuntime::MutexQosUpdates updates);
    void publish_lane_qos_locked();
    bool try_ulock_wait_mismatch(Cpu& cpu);
    void dispatch_bsd_ulock(Cpu& cpu, std::uint32_t number);
    bool register_bsd_pthread(Cpu& cpu);
    bool set_bsd_pthread_qos(Cpu& cpu);
    [[nodiscard]] bool apply_workqueue_qos_policy(
        std::uint32_t processor, const DarwinWorkqueueItem& item);
    [[nodiscard]] bool boost_workqueue_qos(
        std::uint32_t processor, std::optional<std::int32_t> priority);
    [[nodiscard]] bool service_bsd_workqueue(Cpu* requesting_cpu);
    [[nodiscard]] DarwinPthreadRuntime::ActiveWorkers workqueue_active_workers(
        std::optional<std::uint32_t> returning_processor = std::nullopt) const;
    void dispatch_bsd_filesystem_metadata(Cpu& cpu, std::uint32_t number);
    struct PollClockSample {
        std::optional<std::uint64_t> guest;
        std::chrono::steady_clock::time_point host { std::chrono::steady_clock::time_point::max() };
    };
    [[nodiscard]] bool request_workqueue_kevents(Cpu* requesting_cpu, PollClockSample* clock = nullptr);
    [[nodiscard]] bool prepare_workqueue_kevent_upcall(
        std::array<std::uint32_t, 16>& state,
        const DarwinWorkqueueWorker& worker,
        const DarwinWorkqueueItem& item);
    void dispatch_bsd_nosys(Cpu& cpu, bool send_sigsys);
    void dispatch_bsd_coalition(Cpu& cpu);
    [[nodiscard]] std::optional<std::uint32_t> thread_object_for_processor(
        std::size_t processor) const;
    [[nodiscard]] std::optional<CreatedGuestThread> create_guest_thread(
        const std::array<std::uint32_t, 16>& state, std::uint32_t cpsr,
        bool start_suspended, std::uint32_t initial_signal_mask,
        std::uint32_t& kernel_error);
    void dispatch_bsd_aio(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_audit_session(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_fileport(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_platform(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_signal_mask(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] std::uint32_t signal_process(
        std::uint32_t target_pid, std::uint32_t signal);
    void dispatch_bsd_signal_wait(Cpu& cpu);
    void dispatch_bsd_signal_return(Cpu& cpu);
    bool complete_signal_wait(Cpu& cpu, bool interrupted = false);
    void return_waited_signal(Cpu& cpu, std::uint32_t signal, std::uint32_t output);
    void reset_signal_actions_for_exec();
    void discard_ignored_signal(std::uint32_t signal);
    bool process_pending_signals(std::size_t processor);
    bool deliver_pending_signal(Cpu& cpu);
    bool complete_cpu_exception(Cpu& cpu, const MachExceptionDelivery::Completion& completion);
    [[nodiscard]] bool caught_signal_ready(std::size_t processor) const
    {
        return caught_signals_ && (signal_state_.ready(processor) & caught_signals_) && can_deliver_signal(processor);
    }
    [[nodiscard]] bool can_deliver_signal(std::size_t processor) const;
    bool interrupt_thread_wait(Cpu& cpu, bool restart);
    bool transition_signal_stop(bool stopped, std::uint32_t signal = 0,
        std::optional<std::uint32_t> continuation_pid = std::nullopt);
    [[nodiscard]] std::uint32_t deliver_signal_to_thread(
        std::uint32_t signal, std::optional<std::size_t> processor,
        std::uint32_t sender_pid, std::uint32_t sender_uid);
    void dispatch_bsd_process(Cpu& cpu, std::uint32_t number);
    void dispatch_fork(Cpu& cpu, bool vfork);
    void complete_fork(Cpu& cpu, bool vfork);
    void dispatch_wait(Cpu& cpu, bool information = false);
    void record_bsd_sleep();
    [[nodiscard]] ProcessResourceUsage collect_resource_usage() const;
    bool try_wait(Cpu& cpu, PendingWait& request);
    void dispatch_bsd_posix_semaphore(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_semaphore_operation(Cpu& cpu, std::uint32_t number, bool lane);
    void release_process_mach_rights();
    void release_process_descriptors();
    [[nodiscard]] bool release_file_descriptor(std::uint32_t descriptor);
    void release_close_on_exec_descriptors();
    [[nodiscard]] bool dispatch_bsd_process_credentials(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_process_information(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_memorystatus(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_process_role(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_process_policy(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_process_spawn(
        Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_filesystem(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_lseek(Cpu& cpu);
    void dispatch_bsd_readlink(Cpu& cpu, const std::string& path);
    bool dispatch_on_lane(Cpu&, std::uint32_t number,
        std::optional<XnuThreadQosPolicy> requested_qos, bool allow_vm_mutations,
        const std::atomic_bool* policy_changed);
    bool try_lane_filesystem(Cpu& cpu, std::uint32_t number);
    bool try_lane_file_read(Cpu& cpu, std::uint32_t fd, bool positioned);
    void dispatch_bsd_getdirentries(Cpu& cpu, bool extended_entries);
    bool try_lane_getattrlist(Cpu& cpu);
    void dispatch_bsd_statfs_locked(Cpu& cpu, std::uint32_t number,
        const std::string& path, bool virtual_path);
    bool open_vnode_locked(Cpu& cpu, std::filesystem::path host, std::uint32_t flags, bool lane);
    void open_simple_device(Cpu& cpu, std::string_view kind, std::uint32_t flags);
    std::filesystem::path resolve_read_path(const Cpu& cpu, const std::string& path,
        bool follow, bool ordinary = false) const;
    void apply_volume_metadata_locked(hfs::Metadata& metadata) const;
    void dispatch_bsd_directory_attributes(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] const std::vector<DirectoryEntry>* cached_directory_entries(
        const std::filesystem::path& path, std::uint32_t& error,
        std::uint32_t* change_token = nullptr);
    [[nodiscard]] bool dispatch_bsd_filesystem_control(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_filesystem_ownership(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_filesystem_locking(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_record_locking(
        Cpu& cpu, std::uint32_t command, bool thread_only = false);
    void release_record_locks_for_descriptor(std::uint32_t fd);
    [[nodiscard]] bool dispatch_bsd_filesystem_persistence(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_filesystem_timestamps(
        Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_descriptor_memory(Cpu& cpu, std::uint32_t number, bool thread_only = false);
    bool dispatch_file_signature_coverage(Cpu& cpu, bool cache_only);
    void dispatch_bsd_fstat(Cpu& cpu, std::uint32_t number,
        bool filesystem_locked = false);
    [[nodiscard]] bool lane_mach_receive_safe_locked(const PendingMachReceive& receive,
        std::uint32_t member, const KernelSharedState::MachMessage& message,
        bool allow_ool_mapping = false) const;
    bool try_lane_mach_send(Cpu& cpu, std::uint32_t trap, bool allow_vm_mutations, bool concurrent_io);
    bool try_synchronous_mach_rpc(Cpu& cpu, std::uint32_t trap, bool allow_vm_mutations,
        std::span<const std::byte> bytes);
    bool try_anonymous_vm_map_locked(Cpu& cpu, std::span<const std::byte> bytes);
    [[nodiscard]] bool dispatch_bsd_shared_region(
        Cpu& cpu, std::uint32_t number);
    [[nodiscard]] const DyldSharedCache* dyld_shared_cache_for(
        const std::filesystem::path& path, int descriptor = -1);
    [[nodiscard]] bool dispatch_bsd_debug(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool dispatch_bsd_security(Cpu& cpu, std::uint32_t number, bool lane = false);
    void dispatch_bsd_csr(Cpu& cpu);
    void dispatch_bsd_persona(Cpu& cpu);
    [[nodiscard]] std::uint32_t read_spawn_persona(
        std::uint32_t descriptor, SpawnAttributes& attributes);
    void dispatch_bsd_stackshot(Cpu& cpu, std::uint32_t number);
    void sample_microstackshot(Cpu& cpu, std::uint64_t now);
    diagnostic_snapshot::Task capture_diagnostic_task(std::uint32_t pid);
    diagnostic_snapshot::Thread capture_diagnostic_thread(std::uint32_t pid,
        std::uint32_t processor, std::uint32_t object,
        std::span<const std::uint32_t> registers);
    void dispatch_bsd_getentropy(Cpu& cpu);
    void dispatch_bsd_code_signing(Cpu& cpu, bool require_audit_token = false);
    void dispatch_bsd_socket(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_kqueue(Cpu& cpu, std::uint32_t number,
        std::optional<std::uint32_t> lane_flags = {}, std::span<const KeventValue> changes = {});
    [[nodiscard]] bool workqueue_worker_transition_quiet_locked() const;
    [[nodiscard]] bool lane_workqueue_quiet_locked(std::span<const KeventValue> changes) const;
    bool try_lane_kevent(Cpu& cpu, std::uint32_t number);
    static bool indexed_kevent_change_safe(const KeventValue& change);
    void clear_workqueue_servicer_locked(std::size_t processor);
    void dispatch_bsd_guarded_file(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_network_policy(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_nexus(Cpu& cpu, std::uint32_t number);
    void dispatch_bsd_nexus_options(Cpu& cpu, nexus::Controller& controller, bool set);
    void refresh_network_policy_clients();
    bool reject_guarded_descriptor(Cpu& cpu, std::uint32_t fd, std::uint32_t flags);
    struct LaneSysctl {
        std::array<std::uint32_t, 4> mib { };
        std::string_view oid_name;
        std::uint32_t mib_count { };
        std::uint32_t size { };
    };
    void dispatch_bsd_events(Cpu& cpu, std::uint32_t number,
        std::optional<LaneSysctl> lane_sysctl = {});
    [[nodiscard]] bool dispatch_bsd_poll(Cpu& cpu, bool lane);
    void dispatch_bsd_select(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] bool ioctl_bpf_device(Cpu& cpu, std::uint32_t fd);
    [[nodiscard]] bool create_kernel_control_socket(Cpu& cpu);
    [[nodiscard]] bool connect_kernel_control_socket(Cpu& cpu);
    [[nodiscard]] bool ioctl_kernel_control_socket(Cpu& cpu);
    [[nodiscard]] bool name_kernel_control_socket(Cpu& cpu, bool peer);
    [[nodiscard]] bool write_kernel_control_socket(
        Cpu& cpu, std::uint32_t fd, std::span<const std::byte> bytes);
    void dispatch_bsd_signal(Cpu& cpu, std::uint32_t number);
    void dispatch_mach(Cpu& cpu, std::uint32_t trap);
    void dispatch_mach_clock_trap(Cpu& cpu, std::uint32_t trap);
    void dispatch_mach_semaphore_trap(Cpu& cpu, std::uint32_t trap);
    void dispatch_mach_task_trap(Cpu& cpu, std::uint32_t trap);
    void dispatch_mach_scheduler_trap(Cpu& cpu, std::uint32_t trap);
    void dispatch_mach_timer_trap(Cpu& cpu, std::uint32_t trap);
    void dispatch_mach_voucher_trap(Cpu& cpu, std::uint32_t trap,
        std::optional<std::uint32_t> lane_capacity = {});
    struct MachVoucherCreation {
        std::uint32_t error;
        std::uint32_t name;
    };
    [[nodiscard]] MachVoucherCreation create_mach_voucher(
        std::uint32_t host_name, std::span<const std::byte> recipes);

    [[nodiscard]] bool dispatch_mach_port_kernel_rpc_trap(
        Cpu& cpu, std::uint32_t trap, bool lane = false);
    [[nodiscard]] bool dispatch_mach_vm_kernel_rpc_trap(
        Cpu& cpu, std::uint32_t trap, bool lane = false);
    void dispatch_mach_message(Cpu& cpu,
        std::optional<std::uint32_t> receive_address = std::nullopt);
    [[nodiscard]] bool dispatch_mach_host_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_voucher_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_host_special_port_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_processor_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_port_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_port_context_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_port_limit_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_port_membership_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_port_query_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_task_vm_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_task_info_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_exception_ports_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_thread_state_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_thread_lifecycle_message(
        Cpu& cpu, const MachMessageRequest& request);
    void dispatch_mach_thread_self_trap(Cpu& cpu);
    [[nodiscard]] bool dispatch_mach_vm_inherit_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_vm_copy_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_vm_read_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_vm_purgable_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_vm_memory_entry_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_vm_map_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_vm_remap_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_vm_region_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_rights_message(
        Cpu& cpu, const MachMessageRequest& request);
    [[nodiscard]] bool dispatch_mach_notification_message(
        Cpu& cpu, const MachMessageRequest& request);
    void bsd_success(
        Cpu& cpu, std::uint32_t value, std::uint32_t second_value = 0);
    void bsd_error(Cpu& cpu, std::uint32_t error);
    void bsd_socket_write_error(Cpu& cpu, std::uint32_t fd, std::uint32_t error);
    void signal_socket_write_error(std::uint32_t error, const SocketOptions* options);
    [[nodiscard]] bool unmap_memory(
        Cpu& cpu, std::uint32_t address, std::uint32_t size,
        bool thread_only = false);
    void trace_unknown(Cpu& cpu, std::string kind, std::uint32_t number);
    [[nodiscard]] std::filesystem::path resolve_guest_path(
        const std::string& path, bool follow_final_symlink = true,
        std::optional<std::size_t> processor = std::nullopt) const;
    [[nodiscard]] std::filesystem::path resolve_guest_path(const Cpu& cpu,
        const std::string& path, bool follow_final_symlink = true) const;
    [[nodiscard]] const std::filesystem::path& working_directory(
        std::optional<std::size_t> processor = std::nullopt) const;
    [[nodiscard]] bool dispatch_bsd_directory(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] std::optional<std::string> read_guest_path_at(
        Cpu& cpu, std::uint32_t directory_fd, std::uint32_t path_address);
    [[nodiscard]] std::optional<std::string> guest_path_at(
        Cpu& cpu, std::uint32_t directory_fd, std::string path);
    // The caller holds shared_state_->filesystem_mutex.
    void persist_hfs_metadata(
        const hfs::Metadata& metadata, hfs::MetadataOverride& update);
    [[nodiscard]] std::optional<hfs::Metadata> query_hfs_metadata(
        const std::filesystem::path& path, bool follow_symlink,
        bool include_directory_entry_count = true,
        int host_descriptor = -1,
        hfs::MetadataQueryFields fields = hfs::MetadataQueryFields::All) const;
    [[nodiscard]] std::optional<FseventFileInfo> fsevent_file_info(
        const std::filesystem::path& path) const;
    void publish_fsevent(FseventType type, const std::filesystem::path& source,
        std::optional<std::filesystem::path> destination = {},
        std::optional<FseventFileInfo> source_info = {},
        std::optional<FseventFileInfo> destination_info = {},
        std::uint32_t owner = 0);
    [[nodiscard]] bool ioctl_fsevents(Cpu& cpu, std::uint32_t fd);
    [[nodiscard]] bool read_fsevents(Cpu& cpu,
        const std::shared_ptr<FseventRead>& read, std::uint32_t address,
        std::uint32_t size, const std::vector<GuestReadVector>& vectors);
    [[nodiscard]] std::optional<std::vector<std::byte>>
    query_hfs_named_attribute(const hfs::Metadata& metadata,
        bool follow_symlink, std::string_view name) const;
    [[nodiscard]] std::vector<std::string> query_hfs_named_attributes(
        const hfs::Metadata& metadata, bool follow_symlink) const;
    [[nodiscard]] std::uint32_t file_descriptor_limit() const;
    [[nodiscard]] std::optional<std::uint32_t> allocate_file_descriptor() const;
    void copy_kqueue_descriptor_state(
        std::uint32_t source, std::uint32_t destination);
    [[nodiscard]] std::shared_ptr<bsd::RegularFileOpenDescription>
    ensure_regular_file_open_description(std::uint32_t fd);
    [[nodiscard]] std::shared_ptr<bsd::RegularFileOpenDescription>
    open_file_description_locked(const std::filesystem::path& path, std::uint32_t access);
    bool write_guest_stat(std::uint32_t address, const hfs::Metadata& metadata);
    bool write_guest_device_stat(
        std::uint32_t address, std::uint32_t minor, bool character_device,
        std::uint16_t permissions = 0640);
    bool write_guest_kqueue_stat(std::uint32_t address,
        std::uint64_t pending_event_count, bool stat64_layout);
    bool write_guest_stat64(std::uint32_t address, const hfs::Metadata& metadata);
    bool write_guest_device_stat64(
        std::uint32_t address, std::uint32_t minor, bool character_device,
        std::uint16_t permissions = 0640);
    bool write_guest_statfs(
        std::uint32_t address, const hfs::VolumeMetadata& volume);
    bool write_guest_statfs64(
        std::uint32_t address, const hfs::VolumeMetadata& volume);
    std::size_t install_mapped_user_image(Cpu& cpu,
        const std::filesystem::path& image_path, std::uint32_t mapping_address,
        std::uint32_t mapping_size, std::uint64_t file_offset,
        bool shared_cache_mapping = false,
        std::shared_ptr<const MachOImage> parsed_image = { }, int descriptor = -1);
    void install_commpage(bool reuse_resident = false);
    void configure_darwin_notify_state();
    struct PendingMachSend {
        KernelSharedState::MachSendWaiters::Handle ticket;
        std::array<std::uint32_t, 7> arguments;
        std::optional<std::uint32_t> receive_address;
        std::uint32_t caller_header_size;
    };
    void begin_mach_receive(Cpu& cpu, std::optional<std::uint32_t> receive_address);
    void post_mach_send(Cpu& cpu, KernelSharedState::MachMessage&& message,
        std::uint32_t caller_header_size, bool kernel_service,
        std::optional<std::uint32_t> receive_address, std::unique_lock<std::mutex>& mach_lock,
        bool scheduler_completion = false);
    std::optional<XnuThreadId> enqueue_user_mach_message_locked(Cpu& cpu,
        KernelSharedState::MachMessage&& message, std::uint32_t owner, bool no_waiter);
    bool complete_pending_mach_send(Cpu& cpu);
    bool complete_thread_abort(Cpu& cpu);
    void complete_timer(Cpu& cpu, const PendingTimer& pending,
        std::uint32_t result);
    [[nodiscard]] bool mach_receive_poll_required_locked(
        const PendingMachReceive& pending, std::uint64_t now) const;
    bool deliver_pending_mach_if_ready_locked(
        Cpu& cpu, bool waking_blocked_receiver);
    [[nodiscard]] std::optional<std::size_t>
    preferred_pending_mach_receiver_locked(std::uint32_t queued_port, bool include_completed = true);
    bool deliver_pending_mach_locked(Cpu& cpu, bool waking_blocked_receiver);
    struct MachReceiveResult {
        std::uint32_t status { };
        std::uint32_t message_size { };
        std::uint32_t copied_size { };
    };
    struct KeventDataBuffer {
        std::uint32_t address { };
        std::uint32_t remaining { };
    };
    [[nodiscard]] std::optional<MachReceiveResult> receive_mach_message_locked(
        PendingMachReceive& receive, bool queued_receiver,
        bool waking_blocked_receiver,
        std::list<KernelSharedState::MachMessage>* selected_queue = nullptr,
        std::uint32_t selected_member = 0);
    [[nodiscard]] std::optional<MachReceiveResult> receive_kevent_mach_message(
        const KeventRegistration& registration, std::size_t processor,
        bool waking_blocked_receiver, std::uint32_t data_address = 0U,
        std::uint32_t data_size = 0U);
    bool deliver_pending_io_locked(Cpu& cpu);
    std::optional<bool> deliver_pending_resource_wait_locked(Cpu& cpu);
    std::optional<bool> deliver_pending_thread_wait_locked(Cpu& cpu);
    bool deliver_pending_descriptor_wait_locked(Cpu& cpu);
    bool deliver_pending_kevent_locked(Cpu& cpu);
    std::shared_ptr<FileIoOperation> prepare_file_io(Cpu& cpu, std::uint32_t fd,
        FileIoOperation::Kind kind, std::uint32_t address, std::size_t size,
        std::optional<std::uint64_t> position = std::nullopt,
        std::vector<GuestReadVector> vectors = {}, bool asynchronous = false);
    void wait_for_file_io(Cpu& cpu, std::shared_ptr<FileIoOperation> operation);
    void service_file_io();
    bool copy_file_io_input(FileIoOperation& operation);
    bool deliver_pending_file_io(Cpu& cpu);
    bool deliver_pending_aio_suspend(Cpu& cpu);
    void abandon_file_io();
    void dispatch_bsd_filesystem_rename(Cpu& cpu);
    bool deliver_pending_file_rename(Cpu& cpu);
    void service_completed_file_renames();
    bool filesystem_dispatch_conflicts_with_rename(Cpu& cpu, std::uint32_t number) const;
    bool defer_filesystem_dispatch(Cpu& cpu, std::uint32_t number);
    bool deliver_pending_filesystem_dispatch(Cpu& cpu);
    struct PendingFileMapping {
        std::array<std::uint32_t, 7> arguments { };
        std::filesystem::path path;
        VmMappingAttributes attributes;
        std::shared_ptr<FileMappingPreparation> preparation;
        std::shared_ptr<FilePageCache> cache;
        AddressSpace::PageMappingMode mode { AddressSpace::PageMappingMode::CopyOnWrite };
    };
    void dispatch_bsd_mmap(Cpu& cpu);
    void complete_bsd_mapping(Cpu& cpu, PendingFileMapping mapping);
    bool deliver_pending_file_mapping(Cpu& cpu);
    using ProcessImageCommit = std::function<void(Cpu&, PreparedProcessImage)>;
    void prepare_process_image(Cpu& cpu, std::string path,
        std::vector<std::string> arguments, std::uint32_t invalid_image_error,
        ProcessImageCommit commit);
    bool deliver_pending_process_image(Cpu& cpu);
    struct MachPollDependency {
        // Observations use only the bucket watermark, never object identity.
        MachPollDependency(std::uint32_t object, std::uint64_t observed)
            : bucket { xnu::ipc::ReceiveQueueGeneration::bucket(object) }, generation { observed } { }
        explicit MachPollDependency(const PendingMachReceive& receive)
            : bucket { receive.queue_bucket }, generation { receive.observed_queue_generation } { }
        std::size_t bucket;
        std::uint64_t generation;
    };
    using MachPollDependencies = boost::container::small_vector<MachPollDependency, 4>;
    [[nodiscard]] bool mach_poll_snapshot_valid_locked() const;
    [[nodiscard]] bool mach_poll_sources_current_locked() const;
    [[nodiscard]] bool mach_poll_clean_locked() const;
    [[nodiscard]] bool subscribe_workqueue_sources_locked();
    using KqueueTable = std::map<std::uint32_t, std::vector<KeventRegistration>>;
    [[nodiscard]] bool workqueue_poll_clean_locked(KqueueTable::const_iterator queue) const;
    [[nodiscard]] bool workqueue_poll_clean_locked() const
    {
        return workqueue_poll_clean_locked(workqueue_entry_locked());
    }
    [[nodiscard]] bool graphics_poll_pending_locked() const;
    [[nodiscard]] bool pending_mach_poll_snapshot_current_locked(
        std::uint64_t io_generation, bool indexed) const;
    [[nodiscard]] std::optional<std::uint64_t> local_timer_deadline_locked() const;
    [[nodiscard]] std::optional<std::uint64_t> pending_hid_sample_deadline() const;
    [[nodiscard]] bool pending_hid_poll_required_locked(
        std::uint64_t delivery_generation) const;
    struct PendingIoPollCache;
    [[nodiscard]] bool append_pending_io_mach_dependencies_locked(
        std::size_t processor, std::uint64_t io_generation, const PendingIoPollCache* cached);
    [[nodiscard]] std::uint64_t io_event_generation_snapshot_locked() const;
    void note_local_io_event_transition_locked(bool descriptors_changed = false) noexcept;
    void note_kevent_changes_locked() noexcept;
    [[nodiscard]] std::uint32_t socket_io_object_locked(std::uint32_t fd) const;
    [[nodiscard]] std::uint8_t descriptor_interest_locked(std::uint32_t fd,
        IoObjectGeneration::Mask& objects) const;
    [[nodiscard]] std::uint8_t wait_interest_locked(std::size_t processor,
        IoObjectGeneration::Mask& objects, bool& host_probe_possible) const;
    struct IoSample {
        std::uint64_t local, io, vnode, process, fsevents, objects;
        [[nodiscard]] std::uint64_t scoped(std::uint8_t interest) const;
    };
    [[nodiscard]] IoSample sample_io_locked(bool sample_objects = true) const;
    struct DescriptorPollSample {
        IoSample io;
        std::uint64_t mach;
    };
    [[nodiscard]] std::optional<DescriptorPollSample> sample_blocking_poll_locked() const
    {
        // Host snapshot redispatch already has a delivery-side observation.
        if (!poll_gate_.attached() || jit_delivery_)
            return std::nullopt;
        return DescriptorPollSample { sample_io_locked(), mach_message_generation() };
    }
    void remember_blocking_poll_locked(std::size_t processor, const DescriptorPollSample& before);
    [[nodiscard]] bool published_io_current_locked() const;
    [[nodiscard]] bool snapshot_io_current_locked() const;
    [[nodiscard]] std::uint64_t scoped_io_generation_locked(std::uint8_t interest) const;
    // A candidate scan shares the samples taken after EventPollGate::begin().
    // Delivery outside the scan always takes a fresh observation.
    struct PendingIoScan {
        PendingIoPollCache* cached;
        std::uint32_t waits;
        std::uint64_t io_generation, mach_generation, guest_now;
        std::chrono::steady_clock::time_point host_now;
        bool deadline_due;
        const PendingTimer* timer;
    };
    [[nodiscard]] bool pending_io_poll_required_locked(
        std::size_t processor, const PendingIoScan* scan = nullptr);
    [[nodiscard]] bool pending_io_mach_observation_current_locked(
        std::size_t processor, std::uint64_t observed,
        MachPollDependencies* dependencies = nullptr) const;
    void remember_pending_io_not_ready_locked(std::size_t processor,
        std::uint64_t io_generation, std::uint64_t mach_generation, const IoSample& before);
    struct HostSocketWatch {
        std::uint32_t fd;
        std::shared_ptr<HostSocket> socket;
        std::uint8_t events;
        std::shared_ptr<HostSocketEvents::Subscription> subscription;
    };
    using HostSocketRequests = boost::container::flat_map<std::uint32_t,
        std::pair<std::shared_ptr<HostSocket>, std::uint8_t>>;
    using VisitedDescriptors = boost::container::flat_set<std::uint32_t>;
    std::uint64_t host_sockets_generation_ { 1 };
    std::pair<std::uint64_t, std::uint64_t> workqueue_socket_watch_stamp_ { };
    struct SocketWatchStamp {
        std::uint64_t descriptors, sockets;
        std::uint32_t queue;
        bool operator==(const SocketWatchStamp&) const = default;
    };
    std::unordered_map<std::size_t, SocketWatchStamp> socket_watch_stamps_;
    HostSocketRequests workqueue_socket_requests_;
    VisitedDescriptors workqueue_visited_;
    std::vector<std::uint32_t> workqueue_qos_buckets_;
    boost::container::small_vector<std::size_t, 16> workqueue_qos_candidates_;
    // Automatic EV_ONESHOT removal and EV_DISPATCH disabling during
    // copyout also advance the legacy host-poll stamp. Include both edges
    // without invalidating socket watches on unrelated knote updates.
    std::uint64_t descriptor_topology_generation_ { 1 };
    std::uint64_t knote_layout_generation_ { 1 };
    [[nodiscard]] std::uint64_t socket_watch_generation() const noexcept
    {
        return descriptor_topology_generation_ + host_poll_descriptor_generation_;
    }
    [[nodiscard]] std::uint64_t descriptor_source_generation() const noexcept
    {
        return socket_watch_generation() + knote_layout_generation_;
    }
    void note_descriptor_topology_changed(bool namespace_only = false) noexcept;
    [[nodiscard]] std::size_t defunct_socket_count() const noexcept;
    struct DescriptorInterest {
        std::uint64_t generation {};
        std::uint32_t fd {};
        std::uint8_t sources {};
        bool workqueue_descriptors {};
        bool workqueue_indirect {};
        bool host_probe_possible {};
        IoObjectGeneration::Mask objects;
    };
    [[nodiscard]] const DescriptorInterest& descriptor_sources_locked(std::uint32_t fd) const;
    mutable std::array<DescriptorInterest, 4> descriptor_interests_ {};
    // Keep the workqueue's root mask across collisions with ordinary fds.
    mutable DescriptorInterest workqueue_interest_ {};
    mutable std::uint64_t workqueue_interest_generation_ {};
    mutable boost::container::small_vector<std::uint32_t, 16> descriptor_pending_;
    mutable boost::container::flat_set<std::uint32_t> descriptor_visited_;
    struct EmptyKqueue {
        const KeventRegistration* entries {};
        std::size_t count {};
        std::uint64_t generation {}, mach {}, process {};
        std::optional<std::uint64_t> timer;
    };
    std::array<EmptyKqueue, 4> empty_kqueues_ {};
    void collect_host_socket_requests(std::uint32_t fd, std::uint8_t events,
        HostSocketRequests& requests, VisitedDescriptors& visited) const;
    [[nodiscard]] HostSocketRequests host_readiness_requests(
        const std::array<std::uint32_t, 16>& registers, std::uint32_t number) const;
    void update_host_socket_watches(std::size_t processor,
        const HostSocketRequests& requests, bool snapshot = false);
    void refresh_host_socket_watches(std::size_t processor);
    [[nodiscard]] bool defer_host_readiness(Cpu& cpu, std::uint32_t number);
    [[nodiscard]] std::optional<bool> deliver_host_readiness(Cpu& cpu);
    void close_host_socket_waits(std::uint32_t fd);
    [[nodiscard]] std::optional<std::uint64_t>
    pending_io_deadline_locked(std::size_t processor) const;
    [[nodiscard]] bool is_descriptor_only_io_wait_locked(
        std::size_t processor) const noexcept;
    [[nodiscard]] std::chrono::steady_clock::time_point
    descriptor_host_probe_deadline_locked(std::uint32_t fd,
        bool want_read, bool want_write) const;
    [[nodiscard]] std::chrono::steady_clock::time_point
    pending_io_host_probe_deadline_locked(std::size_t processor) const;
    [[nodiscard]] bool pending_io_requires_host_poll_locked(
        std::size_t processor) const;
    [[nodiscard]] bool has_pending_event_locked(
        std::size_t processor) const;
    struct BsdSyscallContext {
        std::array<std::uint32_t, 16> registers;
        std::uint32_t cpsr;
    };
    void refresh_pending_event_processor_locked(std::size_t processor,
        const BsdSyscallContext* entry = nullptr, bool retiring_candidate = false);
    void note_timer_deadline_transition(bool poll = true) noexcept;
    void note_wait_deadline_transition(bool poll) noexcept
    {
        ++queue_deadline_generation_;
        note_timer_deadline_transition(poll);
    }
    void note_queue_deadline_transition(bool poll = true) noexcept
    {
        ++kqueue_deadline_topology_generation_;
        note_wait_deadline_transition(poll);
    }
    void note_local_device_timer_transition() noexcept;
    [[nodiscard]] bool socket_defunct(std::uint32_t fd) const;
    [[nodiscard]] std::optional<std::uint32_t> defunct_socket_send_error(
        std::uint32_t fd, std::uint32_t flags) const;
    bool receive_socket_message(
        Cpu& cpu, std::uint32_t fd, GuestReceiveMessage& message);
    bool send_socket_message(Cpu& cpu, std::uint32_t fd,
        std::uint32_t message_address, std::uint32_t flags);
    bool send_host_socket_bytes(Cpu& cpu, std::uint32_t fd,
        std::vector<std::byte> bytes, std::vector<std::byte> destination,
        bool nonblocking);
    bool receive_bpf_bytes(
        Cpu& cpu, std::uint32_t fd, std::uint32_t address, std::uint32_t size,
        std::span<const GuestReadVector> vectors = {});
    bool write_bpf_bytes(
        Cpu& cpu, std::uint32_t fd, std::uint32_t address, std::uint32_t size);
    [[nodiscard]] bool bpf_descriptor_readable(std::uint32_t fd,
        std::uint64_t* read_generation = nullptr) const;
    bool receive_socket_bytes(Cpu& cpu, std::uint32_t fd, std::uint32_t address,
        std::uint32_t size, const GuestSocketAddressOutput& source = {},
        std::span<const GuestReadVector> vectors = {}, bool peek = false);
    [[nodiscard]] std::optional<std::uint32_t> socket_type(
        std::uint32_t descriptor) const;
    bool copy_socket_address(std::uint32_t address,
        std::uint32_t length_address,
        std::span<const std::byte> socket_address);
    // Completes a local-stream accept when a connection is queued. A false
    // return means the blocking call must remain suspended.
    bool complete_host_accept(Cpu& cpu, std::uint32_t listener_fd,
        const GuestSocketAddressOutput& output);
    bool complete_unix_accept(Cpu& cpu, std::uint32_t listener_fd,
        const GuestSocketAddressOutput& output);
    [[nodiscard]] std::optional<std::uint32_t> install_host_socket(
        std::shared_ptr<HostSocket> socket);
    void dispatch_apple80211_ioctl(
        Cpu& cpu, std::uint32_t fd, std::string_view name);
    void apply_wifi_transition(
        const WifiSnapshot& before, const WifiSnapshot& after);
    void post_network_event(std::string_view interface_name,
        std::uint32_t event_subclass, std::uint32_t event_code,
        std::optional<darwin::network::InterfaceSnapshot> address_snapshot =
            std::nullopt);
    void post_data_link_event(
        std::string_view interface_name, std::uint32_t event_code);
    using SystemEventSocket = KernelSharedState::SystemEventSocket;
    void set_system_event_filter(
        SystemEventSocket& socket, const std::array<std::uint32_t, 3>& filter);
    [[nodiscard]] bool route_message_available(std::uint32_t fd) const;
    [[nodiscard]] std::optional<KernelSharedState::RouteSocketMessage>
    consume_route_message(std::uint32_t fd);
    void post_route_message(std::vector<std::byte> bytes, std::uint8_t family,
        std::optional<std::uint64_t> receiver_socket = std::nullopt);
    void synchronize_interface_routes(
        std::string_view interface_name, std::uint8_t family);
    [[nodiscard]] std::optional<KernelSharedState::DescriptorTransfer>
    export_descriptor(std::uint32_t fd) const;
    [[nodiscard]] std::optional<std::uint32_t> import_descriptor(
        const KernelSharedState::DescriptorTransfer& transfer);
    // Most descriptor kinds have zero or one instance in a given task.
    static auto find_descriptor(auto& table, std::uint32_t fd)
    {
        if (table.empty())
            return table.end();
        if (table.size() == 1)
            return table.begin()->first == fd ? table.begin() : table.end();
        return table.find(fd);
    }
    // Flat-map offsets survive reallocations. Check the key on every hit
    // since close, dup or accept can shift entries while a knote is parked.
    struct SocketLookup {
        std::size_t pair {}, options {};
    };
    mutable std::array<SocketLookup, 16> socket_lookups_ {};
    static auto find_socket_entry(const auto& table, std::uint32_t fd, std::size_t& offset)
    {
        if (table.size() <= 1)
            return !table.empty() && table.begin()->first == fd ? table.begin() : table.end();
        // Retain the lower bound even on misses. Pipes have pair state but
        // no socket options, and other backends have no pair entry. Validate
        // both sides of a cached gap in case fd reuse shifted the flat map.
        if (offset < table.size()) {
            const auto cached = table.nth(offset);
            if (cached->first == fd)
                return cached;
            if (cached->first > fd && (!offset || (cached - 1)->first < fd))
                return table.end();
        } else if (table.rbegin()->first < fd)
            return table.end();
        const auto entry = table.lower_bound(fd);
        offset = table.index_of(entry);
        return entry != table.end() && entry->first == fd ? entry : table.end();
    }

    [[nodiscard]] bool inactive_pair_read_locked(std::uint32_t fd) const
    {
        // The observation belongs to the open endpoint, so it survives
        // knote churn without assuming that a reused fd is the same pipe.
        // Listener backlogs and defunct sockets have independent producers.
        const auto& pairs = socket_pair_endpoints_;
        const auto offset = socket_lookups_[fd % socket_lookups_.size()].pair;
        if (offset >= pairs.size())
            return false;
        const auto entry = pairs.nth(offset);
        if (entry->first != fd)
            return false;
        const auto& endpoint = entry->second;
        const auto& observed = endpoint.observed_read;
        return !observed.readable && observed.pair_generation &&
            observed.pair_generation == endpoint.description->lifetime->readiness_generation.load(
                std::memory_order_acquire) &&
            (unix_listener_states_.empty() || !unix_listener_states_.contains(fd)) &&
            (socket_options_.empty() || !socket_defunct(fd));
    }
    [[nodiscard]] bool descriptor_readable(std::uint32_t fd,
        std::uint64_t* read_generation = nullptr) const;
    [[nodiscard]] const SocketPairEndpoint::ReadObservation& observe_pair_read(
        const SocketPairEndpoint& endpoint, bool defunct = false,
        const KernelSharedState::UnixListener* listener = nullptr) const;
    struct KqueueReadPath {
        std::uint32_t fd;
        const KqueueReadPath* parent;
    };
    [[nodiscard]] bool descriptor_backend_readable(std::uint32_t fd,
        std::uint64_t* read_generation, bool listening, std::uint32_t* available,
        const HostSocket** host = nullptr, const KqueueReadPath* path = nullptr) const;
    [[nodiscard]] bool descriptor_writable(std::uint32_t fd,
        const SocketPairEndpoint** pair = nullptr, const HostSocket** host = nullptr) const;
    using DescriptorPollVisited = boost::container::flat_map<std::uint32_t,
        bool, std::less<std::uint32_t>,
        boost::container::small_vector<std::pair<std::uint32_t, bool>, 16>>;
    [[nodiscard]] bool descriptor_requires_host_poll(
        std::uint32_t fd) const;
    [[nodiscard]] bool descriptor_requires_host_poll(std::uint32_t fd,
        DescriptorPollVisited& visited) const;
    [[nodiscard]] bool descriptor_valid(std::uint32_t fd) const;
    [[nodiscard]] std::uint16_t descriptor_poll_revents(
        std::int32_t fd, std::uint16_t events) const;
    // EVFILT_MACHPORT reports the task-local receive name that currently has a
    // queued message. For a port set this is the ready member, not the set
    // name.
    [[nodiscard]] std::optional<std::uint32_t> ready_mach_kevent_name(
        const KeventRegistration& registration,
        MachMessageQos* message_qos = nullptr) const;
    // A batch borrows the task's name table and topology only while it
    // holds mach_mutex. Every reacquisition must refresh both observations.
    struct MachKeventSnapshot {
        xnu::ipc::MachNamespaceTable::TaskLookup names;
        std::uint64_t topology;
    };
    [[nodiscard]] MachKeventSnapshot mach_kevent_snapshot_locked() const
    {
        return { shared_state_->mach_namespaces.ipc_task(process_.pid),
            shared_state_->mach_queue_generation.topology_snapshot() };
    }
    // Called under mach_mutex after a failed probe. No queue can satisfy
    // an absent name. Use the task's one-shot namespace wake until it binds.
    [[nodiscard]] bool observe_missing_mach_name_locked(const KeventRegistration& note,
        const MachKeventSnapshot& snapshot) const
    {
        if (note.resolved_mach_object || note.resolved_mach_pid != process_.pid ||
            note.resolved_mach_space_generation != snapshot.names.generation())
            return false;
        auto& queues = shared_state_->mach_queue_generation;
        const auto key = snapshot.names.watch_missing_names(queues);
        if (!key)
            return false;
        note.empty_mach_queue_object = key;
        note.empty_mach_queue_pid = process_.pid;
        note.empty_mach_queue_generation = queues.snapshot_with_topology(key, snapshot.topology);
        return true;
    }
    [[nodiscard]] std::optional<xnu::ipc::NameEntry> resolve_mach_kevent_locked(
        const KeventRegistration& registration, const MachKeventSnapshot& snapshot) const;
    [[nodiscard]] std::optional<std::uint32_t> probe_mach_kevent_locked(
        const KeventRegistration& registration, MachMessageQos* message_qos,
        const MachKeventSnapshot& snapshot) const;
    struct KeventSourceState {
        bool ready { };
        std::uint32_t filter_flags { };
        std::uint32_t available { 1U };
        std::uint64_t generation { };
        std::uint16_t result_flags { };
        // Acknowledge only generations represented by a successful copyout.
        std::uint64_t process_exec_generation { };
        std::uint64_t process_exit_generation { };
    };
    [[nodiscard]] std::optional<KeventSourceState> kevent_source_state(
        const KeventRegistration& registration,
        std::optional<std::uint64_t> guest_now = std::nullopt) const;
    [[nodiscard]] KeventSourceState process_kevent_source_locked(
        const KeventRegistration& registration, std::uint64_t proc_gen) const;
    [[nodiscard]] bool inactive_vnode_locked(const KeventRegistration& note) const
    {
        // FSEvents has a separate write generation. Only an ordinary
        // vnode watch can reuse the revision sampled before pending().
        return fsevent_descriptors_.empty() && note.vnode_watch &&
            note.inactive_source_io_generation && *note.inactive_source_io_generation &&
            note.vnode_watch->revision() == *note.inactive_source_io_generation;
    }
    struct WorkqueueKeventQos {
        std::uint32_t bucket;
        std::optional<std::int32_t> override_priority;
    };
    [[nodiscard]] WorkqueueKeventQos workqueue_kevent_qos(
        const KeventRegistration& registration,
        MachMessageQos message_qos) const;
    using WorkqueueProcessors = boost::container::flat_set<std::uint32_t>;
    // The ABI reserves the low byte for relative priority. Use bit 0
    // for unspecified QoS and leave composite class masks unencoded.
    static constexpr std::uint32_t workqueue_bucket_bit(std::uint32_t bucket)
    {
        return !bucket ? 1U : std::has_single_bit(bucket) ? bucket : 0U;
    }
    void assign_workqueue_processor(std::uint32_t bucket, std::uint32_t processor);
    bool release_workqueue_processor(std::uint32_t processor);
    [[nodiscard]] bool workqueue_bucket_blocked(std::uint32_t bucket) const
    {
        if (const auto bit = workqueue_bucket_bit(bucket))
            return (workqueue_blocked_mask_ & bit) != 0;
        return std::ranges::find(workqueue_blocked_buckets_, bucket) != workqueue_blocked_buckets_.end();
    }
    // A request, its zero-capacity probe and its deadline rearm must
    // agree on which assigned workers occupied a concurrency slot.
    struct WorkqueueActivity {
        std::uint32_t sampled {}, active {};
        boost::container::small_vector<std::pair<std::uint32_t, bool>, 2> composite;
    };
    [[nodiscard]] const WorkqueueProcessors* workqueue_processors(std::uint32_t bucket) const;
    [[nodiscard]] bool workqueue_kevent_bucket_active(
        std::uint32_t bucket, const WorkqueueProcessors* processors, WorkqueueActivity& activity) const;
    [[nodiscard]] bool workqueue_kevent_bucket_active(std::uint32_t bucket, WorkqueueActivity& activity) const
    {
        return workqueue_kevent_bucket_active(bucket, workqueue_processors(bucket), activity);
    }
    [[nodiscard]] std::optional<std::uint64_t>
    workqueue_kevent_deadline(WorkqueueActivity* activity = nullptr) const
    {
        if (workqueue_timer_snapshot_ &&
            workqueue_timer_snapshot_->generation == workqueue_observation_generation_)
            return workqueue_timer_snapshot_->deadline;
        return refresh_workqueue_deadline_locked(activity);
    }
    [[nodiscard]] std::optional<std::uint64_t> refresh_workqueue_deadline_locked(WorkqueueActivity* activity) const;
    [[nodiscard]] bool workqueue_kevent_poll_required(
        std::span<const KeventRegistration> registrations,
        std::optional<std::uint64_t>& sampled_guest_time,
        std::uint64_t io_generation, bool io_changed,
        const IoSample* probe_start = nullptr,
        std::optional<std::uint64_t> mach_start = {}, WorkqueueActivity* activity = nullptr) const;
    template<bool Sampled>
    [[nodiscard]] bool probe_workqueue_kevents_locked(
        std::span<const KeventRegistration> registrations,
        std::optional<std::uint64_t>& sampled_guest_time,
        std::uint64_t io_generation, bool io_changed,
        const IoSample* probe_start, std::optional<std::uint64_t> mach_start,
        WorkqueueActivity& activity) const;
    void note_workqueue_kevent_transition();
    [[nodiscard]] bool mach_kevent_observation_current(
        const KeventRegistration& registration) const noexcept
    {
        return registration.empty_mach_queue_pid == process_.pid &&
            registration.empty_mach_queue_object != 0U &&
            registration.empty_mach_queue_generation ==
                shared_state_->mach_receive_generation_snapshot(
                    registration.empty_mach_queue_object);
    }
    [[nodiscard]] bool mach_kevent_observation_current_with_topology(
        const KeventRegistration& registration,
        std::uint64_t mach_topology) const noexcept
    {
        const auto& queues = shared_state_->mach_queue_generation;
        return registration.empty_mach_queue_pid == process_.pid &&
            registration.empty_mach_queue_object != 0U &&
            queues.bucket_current(queues.bucket(registration.empty_mach_queue_object),
                mach_topology, registration.empty_mach_queue_generation);
    }
    // Ordinary fd churn invalidates wait results, but cannot add a timer
    // or a readable kqueue. Detach and automatic delivery can shrink the
    // registration vector without an explicit changelist.
    struct QueueDeadlineIndex {
        std::uint64_t generation {};
        std::size_t registration_count {};
        std::uint32_t fd {};
        boost::container::small_vector<std::size_t, 2> indices;
    };
    mutable std::array<QueueDeadlineIndex, 4> queue_deadline_indices_;
    mutable QueueDeadlineIndex workqueue_deadline_index_;
    [[nodiscard]] std::span<const std::size_t> queue_deadline_indices_locked(
        KqueueTable::const_iterator queue) const;
    void consider_queue_deadline_locked(std::uint32_t fd,
        std::optional<std::uint64_t>& deadline) const;
    [[nodiscard]] bool kevent_mach_poll_required(std::uint32_t queue_fd,
        MachPollDependencies* dependencies = nullptr) const;
    [[nodiscard]] std::optional<std::uint32_t> socket_pending_byte_count(
        std::uint32_t fd, std::uint32_t& darwin_error) const;
    [[nodiscard]] std::shared_ptr<bsd::baseband_device::OpenDescription>
    baseband_open_description(std::uint32_t fd) const;
    [[nodiscard]] std::optional<std::uint32_t> collect_ready_kevents(
        std::size_t processor, KqueueTable::iterator queue, std::uint32_t event_address,
        std::uint32_t event_count, darwin::kqueue::WireFormat format =
        darwin::kqueue::WireFormat::Legacy32,
        bool waking_blocked_receiver = false,
        WorkqueueQosProbe* qos_probe = nullptr,
        KeventDataBuffer* data_buffer = nullptr,
        std::optional<std::uint32_t> required_qos_bucket = std::nullopt,
        std::optional<std::uint64_t>* guest_time = nullptr, const KqueueReadPath* parent = nullptr);
    [[nodiscard]] std::uint32_t apply_kevent_change(
        std::uint32_t queue_fd, const KeventValue& value);
    void detach_kevents_for_descriptor(std::uint32_t fd);
    using WokenThread = std::pair<std::uint32_t, std::uint32_t>;
    [[nodiscard]] SemaphoreState* pending_semaphore_state_locked(
        const PendingSemaphoreWait& pending);
    [[nodiscard]] std::uint32_t signal_semaphore_state_locked(
        SemaphoreState& semaphore, bool all, bool prepost,
        std::optional<WokenThread>* woken_thread = nullptr,
        std::vector<WokenThread>* woken_threads = nullptr);
    [[nodiscard]] std::uint32_t signal_semaphore_object_locked(
        std::uint32_t object, bool all, bool prepost = true,
        std::optional<WokenThread>* woken_thread = nullptr,
        std::vector<WokenThread>* woken_threads = nullptr);
    [[nodiscard]] std::uint32_t signal_semaphore_locked(std::uint32_t name,
        bool all, bool prepost = true,
        std::optional<WokenThread>* woken_thread = nullptr,
        std::vector<WokenThread>* woken_threads = nullptr);
    [[nodiscard]] std::uint32_t signal_semaphore_thread_locked(
        std::uint32_t semaphore_name, std::uint32_t thread_name,
        std::optional<WokenThread>* woken_thread = nullptr);
    void wake_thread_and_maybe_preempt(
        Cpu& cpu, const std::optional<WokenThread>& thread);
    void wake_threads_and_maybe_preempt(
        Cpu& cpu, std::span<const WokenThread> threads);
    void wait_on_semaphore(Cpu& cpu, std::uint32_t wait_name,
        std::uint32_t signal_name,
        std::optional<std::uint64_t> timeout_interval, bool bsd_result);
    void wait_on_semaphore_object(Cpu& cpu, std::uint32_t wait_object,
        std::optional<std::uint32_t> signal_object,
        std::optional<std::uint64_t> timeout_interval, bool bsd_result,
        std::uint32_t wait_trace_identifier,
        std::optional<std::uint32_t> signal_trace_identifier = std::nullopt,
        std::shared_ptr<SemaphoreState> posix_semaphore = {});
    struct LocalDeviceTimerDeadlines {
        std::optional<std::uint64_t> audio;
        std::optional<std::uint64_t> interval;
    };
    [[nodiscard]] LocalDeviceTimerDeadlines local_device_timer_deadlines() const;
    void service_shared_devices(std::uint64_t deadline);
    void schedule_due_audio_io(std::uint64_t deadline);
    void service_due_wifi_driver_events_locked();
    void inject_wifi_driver_event(std::uint32_t event);
    void reap_stopped_audio_threads();

    AddressSpace& memory_;
    Output& output_;
    std::filesystem::path rootfs_;
    const RootfsPathResolver path_resolver_ { rootfs_ };
    std::shared_ptr<const DyldSharedCache> dyld_shared_cache_;
    std::filesystem::path dyld_shared_cache_path_;
    bool dyld_shared_cache_attempted_ { };
    DeviceModel device_model_;
    hfs::VolumeLayout hfs_volumes_;
    hfs::MetadataProvider hfs_metadata_;
    std::shared_ptr<DisplayState> display_state_;
    std::shared_ptr<WifiState> wifi_state_ { std::make_shared<WifiState>() };
    std::shared_ptr<AudioService> audio_service_;
    std::shared_ptr<RingerSwitchState> ringer_switch_state_ {
        std::make_shared<RingerSwitchState>()
    };
    UserlandHleRegistry userland_hle_;
    HidEventSystemHle hid_event_system_hle_;
    IOKitMethodHle iokit_method_hle_;
    SystemConfigurationHle system_configuration_hle_;
    DarwinNotifyStateHle darwin_notify_state_hle_;
    AudioToolboxHle audio_toolbox_hle_;
    CoreMediaHle core_media_hle_;
    CoreAudioHle core_audio_hle_;
    std::shared_ptr<SurfaceStore> surface_store_ {
        std::make_shared<SurfaceStore>()
    };
    std::shared_ptr<PresentationTracker> presentation_tracker_ {
        std::make_shared<PresentationTracker>()
    };
    std::shared_ptr<SceneCoordinator> scene_coordinator_ {
        std::make_shared<SceneCoordinator>()
    };
    CoreSurfaceHle core_surface_hle_;
    OpenGlesHle opengles_hle_;
    Mbx2dHle mbx2d_hle_;
    MobileFramebufferHle mobile_framebuffer_hle_;
    std::filesystem::path guest_working_directory_ { "/" };
    std::map<std::size_t, std::filesystem::path> thread_working_directories_;
    std::string process_image_ { "/sbin/launchd" };
    bool system_ui_process_ { false };
    ProcessContext process_;
    void reset_pthread_runtime();
    DarwinPthreadRuntime pthread_runtime_;
    // Private mutex handoffs update the resource table under mutex_. Only
    // the scheduler owner publishes the resulting effective priorities.
    std::set<std::uint32_t> pending_lane_qos_;
    bool workqueue_kevent_queued_ { };
    bool workqueue_kevent_deferred_redrive_ { false };
    // A slot transition can expose knotes without a new source generation.
    bool workqueue_kevent_redrive_ { };
    // A native dispatch request reserved an idle-worker service pass.
    // Only the poll owner may rewrite another CPU's frame and wake it.
    bool workqueue_reuse_pending_ {};
    boost::container::flat_map<std::uint32_t, WorkqueueProcessors> workqueue_kevent_processors_;
    std::uint32_t workqueue_assigned_mask_ {};
    // Knote changes key the timer view; workqueue slot changes invalidate it.
    std::uint64_t workqueue_observation_generation_ { };
    mutable std::optional<TimerDeadlineSnapshot> workqueue_timer_snapshot_;
    struct WorkqueueMachPollCache {
        std::uint64_t generation { };
        xnu::ipc::ReceiveQueueGeneration::DependencyMask dependencies;
        bool nested_mach { };
        bool busy_mach { };
        // Only a completed request has applied donations and observed
        // eligibility. A source-only probe cannot certify either.
        bool request_checked {};
        bool has_deadlines {};
        bool has_drains {};
        std::uint64_t queued_qos_generation {};
        bool reusable { true };
        bool mach_only { true };
        bool watches_descriptors {};
        bool direct_descriptors {};
        bool indirect_descriptors {};
        bool host_probe_possible {};
        // Valid only with the blocked set from the same negative request.
        std::optional<std::uint64_t> descriptors_checked_at;
        std::uint64_t local_generation { };
        std::uint8_t interest { };
        std::uint64_t scoped_generation { };
        IoObjectGeneration::Mask io_objects { };
        std::uint64_t object_generation { };
        std::chrono::steady_clock::time_point host_probe {
            std::chrono::steady_clock::time_point::max() };
        const KeventRegistration* registrations { };
        std::size_t registration_count { };

        [[nodiscard]] bool matches(std::span<const KeventRegistration> entries,
            std::uint64_t local) const noexcept
        {
            return local_generation == local && registrations == entries.data() &&
                registration_count == entries.size();
        }
    };
    [[nodiscard]] bool workqueue_redrive_reusable_locked(const WorkqueueMachPollCache& cache,
        bool recheck_blocked = false) const
    {
        // Only the request path can recheck suppressed buckets with the
        // scheduler. Never skip outstanding donations. FSEvents can accumulate
        // records before its delayed notification epoch is published.
        return cache.request_checked && !cache.busy_mach && !cache.has_drains &&
            (recheck_blocked || workqueue_blocked_buckets_.empty()) && workqueue_boosted_processors_.empty() &&
            !(cache.interest & EventPollGate::Fsevents) && !cache.indirect_descriptors &&
            (!cache.direct_descriptors || cache.descriptors_checked_at == local_io_event_generation_);
    }
    [[nodiscard]] bool workqueue_mach_dirty_locked(const WorkqueueMachPollCache& cache) const
    {
        // No Mach knotes or nested receive dependencies means no rights or
        // topology changes can affect this index. An empty indexed queue
        // need not bind a reverse subscription just to test its generation.
        return (!cache.dependencies.none() || !poll_gate_.attached()) &&
            shared_state_->mach_queue_generation.dirty_since(workqueue_mach_subscription_, cache.generation);
    }
    [[nodiscard]] static bool needs_boost_probe(const auto& note)
    {
        using namespace darwin::kqueue;
        const auto bucket = workqueue_qos_bucket(note.qos);
        return note.filter == filter_mach_port && bucket && bucket != event_manager_qos_flag &&
            (note.filter_flags & darwin::mach_message::option_receive);
    }
    [[nodiscard]] bool queued_workqueue_needs_no_boost_locked() const
    {
        return workqueue_kevent_queued_ && (workqueue_kevent_processors_.empty() ||
            shared_state_->pthread_contract.priority_encoding == PthreadPriorityEncoding::QueueIndex);
    }
    [[nodiscard]] bool workqueue_io_current_locked(
        const WorkqueueMachPollCache& cache, const IoSample& before) const
    {
        return cache.scoped_generation == before.scoped(cache.interest) - before.local &&
            (cache.io_objects.none() || before.objects == cache.object_generation ||
                shared_state_->io_object_generation->latest(cache.io_objects) <= cache.object_generation);
    }
    [[nodiscard]] bool workqueue_sources_current_locked(const WorkqueueMachPollCache& cache) const
    {
        if ((cache.interest & EventPollGate::SharedIo) && cache.scoped_generation !=
                scoped_io_generation_locked(cache.interest) - local_io_event_generation_)
            return false;
        return cache.io_objects.none() ||
            shared_state_->io_object_generation->snapshot() == cache.object_generation ||
            shared_state_->io_object_generation->latest(cache.io_objects) <= cache.object_generation;
    }
    // Indices are valid only with the corresponding negative observation.
    // Keep their storage across invalidations, including zero-capacity probes.
    struct WorkqueueMachIndex {
        std::size_t index;
        std::uint32_t object;
        std::uint16_t bucket;
        std::uint16_t next {}; // One-based collision chain, zero terminates.
    };
    mutable boost::container::small_vector<WorkqueueMachIndex, 8> workqueue_mach_indices_;
    mutable std::vector<std::uint16_t> workqueue_mach_bucket_heads_;
    void index_workqueue_mach_buckets_locked() const;
    struct WorkqueueMachChanges {
        std::array<std::uint16_t, 16> positions;
        std::size_t count {};
    };
    [[nodiscard]] bool workqueue_mach_changes_locked(
        std::uint64_t observed, std::uint64_t sampled, WorkqueueMachChanges& changes) const;
    mutable boost::container::small_vector<std::size_t, 8> workqueue_other_indices_;
    // When every Mach bucket is unchanged, retain bucket order without
    // walking each empty port during a descriptor or timer redrive.
    mutable boost::container::small_vector<std::size_t, 8> workqueue_qos_indices_;
    // A Mach wake still needs the original bucket ranks and clear/delete
    // edges. Live bound ports already participate in the Mach index.
    mutable boost::container::small_vector<std::size_t, 8> workqueue_mach_qos_indices_;
    mutable boost::container::small_vector<std::size_t, 4> workqueue_servicer_indices_;
    boost::container::small_vector<std::uint32_t, 4> workqueue_blocked_buckets_;
    std::uint32_t workqueue_blocked_mask_ {};
    boost::container::small_vector<std::uint32_t, 4> workqueue_boosted_processors_;
    mutable std::optional<WorkqueueMachPollCache> workqueue_mach_poll_cache_;
    EventPollSampleBatch event_poll_samples_;
    mutable KeventProbeSampleBatch kevent_probe_samples_;
    // BSD adapters, completion paths and SCM_RIGHTS install entries directly.
    // Expose only their audited mutation operations. Subscript is assignment
    // only, including dup2 replacement. Fork retains the destination owner.
    template<class Table>
    class DescriptorTable : private Table {
        CompatibilityKernel& owner_;
        // Readiness frequently rules out both a file and a nested queue.
        // Only cache membership: look up live values on every positive hit.
        std::bitset<256> occupied_;
        static constexpr bool queues = std::is_same_v<Table, KqueueTable>;
        void changed()
        {
            if constexpr (queues)
                ++owner_.kqueue_deadline_topology_generation_;
            else
                owner_.note_descriptor_topology_changed(true);
        }
        void installed(typename Table::iterator entry)
        {
            if (entry->first < occupied_.size())
                occupied_.set(entry->first);
            if constexpr (queues)
                if (entry->first == darwin::kqueue::workqueue_descriptor)
                    owner_.workqueue_entry_ = entry;
            changed();
        }
    public:
        explicit DescriptorTable(CompatibilityKernel& owner) : owner_(owner) {}
        DescriptorTable(const DescriptorTable&) = delete;
        DescriptorTable& operator=(const DescriptorTable& source)
        {
            if (this != &source && (!empty() || !source.empty())) {
                Table::operator=(source);
                occupied_ = source.occupied_;
                if constexpr (queues)
                    owner_.workqueue_entry_ = Table::find(darwin::kqueue::workqueue_descriptor);
                changed();
            }
            return *this;
        }
        using Table::at;
        using Table::begin;
        using Table::empty;
        using Table::end;
        using Table::size;

        bool contains(std::uint32_t fd) const
        {
            return fd < occupied_.size() ? occupied_[fd] : Table::contains(fd);
        }
        typename Table::iterator find(std::uint32_t fd)
        {
            if constexpr (queues)
                if (fd == darwin::kqueue::workqueue_descriptor)
                    return owner_.workqueue_entry_;
            return fd < occupied_.size() && !occupied_[fd] ? end() : Table::find(fd);
        }
        typename Table::const_iterator find(std::uint32_t fd) const
        {
            if constexpr (queues)
                if (fd == darwin::kqueue::workqueue_descriptor)
                    return owner_.workqueue_entry_;
            return fd < occupied_.size() && !occupied_[fd] ? end() : Table::find(fd);
        }
        auto emplace(auto&&... args)
        {
            auto result = Table::emplace(std::forward<decltype(args)>(args)...);
            if (result.second)
                installed(result.first);
            return result;
        }
        auto& operator[](std::uint32_t fd)
        {
            const auto entry = Table::try_emplace(fd).first;
            installed(entry);
            return entry->second;
        }
        auto erase(std::uint32_t fd)
        {
            const auto removed = Table::erase(fd);
            if (removed) {
                if (fd < occupied_.size())
                    occupied_.reset(fd);
                if constexpr (queues)
                    if (fd == darwin::kqueue::workqueue_descriptor)
                        owner_.reset_workqueue_entry();
                changed();
            }
            return removed;
        }
        void clear()
        {
            if (!empty()) {
                Table::clear();
                occupied_.reset();
                if constexpr (queues)
                    owner_.reset_workqueue_entry();
                changed();
            }
        }
    };
    DescriptorTable<std::map<std::uint32_t, std::filesystem::path>> file_descriptors_ { *this };
    std::map<std::uint32_t, std::shared_ptr<bsd::RegularFileOpenDescription>>
        regular_file_open_descriptions_;
    std::map<std::uint32_t, std::pair<std::uint32_t, bool>>
        virtual_block_descriptors_;
    std::map<std::uint32_t, OpenFileOffset> file_offsets_;
    // Bounded by eight 64 KiB scalar reads. Never pin a fileglob or guest page.
    struct FirmwareRead {
        GuestFileGeneration generation;
        std::uint64_t epoch {}, offset {};
        std::vector<std::byte> bytes;
    };
    std::array<FirmwareRead, 8> firmware_reads_ {};
    std::size_t next_firmware_read_ {};
    [[nodiscard]] std::optional<std::uint32_t> cached_firmware_read(
        int host, const std::filesystem::path& path, std::uint64_t offset, std::span<std::byte> output) const;
    struct CachedDirectory {
        std::array<std::uint64_t, 6> host_generation;
        std::vector<DirectoryEntry> entries;
    };
    std::map<std::filesystem::path, CachedDirectory> directory_entries_cache_;
    std::map<std::uint32_t, OpenFileStatusFlags> file_status_flags_;
    boost::container::flat_map<std::uint32_t, std::uint32_t> descriptor_flags_;
    std::map<std::uint32_t, DarwinFileGuard> descriptor_guards_;
    std::map<std::uint32_t, AioCompletion> aio_completions_;
    DescriptorTable<std::unordered_map<std::uint32_t, std::string>> virtual_descriptors_ { *this };
    boost::container::flat_map<std::uint32_t,
        std::shared_ptr<darwin::necp::Clients::Session>>
        network_policy_descriptors_;
    boost::container::flat_map<std::uint32_t,
        std::shared_ptr<FseventSubscription>>
        fsevent_descriptors_;
    std::map<std::uint32_t, std::shared_ptr<nexus::Controller>> nexus_controllers_;
    std::map<std::uint32_t, std::shared_ptr<SemaphoreState>> posix_semaphore_descriptors_;
    std::map<std::uint32_t,
        std::shared_ptr<bsd::baseband_device::OpenDescription>>
        baseband_open_descriptions_;
    std::map<std::uint32_t,
        std::shared_ptr<bsd::offline_serial_device::ResetOpenDescription>>
        bluetooth_reset_open_descriptions_;
    std::map<std::uint32_t, std::shared_ptr<darwin::bpf::DescriptorState>>
        bpf_descriptors_;
    boost::container::flat_map<std::uint32_t, std::shared_ptr<HostSocket>> host_sockets_;
    Apple80211LayoutResolver apple80211_layouts_;
    boost::container::flat_map<std::uint32_t,
        std::shared_ptr<darwin::network::apple80211_driver::EventStream>>
        wifi_driver_event_streams_;
    std::multimap<std::uint64_t, std::uint32_t> scheduled_wifi_driver_events_;
    boost::container::flat_map<std::uint32_t,
        std::shared_ptr<bsd::VirtualUdpSocket>>
        virtual_udp_sockets_;
    boost::container::flat_map<std::uint32_t,
        std::shared_ptr<bsd::kernel_control::Endpoint>>
        kernel_control_endpoints_;
    std::map<std::uint32_t, std::string> bound_socket_names_;
    boost::container::flat_map<std::uint32_t,
        std::shared_ptr<bsd::IsolatedStreamSocket>>
        isolated_stream_sockets_;
    [[nodiscard]] bool socket_listening(std::uint32_t fd) const
    {
        if (!isolated_stream_sockets_.empty()) {
            if (const auto stream = isolated_stream_sockets_.find(fd);
                stream != isolated_stream_sockets_.end())
                return stream->second->listening();
        }
        return !listening_sockets_.empty() && listening_sockets_.contains(fd);
    }
    boost::container::flat_set<std::uint32_t> listening_sockets_;
    boost::container::flat_map<std::uint32_t,
        std::shared_ptr<KernelSharedState::UnixListener>>
        unix_listener_states_;
    boost::container::flat_map<std::uint32_t, std::shared_ptr<SocketOptions>> socket_options_;
    DescriptorTable<boost::container::flat_map<std::uint32_t, std::uint32_t>> duplicated_descriptors_ { *this };
    std::map<std::uint32_t, std::shared_ptr<SystemEventSocket>>
        system_event_sockets_;
    std::map<std::uint32_t,
        std::shared_ptr<KernelSharedState::RouteSocketState>>
        route_socket_states_;
    boost::container::flat_map<std::uint32_t, SocketPairEndpoint>
        socket_pair_endpoints_;
    DescriptorTable<KqueueTable> kqueues_ { *this };
    // std::map preserves this iterator across unrelated insertions and
    // erasures. DescriptorTable updates it on every private queue mutation.
    KqueueTable::iterator workqueue_entry_ { kqueues_.end() };
    [[nodiscard]] KqueueTable::iterator workqueue_entry_locked()
    {
        return workqueue_entry_;
    }
    [[nodiscard]] KqueueTable::const_iterator workqueue_entry_locked() const
    {
        return workqueue_entry_;
    }
    void ensure_workqueue_entry()
    {
        if (workqueue_entry_locked() == kqueues_.end()) {
            kqueues_.emplace(darwin::kqueue::workqueue_descriptor, std::vector<KeventRegistration> {});
            note_descriptor_topology_changed();
        }
    }
    void reset_workqueue_entry()
    {
        workqueue_entry_ = kqueues_.end();
    }
    std::map<std::size_t, std::uint32_t> thread_ports_;
    struct ThreadIdentity {
        std::uint64_t generation { };
        std::size_t slot { };
        std::uint32_t task { }, object { };
    };
    mutable std::array<ThreadIdentity, 8> thread_identities_ { };
    [[nodiscard]] std::uint32_t cached_thread_object_locked(std::size_t slot) const;
    std::map<std::uint32_t, std::uint32_t> vm_purgable_states_;
    std::set<std::size_t> disabled_thread_signals_;
    std::array<std::array<std::uint32_t, 4>, 32> signal_actions_ { };
    std::uint32_t caught_signals_ { };
    void set_signal_action(std::size_t signal, const std::array<std::uint32_t, 4>& action)
    {
        signal_actions_[signal] = action;
        const auto bit = 1U << (signal - 1U);
        if (action[0] > darwin::signal::ignore_action)
            caught_signals_ |= bit;
        else
            caught_signals_ &= ~bit;
    }
    struct SignalSender {
        std::uint32_t pid { }, uid { }, status { }, code { };
    } signal_sender_;
    struct AlternateSignalStack {
        std::uint32_t address { };
        std::uint32_t size { };
        std::uint32_t flags { };
    };
    std::map<std::size_t, AlternateSignalStack> alternate_signal_stacks_;
    std::uint64_t random_state_ { 0x69a5'1e8d'4c3b'2701ULL };
    std::shared_ptr<KernelSharedState> shared_state_ {
        std::make_shared<KernelSharedState>()
    };
    struct ThreadEntryRoutes {
        bool kdebug, thread_self_id, signal_mask, cancel_query, downgrade_stub, upgrade_stub;
    } entry_routes_ {
        shared_state_->bsd_dispatch_table.has_direct_handler(180),
        shared_state_->bsd_dispatch_table.has_direct_handler(372),
        shared_state_->bsd_dispatch_table.has_direct_handler(48) &&
            shared_state_->bsd_dispatch_table.has_direct_handler(329),
        shared_state_->bsd_dispatch_table.has_direct_handler(333),
        shared_state_->darwin_version >= DarwinGeneration::Ios4 &&
            shared_state_->bsd_dispatch_table.has_direct_handler(299),
        shared_state_->darwin_version >= DarwinGeneration::Ios4 &&
            shared_state_->bsd_dispatch_table.has_direct_handler(300)
    };
    std::shared_ptr<TaskSyscallCounters> task_syscalls_;
    std::shared_ptr<TaskVmEvents> task_vm_events_;
    DarwinSignalState signal_state_;
    MachExceptionDelivery exception_delivery_;
    std::map<std::size_t, MachExceptionDelivery::Exception> synchronous_exceptions_;
    ThreadCreateHandler thread_create_handler_;
    ThreadTerminateHandler thread_terminate_handler_;
    std::function<void(std::uint32_t)> device_quiesce_;
    ThreadStateQuery thread_state_query_;
    ThreadStateUpdateHandler thread_state_update_handler_;
    ThreadPointerUpdateHandler thread_pointer_update_handler_;
    ThreadAbortHandler thread_abort_handler_;
    ThreadRunnableHandler thread_runnable_handler_;
    ProcessRunnableHandler process_runnable_handler_;
    ProcessSocketsShutdownHandler process_sockets_shutdown_handler_;
    ThreadWakeHandler thread_wake_handler_;
    ThreadSchedulingStateQuery thread_scheduling_state_query_;
    ThreadStatisticsQuery thread_statistics_query_;
    TaskStatisticsQuery task_statistics_query_;
    MachMessageWakeHandler mach_message_wake_handler_;
    ForkHandler fork_handler_;
    SpawnCreateHandler spawn_create_handler_;
    struct PendingProcessImage {
        std::shared_ptr<ProcessImagePreparation> preparation;
        std::uint32_t invalid_image_error;
        bool application_image {};
        std::chrono::steady_clock::time_point queued_at {};
        ProcessImageCommit commit;
    };
    std::shared_ptr<HostProcessImagePreparer> process_image_preparer_;
    std::uint32_t non_empty_wait_maps_ { };
    // One summary bit per occupied word. Walk in processor order, including
    // the sparse tail used by callers outside the normal worker slot range.
    static constexpr std::size_t wait_slot_count =
        DarwinPthreadRuntime::maximum_workqueue_workers + 64U;
    class ProcessorSet {
        std::array<std::uint64_t, (wait_slot_count + 63) / 64> words_ {};
        static_assert(wait_slot_count <= 64 * 64);
        std::uint64_t occupied_ {};
        std::size_t count_ {};
        boost::container::flat_set<std::size_t> overflow_;

    public:
        bool empty() const { return count_ == 0; }
        std::size_t size() const { return count_; }
        bool contains(std::size_t slot) const
        {
            return slot < wait_slot_count ? (words_[slot / 64] >> (slot % 64)) & 1U
                                          : overflow_.contains(slot);
        }
        bool set(std::size_t slot, bool active)
        {
            if (slot >= wait_slot_count) {
                if (active ? !overflow_.insert(slot).second : !overflow_.erase(slot))
                    return false;
                active ? ++count_ : --count_;
                return true;
            }
            auto& word = words_[slot / 64];
            const auto bit = std::uint64_t { 1 } << (slot % 64);
            if (bool(word & bit) == active)
                return false;
            word ^= bit;
            const auto group = std::uint64_t { 1 } << (slot / 64);
            if (active) {
                ++count_;
                occupied_ |= group;
            } else {
                --count_;
                if (!word)
                    occupied_ &= ~group;
            }
            return true;
        }
        void clear()
        {
            words_.fill(0);
            occupied_ = 0;
            count_ = 0;
            overflow_.clear();
        }
        void visit(auto&& process) const
        {
            for (auto groups = occupied_; groups; groups &= groups - 1) {
                const auto i = static_cast<std::size_t>(std::countr_zero(groups));
                for (auto bits = words_[i]; bits; bits &= bits - 1)
                    process(i * 64 + static_cast<std::size_t>(std::countr_zero(bits)));
            }
            for (const auto slot : overflow_)
                process(slot);
        }
    };
    ProcessorSet pending_event_processors_, pending_io_processors_;
    std::array<std::uint32_t, wait_slot_count> wait_maps_by_slot_ {};
    boost::container::flat_map<std::size_t, std::uint32_t> overflow_wait_maps_;
    [[nodiscard]] std::uint32_t wait_mask(std::size_t slot) const noexcept
    {
        if (slot < wait_slot_count)
            return wait_maps_by_slot_[slot];
        const auto it = overflow_wait_maps_.find(slot);
        return it == overflow_wait_maps_.end() ? 0 : it->second;
    }
    void update_wait_slot(std::size_t slot, std::uint32_t bit, bool pending);
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
    std::array<std::atomic<std::uint32_t>, wait_slot_count> uninterruptible_wait_slots_ {};
    static constexpr std::uint32_t pending_call_bit = 1U << 31;
    [[nodiscard]] bool pending_call_locked(std::size_t slot) const
    {
        // The HLE observer publishes every park, completion and cancellation.
        return slot < wait_slot_count
            ? (uninterruptible_wait_slots_[slot].load(std::memory_order_relaxed) & pending_call_bit) != 0
            : userland_hle_.pending_call(slot);
    }
    void publish_wait(std::size_t slot, std::uint32_t bit, bool pending)
    {
        if (slot >= uninterruptible_wait_slots_.size())
            return;
        auto& flags = uninterruptible_wait_slots_[slot];
        if (pending)
            flags.fetch_or(bit);
        else
            flags.fetch_and(~bit);
    }
    // Keep the summary and timer snapshot in sync at the mutation boundary.
    // Make the bit a type constant so adjacent empty()/contains() tests
    // can use one mask without loading each map's bookkeeping.
    template<class T, unsigned Index, class Map = std::map<std::size_t, T>>
    class WaitMap : private Map {
        CompatibilityKernel& kernel_;
        static_assert(Index < 32);
    public:
        static constexpr unsigned index = Index;
        static constexpr std::uint32_t bit = 1U << Index;

    private:
        static constexpr bool uninterruptible() { return bit & ((1U << 7) | (31U << 9)); }
        void update_slot(std::size_t slot, bool pending)
        {
            kernel_.update_wait_slot(slot, bit, pending);
            if (uninterruptible())
                kernel_.publish_wait(slot, bit, pending);
        }
        void changed()
        {
            if (Map::empty())
                kernel_.non_empty_wait_maps_ &= ~bit;
            else
                kernel_.non_empty_wait_maps_ |= bit;
            kernel_.local_timer_deadline_cache_valid_ = false;
        }
    public:
        explicit WaitMap(CompatibilityKernel& kernel) : kernel_(kernel) { }
        WaitMap(const WaitMap&) = delete;
        WaitMap& operator=(const WaitMap&) = delete;
        WaitMap(WaitMap&&) = delete;
        WaitMap& operator=(WaitMap&&) = delete;
        using Map::begin;
        using Map::end;
        bool empty() const noexcept { return !(kernel_.non_empty_wait_maps_ & bit); }
        using Map::size;
        auto find(std::size_t slot)
        {
            if (!(kernel_.wait_mask(slot) & bit))
                return Map::end();
            if (size() == 1)
                return begin();
            return Map::find(slot);
        }
        auto find(std::size_t slot) const
        {
            if (!(kernel_.wait_mask(slot) & bit))
                return Map::end();
            if (size() == 1)
                return begin();
            return Map::find(slot);
        }
        bool contains(std::size_t slot) const
        {
            return kernel_.wait_mask(slot) & bit;
        }
        // The caller selected this map from the exact slot mask.
        const T* selected(std::size_t slot) const
        {
            if (size() == 1)
                return &begin()->second;
            return &Map::find(slot)->second;
        }
        using Map::at;
        T& operator[](std::size_t slot)
        {
            auto& value = Map::operator[](slot);
            update_slot(slot, true);
            changed();
            return value;
        }
        template<class... Args> auto emplace(Args&&... args)
        {
            auto result = Map::emplace(std::forward<Args>(args)...);
            update_slot(result.first->first, true);
            changed();
            return result;
        }
        template<class... Args> auto insert_or_assign(Args&&... args)
        {
            auto result = Map::insert_or_assign(std::forward<Args>(args)...);
            update_slot(result.first->first, true);
            changed();
            return result;
        }
        template<class Key> auto erase(Key key)
        {
            const std::size_t slot = [&]() -> std::size_t {
                if constexpr (std::is_convertible_v<Key, std::size_t>)
                    return key;
                else
                    return key->first;
            }();
            if constexpr (std::is_convertible_v<Key, std::size_t>) {
                if (!(kernel_.wait_mask(slot) & bit))
                    return typename Map::size_type { 0 };
            }
            const auto count = size();
            auto result = Map::erase(key);
            if (size() != count) {
                update_slot(slot, false);
                changed();
            }
            return result;
        }
        void clear()
        {
            for (const auto& item : *this)
                update_slot(item.first, false);
            Map::clear();
            changed();
        }
    };
    template<class T, unsigned Index>
    using FlatWaitMap = WaitMap<T, Index, boost::container::flat_map<std::size_t, T>>;
    WaitMap<PendingProcessImage, 13> pending_process_images_ { *this };
    ExecHandler exec_handler_;
    SpawnExecHandler spawn_exec_handler_;
    MappedExecutableHandler mapped_executable_handler_;
    SchedulerRunnableQuery scheduler_runnable_query_;
    LegacyThreadPolicyHandler legacy_thread_policy_handler_;
    ThreadPolicyHandler thread_policy_handler_;
    LegacyDaemonThreadPolicyHandler legacy_daemon_thread_policy_handler_;
    ThreadQosOverrideHandler thread_qos_override_handler_;
    ThreadUserPromotionHandler thread_user_promotion_handler_;
    TaskPriorityHandler task_priority_handler_;
    SchedulerPreemptionQuery scheduler_preemption_query_;
    SignalDeliveryHandler signal_delivery_handler_;
    ChildStatusHandler child_status_handler_;
    TaskMemoryStatisticsQuery task_memory_statistics_query_;
    TaskMemoryRegionQuery task_memory_region_query_;
    TaskMemoryShareQuery task_memory_share_query_;
    std::map<std::size_t, SchedulerYieldRequest> scheduler_yields_;
    std::map<std::size_t, XnuThreadId> scheduler_handoffs_;
    std::set<std::size_t> pending_thread_aborts_;
    std::map<std::size_t, PendingWait> pending_waits_;
    std::map<std::size_t, BsdSyscallContext> pending_bsd_entries_;
    FlatWaitMap<PendingMachSend, 0> pending_mach_sends_ { *this };
    // All registration paths publish under mach_mutex. Only locked
    // retirement or pruning of the last message and wait may clear this.
    static_assert(std::atomic_bool::is_always_lock_free);
    std::atomic_bool mach_dependencies_pending_ {};
    KernelSharedState::MachWaitProviderCache mach_wait_providers_; // mach_mutex
    // The original receive object is immutable through rename and membership
    // changes. Index it even before registration and after ticket completion.
    class PendingMachReceives {
        using Receives = std::map<std::size_t, PendingMachReceive>;
        CompatibilityKernel& kernel_;
        Receives receives_;
        // Node iterators remain stable across inserts and unrelated erases.
        std::array<Receives::iterator, wait_slot_count> slots_;
        boost::container::flat_set<std::pair<std::uint32_t, std::size_t>> by_object_;
        // Receive deadlines are immutable until replacement or retirement.
        mutable std::optional<std::uint64_t> earliest_;
        mutable bool rescan_deadlines_ {};

    public:
        explicit PendingMachReceives(CompatibilityKernel& kernel) : kernel_(kernel)
        {
            slots_.fill(receives_.end());
        }
        bool empty() const { return receives_.empty(); }
        std::size_t size() const { return receives_.size(); }
        const PendingMachReceive* lookup(std::size_t slot) const
        {
            const auto it = find(slot);
            return it == receives_.end() ? nullptr : &it->second;
        }
        bool contains(std::size_t slot) const { return lookup(slot) != nullptr; }
        auto begin() const { return receives_.begin(); }
        auto end() const { return receives_.end(); }
        auto end() { return receives_.end(); }
        Receives::iterator find(std::size_t slot)
        {
            return slot < slots_.size() ? slots_[slot] : receives_.find(slot);
        }
        Receives::const_iterator find(std::size_t slot) const
        {
            return slot < slots_.size() ? Receives::const_iterator { slots_[slot] } : receives_.find(slot);
        }
        auto& at(std::size_t slot) { return find(slot)->second; }
        [[nodiscard]] std::optional<std::uint64_t> next_deadline() const;

        void insert_or_assign(const PendingMachReceive& receive);
        void erase(Receives::iterator it);
        void erase(std::size_t slot) { erase(find(slot)); }
        void clear()
        {
            kernel_.display_snapshot_cache_.reset();
            by_object_.clear();
            earliest_.reset();
            rescan_deadlines_ = false;
            receives_.clear();
            slots_.fill(receives_.end());
            kernel_.note_timer_deadline_transition(false);
        }

        template <class Visit>
        void visit(std::uint32_t object, Visit visit_receive) const
        {
            for (auto it = by_object_.lower_bound({ object, 0 });
                it != by_object_.end() && it->first == object; ++it)
                visit_receive(*lookup(it->second));
        }
    } pending_mach_receives_ { *this };
    std::map<std::size_t, GraphicsInputWake> last_delivered_graphics_inputs_;
    FlatWaitMap<PendingKevent, 26> pending_kevents_ { *this };
    WaitMap<PendingRecvmsg, 25> pending_recvmsgs_ { *this };
    WaitMap<PendingSocketRead, 24> pending_socket_reads_ { *this };
    WaitMap<PendingHostConnect, 4> pending_host_connects_ { *this };
    WaitMap<PendingHostAccept, 5> pending_host_accepts_ { *this };
    WaitMap<PendingHostWrite, 6> pending_host_writes_ { *this };
    struct PendingHostReadiness {
        std::uint32_t number;
        std::array<std::uint32_t, 16> registers;
        std::uint64_t guest_time;
    };
    WaitMap<PendingHostReadiness, 3> pending_host_readiness_ { *this };
    std::map<std::size_t, std::vector<HostSocketWatch>> host_socket_watches_;
    std::set<std::size_t> closed_host_socket_waits_;
    WaitMap<std::shared_ptr<FileIoOperation>, 7> pending_file_ios_ { *this };
    struct PendingAioSuspend {
        std::vector<std::shared_ptr<FileIoOperation>> operations;
        std::optional<std::uint64_t> deadline;
    };
    WaitMap<PendingAioSuspend, 8> pending_aio_suspends_ { *this };
    WaitMap<std::shared_ptr<PendingFileRename>, 9> pending_file_renames_ { *this };
    std::vector<std::shared_ptr<PendingFileRename>> file_rename_effects_;
    WaitMap<PendingFilesystemDispatch, 10> pending_filesystem_dispatches_ { *this };
    WaitMap<PendingFileMapping, 11> pending_file_mappings_ { *this };
    WaitMap<FilePageFault, 12> pending_file_page_faults_ { *this };
    WaitMap<PendingBasebandWrite, 14> pending_baseband_writes_ { *this };
    WaitMap<PendingUnixAccept, 15> pending_unix_accepts_ { *this };
    WaitMap<PendingFlock, 2> pending_flocks_ { *this };
    WaitMap<PendingRecordLock, 1> pending_record_locks_ { *this };
    WaitMap<PendingPoll, 23> pending_polls_ { *this };
    WaitMap<PendingSelect, 22> pending_selects_ { *this };
    WaitMap<PendingTimer, 21> pending_timers_ { *this };
    WaitMap<PendingSemaphoreWait, 16> pending_semaphore_waits_ { *this };
    WaitMap<PendingPsynchWait, 17> pending_psynch_waits_ { *this };
    WaitMap<PendingUlockWait, 18> pending_ulock_waits_ { *this };
    struct UlockState {
        std::uint32_t opcode;
        // FIFO order breaks ties after effective and scheduled priority.
        std::vector<std::size_t> waiters;
        std::optional<std::size_t> owner;
        XnuUserPromotionToken promotion;
    };
    std::map<std::uint32_t, UlockState> ulocks_;
    void promote_ulock_owner(UlockState& lock,
        std::optional<std::size_t> owner, std::size_t donor);
    std::size_t finish_ulock_wait(std::size_t processor);
    void retire_ulock_thread(std::size_t processor);
    void clear_ulock_waits();
    WaitMap<PendingSignalSuspend, 19> pending_signal_suspends_ { *this };
    WaitMap<PendingSignalWait, 20> pending_signal_waits_ { *this };
    struct PendingIoPollCache {
        std::uint64_t io_generation { };
        std::uint64_t mach_generation { };
        std::uint64_t local_io_generation { };
        std::uint64_t descriptor_generation { };
        std::chrono::steady_clock::time_point next_host_probe;
        bool host_probe_required { };
        bool descriptor_only_wait { };
        std::uint8_t interest { EventPollGate::SharedIo };
        std::uint64_t scoped_generation { };
        IoObjectGeneration::Mask io_objects { };
        std::uint64_t object_generation { };
        bool host_probe_possible { true };
        bool mach_cached { }, mach_untracked { };
        MachPollDependencies mach_dependencies { };

        [[nodiscard]] bool tracks_mach(std::uint64_t local) const
        {
            return mach_cached && !mach_untracked && local_io_generation == local;
        }
    };
    // Knote changes affect this process's descriptor namespace. Shared I/O
    // producers retain their independent cross-process generation.
    std::uint64_t local_io_event_generation_ { };
    bool native_thread_execution_ { };
    std::uint64_t host_poll_descriptor_generation_ { 1 };
    // CPU numbers are dense cluster slots. Keep storage through cancellation
    // and reuse, but never retain an observation across wait replacement.
    struct PendingIoPollSlots {
        std::vector<std::optional<PendingIoPollCache>> slots;
        void clear() noexcept { slots.clear(); }
        [[nodiscard]] PendingIoPollCache* find(std::size_t processor)
        {
            return processor < slots.size() && slots[processor]
                ? &*slots[processor] : nullptr;
        }
        void erase(std::size_t processor)
        {
            if (processor < slots.size())
                slots[processor].reset();
        }
        PendingIoPollCache& emplace(std::size_t processor, auto&&... args)
        {
            if (processor >= slots.size())
                slots.resize(processor + 1);
            return slots[processor].emplace(std::forward<decltype(args)>(args)...);
        }
    } pending_io_poll_cache_;
    std::vector<std::uint32_t> select_read_scratch_, select_write_scratch_;
    std::vector<std::uint16_t> poll_revents_scratch_;
    // Zero forces a poll. Only the serial poller may publish a future deadline.
    EventPollGate poll_gate_;
    struct GraphicsWait final : HostCompletionWake {
        GraphicsWait(HostCompletionTicket dependency, std::shared_ptr<EventPollGate::Signal> target)
            : ticket { std::move(dependency) }, signal { std::move(target) } { }
        void notify() noexcept override
        {
            fired.store(true, std::memory_order_release);
            signal->notify();
        }
        HostCompletionTicket ticket;
        std::shared_ptr<EventPollGate::Signal> signal;
        std::atomic_bool fired { };
    };
    std::vector<std::shared_ptr<GraphicsWait>> graphics_waits_;
    [[nodiscard]] bool probe_pending_call_locked(std::size_t processor,
        std::chrono::steady_clock::time_point& host_probe, bool known_unready = false);
    struct DeliveryBatch {
        std::size_t visited { }, retired { };
        bool advanced_hle { };
        boost::container::small_vector<std::size_t, 2> reparked;
        EventDelivery outcome { EventDelivery::CompletedRunnable };
    };
    std::optional<DeliveryBatch> jit_delivery_;
    [[nodiscard]] EventDelivery deliver_pending_event_locked(Cpu& cpu);
    [[nodiscard]] bool visit_delivery_candidate_locked(std::size_t processor);
    void record_delivery_locked(std::size_t processor, EventDelivery outcome);
    [[nodiscard]] bool retain_negative_locked(std::size_t processor);
    void subscribe_pending_mach_locked(bool indexed);
    [[nodiscard]] bool file_poll_pending_locked() const;
    EventPublication publish_event_poll_locked(PollMode mode, const IoSample& before, bool file_wait);
    template<bool Sampled>
    void poll_candidates_locked(std::vector<std::size_t>& processors,
        PollMode mode, IoSample& before);
    std::uint64_t pending_event_topology_generation_ { 1 };
    std::uint64_t pending_event_poll_topology_generation_ { };
    std::uint64_t pending_event_poll_io_generation_ { };
    IoObjectGeneration::Subscription io_subscription_;
    std::uint64_t published_object_generation_ { };
    std::uint64_t published_io_generation_ { };
    std::uint8_t published_io_interest_ { };
    bool published_io_valid_ { };
    IoSample previous_poll_io_ { };
    std::uint64_t pending_event_poll_hid_generation_ { };
    std::uint64_t pending_event_poll_mach_generation_ { };
    std::optional<std::uint64_t> pending_event_poll_deadline_;
    std::chrono::steady_clock::time_point pending_event_host_probe_ {
        std::chrono::steady_clock::time_point::min()
    };
    bool pending_event_poll_observed_ { };
    bool suppressed_kqueue_read_ {};
    // Negative observations can absorb unrelated IPC while retaining eligible
    // processors for delivery. Other readiness domains retain their own gates.
    xnu::ipc::ReceiveQueueGeneration::Subscription pending_mach_subscription_;
    mutable xnu::ipc::ReceiveQueueGeneration::Subscription workqueue_mach_subscription_;
    // Indexed scans need only the union, including retained candidates.
    // Keep individual stamps for legacy scans and uncached adapter walks.
    xnu::ipc::ReceiveQueueGeneration::DependencyMask pending_event_mach_mask_;
    MachPollDependencies pending_event_mach_dependencies_;
    boost::container::small_vector<std::size_t, 8> pending_event_mach_candidates_;
    std::uint64_t pending_event_mach_snapshot_receiver_generation_ { };
    struct {
        std::uint64_t topology { };
        std::uint64_t receivers { };
        bool present { };
    } parked_hid_receiver_;
    bool pending_event_mach_snapshot_valid_ { };
    // Parked waits only. Publication also includes workqueue and file interests.
    std::uint8_t snapshot_io_interest_ { };
    std::uint64_t snapshot_io_generation_ { }, snapshot_object_generation_ { };
    IoObjectGeneration::Mask snapshot_io_objects_ { };
    struct PendingIoDeadlineCache {
        std::uint64_t generation { };
        std::optional<std::uint64_t> deadline;
        const PendingTimer* timer {};
        const KernelSharedState::MachSendWaiters::Ticket* send {};
    };
    mutable std::vector<PendingIoDeadlineCache> pending_io_deadline_cache_;
    std::uint64_t queue_deadline_generation_ { 1 };
    std::uint64_t kqueue_deadline_topology_generation_ { 1 };
    [[nodiscard]] PendingIoDeadlineCache wait_deadline_locked(
        std::size_t processor, std::uint32_t waits) const;
    std::uint64_t local_device_timer_state_generation_ { 1 };
    std::uint64_t pending_graphics_generation_ { };
    mutable std::optional<std::uint64_t> local_timer_deadline_cache_;
    mutable bool local_timer_deadline_cache_valid_ { };
    mutable LocalDeviceTimerDeadlines local_device_timer_deadlines_;
    mutable std::uint64_t local_device_timer_generation_ { };
    // Scheduler-owned copy of the shared snapshot, populated under mach_mutex.
    // The atomic event generation invalidates it without reading shared data.
    mutable std::optional<TimerDeadlineSnapshot> shared_timer_deadline_snapshot_;
    std::uint32_t timer_trace_count_ { };
    std::uint32_t port_status_trace_count_ { };
    std::uint32_t thread_trace_count_ { };
    std::uint32_t mapping_trace_count_ { };
    std::uint32_t socket_payload_trace_count_ { };
    std::uint32_t semaphore_wait_trace_count_ { };
    std::uint32_t psynch_trace_count_ { };
    std::uint32_t baseband_io_trace_count_ { };
    std::optional<std::uint64_t> next_display_scanout_deadline_;
    std::uint32_t virtual_processor_count_ { 1 };
    HostNetworkPolicy host_network_policy_ { HostNetworkPolicy::Isolated };
    // All cache accesses and the task-local receiver list share mutex_.
    // A miss additionally takes mach_mutex in that order.
    struct DisplaySnapshotCache {
        struct Key {
            std::uint32_t pid;
            std::uint64_t display, threads, processes, ipc, names;
            bool operator==(const Key&) const = default;
        };
        Key key;
        DisplayVSyncSchedulingSnapshot snapshot;
    };
    std::optional<DisplaySnapshotCache> display_snapshot_cache_;
    mutable std::mutex mutex_;
};

} // namespace ilemu
