// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Own a boot session and coordinate guest scheduling, lifecycle, time
// and shutdown.

#if defined(__ANDROID__)
#include <malloc.h>
#endif

#include "graphics/frame_work_counters.hpp"
#include "foundation/host_file_pager.hpp"
#include "runtime/emulator_session.hpp"
#include "arm64_session.hpp"
#include "crypto/key_store.hpp"
#include "debug/control_channel.hpp"
#include "execution/native_a32_layout.hpp"
#include "foundation/host_file_mapping.hpp"
#include "foundation/host_memory.hpp"
#include "foundation/camera_input.hpp"
#include "foundation/sensor_input.hpp"
#include "graphics/boot_logo.hpp"
#include "graphics/display_presenter.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "async_execution_lanes.hpp"
#include "guest_timing.hpp"
#include "jit_diagnostics.hpp"
#include "event_poll_index.hpp"
#include "jit_lane_policy.hpp"
#include "jit_policy.hpp"
#include "native_process_runtime.hpp"
#include "native_residency_policy.hpp"
#include "process.hpp"
#include "jit_lifecycle.hpp"
#include "resource_policy.hpp"
#include "runtime/application_installation.hpp"
#include "runtime/live_button_scheduler.hpp"
#include "runtime/physical_input.hpp"
#include "runtime/live_touch_scheduler.hpp"
#include "runtime/realtime_pacer.hpp"
#if defined(__ANDROID__)
#include "foundation/android_display_clock.hpp"
#include "foundation/android_thread_affinity.hpp"
#include <android/choreographer.h>
#include <android/looper.h>
#endif
#include "runtime/session_host.hpp"
#include "sensor_control.hpp"
#include "session_catalog.hpp"
#include "session_debugger.hpp"
#include "session_device_state.hpp"
#include "session_diagnostics.hpp"
#include "session_snapshots.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "debug/gdb_rsp.hpp"
#include "device_state/darwin_configuration.hpp"
#include "device_state/factory_data_volume.hpp"
#include "device_state/legacy_application_containers.hpp"
#include "device_state/lockdown_state.hpp"
#include "device_state/network_preferences.hpp"
#include "foundation/address_space.hpp"
#include "foundation/application_path.hpp"
#include "foundation/cpu.hpp"
#include "foundation/device_model.hpp"
#include "foundation/executable_catalog.hpp"
#include "foundation/firmware_prepare.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/host_resource_controller.hpp"
#include "foundation/jit_tiered_execution.hpp"
#include "foundation/jit_artifact.hpp"
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
#include "foundation/shared_immutable_code.hpp"
#include <dynarmic/interface/A32/a32.h>
#endif
#include "foundation/jit_code_cache_governor.hpp"
#include "foundation/jit_translation_profile.hpp"
#include "foundation/jit_work_scheduler.hpp"
#include "foundation/jit_work_signal.hpp"
#include "foundation/macho.hpp"
#include "foundation/output.hpp"
#include "foundation/performance.hpp"
#include "foundation/process_loader.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/display.hpp"
#include "graphics/frame_file_presenter.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/touch_replay.hpp"
#include "kernel/baseband_replay.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel.hpp"
#include "kernel/mach_arm_thread_state.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "device_state/pthread_contract.hpp"
#include "mach/guest_dispatch_policy.hpp"
#include "mach/guest_execution_policy.hpp"
#include "mach/guest_parallelism_policy.hpp"
#include "mach/xnu_scheduler.hpp"
#include "network/virtual_network.hpp"
#include "network/wifi_state.hpp"

namespace ilemu {
using namespace runtime_detail;

NativeTrimOutcome trim_native_memory_slice(AddressSpace&, HostResourceController&,
    std::chrono::steady_clock::time_point deadline, std::size_t page_budget);

#if defined(__ANDROID__)
static std::atomic_bool native_trim_requested {};

void request_native_memory_trim() noexcept
{
    native_trim_requested.store(true, std::memory_order_release);
}
#endif

namespace {
#if defined(__ANDROID__)
    // The Activity registers its own source only for native-a32. JIT owns
    // a separate looper and estimator for the lifetime of this paced session.
    class JitPanelObserver {
    public:
        explicit JitPanelObserver(bool enabled)
        {
            if (enabled)
                thread_ = std::thread { [this] {
                    if (!ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS))
                        return;
                    source_ = AChoreographer_getInstance();
                    if (!source_)
                        return;
                    AChoreographer_postFrameCallback(source_, frame, this);
                    while (!stop_.load(std::memory_order_acquire))
                        if (ALooper_pollOnce(50, nullptr, nullptr, nullptr) == ALOOPER_POLL_ERROR)
                            break;
                } };
        }
        ~JitPanelObserver()
        {
            stop_.store(true, std::memory_order_release);
            if (thread_.joinable())
                thread_.join();
        }
        AndroidDisplayClock clock;
    private:
        static void frame(long timestamp, void* context)
        {
            auto& self = *static_cast<JitPanelObserver*>(context);
            if (self.stop_.load(std::memory_order_acquire))
                return;
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const auto delay = self.clock.observe(timestamp, now);
            AChoreographer_postFrameCallbackDelayed(self.source_, frame, context, delay);
        }
        std::atomic_bool stop_ { };
        AChoreographer* source_ { };
        std::thread thread_;
    };

    [[nodiscard]] std::size_t native_session_retention_budget(
        const HostMemoryBudgetSnapshot& memory,
        std::optional<std::size_t> configured_jit_budget,
        std::size_t artifact_budget)
    {
        constexpr std::uint64_t mib = 1024U * 1024U;
        const auto limit = effective_host_memory_limit(memory);
        if (!limit || *limit < 4096U * mib ||
            host_memory_pressure_level(memory) !=
                HostMemoryPressureLevel::Normal)
            return 0U;
        // Use stable resource limits for capacity. Available/RSS already
        // include the previous warm pool; subtracting them again on each boot
        // would steadily shrink that same pool. Live pressure remains a veto.
        // Respect a smaller artifact cache configuration without allowing
        // multiplication of a user-supplied size to overflow the cap.
        const auto cap = *limit < 5U * 1024U * mib ? 48U :
            *limit <= 7U * 1024U * mib ? 128U : 192U;
        auto bytes = std::min<std::uint64_t>(artifact_budget, cap * mib);
        if (configured_jit_budget)
            bytes = std::min(bytes,
                static_cast<std::uint64_t>(*configured_jit_budget) / 2U);
        return bytes < 16U * mib ? 0U
                                : static_cast<std::size_t>(bytes / mib * mib);
    }
#endif

    // CPU run intervals exclude the serial host work between execution windows.
    // Retain exceptional gaps even when the bounded per-source table rolls over.
    class SerialPhaseDiagnostics {
    public:
        explicit SerialPhaseDiagnostics(Output& output)
            : output_ { output }
            , enabled_ { performance_counters().cpu_source_diagnostics_enabled() }
        {
            if (enabled_)
                detail_started_ = started_ = std::chrono::steady_clock::now();
        }

        ~SerialPhaseDiagnostics() { checkpoint(PerfLatencyKind::Count); }

        void detail(std::string_view step)
        {
            if (!enabled_)
                return;
            detail_at(step, std::chrono::steady_clock::now());
        }

        void detail_at(std::string_view step, std::chrono::steady_clock::time_point now)
        {
            const auto elapsed = std::chrono::duration_cast<
                std::chrono::nanoseconds>(now - detail_started_).count();
            if (elapsed >= 50'000'000) {
                output_.line("[perf] host-event-stall step=" + std::string { step } +
                    " started-ns=" + std::to_string(std::chrono::duration_cast<
                        std::chrono::nanoseconds>(detail_started_.time_since_epoch()).count()) +
                    " elapsed-ns=" + std::to_string(elapsed));
            }
            detail_started_ = now;
        }

        void checkpoint(PerfLatencyKind phase, std::string_view last_step = {})
        {
            if (!enabled_)
                return;
            const auto now = std::chrono::steady_clock::now();
            if (!last_step.empty())
                detail_at(last_step, now);
            const auto elapsed = std::chrono::duration_cast<
                std::chrono::nanoseconds>(now - started_).count();
            if (phase_ != PerfLatencyKind::Count)
                performance_counters().record_latency(phase_, static_cast<std::uint64_t>(elapsed));
            if (phase_ != PerfLatencyKind::Count && elapsed >= 50'000'000) {
                output_.line("[perf] serial-stall phase=" + std::string { perf_latency_kind_name(phase_) } +
                    " started-ns=" + std::to_string(std::chrono::duration_cast<
                        std::chrono::nanoseconds>(started_.time_since_epoch()).count()) +
                    " elapsed-ns=" + std::to_string(elapsed));
            }
            phase_ = phase;
            started_ = now;
        }

    private:
        Output& output_;
        bool enabled_;
        PerfLatencyKind phase_ { PerfLatencyKind::RuntimeHostEvents };
        std::chrono::steady_clock::time_point started_, detail_started_;
    };

    // Mixed host-control and debugger sessions use a bounded poll fallback.
    constexpr auto host_event_poll_fallback = std::chrono::milliseconds { 4 };

    // A general-state replacement supersedes the captured boundary, but
    // the instructions leading up to it still count toward this slice.
    void supersede_jit_boundaries(std::span<PreparedGuestSlice> pending,
        const Runtime* target, std::uint32_t slot, const XnuScheduler& scheduler)
    {
        using Reason = Dynarmic::HaltReason;
        constexpr auto boundary = Reason::MemoryAbort | Reason::UserDefined3 |
            Reason::UserDefined4 | Reason::UserDefined5 | Reason::UserDefined7;
        for (auto& entry : pending) {
            if (entry.runtime != target || entry.thread_index != slot ||
                (entry.scheduled.native_token && !scheduler.native_slice_pending(entry.scheduled)))
                continue;
            auto& result = entry.execution.result;
            if (!result.svc && !result.fault && !result.architectural_exception &&
                result.exception.empty() && !result.file_page_fault &&
                !result.debug_breakpoint && !Dynarmic::Has(result.reason, boundary))
                continue;
            result.svc.reset();
            result.fault.reset();
            result.architectural_exception.reset();
            result.exception.clear();
            result.file_page_fault.reset();
            result.debug_breakpoint.reset();
            result.reason = Reason::UserDefined2 | (result.reason & Reason::CacheInvalidation);
            result.host_yielded = true;
        }
    }

    // A producer racing a clean load leaves its flag set for the next pass.
    // Avoid taking write ownership of the shared dirty line on every turn.
    bool consume_poll_flag(std::atomic_bool& flag)
    {
        return flag.load(std::memory_order_acquire) &&
            flag.exchange(false, std::memory_order_acq_rel);
    }

} // namespace

void EmulatorSession::run()
{
    if (started_)
        throw std::logic_error { "an emulator session can only run once" };
    started_ = true;
    name_runtime_thread("ilemu-control");
    const auto& options = options_;
    auto& host = host_;
    auto& output = output_;
    const bool native_a32 = options.executor_backend == "native-a32";
    if (native_a32) {
        if (!options.executor_factory)
            throw std::invalid_argument { "native-a32 requires a runner executor" };
        if (options.ticks)
            throw std::invalid_argument { "native-a32 does not support --ticks because the runner does not count retired instructions" };
        if (options.gdb_port || options.gdb_socket || options.watch_address)
            throw std::invalid_argument { "native-a32 does not support GDB or memory write watchpoints" };
    }
    if (host.stop_requested())
        return;
    if (options.rootfs.empty())
        throw std::invalid_argument { "boot requires a firmware rootfs" };
    const auto darwin_configuration = resolve_darwin_configuration(
        options.rootfs, options.ios_build);
    if (darwin_configuration.version_source == FirmwareSource::Unresolved) {
        throw std::runtime_error {
            "cannot select Darwin/ABI configuration: firmware iOS build is " +
            (darwin_configuration.version_source_detail.empty()
                    ? std::string { "missing" }
                    : "unsupported (" +
                          darwin_configuration.version_source_detail + ")") +
            "; provide a supported iOS build code"
        };
    }
    const auto guest_architecture =
        arm_architecture_for_model(options.device.processor.model);
    if (guest_architecture == ArmArchitectureVersion::Armv8) {
        const auto binary =
            RootfsPathResolver { options.rootfs }.resolve(options.binary);
        if (select_process_image_abi(binary, guest_architecture) ==
            ProcessImageAbi::Arm64) {
            run_arm64_session(options, darwin_configuration, host, output);
            return;
        }
    }
    host.initialize_graphics();
    const auto& rootfs = options.rootfs;
    const auto host_cache = options.host_cache.empty()
                                ? default_host_cache_directory(rootfs)
                                : options.host_cache;
    const auto catalog_manifest = options.catalog.value_or(
        (host_cache / "executable-catalog.bin").string());
    auto device = options.device;
    device.input.system_gestures.unlock_interaction =
        darwin_configuration.unlock_interaction;
    const auto& darwin_version = darwin_configuration.version;
    prepare_factory_data_volume(rootfs);
    try {
        prepare_legacy_application_containers(rootfs, darwin_version);
    } catch (const std::runtime_error& error) {
        output.line("[device-state] legacy application preparation: " +
            std::string { error.what() });
    }
    const auto native_thread_qos = resolve_pthread_contract(darwin_version).supports_bsdthread_ctl;
    std::optional<SessionCatalog> session_catalog;
    if (use_session_catalog(native_a32, options.catalog.has_value()))
        session_catalog.emplace(rootfs,
            guest_architecture, catalog_manifest,
            output, options.catalog || options.jit_profile_mode != JitProfileMode::Off
                        ? SessionCatalog::Population::FullTree
                        : SessionCatalog::Population::OnDemand);
    if (host.stop_requested())
        return;
    const auto gles_backend = options.gles_backend;
    configure_gles_pipeline_cache(host_cache / "vulkan-pipeline-cache.bin");
    configure_gles_backend(gles_backend);
    const auto binary = options.binary;
    const auto initial_arguments = options.initial_arguments();
    if (const auto display_size = options.display_geometry) {
        const auto profile_display = device.screen.panel;
        device.screen.panel = *display_size;
        // Preserve the explicit Retina split when a native framebuffer size is
        // overridden. Legacy profiles have one geometry, so their diagnostic
        // display-size option keeps the historical window/input behavior.
        if (device.screen.user_interface.width == profile_display.width &&
            device.screen.user_interface.height == profile_display.height) {
            device.screen.user_interface = device.screen.panel;
        }
    }
    output.line(
        "[device] product=" + std::string { device.identity.product_type } +
        " display=" + std::to_string(device.screen.panel.width) + "x" +
        std::to_string(device.screen.panel.height) +
        " ui=" + std::to_string(device.screen.user_interface.width) + "x" +
        std::to_string(device.screen.user_interface.height));
    output.line(
        "[abi] contract=" + std::string { darwin_configuration.version_name } +
        " source=" +
        std::string {
            darwin_version_source_name(darwin_configuration.version_source) } +
        " detail=" + darwin_configuration.version_source_detail);
    const auto configured_device_state = configure_session_device_state(rootfs,
        options.activation, guest_architecture, darwin_configuration.activation,
        device.identity, output);
    const auto& lockdown_capabilities =
        configured_device_state.lockdown_capabilities;
    const auto activation_override = configured_device_state.activation_override;
    const auto ticks_option = options.ticks;
    const auto bounded_execution = ticks_option.has_value();
    const auto device_time_policy =
        bounded_execution ? DeviceTimePolicy::DeterministicExecution
                          : DeviceTimePolicy::HostMappedInteractive;
    const auto ticks = ticks_option ? *ticks_option
                                    : std::numeric_limits<std::uint64_t>::max();
    const bool disable_scheduler_preemption =
        native_a32 || options.disable_scheduler_preemption;
    if (!native_a32) {
        output.line("[jit] compilation-mode=" +
            std::string { jit_compilation_mode_name(options.jit_compilation_mode) });
    }
    const bool jit_observer_only = !native_a32 && options.jit_observer_only;
    const auto jit_profile_mode = native_a32 ? JitProfileMode::Off : options.jit_profile_mode;
    const auto jit_catalog_warming_mode = options.jit_catalog_warming;
    const bool profile_enabled = jit_profile_mode != JitProfileMode::Off;
    const bool profile_recording_enabled =
        jit_profile_records(jit_profile_mode);
    const bool profile_loading_enabled = jit_profile_loads(jit_profile_mode);
    const bool profile_saving_enabled = jit_profile_saves(jit_profile_mode);
    const bool profile_precompile_enabled =
        jit_profile_precompiles(jit_profile_mode);
    const bool startup_profile_enabled =
        jit_profile_startup_work(jit_profile_mode);
    const bool idle_profile_enabled = jit_profile_idle_work(jit_profile_mode);
    const bool profile_background_warming_enabled = idle_profile_enabled;
    // Adaptive mode learns and reuses the current interactive working set only
    // on actual demand. Predictive Native imports and Portable persistence are
    // explicit idle/startup experiments: their host work must not become a
    // default foreground-launch tenant merely because a profile is present.
    const bool profile_offline_warming_enabled =
        jit_profile_mode == JitProfileMode::Idle;
    const auto startup_profile_blocks = options.startup_profile_blocks;
    const auto startup_profile_budget_us = options.startup_profile_budget_us;
    if (!native_a32) {
        if (startup_profile_blocks == 0 || startup_profile_budget_us == 0)
            throw std::invalid_argument { "JIT startup budgets must be positive" };
        if (startup_profile_blocks > 64U) {
            throw std::runtime_error {
                "--jit-startup-profile-blocks must be in the range 1..64"
            };
        }
        output.line(
            std::string { "[jit-profile] mode=" } +
            std::string { jit_profile_mode_name(jit_profile_mode) } +
            " record=" + (profile_recording_enabled ? "enabled" : "disabled") +
            " load=" + (profile_loading_enabled ? "enabled" : "disabled") +
            " save=" + (profile_saving_enabled ? "enabled" : "disabled") +
            " idle=" + (idle_profile_enabled ? "enabled" : "disabled") +
            " offline=" +
            (profile_offline_warming_enabled ? "enabled" : "disabled") +
            " startup-sync=" + (startup_profile_enabled ? "enabled" : "disabled") +
            " catalog-warming=" +
            std::string {
                jit_catalog_warming_mode_name(jit_catalog_warming_mode) } +
            " blocks=" + std::to_string(startup_profile_blocks) +
            " budget-us=" + std::to_string(startup_profile_budget_us));
    }
    if (disable_scheduler_preemption) {
        output.line("[scheduler] semantic-preemption=disabled "
                    "host-cooperation=enabled");
    }
    const auto default_processor_count =
        static_cast<std::size_t>(device.processor.topology.logical_cpu_count);
    if (!device.processor.topology.valid()) {
        throw std::runtime_error {
            "device profile has invalid guest CPU topology"
        };
    }
    const auto cpu_model = make_arm_cpu_model(
        device.processor.model, device.processor.frequency_hz());
    const auto guest_ticks_per_second = cpu_model->ticks_per_second();
    GuestTickClock guest_tick_clock { guest_ticks_per_second };
    const auto host_concurrency =
        std::max<unsigned>(1U, std::thread::hardware_concurrency());
    const auto explicit_processor_count = options.cores;
    const auto guest_processor_count =
        native_a32 ? NativeProcessRuntime::guest_processors(default_processor_count,
            host_concurrency, explicit_processor_count)
                   : explicit_processor_count.value_or(default_processor_count);
    if (guest_processor_count == 0 ||
        guest_processor_count > maximum_virtual_processors) {
        throw std::runtime_error { "--cores must be in the range 1.." +
                                   std::to_string(maximum_virtual_processors) };
    }
    if (explicit_processor_count) {
        const auto monitor_warning = native_a32 ? "" :
            " warning=\"--cores overrides the device topology\"";
        output.line(
            "[cpu] mode=stress/dev cores=" +
            std::to_string(guest_processor_count) +
            " profile-cores=" + std::to_string(default_processor_count) + monitor_warning);
    } else {
        output.line(
            std::string(guest_processor_count == default_processor_count
                ? "[cpu] mode=faithful guest-cores=" : "[cpu] mode=native guest-cores=") +
            std::to_string(guest_processor_count) + " physical-cores=" +
            std::to_string(device.processor.topology.physical_core_count) +
            " topology-cache-id=" +
            std::to_string(device.processor.topology.cache_topology_id));
    }
    const auto initial_host_memory = native_a32
        ? HostMemoryBudgetSnapshot { } : host.memory_budget_snapshot();
    auto configured_jit_code_cache_size = native_a32 ? 0U
        : options.jit_cache_bytes
            ? *options.jit_cache_bytes
            : adaptive_jit_code_cache_size(initial_host_memory);
    auto jit_cache_budget = native_a32 ? JitCodeCacheBudget { }
        : jit_code_cache_budget(options.jit_cache_budget_bytes,
            initial_host_memory, device.memory.ram_bytes);
#if defined(__ANDROID__)
    constexpr std::size_t android_mib = 1024U * 1024U;
    const auto host_mib = effective_host_memory_limit(initial_host_memory).value_or(0) / android_mib;
    const auto live_cap = host_mib < 5120 ? 384U : host_mib <= 7168 ? 576U : 896U;
    configured_jit_code_cache_size = std::min(configured_jit_code_cache_size, 64U * android_mib);
    jit_cache_budget.total_bytes = std::min(jit_cache_budget.total_bytes, live_cap * android_mib);
#endif
    if (!native_a32) {
        output.line("[jit] code-cache-mib=" +
                    std::to_string(configured_jit_code_cache_size / 1024U / 1024U));
        output.line(
            "[jit] host-memory physical-mib=" +
            std::to_string(
                jit_cache_budget.memory.physical_bytes / bytes_per_mebibyte) +
            " available-mib=" +
            std::to_string(
                jit_cache_budget.memory.available_bytes / bytes_per_mebibyte) +
            " rss-mib=" +
            std::to_string(jit_cache_budget.memory.rss_bytes / bytes_per_mebibyte) +
            " cgroup-limit-mib=" +
            (!jit_cache_budget.memory.cgroup_limit_known
                    ? std::string { "unlimited" }
                    : std::to_string(jit_cache_budget.memory.cgroup_limit_bytes /
                                     bytes_per_mebibyte)) +
            " cgroup-current-mib=" +
            std::to_string(
                jit_cache_budget.memory.cgroup_current_bytes / bytes_per_mebibyte) +
            " budget-source=" +
            (jit_cache_budget.explicit_override ? "explicit" : "adaptive") +
            " physical-state=" +
            (jit_cache_budget.memory.physical_known ? "known" : "unavailable") +
            " available-state=" +
            (jit_cache_budget.memory.available_known ? "known" : "unavailable") +
            " rss-state=" +
            (jit_cache_budget.memory.rss_known ? "known" : "unavailable") +
            " cgroup-limit-state=" +
            (jit_cache_budget.memory.cgroup_limit_known ? "known" : "unavailable") +
            " cgroup-current-state=" +
            (jit_cache_budget.memory.cgroup_current_known ? "known"
                                                          : "unavailable") +
            " pressure=" +
            std::string { host_memory_pressure_name(jit_cache_budget.memory) } +
            " total-budget-mib=" +
            std::to_string(jit_cache_budget.total_bytes / bytes_per_mebibyte));
    }
    static thread_local bool control_owner;
    GuestExecutionCoordinator::CpuTimeSource thread_cpu_time;
    if (!native_a32 && device_time_policy == DeviceTimePolicy::HostMappedInteractive)
        thread_cpu_time = [&host] {
            static thread_local bool named;
            if (!named && !control_owner) {
                name_runtime_thread("ilemu-jit");
                named = true;
            }
            return host.thread_cpu_time_nanoseconds();
        };
    const bool native_turn_timing = native_a32 &&
        performance_counters().cpu_source_diagnostics_configured();
    const auto gdb_port = options.gdb_port;
    const bool gdb_enabled = gdb_port.has_value() || options.gdb_socket.has_value();
    const bool tiered_execution = !native_a32 && options.jit_tiered_execution;
    // A cold turn always needs a worker, including on a uniprocessor.
    // Reserve the control core and, on eight-core hosts, leave one worker's
    // worth of headroom for presentation, paging and runner carriers.
    const bool async_jit = !native_a32 && !bounded_execution && host_concurrency > 1 &&
        guest_processor_count > 1 && !gdb_enabled && !options.executor_factory && !tiered_execution;
    const bool async_execution = native_a32 || async_jit;
    const bool synchronous_jit = !native_a32 && !async_execution;
    const auto execution_channel_count = native_a32
        ? (guest_processor_count == 1 ? 1U : std::min<std::size_t>(
            std::max(host_concurrency, 2U) - (host_concurrency >= 8 ? 2U : 1U),
            NativeProcessRuntime::max_host_lanes - 1))
        : async_jit
            ? std::min<std::size_t>(std::max(2U, host_concurrency - 1),
                std::min<std::size_t>(std::max<std::size_t>(guest_processor_count, host_concurrency / 2), 4U))
            : (native_a32 ? 1U : guest_processor_count);
    using WorkerAffinity = GuestExecutionCoordinator::WorkerAffinity;
    auto guest_execution_coordinator =
        std::make_shared<GuestExecutionCoordinator>(execution_channel_count,
            native_turn_timing ? GuestExecutionCoordinator::CpuTimeSource {
                [&host] { return host.thread_cpu_time_nanoseconds(); } } : thread_cpu_time,
            native_a32 ? WorkerAffinity::Split : async_jit ? WorkerAffinity::Fast : WorkerAffinity::Inherit);
    const auto cpu_time_ticks = [&](std::uint64_t nanoseconds) {
        return duration_to_guest_ticks(nanoseconds / options.time_dilation,
            1'000'000'000U, guest_ticks_per_second);
    };
    const auto quantum_elapsed_ticks = [&](const GuestExecutionRequest& request) {
        return native_a32 ? std::uint64_t { 0 }
            : thread_cpu_time ? cpu_time_ticks(request.cpu_time_ns)
                               : request.result.ticks_consumed;
    };
    const auto network_policy = options.network;
    const auto airport_configuration = NetworkPreferencesAirport {
        .interface_name = "en0",
        .mac_address = wifi_interface_mac_address,
        .ipv4 =
            NetworkPreferencesIpv4 {
                .address = virtual_network::client_address,
                .netmask = virtual_network::netmask,
                .gateway = virtual_network::gateway_address,
                .dns_servers = { virtual_network::dns_proxy_address },
            },
        .default_network_ssid = virtual_network::access_point_ssid,
    };
    NetworkPreferencesResult network_preferences;
    if (network_policy == HostNetworkPolicy::Disabled) {
        output.line("[device-state] airport-service=hidden");
    } else {
        network_preferences =
            ensure_network_preferences(rootfs, airport_configuration);
        output.line("[device-state] airport-service=" +
                    (network_preferences.service_identifier.empty()
                            ? std::string { "unavailable" }
                            : network_preferences.service_identifier) +
                    " path=" + network_preferences.path.string() +
                    " supported=" +
                    std::to_string(network_preferences.supported) +
                    " changed=" +
                    std::to_string(network_preferences.changed));
    }
    if (options.quiet_output)
        output.set_verbose(false);
    std::unique_ptr<DisplayPresenter> display_presenter;
    std::unique_ptr<FrameFilePresenter> frame_file_presenter;
    std::unique_ptr<TouchReplay> touch_replay;
    std::unique_ptr<ControlChannel> live_control;
    std::vector<LiveControlCommand> pending_control_commands;
    bool control_stop_requested = false;
    const auto debug_stop_requested = [&]() {
        if (live_control) {
            for (auto& command : live_control->poll()) {
                if (command.kind == LiveControlCommandKind::Quit)
                    control_stop_requested = true;
                else
                    pending_control_commands.push_back(std::move(command));
            }
        }
        return control_stop_requested || host.stop_requested();
    };
    LiveButtonScheduler live_button_scheduler;
    struct PendingHomeWake {
        std::optional<std::uint64_t> awaiting_frame_after;
        std::chrono::steady_clock::time_point deadline;
        std::chrono::milliseconds delay;
        std::chrono::milliseconds hold;
    };
    std::optional<PendingHomeWake> pending_home_wake;
    LiveTouchScheduler live_touch_scheduler;
    struct TransitionAttribution {
        std::mutex mutex;
        std::atomic<bool> internal_stability_active { false };
        std::uint64_t next_transition_id { };
        std::uint64_t active_transition_id { };
        bool awaiting_first_submission { };
        bool internal_stability_marker_emitted { };
        bool stability_baseline_set { };
        std::uint64_t input_complete_nanoseconds { };
        std::uint64_t first_submission_sequence { };
        std::uint64_t latest_content_revision { };
        std::uint64_t stability_baseline_vsync_pulses { };
        std::uint64_t stability_baseline_display_time { };
        std::uint64_t stability_observation_count { };
        std::uint64_t stability_content_reset_count { };
        std::uint64_t stability_last_observed_content_revision { };
        std::uint64_t stability_last_observed_vsync_pulses { };
    } transition_attribution;
    std::optional<std::string> pending_touch_input_completion;
    std::optional<std::string> pending_button_input_completion;
    const auto cancel_pending_unlock = [&](SystemButton button) {
        if (pending_home_wake && (button == SystemButton::Home || button == SystemButton::Lock)) {
            pending_home_wake.reset();
            if (pending_button_input_completion == "unlock")
                pending_button_input_completion.reset();
        }
    };
    if (options.windowed) {
        display_presenter = host.create_display(device);
        if (!display_presenter)
            throw std::runtime_error {
                "host did not provide a display presenter"
            };
        if (const auto presenter =
                display_presenter->vulkan_presenter_configuration()) {
            configure_gles_vulkan_presenter(*presenter);
        }
    }
    auto gles_renderer = shared_gles_renderer();
    if (display_presenter)
        display_presenter->set_host_graphics(gles_renderer);
    output.line(
        "[gles] requested=" + std::string { gles_backend_name(gles_backend) } +
        " renderer=\"" + std::string { gles_renderer->name() } +
        "\" accelerated=" + std::to_string(gles_renderer->accelerated()) +
        " hardware-accelerated=" +
        std::to_string(gles_renderer->hardware_accelerated()) +
        " software-fallback=" +
        (gles_renderer->software_fallback_allowed() ? "allowed" : "disabled") +
        " direct-present=" +
        (gles_renderer->native_presentation_available() ? "yes" : "no"));
    struct RendererLifetime {
        std::shared_ptr<GlesRenderer>& renderer;
        DisplayPresenter* display;
        ~RendererLifetime()
        {
            if (display)
                display->set_host_graphics({ });
            renderer.reset();
            shutdown_gles_renderer();
        }
    } renderer_lifetime { gles_renderer, display_presenter.get() };
#if defined(__ANDROID__)
    // Create the render thread before the native control owner narrows its
    // affinity. A spinning consumer must let its producer run concurrently.
    enable_gles_worker_spin(native_a32 && display_presenter && gles_renderer->accelerated());
#else
    enable_gles_worker_spin(display_presenter && gles_renderer->accelerated());
#endif
    if (const auto path = options.frame_output) {
        frame_file_presenter = std::make_unique<FrameFilePresenter>(*path);
    }
    auto display_state = std::make_shared<DisplayState>(device.screen.panel,
        std::chrono::nanoseconds {
            iokit_abi::display_vsync::period_absolute_time });
    std::vector<std::uint32_t> boot_pixels;
    const std::filesystem::path boot_logo_paths[] {
        options.boot_logo.value_or(std::filesystem::path { }),
        host_cache / "boot-logos" / device.identity.product_type /
            (darwin_configuration.identity.build_version + ".png"),
    };
    for (const auto& path : boot_logo_paths) {
        if (path.empty())
            continue;
        try {
            if (!std::filesystem::exists(path))
                continue;
            boot_pixels = BootLogo::load(path, device.screen.panel);
            output.marker("[boot] logo-loaded " + path.string());
            break;
        } catch (const std::exception& error) {
            output.marker("[boot] logo-unavailable " + path.string() + ": " +
                          error.what());
        }
    }
    if (boot_pixels.empty()) {
        boot_pixels = BootLogo::placeholder(
            device.screen.panel, device.screen.user_interface);
        output.marker("[boot] logo-source=built-in-placeholder");
    }
    // The bootloader's panel contents are already live when the kernel starts.
    display_state->set_boot_logo(std::move(boot_pixels));
    if (display_presenter) {
        auto frame = display_state->capture_frame();
        frame.panel_refresh = true;
        display_presenter->present(std::move(frame));
        display_presenter->flush_presentation();
    } else if (frame_file_presenter) {
        frame_file_presenter->present(display_state->capture_frame());
    }
    if (const auto path = options.touch_replay) {
        touch_replay = std::make_unique<TouchReplay>(*path);
    }
    if (options.control_enabled) {
        live_control = host.create_control(device);
        if (!live_control)
            throw std::runtime_error {
                "host did not provide a control channel"
            };
        output.marker("[control] ready; use help for commands");
    }
    // The callback is host-only and is unregistered before either adapter is
    // destroyed. Its mutex serializes unregister with an in-flight publisher.
    std::mutex host_activity_mutex;
    std::condition_variable host_activity_changed;
    std::atomic_uint64_t host_activity_generation { 1 };
    enum class HostWait { None, Display, Control, Condition };
    auto host_wait = HostWait::None;
    std::atomic_uint64_t peer_activity_generation { 1 };
    const auto wake_host = [&host_activity_mutex, &host_activity_changed,
        &host_activity_generation, &host_wait, display = display_presenter.get(), control = live_control.get(),
            execution = guest_execution_coordinator.get()] {
            HostWait waiting;
            {
                std::lock_guard lock { host_activity_mutex };
                ++host_activity_generation;
                waiting = std::exchange(host_wait, HostWait::None);
            }
            execution->notify_host_completion();
            if (waiting == HostWait::Display)
                display->wake_event_wait();
            else if (waiting == HostWait::Control)
                control->wake_event_wait();
            else if (waiting == HostWait::Condition)
                host_activity_changed.notify_one();
        };
    // GLES tickets wake the host wait loop but do not identify a runnable
    // peer. The active continuation observes its own ticket directly.
    set_gles_completion_wake(wake_host);
    const auto host_completion_wake = [&peer_activity_generation, wake_host] {
        peer_activity_generation.fetch_add(1, std::memory_order_release);
        wake_host();
    };
    HostSocketEvents::instance().set_wake(host_completion_wake);
    struct CompletionWakeLifetime {
        ~CompletionWakeLifetime()
        {
            HostSocketEvents::instance().set_wake({ });
            set_gles_completion_wake({ });
        }
    } completion_wake_lifetime;
    const auto watch_address = options.watch_address;
    const auto baseband_input_path = options.baseband_input;
    const auto baseband_output_path = options.baseband_output;
    std::optional<std::ofstream> baseband_capture_stream;
    std::uint64_t baseband_capture_bytes { };
    if (baseband_output_path) {
        baseband_capture_stream.emplace(
            *baseband_output_path, std::ios::binary | std::ios::trunc);
        if (!*baseband_capture_stream) {
            throw std::runtime_error { "cannot open baseband capture output: " +
                                       *baseband_output_path };
        }
    }
    const auto baseband_input =
        baseband_input_path
            ? bsd::baseband_device::load_replay_file(*baseband_input_path)
            : std::vector<std::byte> { };
    // A replay input is the only fixture that supplies a device-side transport
    // contract. Without one, retain the common Offline/no-modem policy so a
    // missing radio cannot block the rest of the system.
    device.baseband.transport = baseband_input_path ? BasebandTransport::Virtual
                                                    : device.baseband.transport;

    auto initial_memory = std::make_unique<AddressSpace>();
    initial_memory->set_parallel_access(native_a32 || guest_processor_count > 1);
    const auto pie_floor = native_a32 ? execution::native_a32::low_address_limit : 0U;
    ProcessLoader loader { rootfs, *initial_memory, guest_architecture,
        session_catalog ? session_catalog->index() : nullptr, darwin_version, pie_floor };
    std::vector<std::string> initial_environment {
        "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/var/root", "SHELL=/bin/sh"
    };
    auto process =
        loader.load(binary, std::move(initial_arguments), initial_environment);
    if (native_a32)
        initial_memory->set_native_image_probe_address(process.main_header);
    // Dynarmic's global monitor indexes reservations by processor id. Reserve
    // disjoint ranges for boot-created Guest processes so same-address shared
    // mappings can invalidate reservations across process boundaries.
    Dynarmic::ExclusiveMonitor shared_exclusive_monitor {
        maximum_shared_monitor_slots
    };
    auto shared_exclusive_address_resolver =
        std::make_shared<GuestExclusiveAddressResolver>();
    std::size_t next_shared_monitor_slot { };
    const auto allocate_shared_monitor_slots = [&]() {
        if (guest_processor_count >
            maximum_shared_monitor_slots - next_shared_monitor_slot) {
            throw std::runtime_error {
                "shared exclusive monitor processor capacity exhausted"
            };
        }
        const auto base = next_shared_monitor_slot;
        next_shared_monitor_slot += guest_processor_count;
        return base;
    };
    auto jit_code_cache_governor = options.executor_factory
        ? JitCodeCacheGovernor { configured_jit_code_cache_size,
              jit_cache_budget.total_bytes, options.executor_factory.cache_layout() }
        : JitCodeCacheGovernor { configured_jit_code_cache_size,
              jit_cache_budget.total_bytes };
    if (!native_a32) {
        jit_code_cache_governor.set_pressure_limited(
            host_memory_is_pressured(jit_cache_budget.memory));
        output.line(
            "[jit] global-code-cache-budget-mib=" +
            std::to_string(jit_code_cache_governor.total_budget() / 1024U / 1024U));
        output.line(
            "[jit] shared-slab-map-mib=" +
            std::to_string(jit_code_cache_governor.shared_slab_cap() /
                           1024U / 1024U) +
            " pressure-limited=" +
            std::to_string(jit_code_cache_governor.pressure_limited() ? 1 : 0));
    }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    std::shared_ptr<SharedImmutableCodeCache> immutable_code_cache;
    if (!native_a32 && !options.executor_factory && !gdb_enabled) {
        immutable_code_cache = std::make_shared<SharedImmutableCodeCache>();
        immutable_code_cache->slab = std::make_shared<Dynarmic::A32::NativeCodeSlab>();
        immutable_code_cache->reservation = jit_code_cache_governor.reserve_immutable(
            SharedImmutableCodeCache::capacity);
    }
#endif
    const auto start_helpers = [&](auto create) {
#if defined(__ANDROID__)
        AndroidHelperThreadStart inherit { native_a32 };
#endif
        return create();
    };
    auto runtime_reaper = start_helpers([] { return RuntimeReaper {}; });
    std::vector<std::unique_ptr<Runtime>> runtimes;
    // Busy VMs defer delivery until collection republishes their dirty bit.
    // Topology changes still force a full pass.
    constexpr bool indexed_polling = true;
    const auto poll_dirty = indexed_polling ? std::make_shared<PollDirtySet>() : nullptr;
    if (native_a32) {
        poll_dirty->wake = [weak = std::weak_ptr { guest_execution_coordinator }] {
            if (const auto coordinator = weak.lock())
                coordinator->notify_host_completion();
        };
    }
    EventPollIndex poll_index;
    JitLanePolicy lane_policy { device_time_policy };
    // Appends extend the prefix. Retirement compacts signals and indexed
    // observations together, preserving runtime order.
    std::size_t indexed_runtime_count {};
    bool poll_reindex = true;
    // Consumed independently of poll registration at either clock sync.
    bool sibling_list_changed = true;
    bool jit_classes_dirty = true;
    // Control-owner invalidation survives poll retries and early continues.
    bool dispatch_observations_dirty = true;
    bool dispatch_context_dirty = true;
    std::uint64_t runtime_class_epoch {};
    std::vector<Runtime*> preparing_runtimes;
    std::vector<Runtime*> precompiling_runtimes;
    std::vector<Runtime*> waiting_parents;
    std::optional<std::chrono::steady_clock::time_point> next_retirement;
    bool interaction_throttle_active = false;
    std::uint64_t observed_display_submissions { };
    std::optional<RuntimeJitMemoryAggregate> runtime_jit_memory;
    if (!native_a32 && (performance_counters().enabled() || jit_observer_only))
        runtime_jit_memory.emplace();
    JitPrecompileMemoryStats concurrent_live_current_at_stop { };
    const auto observe_runtime_jit_memory = [&runtime_jit_memory](
                                                Runtime& runtime) {
        if (!runtime_jit_memory || !runtime.cpus ||
            !runtime.cpus->has_execution_resources()) {
            return;
        }
        runtime_jit_memory->observe(static_cast<const void*>(&runtime),
            runtime.cpus->precompile_memory_stats());
    };
    const auto observe_runtime_jit_memory_counted =
        [&runtime_jit_memory, &observe_runtime_jit_memory](Runtime& runtime) {
            if (!runtime_jit_memory)
                return;
            ++runtime_jit_memory->runtime_scan_iterations;
            observe_runtime_jit_memory(runtime);
        };
    std::optional<std::chrono::steady_clock::time_point>
        next_runtime_jit_sample;
    if (runtime_jit_memory && !jit_observer_only) {
        // Observer-only mode is lifecycle-accounted and takes one final atomic
        // snapshot. It must not periodically walk every live Runtime just to
        // produce a diagnostic line whose queue fields are final-state values.
        next_runtime_jit_sample =
            std::chrono::steady_clock::now() + std::chrono::milliseconds { 50 };
    }
    constexpr auto runtime_jit_sample_interval =
        std::chrono::milliseconds { 50 };
    const auto observe_all_runtime_jit_memory = [&]() {
        if (!runtime_jit_memory)
            return;
        runtime_jit_memory->runtime_scan_iterations += runtimes.size();
        for (auto& runtime : runtimes)
            observe_runtime_jit_memory(*runtime);
        next_runtime_jit_sample =
            std::chrono::steady_clock::now() + runtime_jit_sample_interval;
    };
    const auto observe_runtime_jit_memory_if_due = [&]() {
        if (jit_observer_only || !runtime_jit_memory ||
            !next_runtime_jit_sample ||
            std::chrono::steady_clock::now() < *next_runtime_jit_sample) {
            return;
        }
        observe_all_runtime_jit_memory();
    };
    const auto account_runtime_jit_memory =
        [&runtime_jit_memory](Runtime& runtime, bool already_observed = false) {
            if (!runtime_jit_memory || runtime.jit_memory_accounted ||
                !runtime.cpus || !runtime.cpus->has_execution_resources()) {
                return;
            }
            const auto key = static_cast<const void*>(&runtime);
            if (already_observed) {
                runtime_jit_memory->retire(key);
            } else {
                runtime_jit_memory->note_stats_sample();
                runtime_jit_memory->retire(
                    key, runtime.cpus->precompile_memory_stats());
            }
            runtime.jit_memory_accounted = true;
        };
    RuntimeIndex runtime_index;
    std::optional<std::uint32_t> springboard_pid, backboardd_pid;
    const auto observe_ui_image = [&](std::uint32_t pid, std::string_view path) {
        if (path.ends_with("/SpringBoard"))
            springboard_pid = pid;
        else if (springboard_pid == pid)
            springboard_pid.reset();
        if (path.ends_with("/backboardd"))
            backboardd_pid = pid;
        else if (backboardd_pid == pid)
            backboardd_pid.reset();
    };
    auto next_native_trim = std::chrono::steady_clock::time_point::max();
    auto next_native_detach = next_native_trim;
    auto next_native_sweep = next_native_trim;
    std::size_t trim_cursor = 0, sweep_cursor = 0;
    std::chrono::steady_clock::time_point native_pressure_until {};
    std::vector<std::uint32_t> trim_providers, trim_senders;
    HostResourceBudget host_resource_budget;
    // Parked Mach threads use no CPU. Keep half the host capacity
    // available for page-ins, process startup and other background work.
    const auto reserved_guest_workers =
        native_a32 ? std::max(1U, host_concurrency / 2U)
                   : std::max<std::size_t>(1U, guest_processor_count);
    const auto spare_host_workers =
        host_concurrency > reserved_guest_workers
            ? static_cast<std::size_t>(host_concurrency) -
                  reserved_guest_workers
            : 0U;
    host_resource_budget.worker_count = std::clamp(
        spare_host_workers, std::size_t { 0 }, maximum_background_workers);
    const auto translation_lanes = native_a32 ? 0U
        : JitWorkScheduler::recommended_translation_lanes(
            host_resource_budget.worker_count);
    if (host_resource_budget.worker_count != 0U) {
        // The core policy reserves at least half of a multi-worker pool for
        // Guest-adjacent services. Host admission accounts concurrent compile
        // wall time as aggregate worker-time while retaining per-task deadline
        // protection.
        host_resource_budget.interactive_compile_budget =
            host_resource_budget.duty_period *
            static_cast<std::int64_t>(translation_lanes);
    }
    const auto execution_worker_counts = native_a32
        ? " coordinator-workers=on-demand native-threads-per-vm=" +
            std::to_string(maximum_guest_threads)
        : " guest-workers-reserved=" + std::to_string(reserved_guest_workers);
    output.line(
        "[host] background-workers=" +
        std::to_string(host_resource_budget.worker_count) +
        " translation-lanes=" + std::to_string(translation_lanes) +
        " host-concurrency=" + std::to_string(host_concurrency) +
        execution_worker_counts);
    auto host_resources = start_helpers([&] { return HostResourceController { host_resource_budget }; });
    auto tiered_executor = tiered_execution
        ? std::make_shared<JitTieredExecution>(host_resources) : nullptr;
    if (!native_a32) {
        output.line(std::string{"[jit-tiered] mode="} + (tiered_execution ? "enabled" : "disabled"));
    }
    const auto report_tiered_statistics = [&] {
        if (!tiered_execution)
            return;
        const auto stats = tiered_executor->statistics();
        output.marker("[jit-tiered] requests=" + std::to_string(stats.requests) +
            " compiled=" + std::to_string(stats.compiled) +
            " ready=" + std::to_string(stats.ready) +
            " interpreted-ticks=" + std::to_string(stats.interpreted_ticks) +
            " interpretation-ns=" + std::to_string(stats.interpretation_nanoseconds) +
            " synchronous-fallbacks=" + std::to_string(stats.synchronous_fallbacks) +
            " demand-jobs=" + std::to_string(stats.demand_requests) +
            " optimized=" + std::to_string(stats.optimized_blocks));
    };
    std::unique_ptr<JitTranslationProfileStore> translation_profiles;
    if (profile_enabled) {
        translation_profiles = std::make_unique<JitTranslationProfileStore>(
            host_cache / "jit-translation-profiles", profile_saving_enabled);
    }
    std::shared_ptr<JitArtifactStore> jit_artifacts;
    if (!native_a32) {
        JitArtifactLimits jit_artifact_limits;
        jit_artifact_limits.resident_bytes = options.artifact_memory_bytes;
#if defined(__ANDROID__)
        const std::size_t artifact_cap = (host_mib < 5120 ? 64U :
            host_mib <= 7168 ? 128U : 192U) * android_mib;
        if (!jit_artifact_limits.resident_bytes || jit_artifact_limits.resident_bytes > artifact_cap)
            jit_artifact_limits.resident_bytes = artifact_cap;
        jit_artifact_limits.native_session_bytes =
            native_session_retention_budget(initial_host_memory,
                jit_cache_budget.total_bytes, jit_artifact_limits.resident_bytes);
#endif
        constexpr auto minimum_artifact_free_bytes =
            std::uintmax_t { 128U } * 1024U * 1024U;
        constexpr auto maximum_artifact_disk_bytes =
            std::uintmax_t { 4U } * 1024U * 1024U * 1024U;
        jit_artifact_limits.minimum_free_bytes = minimum_artifact_free_bytes;
        const auto configured_disk_bytes = options.artifact_disk_bytes;
        const auto artifact_filesystem =
            nearest_existing_filesystem_path(host_cache);
        if (configured_disk_bytes) {
            const auto configured_bytes = *configured_disk_bytes;
            if (configured_bytes == 0U) {
                jit_artifact_limits.persistence_enabled = false;
            } else {
                jit_artifact_limits.persistence_bytes = static_cast<std::size_t>(
                    std::min(configured_bytes, maximum_artifact_disk_bytes));
            }
        } else {
            std::error_code disk_space_error;
            const auto disk_space =
                std::filesystem::space(artifact_filesystem, disk_space_error);
            if (!disk_space_error &&
                disk_space.available > minimum_artifact_free_bytes) {
                const auto available_budget =
                    disk_space.available - minimum_artifact_free_bytes;
                jit_artifact_limits.persistence_bytes = static_cast<std::size_t>(
                    std::min(available_budget, maximum_artifact_disk_bytes));
            } else {
                jit_artifact_limits.persistence_enabled = false;
            }
        }
        output.line(
            "[jit-artifact] memory-mib=" +
            std::to_string(jit_artifact_limits.resident_bytes / 1024U / 1024U) +
            " writeback-mib=" +
            std::to_string(jit_artifact_limits.writeback_bytes / 1024U / 1024U) +
            " disk-mib=" +
            std::to_string(jit_artifact_limits.persistence_bytes / 1024U / 1024U) +
            " persistence=" +
            (jit_artifact_limits.persistence_enabled ? "enabled" : "disabled") +
            " filesystem=" +
            (artifact_filesystem.empty() ? std::string { "unavailable" }
                                         : artifact_filesystem.string()));
#if defined(__ANDROID__)
        output.line("[jit-artifact] native-session-mib=" +
            std::to_string(jit_artifact_limits.native_session_bytes /
                bytes_per_mebibyte));
#endif
        jit_artifacts = std::make_shared<JitArtifactStore>(
            host_cache / "jit-artifacts.bin", jit_artifact_limits);
    }
    std::shared_ptr<HostWorkToken> artifact_compaction_task;
    std::shared_ptr<ArtifactCompactionTaskRecord> artifact_compaction_record;
    ArtifactCompactionAdmission artifact_compaction_admission {
        ArtifactCompactionAdmission::Config { std::chrono::milliseconds { 2 },
            std::chrono::seconds { 15 }, std::chrono::milliseconds { 250 },
            std::chrono::milliseconds { 2 } }
    };
    constexpr auto artifact_compaction_deadline_reserve =
        std::chrono::milliseconds { 2 };
    struct ArtifactCompactionTelemetry {
        std::atomic<std::uint64_t> next_task_id { 1U };
        std::atomic<std::uint64_t> admitted { };
        std::atomic<std::uint64_t> rejected { };
        std::atomic<std::uint64_t> cancellation_requests { };
        std::atomic<std::uint64_t> completed { };
        std::atomic<std::uint64_t> cancelled_before_start { };
        std::atomic<std::uint64_t> cancelled_in_progress { };
        std::atomic<std::uint64_t> failures { };
        std::atomic<std::uint64_t> outstanding { };
        std::atomic<std::uint64_t> worker_execution_count { };
        std::atomic<std::uint64_t> worker_execution_total_nanoseconds { };
        std::atomic<std::uint64_t> worker_execution_max_nanoseconds { };
        std::atomic<std::uint64_t> lifecycle_count { };
        std::atomic<std::uint64_t> lifecycle_total_nanoseconds { };
        std::atomic<std::uint64_t> lifecycle_max_nanoseconds { };
        std::atomic<std::uint64_t> cancellation_observed_count { };
        std::atomic<std::uint64_t>
            cancellation_request_to_observed_nanoseconds { };
        std::atomic<std::uint64_t>
            cancellation_request_to_observed_max_nanoseconds { };
        std::atomic<std::uint64_t> lock_wait_total_nanoseconds { };
        std::atomic<std::uint64_t> lock_wait_max_nanoseconds { };
        std::atomic<std::uint64_t> snapshot_total_nanoseconds { };
        std::atomic<std::uint64_t> snapshot_max_nanoseconds { };
        std::atomic<std::uint64_t> save_total_nanoseconds { };
        std::atomic<std::uint64_t> save_max_nanoseconds { };
        std::atomic<std::uint64_t> cleanup_total_nanoseconds { };
        std::atomic<std::uint64_t> cleanup_max_nanoseconds { };
        std::atomic<std::uint64_t> rename_total_nanoseconds { };
        std::atomic<std::uint64_t> rename_max_nanoseconds { };
        std::atomic<std::uint64_t> return_total_nanoseconds { };
        std::atomic<std::uint64_t> return_max_nanoseconds { };
        std::atomic<std::uint64_t> bytes_before_cancel { };
        std::atomic<std::uint64_t> records_before_cancel { };
        std::atomic<std::uint64_t> temporary_cleanup_attempted { };
        std::atomic<std::uint64_t> temporary_cleanup_succeeded { };
        std::atomic<std::uint64_t> temporary_cleanup_failed { };
        std::atomic<std::uint64_t> temporary_residue_found { };
        std::mutex timing_samples_mutex;
        std::vector<std::uint64_t> cancellation_request_to_observed_samples;
        std::vector<std::uint64_t> lifecycle_samples;
        std::vector<std::uint64_t> lock_wait_samples;
        std::vector<std::uint64_t> snapshot_samples;
        std::vector<std::uint64_t> save_samples;
        std::vector<std::uint64_t> cleanup_samples;
        std::vector<std::uint64_t> rename_samples;
        std::vector<std::uint64_t> return_samples;
    } artifact_compaction_telemetry;
    const auto atomic_max = [](std::atomic<std::uint64_t>& target,
                                std::uint64_t value) {
        auto current = target.load(std::memory_order_relaxed);
        while (current < value &&
               !target.compare_exchange_weak(current, value,
                   std::memory_order_relaxed, std::memory_order_relaxed)) { }
    };
    const auto steady_nanoseconds = [] {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    };
    const auto mark_transition_input_complete = [&](std::string_view kind) {
        const auto completed_at = steady_nanoseconds();
        if (!runtimes.empty())
            runtimes.front()
                ->kernel->mark_foreground_transition_input_complete();
        std::lock_guard lock { transition_attribution.mutex };
        transition_attribution.active_transition_id =
            ++transition_attribution.next_transition_id;
        transition_attribution.internal_stability_active.store(
            true, std::memory_order_release);
        transition_attribution.input_complete_nanoseconds = completed_at;
        transition_attribution.awaiting_first_submission = true;
        transition_attribution.internal_stability_marker_emitted = false;
        transition_attribution.stability_baseline_set = false;
        transition_attribution.first_submission_sequence = 0;
        transition_attribution.latest_content_revision = 0;
        transition_attribution.stability_baseline_vsync_pulses = 0;
        transition_attribution.stability_baseline_display_time = 0;
        transition_attribution.stability_observation_count = 0;
        transition_attribution.stability_content_reset_count = 0;
        transition_attribution.stability_last_observed_content_revision = 0;
        transition_attribution.stability_last_observed_vsync_pulses = 0;
        output.marker(
            "[transition] input-complete id=" +
            std::to_string(transition_attribution.active_transition_id) +
            " kind=" + std::string { kind } +
            " completed-ns=" + std::to_string(completed_at));
    };
    const auto timing_p95 =
        [&artifact_compaction_telemetry](
            std::vector<std::uint64_t> ArtifactCompactionTelemetry::* field) {
            std::vector<std::uint64_t> samples;
            {
                const std::lock_guard lock {
                    artifact_compaction_telemetry.timing_samples_mutex
                };
                const auto& source = artifact_compaction_telemetry.*field;
                samples.assign(source.begin(), source.end());
            }
            if (samples.empty())
                return std::uint64_t { 0U };
            const auto rank = (samples.size() * 95U + 99U) / 100U;
            const auto index = rank == 0U ? 0U : rank - 1U;
            auto selected = samples.begin() +
                            static_cast<std::ptrdiff_t>(std::min<std::size_t>(
                                index, samples.size() - 1U));
            std::nth_element(samples.begin(), selected, samples.end());
            return *selected;
        };
    const auto record_timing_sample =
        [&artifact_compaction_telemetry](
            std::vector<std::uint64_t> ArtifactCompactionTelemetry::* field,
            std::uint64_t value) {
            if (value == 0U)
                return;
            const std::lock_guard lock {
                artifact_compaction_telemetry.timing_samples_mutex
            };
            (artifact_compaction_telemetry.*field).push_back(value);
        };
    const auto observe_compaction_execution =
        [&artifact_compaction_telemetry, &atomic_max](std::uint64_t elapsed) {
            artifact_compaction_telemetry.worker_execution_count.fetch_add(
                1U, std::memory_order_relaxed);
            artifact_compaction_telemetry.worker_execution_total_nanoseconds
                .fetch_add(elapsed, std::memory_order_relaxed);
            atomic_max(
                artifact_compaction_telemetry.worker_execution_max_nanoseconds,
                elapsed);
        };
    const auto observe_compaction_terminal =
        [&artifact_compaction_telemetry, &atomic_max, &record_timing_sample](
            const ArtifactCompactionTaskRecord& record,
            ArtifactCompactionTaskState terminal, std::uint64_t terminal_time,
            std::uint64_t cancellation_observed,
            std::uint64_t bytes_before_cancel,
            std::uint64_t records_before_cancel,
            std::uint64_t cleanup_attempted, std::uint64_t cleanup_succeeded,
            std::uint64_t cleanup_failed, std::uint64_t cleanup_residue,
            std::uint64_t lock_wait_nanoseconds,
            std::uint64_t snapshot_nanoseconds, std::uint64_t save_nanoseconds,
            std::uint64_t cleanup_nanoseconds, std::uint64_t rename_nanoseconds,
            std::uint64_t return_nanoseconds) {
            switch (terminal) {
            case ArtifactCompactionTaskState::Completed:
                artifact_compaction_telemetry.completed.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::CancelledBeforeStart:
                artifact_compaction_telemetry.cancelled_before_start.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::CancelledInProgress:
                artifact_compaction_telemetry.cancelled_in_progress.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::Failed:
                artifact_compaction_telemetry.failures.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::Queued:
            case ArtifactCompactionTaskState::Running:
                return;
            }
            artifact_compaction_telemetry.outstanding.fetch_sub(
                1U, std::memory_order_relaxed);
            const auto lifecycle =
                terminal_time >= record.admitted_nanoseconds()
                    ? terminal_time - record.admitted_nanoseconds()
                    : 0U;
            artifact_compaction_telemetry.lifecycle_count.fetch_add(
                1U, std::memory_order_relaxed);
            artifact_compaction_telemetry.lifecycle_total_nanoseconds.fetch_add(
                lifecycle, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.lifecycle_max_nanoseconds,
                lifecycle);
            artifact_compaction_telemetry.bytes_before_cancel.fetch_add(
                bytes_before_cancel, std::memory_order_relaxed);
            artifact_compaction_telemetry.records_before_cancel.fetch_add(
                records_before_cancel, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_cleanup_attempted.fetch_add(
                cleanup_attempted, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_cleanup_succeeded.fetch_add(
                cleanup_succeeded, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_cleanup_failed.fetch_add(
                cleanup_failed, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_residue_found.fetch_add(
                cleanup_residue, std::memory_order_relaxed);
            artifact_compaction_telemetry.lock_wait_total_nanoseconds.fetch_add(
                lock_wait_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.lock_wait_max_nanoseconds,
                lock_wait_nanoseconds);
            artifact_compaction_telemetry.snapshot_total_nanoseconds.fetch_add(
                snapshot_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.snapshot_max_nanoseconds,
                snapshot_nanoseconds);
            artifact_compaction_telemetry.save_total_nanoseconds.fetch_add(
                save_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.save_max_nanoseconds,
                save_nanoseconds);
            artifact_compaction_telemetry.cleanup_total_nanoseconds.fetch_add(
                cleanup_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.cleanup_max_nanoseconds,
                cleanup_nanoseconds);
            artifact_compaction_telemetry.rename_total_nanoseconds.fetch_add(
                rename_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.rename_max_nanoseconds,
                rename_nanoseconds);
            artifact_compaction_telemetry.return_total_nanoseconds.fetch_add(
                return_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.return_max_nanoseconds,
                return_nanoseconds);
            record_timing_sample(
                &ArtifactCompactionTelemetry::lifecycle_samples, lifecycle);
            record_timing_sample(
                &ArtifactCompactionTelemetry::lock_wait_samples,
                lock_wait_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::snapshot_samples,
                snapshot_nanoseconds);
            record_timing_sample(
                &ArtifactCompactionTelemetry::save_samples, save_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::cleanup_samples,
                cleanup_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::rename_samples,
                rename_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::return_samples,
                return_nanoseconds);
            const auto requested = record.cancellation_requested_nanoseconds();
            if ((terminal ==
                        ArtifactCompactionTaskState::CancelledBeforeStart ||
                    terminal ==
                        ArtifactCompactionTaskState::CancelledInProgress) &&
                requested != 0U && cancellation_observed >= requested) {
                const auto elapsed = cancellation_observed - requested;
                artifact_compaction_telemetry.cancellation_observed_count
                    .fetch_add(1U, std::memory_order_relaxed);
                artifact_compaction_telemetry
                    .cancellation_request_to_observed_nanoseconds.fetch_add(
                        elapsed, std::memory_order_relaxed);
                atomic_max(
                    artifact_compaction_telemetry
                        .cancellation_request_to_observed_max_nanoseconds,
                    elapsed);
                record_timing_sample(
                    &ArtifactCompactionTelemetry::
                        cancellation_request_to_observed_samples,
                    elapsed);
            }
        };
    const auto precompile_phase_for_lifecycle =
        [](bool interactive_activation) {
            return interactive_activation
                       ? JitPrecompilePhase::InteractiveActivation
                       : JitPrecompilePhase::PriorStartup;
        };
    struct PrecompileOutcomeCounters {
        std::atomic<std::uint64_t> elapsed_nanoseconds { };
        std::atomic<std::uint64_t> attempted { };
        std::atomic<std::uint64_t> native_compiled { };
        std::atomic<std::uint64_t> portable_generated { };
        std::atomic<std::uint64_t> portable_artifact_hits { };
        std::atomic<std::uint64_t> artifact_imported { };
        std::atomic<std::uint64_t> artifact_probe_hits { };
        std::atomic<std::uint64_t> shared_slab_hits { };
        std::atomic<std::uint64_t> deferred { };
        std::atomic<std::uint64_t> unstable { };
        std::atomic<std::uint64_t> cache_full { };
        std::atomic<std::uint64_t> failed { };
        std::atomic<std::uint64_t> cancelled { };
        std::atomic<std::uint64_t> deadline_stops { };
    } precompile_outcomes;
    struct PrecompileSourceOutcomeCounters {
        std::atomic<std::uint64_t> elapsed_nanoseconds { };
        std::atomic<std::uint64_t> attempted { };
        std::atomic<std::uint64_t> native_compiled { };
        std::atomic<std::uint64_t> portable_generated { };
        std::atomic<std::uint64_t> portable_artifact_hits { };
        std::atomic<std::uint64_t> artifact_imported { };
        std::atomic<std::uint64_t> artifact_probe_hits { };
        std::atomic<std::uint64_t> shared_slab_hits { };
        std::atomic<std::uint64_t> deferred { };
        std::atomic<std::uint64_t> unstable { };
        std::atomic<std::uint64_t> cache_full { };
        std::atomic<std::uint64_t> failed { };
        std::atomic<std::uint64_t> cancelled { };
    };
    std::array<PrecompileSourceOutcomeCounters, jit_precompile_source_count>
        precompile_source_outcomes { };
    enum class PrecompileScheduleSkip : std::uint8_t {
        NoRuntime,
        TaskBusy,
        NoPhase,
        MemoryPressure,
        DisplayQuiet,
        GuestNotIdle,
        DeadlineReserve,
        ZeroBudget,
        HostRejected,
        Count,
    };
    constexpr auto precompile_schedule_skip_count =
        static_cast<std::size_t>(PrecompileScheduleSkip::Count);
    JitWorkScheduler jit_work_scheduler;
    auto jit_work_signal = std::make_shared<JitWorkObservationSignal>();
    std::array<std::uint64_t, precompile_schedule_skip_count>
        precompile_schedule_skips { };
    const auto record_precompile_schedule_skip =
        [&precompile_schedule_skips](PrecompileScheduleSkip reason) {
            ++precompile_schedule_skips[static_cast<std::size_t>(reason)];
        };
    const auto record_jit_schedule_skips =
        [&precompile_schedule_skips](const JitWorkSchedule& schedule) {
            const auto core_count = [&schedule](JitWorkScheduleSkip reason) {
                return schedule.skipped[static_cast<std::size_t>(reason)];
            };
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::NoRuntime)] +=
                core_count(JitWorkScheduleSkip::NoCandidate);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::TaskBusy)] +=
                core_count(JitWorkScheduleSkip::WorkerBusy);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::NoPhase)] +=
                core_count(JitWorkScheduleSkip::NoWork);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::MemoryPressure)] +=
                core_count(JitWorkScheduleSkip::MemoryPressure);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::DisplayQuiet)] +=
                core_count(JitWorkScheduleSkip::DisplayBusy);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::GuestNotIdle)] +=
                core_count(JitWorkScheduleSkip::GuestBusy);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::DeadlineReserve)] +=
                core_count(JitWorkScheduleSkip::DeadlineReserve);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::ZeroBudget)] +=
                core_count(JitWorkScheduleSkip::ZeroBudget);
        };
    const auto record_precompile_outcomes =
        [&precompile_outcomes, &precompile_source_outcomes](
            const JitPrecompileBatchResult& result,
            JitPrecompileSource source) {
            precompile_outcomes.elapsed_nanoseconds.fetch_add(
                result.elapsed_nanoseconds, std::memory_order_relaxed);
            precompile_outcomes.attempted.fetch_add(
                result.attempted, std::memory_order_relaxed);
            precompile_outcomes.native_compiled.fetch_add(
                result.native_compiled, std::memory_order_relaxed);
            precompile_outcomes.portable_generated.fetch_add(
                result.portable_generated, std::memory_order_relaxed);
            precompile_outcomes.portable_artifact_hits.fetch_add(
                result.portable_artifact_hits, std::memory_order_relaxed);
            precompile_outcomes.artifact_imported.fetch_add(
                result.artifact_imported, std::memory_order_relaxed);
            precompile_outcomes.artifact_probe_hits.fetch_add(
                result.artifact_probe_hits, std::memory_order_relaxed);
            precompile_outcomes.shared_slab_hits.fetch_add(
                result.shared_slab_hits, std::memory_order_relaxed);
            precompile_outcomes.deferred.fetch_add(
                result.deferred, std::memory_order_relaxed);
            precompile_outcomes.unstable.fetch_add(
                result.unstable, std::memory_order_relaxed);
            precompile_outcomes.cache_full.fetch_add(
                result.cache_full, std::memory_order_relaxed);
            precompile_outcomes.failed.fetch_add(
                result.failed, std::memory_order_relaxed);
            precompile_outcomes.cancelled.fetch_add(
                result.cancelled, std::memory_order_relaxed);
            precompile_outcomes.deadline_stops.fetch_add(
                result.deadline_stops, std::memory_order_relaxed);
            auto& source_outcome =
                precompile_source_outcomes[static_cast<std::size_t>(source)];
            source_outcome.elapsed_nanoseconds.fetch_add(
                result.elapsed_nanoseconds, std::memory_order_relaxed);
            source_outcome.attempted.fetch_add(
                result.attempted, std::memory_order_relaxed);
            source_outcome.native_compiled.fetch_add(
                result.native_compiled, std::memory_order_relaxed);
            source_outcome.portable_generated.fetch_add(
                result.portable_generated, std::memory_order_relaxed);
            source_outcome.portable_artifact_hits.fetch_add(
                result.portable_artifact_hits, std::memory_order_relaxed);
            source_outcome.artifact_imported.fetch_add(
                result.artifact_imported, std::memory_order_relaxed);
            source_outcome.artifact_probe_hits.fetch_add(
                result.artifact_probe_hits, std::memory_order_relaxed);
            source_outcome.shared_slab_hits.fetch_add(
                result.shared_slab_hits, std::memory_order_relaxed);
            source_outcome.deferred.fetch_add(
                result.deferred, std::memory_order_relaxed);
            source_outcome.unstable.fetch_add(
                result.unstable, std::memory_order_relaxed);
            source_outcome.cache_full.fetch_add(
                result.cache_full, std::memory_order_relaxed);
            source_outcome.failed.fetch_add(
                result.failed, std::memory_order_relaxed);
            source_outcome.cancelled.fetch_add(
                result.cancelled, std::memory_order_relaxed);
        };
    const auto assign_jit_process_profile = [native_a32, &translation_profiles,
                                                profile_enabled,
                                                profile_recording_enabled,
                                                profile_loading_enabled,
                                                profile_precompile_enabled,
                                                startup_profile_enabled](
                                                Runtime& runtime,
                                                const LoadedProcess& loaded,
                                                JitPrecompilePhase phase) {
        if (native_a32)
            return;
        runtime.jit_cache_activity = { };
        runtime.precompile_phase = phase;
        if (profile_enabled && translation_profiles) {
            runtime.jit_translation_profile = translation_profiles->profile_for(
                loaded.executable.content_identity(), profile_loading_enabled);
            // Startup installs its profile after image setup, once we know
            // whether this one synchronous warming opportunity is available.
            if (!startup_profile_enabled)
                runtime.cpus->set_translation_profile(runtime.jit_translation_profile,
                    phase, profile_recording_enabled, profile_precompile_enabled);
        } else {
            runtime.jit_translation_profile.reset();
            runtime.cpus->set_translation_profile(nullptr, phase, false, false);
        }
        runtime.translation_profile_mapping_generation =
            runtime.memory->translation_profile_mapping_generation();
    };
    const auto set_interaction_throttle = [&](bool active) {
        if (std::exchange(interaction_throttle_active, active) == active ||
            !active || precompiling_runtimes.empty())
            return;
        // Both optional targets check cancellation between descriptors.
        // Demand compilation and required execution preparation keep running.
        for (const auto* runtime : precompiling_runtimes)
            for (const auto& task : runtime->precompile_tasks)
                task.cancel();
        host_resources.wake();
    };
    const auto precompile_startup_profile =
        [&output, &record_precompile_outcomes, startup_profile_enabled,
            &interaction_throttle_active,
            profile_recording_enabled, startup_profile_blocks, startup_profile_budget_us](
            Runtime& runtime, std::string_view executable_path) {
            // Spawn/exec can start a transition before the next dispatch snapshot.
            if (!startup_profile_enabled || !runtime.jit_translation_profile)
                return;
            const bool suppress = interaction_throttle_active ||
                runtime.kernel->foreground_activity().transitioning;
            runtime.cpus->set_translation_profile(runtime.jit_translation_profile,
                runtime.precompile_phase, profile_recording_enabled, !suppress);
            if (suppress)
                return;
            const auto target = CpuCluster::reusable_precompile_target();
            if (runtime.cpus->next_precompile_phase(
                    target,
                    JitPrecompileSource::DemandProfile)) {
                const auto result = runtime.cpus->precompile_pending(
                    static_cast<std::size_t>(startup_profile_blocks),
                    startup_profile_budget_us * 1'000U,
                    target, { },
                    JitPrecompileSource::DemandProfile);
                record_precompile_outcomes(
                    result, JitPrecompileSource::DemandProfile);
                output.line(
                    std::string { target == JitPrecompileTarget::NativeCode
                        ? "[jit-profile] startup-native-warm executable="
                        : "[jit-profile] startup-portable-warm executable=" } +
                    std::string { executable_path } +
                    " blocks=" + std::to_string(target == JitPrecompileTarget::NativeCode
                            ? result.native_compiled
                            : result.portable_generated) +
                    " attempted=" + std::to_string(result.attempted) +
                    " elapsed-ns=" +
                    std::to_string(result.elapsed_nanoseconds) +
                    " artifact-imported=" +
                    std::to_string(result.artifact_imported) +
                    " shared-slab=" + std::to_string(result.shared_slab_hits) +
                    " deferred=" + std::to_string(result.deferred) +
                    " failed=" + std::to_string(result.failed));
            }
            const auto native_remaining = runtime.cpus->next_precompile_phase(
                JitPrecompileTarget::NativeCode,
                JitPrecompileSource::DemandProfile);
            const auto portable_remaining = runtime.cpus->next_precompile_phase(
                JitPrecompileTarget::PortableIr,
                JitPrecompileSource::DemandProfile);
            if (native_remaining || portable_remaining) {
                output.line("[jit-profile] startup-remaining-cancelled=1");
                // Startup mode has a synchronous, bounded contract. Any
                // remainder is an explicit terminal cancellation; it must not
                // leak into the idle scheduler after the startup window closes.
                runtime.cpus->quiesce_precompilation();
            }
        };
    const auto configure_runtime_executor = [&](Runtime& runtime) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        if (immutable_code_cache)
            runtime.cpus->set_immutable_code_cache(immutable_code_cache);
#endif
        if (runtime.jit_cache_reservation) {
            runtime.cpus->set_jit_code_cache_size(
                runtime.jit_cache_reservation->shared_slab_bytes());
        }
        if (options.executor_factory)
            runtime.cpus->set_executor_factory(options.executor_factory);
        if (tiered_execution && !options.executor_factory)
            runtime.cpus->set_tiered_execution(tiered_executor);
        if (!native_a32) {
            runtime.jit_work_signal = jit_work_signal;
            runtime.cpus->set_jit_work_signal(jit_work_signal);
            runtime.cpus->set_jit_artifact_retention(
                runtime.jit_cache_class == JitCodeCacheClass::BootCritical
                    ? JitArtifactRetention::BootWorkingSet
                    : runtime.jit_cache_class == JitCodeCacheClass::Foreground
                        ? JitArtifactRetention::Normal
                        : JitArtifactRetention::Background);
        }
    };
    // CpuCluster requires an initial compiler slot. Installing the native
    // factory clears it before any executable cache is prepared.
    const auto precompile_lanes = native_a32 ? 1U
        : std::max<std::size_t>(1U, translation_lanes);
    auto initial = std::make_unique<Runtime>();
    initial->memory = std::move(initial_memory);
    initial->jit_cache_class = JitCodeCacheClass::BootCritical;
    if (!native_a32) {
        initial->jit_cache_reservation = jit_code_cache_governor.reserve(
            guest_processor_count, initial->jit_cache_class);
        if (!initial->jit_cache_reservation) {
            throw std::runtime_error { "failed to reserve initial JIT code cache" };
        }
    }
    initial->cpus = std::make_unique<CpuCluster>(initial_guest_thread_slots,
        maximum_guest_threads, *initial->memory, guest_processor_count,
        *cpu_model, shared_exclusive_monitor, allocate_shared_monitor_slots(),
        jit_artifacts, shared_exclusive_address_resolver,
        precompile_lanes, options.jit_compilation_mode);
    configure_runtime_executor(*initial);
    output.line("[execution] backend=" + options.executor_backend);
    if (native_a32)
        output.marker("[native-a32] retired-instruction-count=unavailable clock=host-monotonic");
    if (initial->jit_cache_reservation) {
        initial->cpus->set_jit_artifact_retention(JitArtifactRetention::BootWorkingSet);
        output.line("[jit] initial-runtime-shared-slab-mib=" +
            std::to_string(initial->jit_cache_reservation->shared_slab_bytes() /
                1024U / 1024U));
    }
    assign_jit_process_profile(
        *initial, process, JitPrecompilePhase::Bootstrap);
    initial->kernel = std::make_unique<CompatibilityKernel>(*initial->memory,
        output, rootfs, device, activation_override, lockdown_capabilities,
        darwin_configuration, display_state,
        native_a32 ? UserlandHleRegistry::RoutinePolicy::PreferFirmware
                   : UserlandHleRegistry::RoutinePolicy::AllowHostAcceleration);
    initial->kernel->set_simulated_screen_brightness_enabled(
        options.simulate_screen_brightness);
    output.line(std::string { "[display] simulated-brightness=" } +
        (options.simulate_screen_brightness ? "enabled" : "disabled"));
    if (device.keybag.apple_key_store_available) {
        const auto canonical_rootfs = std::filesystem::canonical(rootfs);
        const auto device_state = canonical_rootfs.parent_path() /
                                  ".ilemu-device-state" /
                                  canonical_rootfs.filename() / "key-store-v1.key";
        auto key_store = KeyStore::open(device_state);
        if (!key_store)
            throw std::runtime_error("cannot open persistent device key store");
        initial->kernel->set_key_store(std::move(key_store));
    }
    if (baseband_capture_stream) {
        auto* stream = &*baseband_capture_stream;
        initial->kernel->set_baseband_transmit_sink(
            [stream, &baseband_capture_bytes](
                std::span<const std::byte> bytes) {
                stream->write(reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
                if (!*stream)
                    return false;
                baseband_capture_bytes += bytes.size();
                return true;
            });
        output.line(
            "[baseband] capture mode=stream output=" + *baseband_output_path);
    } else {
        initial->kernel->set_baseband_capture_enabled(false);
        output.line("[baseband] capture mode=null");
    }
    output.line(std::string { "[baseband] profile=" } +
                (baseband_input_path ? "virtual" : "offline") + " service=" +
                ((baseband_input_path || device.baseband.device_available)
                        ? "visible"
                        : "unavailable") +
                " mux=" + (baseband_input_path ? "replay" :
                    device.baseband.device_available ? "local-control" : "unavailable") +
                " data=" + (baseband_input_path ? "replay-only" : "none"));
    initial->cpus->set_process_id(initial->kernel->process().pid);
    auto audio = host.create_audio();
    if (options.use_microphone && has_builtin_microphone(device.audio))
        initial->kernel->set_audio_input(host.microphone());
    auto camera = host.camera();
    if (!camera) camera = std::make_shared<CameraInput>();
    initial->kernel->set_camera_input(camera);
    auto sensors = host.sensors();
    if (!sensors) sensors = std::make_shared<SensorInput>();
    initial->kernel->set_sensor_input(sensors);
    auto audio_sink = audio.sink;
    if (audio_sink) {
        initial->kernel->set_audio_sink(audio_sink);
        output.line("[audio] backend=" + audio.backend_name + " open=lazy");
    } else {
        output.line("[audio] backend=none");
    }
    if (audio.decoder)
        initial->kernel->set_audio_decoder(audio.decoder);
    output.line("[audio] decoder=" + audio.decoder_name);
    initial->kernel->set_process_arguments(
        process.arguments, initial_environment);
    observe_ui_image(initial->kernel->process().pid, process.executable_path);
    initial->kernel->set_process_image(process.executable_path,
        process.executable.code_signature_entitlements(),
        &process.dynamic_linker, &process.executable);
    initial->kernel->install_loaded_image_hle(initial->cpus->cpu(0),
        std::make_shared<MachOImage>(std::move(process.dynamic_linker)));
    precompile_startup_profile(*initial, process.executable_path);
    observe_runtime_jit_memory_counted(*initial);
    initial->kernel->enqueue_baseband_input(baseband_input);
    initial->kernel->set_baseband_receive_eof(baseband_input_path.has_value());
    if (baseband_input_path) {
        output.line("[baseband] replay input=" + *baseband_input_path +
                    " bytes=" + std::to_string(baseband_input.size()));
    }
    const auto record_first_transition_submission =
        [&](const DisplayFrame& frame) {
            std::lock_guard lock { transition_attribution.mutex };
            if (!transition_attribution.awaiting_first_submission)
                return;
            transition_attribution.awaiting_first_submission = false;
            transition_attribution.first_submission_sequence = frame.sequence;
            transition_attribution.stability_baseline_set = false;
            transition_attribution.stability_baseline_display_time = 0;
            transition_attribution.internal_stability_marker_emitted = false;
            const auto submitted_nanoseconds =
                frame.submitted_at == std::chrono::steady_clock::time_point { }
                    ? steady_nanoseconds()
                    : static_cast<std::uint64_t>(
                          std::chrono::duration_cast<std::chrono::nanoseconds>(
                              frame.submitted_at.time_since_epoch())
                              .count());
            output.marker(
                "[transition] frame-submit id=" +
                std::to_string(transition_attribution.active_transition_id) +
                " sequence=" + std::to_string(frame.sequence) +
                " owner-pid=" + std::to_string(frame.owner_process_id) +
                " submitted-ns=" + std::to_string(submitted_nanoseconds) +
                " input-complete-ns=" +
                std::to_string(
                    transition_attribution.input_complete_nanoseconds));
        };
    if (display_presenter) {
        initial->kernel->set_display_presenter(
            [backend = display_presenter.get(), kernel = initial->kernel.get(),
                &record_first_transition_submission](DisplayFrame frame) {
                if (!frame.panel_refresh) {
                    kernel->record_foreground_transition_display_submission(
                        frame.owner_process_id, frame.sequence);
                    record_first_transition_submission(frame);
                }
                backend->present(std::move(frame));
            });
    } else if (frame_file_presenter) {
        initial->kernel->set_display_presenter(
            [backend = frame_file_presenter.get(),
                kernel = initial->kernel.get(), &output,
                &record_first_transition_submission](DisplayFrame frame) {
                if (!frame.panel_refresh) {
                    kernel->record_foreground_transition_display_submission(
                        frame.owner_process_id, frame.sequence);
                    record_first_transition_submission(frame);
                }
                // Animation diagnostics must not turn the measured window into
                // a PNG-writing benchmark. The presenter callback is still the
                // actual CPU-present boundary for the headless sink; retain
                // pixels already carried by the frame for in-memory change
                // detection.
                const auto diagnostic_window =
                    performance_counters()
                        .frame_content_diagnostics_enabled() &&
                    performance_counters().display_window_active();
                const auto file_output_enabled = backend->enabled();
                if (!diagnostic_window && file_output_enabled)
                    backend->present(frame);
                performance_counters().record_cpu_present_fallback(
                    (frame.panel_refresh ? 0U : frame.sequence), frame.submitted_at);
                if (diagnostic_window) {
                    const auto pixels = frame.pixel_span();
                    performance_counters().record_diagnostic_frame_content(
                        (frame.panel_refresh ? 0U : frame.sequence), frame.owner_process_id,
                        frame.submitted_at, frame.width, frame.height, pixels);
                    return;
                }
                if (!file_output_enabled)
                    return;
                if (frame.pixel_span().empty() && frame.read_pixels)
                    frame.pixels = frame.read_pixels();
                const auto pixels = frame.pixel_span();
                // A content-diagnostic window is part of the measured presenter
                // path. Do not turn it into a per-frame stdout-flush benchmark:
                // the in-memory content record above already retains the
                // semantic change evidence needed by the offline analyzer.
                if (!diagnostic_window) {
                    const auto visible = std::count_if(
                        pixels.begin(), pixels.end(), [](std::uint32_t pixel) {
                            return (pixel & 0x00ffffffU) != 0;
                        });
                    output.line(
                        "[display] frame=" + std::to_string(frame.sequence) +
                        " visible-pixels=" + std::to_string(visible));
                }
            });
    }
    initial->allocated.assign(initial_guest_thread_slots, false);
    Runtime* initial_runtime = initial.get();
    Runtime* display_scanout_owner = nullptr;
    const auto static_peer_rank = [initial_runtime](const Runtime& runtime) -> std::uint8_t {
        const auto& policy = *runtime.kernel->process().execution_policy;
        const auto role = policy.role();
        if (role == DarwinProcessRole::FocalUi)
            return 3;
        if (&runtime == initial_runtime || runtime.jit_cache_class == JitCodeCacheClass::BootCritical ||
            role == DarwinProcessRole::Ui || role == DarwinProcessRole::NonFocalUi)
            return 2;
        const auto type = policy.type();
        return type == DarwinProcessType::App || type == DarwinProcessType::TalApp ||
            type == DarwinProcessType::InteractiveDaemon ? 1 : 0;
    };
    std::optional<std::uint32_t> system_input_owner, digitizer_owner;
    const auto sample_input_owners = [&] {
        system_input_owner = initial_runtime->kernel->graphics_input_receiver_process_id();
        const auto consumer = initial_runtime->kernel->hid_event_queue().consumer();
        digitizer_owner = consumer && consumer->digitizer_events
            ? std::optional { consumer->process } : std::nullopt;
    };
    const auto owns_input = [&](std::uint32_t process_id) {
        return system_input_owner == process_id || digitizer_owner == process_id;
    };
    const auto apply_jit_runtime_class = [&](Runtime& runtime,
        JitClassTransition transition, bool activating,
        std::chrono::steady_clock::time_point now, bool eviction = false) {
        if (native_a32) {
            if (transition != JitClassTransition::Live)
                runtime.cpus->clear_cache();
            return;
        }
        if (transition != JitClassTransition::Live)
            sample_input_owners();
        const auto& task = runtime.kernel->process();
        const auto desired = classify_jit_image(*task.execution_policy,
            { .boot = &runtime == initial_runtime,
                .scanout = &runtime == display_scanout_owner && runtime.kernel->owns_display_scanout(),
                .foreground = activating, .input = owns_input(task.pid) });
        const bool resized = apply_jit_class(runtime, desired, transition,
            jit_code_cache_governor, runtime_reaper, host_resources, now, eviction);
        if (resized && transition == JitClassTransition::Live) {
            std::erase(precompiling_runtimes, &runtime);
            runtime.cpus->set_translation_profile(runtime.jit_translation_profile,
                runtime.precompile_phase, profile_recording_enabled, profile_background_warming_enabled);
        }
    };
    std::optional<CatalogMaintenance> catalog_maintenance;
    if (session_catalog)
        catalog_maintenance.emplace(*session_catalog, guest_architecture, host_resources);
    runtimes.push_back(std::move(initial));
    runtime_index.insert(*initial_runtime);
    if (network_policy == HostNetworkPolicy::Disabled) {
        initial_runtime->kernel->disable_wifi_network();
    } else {
        initial_runtime->kernel->initialize_wifi(
            std::move(network_preferences.preferred_wifi_networks),
            network_preferences.wifi_powered);
    }
    BootGdbTarget debug_target { runtimes };
    XnuScheduler scheduler { guest_ticks_per_second /
                                 xnu::scheduler::default_preemption_rate,
        guest_ticks_per_second / xnu::scheduler::scheduler_ticks_per_second,
        guest_processor_count, guest_ticks_per_second,
        (darwin_version >= DarwinGeneration::Ios4 &&
            darwin_version < DarwinGeneration::Ios7)
            ? 4
            : xnu::scheduler::minimum_priority,
        SchedulerLoadProfile::for_version(darwin_version) };
    GuestExecutionPolicy guest_execution_policy { std::chrono::nanoseconds {
        static_cast<std::int64_t>(
            iokit_abi::display_vsync::period_absolute_time) } };
    GuestDispatchPolicy guest_dispatch_policy { std::chrono::nanoseconds {
        static_cast<std::int64_t>(
            iokit_abi::display_vsync::period_absolute_time) } };
    GuestParallelismPolicy guest_parallelism_policy {
        guest_ticks_per_second, guest_processor_count };
    NativeProcessRuntime native_process_runtime { output, guest_processor_count, native_turn_timing };
    std::optional<XnuThreadId> last_serial_thread;
    std::optional<XnuThreadId> scheduler_handoff_thread;
    std::optional<XnuThreadId> native_event_yielded_thread;
    std::optional<std::uint32_t> display_urgent_process;
    std::optional<XnuThreadId> display_urgent_thread;
    std::optional<XnuThreadId> display_urgent_receiver_thread;
    std::optional<XnuThreadId> display_yielded_thread;
    JitFrameYield frame_yield;
    std::optional<std::chrono::steady_clock::time_point>
        display_urgent_lease_deadline;
    std::optional<std::chrono::steady_clock::time_point>
        display_callback_pending_since;
    bool display_callback_pending_reported = false;
    std::optional<XnuThreadId> diagnostic_svc_spin_thread;
    std::uint64_t diagnostic_svc_spin_calls = 0;
    std::uint64_t diagnostic_svc_spin_report_at = 1'000;
    std::uint64_t diagnostic_display_yield_count = 0;

    std::uint32_t next_pid = 2;
    std::size_t watchpoint_trace_count = 0;
    std::mutex watchpoint_mutex;
    std::uint64_t catalog_mapped_executable_ranges = 0;
    std::uint64_t catalog_mapped_entry_hints = 0;
    std::array<std::uint64_t, jit_precompile_phase_count>
        catalog_mapped_entry_hints_by_phase { };
    std::array<std::uint64_t, jit_precompile_phase_count>
        precompile_tasks_by_phase { };
    std::array<std::atomic<std::uint64_t>, jit_precompile_phase_count>
        precompile_blocks_by_phase { };
    std::array<std::uint64_t, jit_precompile_target_count>
        precompile_tasks_by_target { };
    std::array<std::atomic<std::uint64_t>, jit_precompile_target_count>
        precompile_blocks_by_target { };
    auto file_mapping_preparer = start_helpers([] { return std::make_shared<HostFileMappingPreparer>(); });
    // The session condition variable retains its wake. Any host adapter
    // that can also wait must explicitly guarantee the same behavior.
    const bool reliable_completion_wake =
        (!display_presenter || display_presenter->supports_completion_wake()) &&
        (!live_control || live_control->supports_completion_wake());
    auto file_pager = start_helpers([&] {
        return std::make_shared<HostFilePager>(
            [poll_dirty, host_completion_wake] {
                if (poll_dirty)
                    poll_dirty->page_completions.fetch_add(1, std::memory_order_release);
                host_completion_wake();
            }, reliable_completion_wake);
    });
    auto process_image_preparer = start_helpers([&] {
        return std::make_shared<HostProcessImagePreparer>(rootfs, guest_architecture,
            session_catalog ? session_catalog->index() : nullptr,
            host_completion_wake, reliable_completion_wake);
    });
    // A captured deferred SVC has entered the kernel even before its serial
    // dispatch. Track the uncommitted suffix without per-slice allocation.
    std::span<PreparedGuestSlice> pending_kernel_entries;
    AsyncExecutionLanes lanes { *guest_execution_coordinator, native_process_runtime, scheduler,
        async_execution ? execution_channel_count : 0, pending_kernel_entries, poll_dirty.get(), native_a32 };
    // The direct slot is outside lanes' worker array. A serial policy
    // update during a direct turn invalidates its admission snapshot too.
    // Only the control owner sets the identity or writes scheduler policy.
    XnuThreadId direct_policy_thread {};
    std::atomic_bool direct_policy_changed {};
    const auto quiesce_vm = [&](std::uint32_t pid) {
        if (lanes.outstanding())
            if (auto* vm = runtime_index.find(pid))
                lanes.quiesce_all_lanes(*vm);
    };
    const auto trim_native = [&](Runtime& task, std::chrono::steady_clock::time_point deadline, bool sweep) {
        const auto outcome = trim_native_memory_slice(*task.memory, host_resources, deadline,
            sweep ? NativeResidencyPolicy::pages_per_tick : 0);
        const auto now = std::chrono::steady_clock::now();
        task.note_native_trim(outcome, now);
        if (outcome.detached) {
            task.native_trim_retry = now + NativeResidencyPolicy::sweep_interval;
            next_native_sweep = std::min(next_native_sweep, task.native_trim_retry);
        } else if (sweep && outcome.more_pages && outcome.status != NativeTrimStatus::Busy) {
            task.native_trim_retry = next_native_sweep;
        }
        if (outcome.status == NativeTrimStatus::Compressed && !outcome.more_pages)
            task.native_compression_pending = false;
        if (outcome.reclaimed_bytes)
            runtime_reaper.request_purge(outcome.reclaimed_bytes);
    };
    std::optional<std::pair<XnuThreadId, std::uint64_t>> active_thread_accounting;
    const XnuScheduler::PendingThreadTicksQuery pending_thread_ticks =
        [&pending_kernel_entries, &active_thread_accounting, &scheduler](XnuThreadId thread) {
            if (active_thread_accounting && active_thread_accounting->first == thread)
                return active_thread_accounting->second;
            for (const auto& entry : pending_kernel_entries) {
                if (entry.scheduled.thread == thread &&
                    (!entry.scheduled.native_token ||
                        scheduler.native_slice_pending(entry.scheduled)))
                    return entry.execution.result.ticks_consumed;
            }
            return std::uint64_t { 0 };
        };
    NativeProcessRuntime::BootState native_boot;
    const auto prepare_execution = [&](Runtime* child_runtime, std::uint64_t image_epoch,
                                       std::uint32_t slot, bool transition_destination, bool start_suspended,
                                       bool background) {
        const auto initial_thread = XnuThreadId { child_runtime->kernel->process().pid, slot };
        // SIGCONT can arrive while the worker probes the image.
        // Give native preparation its own independent suspension.
        const bool needs_hold = native_a32 || !start_suspended;
        const auto held_for_prepare =
            !needs_hold ||
            scheduler.suspend_thread(
                initial_thread, XnuThreadSuspension::Preparation);
        if (held_for_prepare) {
            child_runtime->execution_prepare_task = host_resources.submit(
                background ? HostWorkKind::Maintenance : HostWorkKind::ForegroundPrepare, std::nullopt,
                [=] {
#if defined(__ANDROID__)
                    if (native_a32)
                        prefer_android_helper_cores();
#endif
                    try {
                        child_runtime->cpus->prepare_primary_execution_resource(
                            [child_runtime, image_epoch] {
                                return child_runtime->work_epoch.stop_requested(image_epoch);
                            });
                    } catch (...) {
                        // First execution retries cold runner/JIT setup.
                    }
                }, {}, host_completion_wake);
        }
        if (child_runtime->execution_prepare_task) {
            child_runtime->preparation_thread = slot;
            preparing_runtimes.push_back(child_runtime);
            child_runtime->resume_after_execution_prepare = needs_hold;
            child_runtime->set_image_activation_pending(
                transition_destination && !start_suspended);
        } else if (held_for_prepare && needs_hold) {
            static_cast<void>(
                scheduler.resume_thread(
                    initial_thread, XnuThreadSuspension::Preparation));
        }
    };

    NativeResidencyPolicy::RecentApplications recent_apps;
    constexpr auto launch_lease = std::chrono::milliseconds { 1500 };
    struct NativeLaunch {
        std::uint32_t pid;
        std::chrono::steady_clock::time_point until;
        bool ui_destination;
    };
    // Store PIDs because a runtime may retire between control turns.
    std::vector<NativeLaunch> native_launches;
    std::vector<std::uint32_t> launching_ui_pids;
    const auto app_type = [](DarwinProcessType type) {
        return type == DarwinProcessType::App || type == DarwinProcessType::TalApp;
    };
    const auto begin_native_launch = [&](Runtime& vm, std::string_view path,
                                         bool transition, bool background_launch) {
        if (!native_a32)
            return false;
        const auto& task = vm.kernel->process();
        const auto& policy = *task.execution_policy;
        const auto now = std::chrono::steady_clock::now();
        const bool foreground = !background_launch &&
            KernelSharedState::foreground_spawn_policy(policy);
        // The proxy and the new app can both run before the scene binds a
        // destination. Keep the launch lease across dyld's first guest turn.
        const bool application = foreground && is_application_executable_path(path);
        const bool destination = foreground && (transition || app_type(policy.type()) ||
            (task.parent_pid == 1 && application && vm.kernel->hid_event_queue().matches_launch_gesture(task.pid)));
        const bool proxy = !background_launch && (path == "xpcproxy" || path.ends_with("/xpcproxy"));
        const auto role = policy.role();
        const bool extension = foreground && (path.find(".appex/") != std::string_view::npos ||
            role == DarwinProcessRole::Ui || role == DarwinProcessRole::NonFocalUi);
        std::erase_if(native_launches, [&](const auto& item) { return item.pid == task.pid; });
        vm.spawn_boost_until.reset();
        // A neutral child may acquire an IPC dependency after spawn. Its
        // eligibility still expires relative to image installation.
        native_launches.push_back({ task.pid, now + launch_lease, destination || application });
        if (destination || extension || application || proxy)
            vm.spawn_boost_until = now + launch_lease;
        return destination || extension;
    };

    std::function<void(Runtime&)> configure_runtime;
    const auto refresh_dispatch_task = [&](Runtime& vm) {
        vm.static_peer_rank = static_peer_rank(vm);
        if (native_a32)
            native_process_runtime.cache_task(vm);
    };
    configure_runtime = [&](Runtime& runtime) {
        auto* runtime_ptr = &runtime;
        refresh_dispatch_task(runtime);
        runtime.memory->set_file_pager(file_pager);
        runtime.kernel->set_process_image_preparer(process_image_preparer);
        runtime.kernel->set_host_network_policy(network_policy);
        runtime.kernel->set_native_thread_execution(native_a32);
        if (async_execution)
            runtime.kernel->set_device_quiesce_handler(quiesce_vm);
        if (poll_dirty)
            runtime.kernel->attach_event_poll_signal(poll_dirty);
        runtime.kernel->enable_graphics_fast_paths();
        if (session_catalog) {
            runtime.kernel->set_mapped_executable_handler(
                [runtime_ptr, &session_catalog, &catalog_mapped_executable_ranges,
                    &catalog_mapped_entry_hints,
                    &catalog_mapped_entry_hints_by_phase](
                    const std::filesystem::path& path,
                    std::uint32_t mapping_address, std::uint32_t mapping_size,
                    std::uint64_t file_offset) {
                    if (session_catalog->index() == nullptr)
                        return;
                    auto entry_points =
                        session_catalog->index()->fixed_mapping_entry_points(
                            path, mapping_address, mapping_size, file_offset);
                    if (entry_points.empty())
                        return;
                    ++catalog_mapped_executable_ranges;
                    catalog_mapped_entry_hints += entry_points.size();
                    catalog_mapped_entry_hints_by_phase[static_cast<std::size_t>(
                        runtime_ptr->precompile_phase)] += entry_points.size();
                });
        }
        // Children install the session topology at construction, reusing
        // resident commpage bytes only when the address space was cloned.
        if (&runtime == initial_runtime && !runtime.kernel->set_virtual_processor_count(guest_processor_count)) {
            throw std::runtime_error { "invalid virtual processor topology" };
        }
        const auto configure_cpu = [&, runtime_ptr](std::size_t index) {
            auto& cpu = runtime.cpus->cpu(index);
            if (native_a32 || async_execution) {
                cpu.set_svc_handler(
                    [runtime_ptr, &host, &lanes, &runtime_index, &active_thread_accounting, native_a32](
                        Cpu& source, std::uint32_t immediate) {
                        if (!native_a32) {
                            active_thread_accounting = std::pair {
                                XnuThreadId { runtime_ptr->kernel->process().pid,
                                    static_cast<std::uint32_t>(source.processor_id()) },
                                source.active_ticks_consumed() };
                        }
                        runtime_ptr->kernel->dispatch(source, immediate);
                        if (!native_a32)
                            active_thread_accounting.reset();
                        lanes.finish_suspend_quiesces(runtime_index);
                        if (native_a32)
                            lanes.recheck_direct_mappings();
                        if (runtime_ptr->task_suspended || host.stop_requested() || lanes.refill_due())
                            source.request_host_checkpoint();
                    });
            } else {
                runtime.kernel->attach(cpu);
            }
            cpu.set_svc_dispatch_mode(native_a32 || guest_processor_count > 1
                                          ? SvcDispatchMode::Deferred
                                          : SvcDispatchMode::Immediate);
            cpu.set_debug_breakpoints_enabled(gdb_enabled);
            if (watch_address) {
                cpu.set_memory_write_watchpoint(*watch_address,
                    [&, runtime_ptr](Cpu& source, std::uint32_t address,
                        std::size_t size, std::uint64_t value) {
                        const std::scoped_lock lock { watchpoint_mutex };
                        if (watchpoint_trace_count >= maximum_watchpoint_traces)
                            return;
                        ++watchpoint_trace_count;
                        std::ostringstream message;
                        message << "[watch] pid="
                                << runtime_ptr->kernel->process().pid
                                << " cpu=" << source.processor_id() << " pc=0x"
                                << std::hex << source.registers()[15]
                                << " address=0x" << address << " size=0x"
                                << size << " value=0x" << value;
                        for (std::size_t register_index = 0; register_index < 4;
                            ++register_index) {
                            message << " r" << std::dec << register_index
                                    << "=0x" << std::hex
                                    << source.registers()[register_index];
                        }
                        message << " sp=0x" << source.registers()[13]
                                << " lr=0x" << source.registers()[14];
                        output.line(message.str());
                    });
            }
        };
        for (std::size_t index = 0; index < runtime.cpus->size(); ++index) {
            configure_cpu(index);
        }
        runtime.kernel->set_thread_create_handler(
            [runtime_ptr, &scheduler, configure_cpu](
                const std::array<std::uint32_t, 16>& registers,
                std::uint32_t cpsr) -> std::optional<std::size_t> {
                const auto allocate_slot =
                    [&](std::size_t index) -> std::optional<std::size_t> {
                    if (runtime_ptr->allocated[index])
                        return std::nullopt;
                    auto& child = runtime_ptr->cpus->cpu(index);
                    child.reset();
                    child.registers() = registers;
                    child.set_cpsr(cpsr);
                    runtime_ptr->allocated[index] = true;
                    const auto registered = scheduler.register_thread(
                        XnuThreadId { runtime_ptr->kernel->process().pid,
                            static_cast<std::uint32_t>(index) },
                        runtime_ptr->kernel->process().thread_base_priority);
                    if (!registered) {
                        runtime_ptr->allocated[index] = false;
                        return std::nullopt;
                    }
                    if (runtime_ptr->kernel->process().execution_policy->type() ==
                        DarwinProcessType::LegacyAppleDaemon)
                        static_cast<void>(scheduler.set_legacy_daemon_background(
                            { runtime_ptr->kernel->process().pid,
                                static_cast<std::uint32_t>(index) },
                            runtime_ptr->kernel->process().thread_base_priority, true));
                    return index;
                };
                for (std::size_t index = 1; index < runtime_ptr->cpus->size();
                    ++index) {
                    if (runtime_ptr->allocated[index])
                        continue;
                    return allocate_slot(index);
                }
                const auto added = runtime_ptr->cpus->add_cpu();
                if (!added)
                    return std::nullopt;
                runtime_ptr->allocated.push_back(false);
                configure_cpu(*added);
                return allocate_slot(*added);
            });
        runtime.kernel->set_thread_terminate_handler(
            [runtime_ptr, &scheduler, &guest_execution_policy,
                &guest_parallelism_policy, &pending_thread_ticks,
                &native_process_runtime, &quiesce_vm, native_a32](
                std::uint32_t pid, std::size_t processor) {
                if (pid != runtime_ptr->kernel->process().pid ||
                    processor >= runtime_ptr->allocated.size() ||
                    !runtime_ptr->allocated[processor])
                    return false;
                // Join before retiring the reservation or exposing Cpu::reset to reuse.
                quiesce_vm(pid);
                if (!scheduler.remove_thread(XnuThreadId {
                        pid, static_cast<std::uint32_t>(processor) },
                        pending_thread_ticks(XnuThreadId { pid,
                            static_cast<std::uint32_t>(processor) }))) {
                    return false;
                }
                runtime_ptr->kernel->clear_thread_io_policy(processor);
                runtime_ptr->kernel->retire_thread_continuations(processor);
                runtime_ptr->frame_continuation.retire(processor);
                guest_execution_policy.forget(
                    XnuThreadId { pid, static_cast<std::uint32_t>(processor) });
                guest_parallelism_policy.forget(
                    XnuThreadId { pid, static_cast<std::uint32_t>(processor) });
                if (native_a32)
                    native_process_runtime.forget_thread(
                        { pid, static_cast<std::uint32_t>(processor) });
                runtime_ptr->native_compute_credits[processor] = Runtime::initial_compute_credit;
                runtime_ptr->empty_cooperations[processor] = 0;
                runtime_ptr->allocated[processor] = false;
                return true;
            });
        runtime.kernel->set_thread_state_query(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t slot,
                std::uint32_t flavor, std::span<std::uint32_t> state) {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() || !target->allocated[slot])
                    return false;
                return darwin::arm_thread::read_state(
                    target->cpus->cpu(slot), flavor, state);
            });
        runtime.kernel->set_thread_state_update_handler(
            [&quiesce_vm, &runtime_index, &scheduler, &pending_kernel_entries, native_a32](
                std::uint32_t pid, std::uint32_t slot,
                std::uint32_t flavor, std::span<const std::uint32_t> state) {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() || !target->allocated[slot])
                    return false;
                if (!darwin::arm_thread::write_state(
                        target->cpus->cpu(slot), flavor, state))
                    return false;
                if (flavor != darwin::arm_thread::general_state_flavor)
                    return true;
                if (!native_a32) {
                    supersede_jit_boundaries(pending_kernel_entries, target, slot, scheduler);
                    return true;
                }
                for (auto& entry : pending_kernel_entries) {
                    if (entry.runtime != target || entry.thread_index != slot ||
                        !scheduler.native_slice_pending(entry.scheduled))
                        continue;
                    auto& result = entry.execution.result;
                    if (result.svc || result.fault || result.architectural_exception) {
                        const auto assisted = result.low_address_assisted_instructions;
                        result = {};
                        result.host_yielded = true;
                        result.low_address_assisted_instructions = assisted;
                    }
                    break;
                }
                return true;
            });
        runtime.kernel->set_thread_pointer_update_handler(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t slot,
                std::optional<std::uint32_t> cthread_self) {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() ||
                    !target->allocated[slot]) {
                    return false;
                }
                target->cpus->cpu(slot).set_cthread_self(cthread_self);
                return true;
            });
        runtime.kernel->set_thread_abort_handler(
            [&quiesce_vm, &runtime_index, &scheduler, &pending_kernel_entries](
                std::uint32_t pid, std::uint32_t slot, bool safely) {
                quiesce_vm(pid);
                auto* target = runtime_index.find(pid);
                if (!target || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() || !target->allocated[slot])
                    return false;
                const auto entry_pending = std::any_of(
                    pending_kernel_entries.begin(), pending_kernel_entries.end(),
                    [target, slot, &scheduler](const auto& entry) {
                        return entry.runtime == target && entry.thread_index == slot &&
                               (!entry.scheduled.native_token ||
                                   scheduler.native_slice_pending(entry.scheduled)) &&
                               entry.deferred_svc && entry.execution.result.svc;
                    });
                if (target->kernel->abort_thread(
                        target->cpus->cpu(slot), safely, entry_pending))
                    static_cast<void>(scheduler.wake_thread({ pid, slot }));
                return true;
            });
        runtime.kernel->set_thread_runnable_handler(
            [&scheduler, &quiesce_vm](std::uint32_t pid, std::uint32_t slot, bool runnable) {
                if (!runnable)
                    quiesce_vm(pid);
                const XnuThreadId thread { pid, slot };
                return runnable ? scheduler.resume_thread(thread)
                                : scheduler.suspend_thread(thread);
            });
        runtime.kernel->set_process_runnable_handler(
            [&scheduler, &runtime_index, &lanes](
                std::uint32_t pid, bool runnable) {
                if (auto* target = runtime_index.find(pid)) {
                    if (!runnable)
                        lanes.interrupt_for_suspend(pid);
                    target->task_suspended = !runnable;
                    target->kernel->invalidate_event_poll();
                }
                if (runnable)
                    static_cast<void>(scheduler.resume_process(pid));
                else
                    static_cast<void>(scheduler.suspend_process(pid));
            });
        runtime.kernel->set_thread_wake_handler(
            [&scheduler](std::uint32_t pid, std::uint32_t slot) {
                return scheduler.wake_thread({ pid, slot });
            });
        runtime.kernel->set_process_sockets_shutdown_handler(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t level) {
                quiesce_vm(pid);
                if (auto* target = runtime_index.find(pid))
                    target->kernel->shutdown_peer_sockets(level);
            });
        runtime.kernel->set_thread_scheduling_state_query(
            [&scheduler](std::uint32_t pid,
                std::uint32_t slot) -> std::optional<XnuThreadState> {
                const auto* info = scheduler.find_info(XnuThreadId { pid, slot });
                return info ? std::optional { info->state } : std::nullopt;
            });
        runtime.kernel->set_task_statistics_query(
            [&scheduler, &pending_thread_ticks](std::uint32_t pid, bool include_live) {
                return scheduler.task_statistics(pid, include_live, pending_thread_ticks);
            });
        runtime.kernel->set_thread_statistics_query(
            [&runtime_index, &scheduler, &pending_thread_ticks](
                std::uint32_t pid, std::uint32_t slot) {
                const XnuThreadId thread { pid, slot };
                auto result = scheduler.statistics(thread, pending_thread_ticks(thread));
                if (result) {
                    if (auto* target = runtime_index.find(pid))
                        result->uninterruptible =
                            target->kernel->thread_wait_uninterruptible(slot);
                }
                return result;
            });
        runtime.kernel->set_mach_message_wake_handler(
            [&runtime_index, &scheduler](
                std::uint32_t pid, std::uint32_t object) {
                auto* receiver = runtime_index.find(pid);
                if (receiver == nullptr)
                    return XnuThreadWakeResult { };
                const auto processor =
                    receiver->kernel->pending_mach_receiver_processor(object);
                if (!processor)
                    return XnuThreadWakeResult { };
                return scheduler.wake_thread(XnuThreadId {
                    pid, static_cast<std::uint32_t>(*processor) });
            });
        const auto create_child_runtime =
            [&, runtime_ptr](Cpu& parent_cpu,
                CompatibilityKernel::ProcessInheritance inheritance)
            -> std::optional<std::uint32_t> {
            const auto child_pid = next_pid++;
            auto child = std::make_unique<Runtime>();
            // Both image installation paths size the replacement before translation.
            child->jit_cache_class = JitCodeCacheClass::Background;
            if (!native_a32 && runtime_ptr == initial_runtime && interaction_throttle_active)
                child->spawn_boost_until = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds { 400 };
            if (!native_a32) {
                child->jit_cache_reservation = jit_code_cache_governor.reserve(
                    guest_processor_count, child->jit_cache_class);
                if (!child->jit_cache_reservation)
                    return std::nullopt;
            }
            if (inheritance ==
                CompatibilityKernel::ProcessInheritance::SpawnExec) {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessFreshMemory
                };
                child->memory = std::make_unique<AddressSpace>();
                child->memory->set_parallel_access(native_a32 || guest_processor_count > 1);
                child->fresh_spawn_address_space = true;
            } else {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessCloneMemory
                };
                child->memory = runtime_ptr->memory->clone();
                if (!child->memory)
                    return std::nullopt;
                debug_target.prepare_fork_child(
                    runtime_ptr->kernel->process().pid, *child->memory);
            }
            {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessCreateCpu
                };
                child->cpus = std::make_unique<CpuCluster>(
                    initial_guest_thread_slots, maximum_guest_threads,
                    *child->memory, guest_processor_count, *cpu_model,
                    shared_exclusive_monitor, allocate_shared_monitor_slots(),
                    jit_artifacts, shared_exclusive_address_resolver,
                    precompile_lanes, options.jit_compilation_mode);
                configure_runtime_executor(*child);
            }
            {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessCreateKernel
                };
                child->kernel = std::make_unique<CompatibilityKernel>(
                    *child->memory, *runtime_ptr->kernel, activation_override, lockdown_capabilities,
                    inheritance == CompatibilityKernel::ProcessInheritance::SpawnExec
                        ? CompatibilityKernel::ChildTopology::Fresh
                        : CompatibilityKernel::ChildTopology::Inherit);
            }
            if (inheritance ==
                CompatibilityKernel::ProcessInheritance::SpawnExec) {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessInheritSpawnKernel
                };
                child->kernel->inherit_process_state(
                    *runtime_ptr->kernel, child_pid, inheritance,
                    parent_cpu.processor_id());
            } else {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessInheritKernel
                };
                child->kernel->inherit_process_state(
                    *runtime_ptr->kernel, child_pid, inheritance,
                    parent_cpu.processor_id());
            }
            child->cpus->set_process_id(child_pid);
            child->allocated.assign(initial_guest_thread_slots, false);
            {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessConfigureRuntime
                };
                configure_runtime(*child);
            }
            if (inheritance == CompatibilityKernel::ProcessInheritance::Fork) {
                auto& child_cpu = child->cpus->cpu(0);
                child_cpu.restore_thread_state(parent_cpu.capture_thread_state());
                child_cpu.registers()[0] = 0;
                child_cpu.set_cpsr(child_cpu.cpsr() & ~(1U << 29U));
            }
            child->allocated[0] = true;
            static_cast<void>(
                scheduler.register_thread(XnuThreadId { child_pid, 0 },
                    child->kernel->process().thread_base_priority));
            if (native_thread_qos && inheritance == CompatibilityKernel::ProcessInheritance::Fork) {
                scheduler.set_task_qos_policy(child_pid,
                    child->kernel->process().execution_policy->qos_policy());
                const auto* parent = scheduler.find_info({ runtime_ptr->kernel->process().pid,
                    static_cast<std::uint32_t>(parent_cpu.processor_id()) });
                if (parent)
                    static_cast<void>(scheduler.set_requested_qos(
                        { child_pid, 0 }, parent->requested_qos));
            }
            if (inheritance == CompatibilityKernel::ProcessInheritance::Fork &&
                child->kernel->process().execution_policy->type() ==
                    DarwinProcessType::LegacyAppleDaemon)
                static_cast<void>(scheduler.set_legacy_daemon_background(
                    { child_pid, 0 }, child->kernel->process().thread_base_priority, true));
            observe_runtime_jit_memory_counted(*child);
            runtime_index.insert(*child);
            runtimes.push_back(std::move(child));
            sibling_list_changed = true;
            jit_classes_dirty = true;
            if (native_a32)
                parent_cpu.request_host_checkpoint();
            return child_pid;
        };
        runtime.kernel->set_fork_handler(
            [create_child_runtime](Cpu& parent_cpu) {
                return create_child_runtime(
                    parent_cpu, CompatibilityKernel::ProcessInheritance::Fork);
            });
        runtime.kernel->set_spawn_create_handler([create_child_runtime](Cpu& source) {
            return create_child_runtime(
                source, CompatibilityKernel::ProcessInheritance::SpawnExec);
        });
        runtime.kernel->set_exec_handler(
            [runtime_ptr](Cpu& source, PreparedProcessImage image,
                std::vector<std::string> environment) {
                runtime_ptr->pending_exec = PendingExec {
                    source.processor_id(), std::move(image),
                    std::move(environment), std::chrono::steady_clock::now() };
                return true;
            });
        runtime.kernel->set_spawn_exec_handler([&](std::uint32_t child_pid,
            PreparedProcessImage image, std::vector<std::string> environment,
            bool start_suspended,
            const CompatibilityKernel::SpawnAttributes& spawn_attributes) {
            auto* child_runtime = runtime_index.find(child_pid);
            if (child_runtime == nullptr)
                return false;
            if (!child_runtime->fresh_spawn_address_space)
                quiesce_vm(child_pid);
            const auto path = std::move(image.requested_path);

            const auto foreground = initial_runtime->kernel->foreground_activity();
            const bool transition_destination =
                foreground.transitioning && foreground.process == child_pid;
            const auto interactive_activation =
                transition_destination || start_suspended;

            const auto image_epoch =
                child_runtime->begin_image_transition(host_resources);
            if (!child_runtime->fresh_spawn_address_space)
                std::erase(preparing_runtimes, child_runtime);
            jit_classes_dirty = true;
            try {
                if (catalog_maintenance)
                    catalog_maintenance->poll(*initial_runtime->kernel, true);
                debug_target.notify_exec(child_pid);
                if (!child_runtime->fresh_spawn_address_space) {
                    PerformanceLatencyScope latency {
                        PerfLatencyKind::SpawnMemoryClear
                    };
                    runtime_reaper.retire_exec_image(*child_runtime->memory);
                }
                LoadedProcess loaded;
                {
                    PerformanceLatencyScope latency {
                        PerfLatencyKind::SpawnImageLoad
                    };
                    ProcessLoader child_loader { rootfs, *child_runtime->memory,
                        guest_architecture, session_catalog ? session_catalog->index() : nullptr,
                        darwin_version, pie_floor };
                    loaded =
                        child_loader.load(std::move(image), environment);
                }
                if (native_a32)
                    child_runtime->memory->set_native_image_probe_address(loaded.main_header);
                {
                    PerformanceLatencyScope latency {
                        PerfLatencyKind::SpawnResetRuntime
                    };
                    child_runtime->kernel->set_process_arguments(
                        loaded.arguments, environment);
                    child_runtime->kernel->set_process_image(
                        path, loaded.executable.code_signature_entitlements(),
                        &loaded.dynamic_linker, &loaded.executable);
                    observe_ui_image(child_pid, loaded.executable_path);
                    child_runtime->kernel->prepare_exec(0);
                    child_runtime->kernel->apply_spawn_attributes(
                        spawn_attributes);
                    if (native_thread_qos) {
                        const auto& policy = *child_runtime->kernel->process().execution_policy;
                        scheduler.set_task_qos_policy(child_pid, policy.qos_policy());
                        static_cast<void>(scheduler.set_requested_qos(
                            { child_pid, 0 }, policy.main_thread_qos()));
                    } else if (child_runtime->kernel->process().execution_policy->type() ==
                        DarwinProcessType::LegacyAppleDaemon) {
                        static_cast<void>(scheduler.set_legacy_daemon_background(
                            { child_pid, 0 }, child_runtime->kernel->process().thread_base_priority,
                            true));
                    }
                    auto& child_cpu = child_runtime->cpus->cpu(0);
                    child_cpu.reset();
                    child_cpu.registers()[13] = loaded.stack_pointer;
                    child_cpu.registers()[15] = loaded.entry_point;
                    child_cpu.set_cpsr(0x10);
                    // Install the new image's frozen prediction only after the
                    // old native cache has been cleared. Otherwise the clear
                    // immediately restarts the same complete plan.
                    if (!native_a32 || !child_runtime->fresh_spawn_address_space) {
                        apply_jit_runtime_class(*child_runtime, JitClassTransition::FreshImage,
                            transition_destination ||
                                initial_runtime->kernel->active_client_process_id() == child_pid,
                            std::chrono::steady_clock::now());
                        assign_jit_process_profile(*child_runtime, loaded,
                            precompile_phase_for_lifecycle(interactive_activation));
                    }
                    refresh_dispatch_task(*child_runtime);
                    child_runtime->kernel->install_loaded_image_hle(
                        child_cpu, std::make_shared<MachOImage>(std::move(loaded.executable)));
                    child_runtime->kernel->install_loaded_image_hle(
                        child_cpu, std::make_shared<MachOImage>(std::move(loaded.dynamic_linker)));
                    precompile_startup_profile(
                        *child_runtime, loaded.executable_path);
                    observe_runtime_jit_memory_counted(*child_runtime);
                }
                child_runtime->activate_image_epoch(image_epoch);
                const bool fresh_spawn = child_runtime->fresh_spawn_address_space;
                child_runtime->fresh_spawn_address_space = false;
                const bool prepare_launch = begin_native_launch(*child_runtime, loaded.executable_path,
                    transition_destination, std::ranges::find(loaded.arguments, "--suspended") != loaded.arguments.end());
                // Overlap cold runner acquisition and image probing with an
                // already busy boot wave. Leave at least half the helpers for
                // page-ins and image reads, and never park a lone ready child.
                const bool prepare_boot = native_a32 && fresh_spawn && !native_boot.ui_ready &&
                    !interactive_activation && !prepare_launch && lanes.outstanding() &&
                    scheduler.runnable_count() > std::max<std::size_t>(1, lanes.available_fast()) &&
                    preparing_runtimes.size() < host_resource_budget.worker_count / 2;
                if (interactive_activation || prepare_launch || native_boot.ui_ready || prepare_boot)
                    prepare_execution(child_runtime, image_epoch, 0, transition_destination, start_suspended,
                        prepare_boot || (native_boot.ui_ready && !prepare_launch && !transition_destination));
                if (start_suspended) {
                    // POSIX_SPAWN_START_SUSPENDED is a process stop (SSTOP
                    // in XNU), not a wait for an I/O event. SIGCONT must be
                    // able to release it while preserving other holds.
                    static_cast<void>(child_runtime->kernel->deliver_signal(
                        darwin::signal::stop));
                }
            } catch (const std::exception& error) {
                output.line("[process] spawn exec failed pid=" +
                            std::to_string(child_pid) + " path=" + path +
                            " error=" + error.what());
                child_runtime->kernel->exit_process(127);
                scheduler.remove_process(child_pid);
                guest_execution_policy.forget_process(child_pid);
                guest_parallelism_policy.forget_process(child_pid);
                std::fill(child_runtime->allocated.begin(),
                    child_runtime->allocated.end(), false);
                return false;
            }
            return true;
        });
        runtime.kernel->set_scheduler_runnable_query(
            [&scheduler, runtime_ptr](std::size_t thread_slot) {
                return scheduler.should_yield(
                    XnuThreadId { runtime_ptr->kernel->process().pid,
                        static_cast<std::uint32_t>(thread_slot) });
            });
        runtime.kernel->set_child_status_handler(
            [&quiesce_vm, &runtime_index, poll_dirty](std::uint32_t parent_pid,
                const CompatibilityKernel::ChildStatus& status) {
                quiesce_vm(parent_pid);
                if (poll_dirty && status.kind == CompatibilityKernel::ChildStatus::Kind::Exit)
                    poll_dirty->exits_pending.store(true, std::memory_order_release);
                if (auto* parent = runtime_index.find(parent_pid);
                    parent && !parent->kernel->process().exited)
                    parent->kernel->notify_child_status(status);
            });
        runtime.kernel->set_signal_delivery_handler(
            [&quiesce_vm, &runtime_index, &scheduler, &guest_execution_policy,
                &guest_parallelism_policy, runtime_ptr](
                std::uint32_t target_pid, std::uint32_t signal) {
                quiesce_vm(target_pid);
                auto* target = runtime_index.find(target_pid);
                if (target == nullptr)
                    return darwin::error::no_such_process;
                const auto error = target->kernel->deliver_signal(signal,
                    runtime_ptr->kernel->process().pid,
                    runtime_ptr->kernel->process().uid);
                if (error == 0 && target->kernel->process().exited) {
                    scheduler.remove_process(target_pid);
                    guest_execution_policy.forget_process(target_pid);
                    guest_parallelism_policy.forget_process(target_pid);
                }
                return error;
            });
        runtime.kernel->set_task_memory_statistics_query(
            [&runtime_index](std::uint32_t pid) -> std::optional<TaskMemoryStatistics> {
                const auto* target = runtime_index.find(pid);
                if (!target)
                    return std::nullopt;
                const auto resident = target->memory->resident_page_statistics();
                return TaskMemoryStatistics {
                    static_cast<std::uint64_t>(target->memory->mapped_page_count()) * AddressSpace::page_size,
                    static_cast<std::uint64_t>(resident.current) * AddressSpace::page_size,
                    static_cast<std::uint64_t>(resident.maximum) * AddressSpace::page_size };
            });
        runtime.kernel->set_task_memory_region_query(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t address)
                -> std::optional<AddressSpace::MappingRegion> {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr)
                    return std::nullopt;
                return target->memory->mapping_region_at_or_after(address);
            });
        runtime.kernel->set_task_memory_share_query(
            [&quiesce_vm, &runtime_index](
                std::uint32_t pid, std::uint32_t address, std::uint32_t size)
                -> std::optional<CompatibilityKernel::SharedTaskMemoryRange> {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr)
                    return std::nullopt;
                return target->memory->share_mapping(address, size);
            });
        if (!disable_scheduler_preemption)
            runtime.kernel->set_scheduler_preemption_query(
                [runtime_ptr, &scheduler](
                    std::size_t processor) {
                    const XnuThreadId thread { runtime_ptr->kernel->process().pid,
                        static_cast<std::uint32_t>(processor) };
                    return scheduler.running_preemption(thread).value_or(XnuPreemption::None) !=
                        XnuPreemption::None;
                });
        runtime.kernel->set_task_priority_handler(
            [runtime_ptr, &scheduler](std::int32_t priority) {
                for (std::size_t processor = 0;
                    processor < runtime_ptr->allocated.size(); ++processor) {
                    if (!runtime_ptr->allocated[processor])
                        continue;
                    static_cast<void>(scheduler.set_task_priority(
                        XnuThreadId { runtime_ptr->kernel->process().pid,
                            static_cast<std::uint32_t>(processor) },
                        priority));
                }
            });
        runtime.kernel->set_legacy_thread_policy_handler(
            [&runtime_index, &scheduler](std::uint32_t pid, std::uint32_t processor,
                std::uint32_t policy, std::int32_t priority) {
                const auto* target = runtime_index.find(pid);
                return target && scheduler.set_legacy_policy(
                    XnuThreadId { pid, processor },
                    policy == darwin::mach::thread_policy::legacy_timeshare_policy,
                    target->kernel->process().thread_base_priority, priority);
            });
        runtime.kernel->set_thread_qos_override_handler(
            [runtime_ptr, &scheduler](std::size_t processor,
                std::optional<std::int32_t> priority) {
                return scheduler.set_qos_override_priority(
                    XnuThreadId { runtime_ptr->kernel->process().pid,
                        static_cast<std::uint32_t>(processor) }, priority);
            });
        runtime.kernel->set_thread_user_promotion_handler(
            [runtime_ptr, &scheduler](std::size_t owner, std::size_t donor,
                XnuUserPromotionToken& token, XnuUserPromotionAction action) {
                const auto pid = runtime_ptr->kernel->process().pid;
                const XnuThreadId target { pid, static_cast<std::uint32_t>(owner) };
                return action == XnuUserPromotionAction::Drop
                    ? scheduler.drop_user_thread_promotion(target)
                    : scheduler.promote_user_thread(target,
                        { pid, static_cast<std::uint32_t>(donor) }, token,
                        action == XnuUserPromotionAction::Add);
            });
        runtime.kernel->set_legacy_daemon_thread_policy_handler(
            [runtime_ptr, &scheduler](std::size_t processor,
                CompatibilityKernel::LegacyDaemonThreadAction action,
                std::int32_t importance) {
                const auto& task = runtime_ptr->kernel->process();
                if (task.execution_policy->type() != DarwinProcessType::LegacyAppleDaemon)
                    return false;
                const XnuThreadId thread { task.pid,
                    static_cast<std::uint32_t>(processor) };
                if (action == CompatibilityKernel::LegacyDaemonThreadAction::SaveImportance)
                    return scheduler.save_legacy_daemon_importance(thread, importance);
                return scheduler.set_legacy_daemon_background(thread,
                    task.thread_base_priority,
                    action == CompatibilityKernel::LegacyDaemonThreadAction::Background);
            });
        runtime.kernel->set_thread_policy_handler(
            [runtime_ptr, &runtime_index, &scheduler, &lanes, &direct_policy_thread,
                &direct_policy_changed, guest_ticks_per_second, timeshare_version = darwin_version](std::uint32_t pid,
                std::uint32_t processor, std::uint32_t flavor,
                std::span<const std::uint32_t> policy) {
                using namespace darwin::mach::thread_policy;
                const auto* target = runtime_index.find(pid);
                if (!target)
                    return false;
                const XnuThreadId thread { pid, processor };
                if (thread == direct_policy_thread)
                    direct_policy_changed.store(true, std::memory_order_release);
                lanes.invalidate_policy(*target);
                if (flavor == qos_policy && policy.size() >= qos_policy_word_count) {
                    scheduler.set_task_qos_policy(pid,
                        target->kernel->process().execution_policy->qos_policy());
                    return scheduler.set_requested_qos(thread, {
                        static_cast<XnuQosTier>(policy[0]),
                        std::bit_cast<std::int32_t>(policy[1]) });
                }
                if (flavor == extended_policy) {
                    const auto timeshare =
                        policy.empty() ||
                        ((timeshare_version >= DarwinGeneration::Ios7)
                                ? policy[0] == 1U
                                : policy[0] != 0U);
                    return scheduler.set_requested_qos(thread, { }) &&
                        scheduler.set_timeshare(thread, timeshare);
                }
                if (flavor == time_constraint_policy &&
                    policy.size() >= time_constraint_policy_word_count) {
                    scheduler.set_realtime_clock_ticks(duration_to_guest_ticks(
                        runtime_ptr->kernel->current_absolute_time(),
                        absolute_time_units_per_second, guest_ticks_per_second));
                    const auto applied = scheduler.set_realtime_policy(thread, {
                        policy[realtime_period_index],
                        policy[realtime_computation_index],
                        policy[realtime_constraint_index],
                        policy[realtime_preemptible_index] });
                    return applied && scheduler.set_requested_qos(thread, { });
                }
                if (flavor == precedence_policy &&
                    policy.size() >= precedence_policy_word_count) {
                    return scheduler.set_precedence(thread,
                        target->kernel->process().thread_base_priority,
                        std::bit_cast<std::int32_t>(policy[precedence_importance_index]));
                }
                return false;
            });
    };
    initial_runtime->kernel->set_file_mapping_preparer(file_mapping_preparer);
    // Completion callbacks capture the counter selected by gate attachment.
    configure_runtime(*initial_runtime);
    initial_runtime->kernel->set_host_file_completion_wake(
        host_completion_wake, reliable_completion_wake);

    if (host.stop_requested())
        return;
    auto& initial_cpu = initial_runtime->cpus->cpu(0);
    initial_runtime->allocated[0] = true;
    static_cast<void>(scheduler.register_thread(
        XnuThreadId { initial_runtime->kernel->process().pid, 0 },
        initial_runtime->kernel->process().thread_base_priority));
    if (native_thread_qos) {
        scheduler.set_task_qos_policy(initial_runtime->kernel->process().pid,
            initial_runtime->kernel->process().execution_policy->qos_policy());
        static_cast<void>(scheduler.set_requested_qos(
            { initial_runtime->kernel->process().pid, 0 }, { XnuQosTier::UserInitiated }));
    }
    initial_cpu.registers()[13] = process.stack_pointer;
    initial_cpu.registers()[15] = process.entry_point;
    initial_cpu.set_cpsr(0x10);

    {
        std::ostringstream message;
        message << "[loader] main=0x" << std::hex << process.main_header
                << " dyld_entry=0x" << process.entry_point << " sp=0x"
                << process.stack_pointer << std::dec
                << " processors=" << guest_processor_count
                << " network=" << host_network_policy_name(network_policy)
                << '\n';
        output.write(message.str());
    }
    std::uint64_t remaining_ticks = ticks;
    std::uint64_t consumed_ticks = 0;
    std::uint32_t stopped_pid = 1;
    std::size_t stopped_cpu = 0;
    CpuRunResult stopped_result { };
    bool hard_stop = false;
    std::unique_ptr<GdbRemoteServer> gdb_server;
    std::optional<GdbResumeRequest> debug_request;
    if (gdb_enabled) {
        if (options.gdb_socket)
            gdb_server = std::make_unique<GdbRemoteServer>(
                *options.gdb_socket, output, debug_stop_requested);
        else
            gdb_server = std::make_unique<GdbRemoteServer>(
                *gdb_port, output, debug_stop_requested);
        if (!gdb_server->listen_and_accept()) {
            output.marker("[gdb] connection wait stopped");
            return;
        }
        const GdbThreadId initial_thread { 1, 1 };
        debug_target.set_current_thread(initial_thread);
        auto request = gdb_server->command_loop(debug_target, initial_thread);
        if (request.kind == GdbResumeKind::Detach) {
            debug_target.remove_all_breakpoints();
            gdb_server->detach();
            gdb_server.reset();
            for (auto& runtime : runtimes) {
                for (std::size_t processor = 0;
                    processor < runtime->cpus->size(); ++processor) {
                    runtime->cpus->cpu(processor).set_debug_breakpoints_enabled(
                        false);
                }
            }
        } else if (request.kind == GdbResumeKind::Kill) {
            hard_stop = true;
        } else {
            debug_request = request;
        }
    }
    std::optional<RealtimePacer> realtime_pacer;
    std::vector<
        std::pair<std::chrono::steady_clock::time_point, std::filesystem::path>>
        scheduled_snapshots;
    SessionSnapshots snapshots { gles_renderer, output };
    bool quit_after_snapshots = false;
    // Only frontend service mutates these four queues. Keep their minimum
    // through pacing, dispatch, worker refills and idle waits.
    std::optional<std::chrono::steady_clock::time_point> host_control_deadline;
    const auto refresh_host_control_deadline = [&] {
        host_control_deadline = live_button_scheduler.next_deadline();
        const auto include = [&](std::optional<std::chrono::steady_clock::time_point> deadline) {
            if (deadline && (!host_control_deadline || *deadline < *host_control_deadline))
                host_control_deadline = deadline;
        };
        if (pending_home_wake)
            include(pending_home_wake->deadline);
        include(live_touch_scheduler.next_deadline());
        if (touch_replay)
            include(touch_replay->next_deadline());
        if (!scheduled_snapshots.empty())
            include(scheduled_snapshots.front().first);
    };
    std::uint64_t polled_host_activity_generation;
    polled_host_activity_generation = host_activity_generation.load(std::memory_order_acquire);
    constexpr auto jit_quota_refresh_period = std::chrono::milliseconds { 250 };
    auto last_jit_quota_refresh = std::chrono::steady_clock::now();
    auto latest_host_memory_budget = jit_cache_budget.memory;
    bool jit_cache_pressure = !native_a32 &&
        host_memory_is_pressured(latest_host_memory_budget);
    bool pressure_reclamation_applied { };
    std::optional<JitArtifactStore::PressureTrim> pressure_trim;
    auto next_pressure_trim = last_jit_quota_refresh;
#if defined(__ANDROID__)
    bool native_retention_pressure_applied { };
    bool native_retention_reclaim_pending { };
#endif
    std::optional<CompatibilityKernel::PollEpoch> previous_poll_epoch;
    std::uint64_t previous_mach_poll { };
    const auto indexed_batch = [&] {
        return indexed_polling && runtimes.size() <= PollDirtySet::capacity;
    };
    const auto poll_pending = [&] {
        const auto& kernel = *initial_runtime->kernel;
        return poll_reindex || indexed_runtime_count != runtimes.size() ||
            !previous_poll_epoch || kernel.poll_epoch() != *previous_poll_epoch ||
            kernel.mach_message_generation() != previous_mach_poll ||
            poll_dirty->exits_pending.load(std::memory_order_acquire) ||
            poll_dirty->waits_pending.load(std::memory_order_acquire) ||
            EventPollIndex::pending(*poll_dirty, runtimes.size());
    };
    const auto indexed_host_deadline = [&](std::chrono::steady_clock::time_point now) {
        const auto file = initial_runtime->kernel->next_file_poll_deadline(now);
        const auto probe = poll_index.next_host_deadline();
        if (probe == EventPollGate::no_probe)
            return file;
        return std::min(file, std::chrono::steady_clock::time_point {
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds { probe }) });
    };
    const auto wait_for_host_activity = [&](std::chrono::nanoseconds delay,
                                            bool idle_batch = false) {
        // Sample before the serial readiness scan, not after it. Headless
        // sessions have no retained SDL/control event to cover that window.
        const auto activity_generation = polled_host_activity_generation;
        if (delay <= std::chrono::nanoseconds::zero())
            return;
        // A headless host can cancel without a display or FIFO event.
        // With no adapter the delay may also be nanoseconds::max(), which
        // would overflow a relative condition-variable wait.
        if (!display_presenter &&
            (native_a32 || !live_control || live_control->closed())) {
            delay = std::min(delay,
                std::chrono::nanoseconds { NativeProcessRuntime::headless_stop_poll });
        }
        // Preserve deadlines for host sources which still require probes.
        // Graphics completion separately interrupts the native idle wait;
        // neither path advances guest clocks or wakes unrelated guest tasks.
        const auto now = std::chrono::steady_clock::now();
        // A fully idle guest may have no more timers. Wake for the next
        // maintenance opportunity without polling an already expired deadline.
        if (idle_batch && native_a32 && next_native_trim <= now)
            return;
        if (idle_batch && native_a32 && next_native_trim != std::chrono::steady_clock::time_point::max())
            delay = std::min(delay, std::chrono::duration_cast<std::chrono::nanoseconds>(next_native_trim - now));
        if (idle_batch && !native_a32) {
            const auto quota_deadline =
                last_jit_quota_refresh + jit_quota_refresh_period;
            const auto limit_wait = [&](auto deadline) {
                delay = std::min(delay,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
            };
            if (jit_cache_pressure)
                limit_wait(quota_deadline);
            if (pressure_trim)
                limit_wait(next_pressure_trim);
#if defined(__ANDROID__)
            for (const auto& runtime : runtimes) {
                if (!runtime->task_suspended ||
                    runtime->jit_cache_class != JitCodeCacheClass::Background ||
                    !runtime->jit_cache_reservation || runtime->kernel->process().exited ||
                    runtime->pending_exec || !runtime->cpus->has_execution_resources())
                    continue;
                if (const auto deadline = runtime->jit_cache_activity
                        .suspended_retirement_deadline(runtime->task_suspended)) {
                    // Retirement runs at quota checks. A deferred victim must
                    // not spin the idle loop on an already expired deadline.
                    limit_wait(std::max(*deadline, quota_deadline));
                }
            }
#endif
            if (delay <= std::chrono::nanoseconds::zero())
                return;
        }
        if (indexed_batch()) {
            if (poll_pending())
                return;
            const auto deadline = indexed_host_deadline(now);
            if (deadline <= now)
                return;
            if (deadline != std::chrono::steady_clock::time_point::max())
                delay = std::min(delay, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
        } else {
            // Overflow runtimes have no dirty slot or cached projection.
            for (const auto& runtime : runtimes) {
                if (runtime->kernel->process().exited)
                    continue;
                if (const auto deadline = runtime->kernel->next_host_event_poll_deadline(indexed_polling)) {
                    if (*deadline <= now)
                        return;
                    delay = std::min(delay, std::chrono::duration_cast<std::chrono::nanoseconds>(*deadline - now));
                }
            }
        }
        // A display submission may be the final Guest action before VSync is
        // disabled.  Do not let the idle wait hide an already queued frame
        // until an unrelated window event wakes the loop; the next iteration will
        // drain the mailbox without changing Guest time or presentation
        // cadence.
        if (display_presenter && display_presenter->has_pending_presentation())
            return;
        const auto waitable_window_session =
            display_presenter && (!live_control || live_control->closed()) &&
            !gdb_server;
        if (!waitable_window_session && display_presenter) {
            delay = std::min(
                delay, std::chrono::duration_cast<std::chrono::nanoseconds>(
                           host_event_poll_fallback));
        }
        // Arm only the adapter that is about to sleep. SDL and the control
        // pipe retain a wake delivered between unlocking and wait entry.
        std::unique_lock lock { host_activity_mutex };
        if (host_activity_generation != activity_generation ||
            (indexed_batch() && EventPollIndex::pending(*poll_dirty, runtimes.size())))
            return;
        if (waitable_window_session) {
            host_wait = HostWait::Display;
            lock.unlock();
            static_cast<void>(display_presenter->wait_for_event(delay));
            lock.lock();
        } else if (live_control && !live_control->closed()) {
            host_wait = HostWait::Control;
            lock.unlock();
            live_control->wait_for(delay);
            lock.lock();
        } else {
            host_wait = HostWait::Condition;
            host_activity_changed.wait_for(lock, delay, [&] {
                return host_activity_generation != activity_generation;
            });
        }
        host_wait = HostWait::None;
    };
    std::optional<std::string> display_performance_window;
    const auto native_code_map_output =
        performance_counters().native_code_map_output();
    std::vector<CpuNativeCodeSnapshot> native_code_map_begins;
    bool native_code_map_begin_complete { };
    std::uint64_t native_code_map_started_at { };
    const auto capture_native_code_map_begin = [&]() {
        native_code_map_begins.clear();
        native_code_map_begin_complete = false;
        try {
            for (const auto& runtime : runtimes) {
                if (runtime->cpus) {
                    // Zero records reads validity stamps without scanning or
                    // allocating a native range table before the timed window.
                    native_code_map_begins.push_back(
                        runtime->cpus->native_code_ranges(0));
                }
            }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            // One shared code pool backs firmware blocks in many processes.
            // Reserve (pid, context) = (0, 0) for it instead of charging
            // shared executable addresses to an arbitrary guest process.
            if (immutable_code_cache)
                native_code_map_begins.push_back(
                    { 0, 0, immutable_code_cache->slab->GetCodeRanges(0) });
#endif
            native_code_map_begin_complete = true;
        } catch (const std::exception& error) {
            output.marker(std::string { "[perf-native-map] begin-error=" } + error.what());
        }
        native_code_map_started_at = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    const auto write_native_code_map = [&](const std::string& label,
                                          std::chrono::steady_clock::time_point ended_at) {
        if (native_code_map_output.empty())
            return;
        try {
            std::ofstream map;
            map.exceptions(std::ios::failbit | std::ios::badbit);
            map.open(native_code_map_output, std::ios::trunc);
            map << "ilemu-native-code-map 1\nwindow " << std::quoted(label)
                << ' ' << native_code_map_started_at << ' '
                << std::chrono::duration_cast<std::chrono::nanoseconds>(
                       ended_at.time_since_epoch()).count()
                << ' ' << native_code_map_begin_complete << '\n';
            std::size_t contexts { }, retained { }, dropped { };
            // This explicit diagnostic export runs after the measured window.
            // Truncation loses attribution for code emitted later in a pool.
            constexpr auto maximum_ranges_per_context =
                std::numeric_limits<std::size_t>::max();
            const auto write_pool = [&](const CpuNativeCodeSnapshot& snapshot) {
                ++contexts;
                const auto begin = std::find_if(native_code_map_begins.begin(),
                    native_code_map_begins.end(), [&](const auto& entry) {
                        return entry.context_id == snapshot.context_id;
                    });
                const bool found = begin != native_code_map_begins.end();
                const auto before = found ? begin->code
                                          : Dynarmic::A32::NativeCodeSlab::CodeRangeSnapshot { };
                const auto& after = snapshot.code;
                const auto count = after.ranges.size();
                const auto omitted = after.total_ranges - count;
                // "pool" contains begin/end validity stamps. "range" rows
                // are descriptor, native start, length, kind. Runtime ranges
                // have no Guest owner PC; no nearest-symbol guess is made.
                map << "pool " << snapshot.process_id << ' ' << snapshot.context_id
                    << ' ' << found << ' ' << before.initialized
                    << ' ' << before.generation << ' ' << before.storage_generation
                    << ' ' << before.segment_recycles << ' ' << before.full_generation_clears
                    << ' ' << after.initialized << ' ' << after.generation
                    << ' ' << after.storage_generation << ' ' << after.segment_recycles
                    << ' ' << after.full_generation_clears << ' ' << after.pending_invalidation
                    << ' ' << after.retains_invalidated << ' ' << after.total_ranges
                    << ' ' << count << ' ' << omitted << '\n';
                for (const auto& range : after.ranges) {
                    map << "range " << range.location_descriptor << ' '
                        << range.entrypoint << ' ' << range.size << ' '
                        << static_cast<unsigned>(range.kind) << '\n';
                }
                retained += count;
                dropped += omitted;
            };
            for (const auto& runtime : runtimes) {
                if (!runtime->cpus)
                    continue;
                const auto snapshot = runtime->cpus->native_code_ranges(
                    maximum_ranges_per_context);
                if (snapshot.context_id)
                    write_pool(snapshot);
            }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            if (immutable_code_cache)
                write_pool({ 0, 0, immutable_code_cache->slab->GetCodeRanges(
                    maximum_ranges_per_context) });
#endif
            map << "end " << contexts << ' ' << retained << ' ' << dropped << '\n';
            map.close();
            output.marker("[perf-native-map] label=" + label + " path=" +
                native_code_map_output + " retained=" + std::to_string(retained) +
                " dropped=" + std::to_string(dropped));
        } catch (const std::exception& error) {
            output.marker(std::string { "[perf-native-map] write-error=" } + error.what());
        }
        native_code_map_begins.clear();
    };
    struct DisplayClockWindow {
        std::chrono::steady_clock::time_point started_at;
        std::uint64_t guest_started_at { };
        std::uint64_t pacer_started_at { };
        std::uint64_t host_sync_count { };
        std::uint64_t host_sync_deficit_total_nanoseconds { };
        std::uint64_t host_sync_deficit_max_nanoseconds { };
    };
    std::optional<DisplayClockWindow> display_clock_window;
    std::vector<std::uint32_t> foreground_processes;
    std::vector<std::uint32_t> boot_processes, boot_cohort, queued_providers;
    if (native_a32) {
        boot_cohort.reserve(NativeProcessRuntime::boot_provider_limit + 4);
        queued_providers.reserve(NativeProcessRuntime::boot_provider_limit);
    }
    std::vector<std::uint32_t> visible_processes;
    using ClassSnapshot = std::tuple<std::optional<std::uint32_t>,
        std::optional<std::uint32_t>, std::uint32_t, std::size_t>;
    std::optional<ClassSnapshot> last_classes;
    std::optional<std::chrono::steady_clock::time_point>
        foreground_transition_throttle_started;
    std::pair<std::uint64_t, std::optional<std::uint32_t>>
        foreground_transition_throttle_identity;
    const auto observe_transition = [&](const CompatibilityKernel::ForegroundActivity& activity) {
        const auto identity = std::pair { activity.transition_generation, activity.process };
        if (!activity.transitioning || identity != foreground_transition_throttle_identity)
            foreground_transition_throttle_started.reset();
        foreground_transition_throttle_identity = identity;
    };
    const auto refresh_jit_runtime_classes = [&](bool quota_sample = false,
        std::size_t growth_budget = 0) {
        // Native dispatch only consumes task QoS and foreground roles from
        // this pass. Their changes, including adaptive boosts, are published
        // by the policy gate. Fork, exec and retirement invalidate the list.
        if (native_a32) {
            const bool changed = consume_poll_flag(poll_dirty->policy_changed);
            if (!jit_classes_dirty && !changed)
                return;
            jit_classes_dirty = false;
        }
        std::optional<std::uint32_t> active_process, transition_destination;
        // Display stability is observational; live launch ownership controls
        // retention until native role/visibility policy takes over.
        if (!native_a32) {
            active_process = initial_runtime->kernel->active_client_process_id();
            const auto foreground = initial_runtime->kernel->foreground_activity();
            if (foreground.transitioning)
                transition_destination = foreground.process;
            // Only arm a newly observed transition here. Dispatch owns the
            // time limit even if the launch remains pending indefinitely.
            observe_transition(foreground);
            if (foreground.transitioning && !foreground_transition_throttle_started)
                set_interaction_throttle(true);
            const ClassSnapshot current { transition_destination, active_process,
                display_scanout_owner ? display_scanout_owner->kernel->process().pid : 0U,
                runtimes.size() };
            const bool policy_changed = consume_poll_flag(poll_dirty->policy_changed);
            if (!quota_sample && !jit_classes_dirty && !policy_changed && last_classes == current)
                return;
            jit_classes_dirty = false;
            last_classes = current;
            sample_input_owners();
        }
        const auto now = native_a32 ? std::chrono::steady_clock::time_point {}
                                    : std::chrono::steady_clock::now();
        const auto large = quota_sample
            ? jit_code_cache_governor.shared_capacity(JitSlabSize::Large) : std::nullopt;
        ++runtime_class_epoch;
        dispatch_observations_dirty = true;
        dispatch_context_dirty = true;
        foreground_processes.clear();
        boot_processes.clear();
        visible_processes.clear();
        for (auto& runtime : runtimes) {
            if (runtime->kernel->process().exited)
                continue;
            const auto process_id = runtime->kernel->process().pid;
            const auto& policy = *runtime->kernel->process().execution_policy;
            if (native_thread_qos || (darwin_version == DarwinGeneration::Ios6 &&
                    policy.type() == DarwinProcessType::AdaptiveDaemon))
                scheduler.set_task_qos_policy(process_id, policy.qos_policy());
            if (policy.role() == DarwinProcessRole::FocalUi)
                foreground_processes.push_back(process_id);
            if (native_a32) {
                runtime->static_peer_rank = static_peer_rank(*runtime);
                if (process_id == 1 || runtime->kernel->system_ui_process())
                    boot_processes.push_back(process_id);
                continue;
            }
            const bool interactive = active_process == process_id ||
                transition_destination == process_id;
            if (interactive || runtime->image_activation_pending ||
                policy.visible().value_or(false) || owns_input(process_id))
                visible_processes.push_back(process_id);
            if (!lanes.has_active_lane(*runtime)) {
                bool eviction = false;
                if (quota_sample && large && runtime->jit_cache_reservation &&
                    runtime->jit_cache_reservation->shared_slab_bytes() < *large &&
                    runtime->cpus->has_execution_resources()) {
                    const auto growth = *large - runtime->jit_cache_reservation->shared_slab_bytes();
                    eviction = observe_jit_eviction(*runtime, runtime->cpus->jit_recycled_code_bytes(),
                        !runtime->task_suspended &&
                        runtime->jit_cache_activity.idle_for(now) < jit_quota_refresh_period) &&
                        growth <= growth_budget;
                    if (eviction)
                        growth_budget -= growth;
                }
                apply_jit_runtime_class(*runtime, JitClassTransition::Live, interactive, now, eviction);
            }
            runtime->static_peer_rank = static_peer_rank(*runtime);
        }
    };
    observed_display_submissions = initial_runtime->kernel->display_submitted_frames();
    auto last_display_submission = std::chrono::steady_clock::now();
    auto last_active_display_submission = last_display_submission;
    constexpr auto recent_frame_window = std::chrono::milliseconds { 250 };
    constexpr std::uint64_t internal_stability_vsync_pulses = 60;
    const auto transition_timestamp = [](const auto& timestamp) {
        if (!timestamp)
            return std::string { "none" };
        return std::to_string(timestamp->device_monotonic_time) + "/" +
               std::to_string(timestamp->host_steady_nanoseconds);
    };
    const auto format_transition_process = [](const auto& identity) {
        if (!identity)
            return std::string { "none" };
        return std::to_string(identity->process_id) + "/" +
               std::to_string(identity->incarnation);
    };
    const auto transition_terminal = [](const auto terminal) {
        using Terminal = KernelSharedState::ForegroundTransitionTerminalState;
        switch (terminal) {
        case Terminal::Pending:
            return std::string { "pending" };
        case Terminal::Stable:
            return std::string { "stable" };
        case Terminal::Cancelled:
            return std::string { "cancelled" };
        case Terminal::Superseded:
            return std::string { "superseded" };
        }
        return std::string { "unknown" };
    };
    const auto emit_foreground_transition_snapshot =
        [&](std::string_view phase) {
            const auto snapshot =
                initial_runtime->kernel->foreground_transition_snapshot();
            if (!snapshot) {
                output.marker("[transition-snapshot] phase=" +
                              std::string { phase } + " state=none");
                return;
            }
            output.marker(
                "[transition-snapshot] phase=" + std::string { phase } +
                " generation=" + std::to_string(snapshot->generation) +
                " token=" + std::to_string(snapshot->launch_token) +
                " input-sequence=" + std::to_string(snapshot->input_sequence) +
                " source=" + format_transition_process(snapshot->source) +
                " destination=" + format_transition_process(snapshot->destination) +
                " input-complete=" +
                transition_timestamp(snapshot->input_completed) + " spawned=" +
                transition_timestamp(snapshot->spawned) + " event-port-ready=" +
                transition_timestamp(snapshot->event_port_ready) +
                " lifecycle=" + transition_timestamp(snapshot->lifecycle) +
                " scene-committed=" +
                transition_timestamp(snapshot->scene_committed) +
                " vsync-disabled=" +
                transition_timestamp(snapshot->vsync_disabled) +
                " vsync-enabled=" +
                transition_timestamp(snapshot->vsync_enabled) +
                " destination-first-frame=" +
                transition_timestamp(snapshot->destination_first_frame) +
                " destination-first-frame-sequence=" +
                std::to_string(snapshot->destination_first_frame_sequence) +
                " first-content-change=" +
                transition_timestamp(snapshot->first_content_change) +
                " first-content-revision=" +
                std::to_string(snapshot->first_content_revision) +
                " last-content-change=" +
                transition_timestamp(snapshot->last_content_change) +
                " last-content-revision=" +
                std::to_string(snapshot->last_content_revision) +
                " terminal=" + transition_terminal(snapshot->terminal_state) +
                " terminal-time=" + transition_timestamp(snapshot->terminal));
        };
    const auto observe_transition_stability = [&]() {
        if (!transition_attribution.internal_stability_active.load(
                std::memory_order_acquire)) {
            return;
        }
        const auto vsync_pulses =
            initial_runtime->kernel->display_vsync_pulse_count();
        const auto content_revision =
            initial_runtime->kernel->display_content_revision();
        const auto display_time =
            initial_runtime->kernel->current_absolute_time();
        initial_runtime->kernel->note_foreground_transition_content_change(
            initial_runtime->kernel->display_content_owner_process_id(),
            content_revision);
        std::lock_guard lock { transition_attribution.mutex };
        ++transition_attribution.stability_observation_count;
        transition_attribution.stability_last_observed_content_revision =
            content_revision;
        transition_attribution.stability_last_observed_vsync_pulses =
            vsync_pulses;
        if (!transition_attribution.internal_stability_active.load(
                std::memory_order_relaxed) ||
            transition_attribution.awaiting_first_submission ||
            transition_attribution.first_submission_sequence == 0 ||
            transition_attribution.internal_stability_marker_emitted) {
            return;
        }
        if (!transition_attribution.stability_baseline_set) {
            transition_attribution.latest_content_revision = content_revision;
            transition_attribution.stability_baseline_vsync_pulses =
                vsync_pulses;
            transition_attribution.stability_baseline_display_time =
                display_time;
            transition_attribution.stability_baseline_set = true;
            return;
        }
        if (content_revision !=
            transition_attribution.latest_content_revision) {
            transition_attribution.latest_content_revision = content_revision;
            ++transition_attribution.stability_content_reset_count;
            transition_attribution.stability_baseline_set = false;
            transition_attribution.stability_baseline_display_time = 0;
        }
        if (!transition_attribution.stability_baseline_set) {
            transition_attribution.stability_baseline_vsync_pulses =
                vsync_pulses;
            transition_attribution.stability_baseline_display_time =
                display_time;
            transition_attribution.stability_baseline_set = true;
            return;
        }
        constexpr auto display_period =
            iokit_abi::display_vsync::period_absolute_time;
        constexpr auto internal_stability_display_time =
            internal_stability_vsync_pulses * display_period;
        if (display_time <
                transition_attribution.stability_baseline_display_time ||
            display_time -
                    transition_attribution.stability_baseline_display_time <
                internal_stability_display_time) {
            return;
        }
        transition_attribution.internal_stability_marker_emitted = true;
        transition_attribution.internal_stability_active.store(
            false, std::memory_order_release);
        const auto stable_nanoseconds = steady_nanoseconds();
        initial_runtime->kernel->mark_foreground_transition_stable();
        emit_foreground_transition_snapshot("stable");
        output.marker(
            "[transition] internal-stable id=" +
            std::to_string(transition_attribution.active_transition_id) +
            " sequence=" +
            std::to_string(transition_attribution.first_submission_sequence) +
            " content-revision=" +
            std::to_string(transition_attribution.latest_content_revision) +
            " delivered-vsync-pulses=" + std::to_string(vsync_pulses) +
            " stable-display-periods=" +
            std::to_string(
                (display_time -
                    transition_attribution.stability_baseline_display_time) /
                display_period) +
            " stable-ns=" + std::to_string(stable_nanoseconds) +
            " input-complete-ns=" +
            std::to_string(transition_attribution.input_complete_nanoseconds));
    };
    std::optional<std::chrono::steady_clock::time_point> guest_idle_since;
    std::uint64_t guest_timer_overshoot_samples { };
    std::uint64_t guest_timer_overshoot_total_nanoseconds { };
    std::uint64_t guest_timer_overshoot_max_nanoseconds { };
    std::optional<std::uint64_t> observed_guest_timer_deadline;
    if (device_time_policy == DeviceTimePolicy::HostMappedInteractive) {
        realtime_pacer.emplace(
            initial_runtime->kernel->current_absolute_time(),
            options.time_dilation);
        std::optional<execution::ClockOrigin> origin;
        if (native_a32 && options.time_dilation == 1) {
            // Evaluate both domains at the very same instant. Subtracting
            // consecutive host and device samples would accumulate skew.
            const auto instant = std::chrono::steady_clock::now();
            const auto host_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                instant.time_since_epoch()).count();
            if (host_ns >= 0)
                origin = execution::ClockOrigin { static_cast<std::uint64_t>(host_ns),
                    realtime_pacer->device_time_at(instant) };
        }
        initial_runtime->kernel->set_absolute_time_source(
            [pacer = *realtime_pacer] {
                return pacer.allowed_device_monotonic_time();
            }, origin);
        const auto host_wall_time =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        if (host_wall_time > 0) {
            initial_runtime->kernel->set_wall_time(
                static_cast<std::uint64_t>(host_wall_time));
        }
        output.line("[clock] mode=virtual-rtc seed=host-once rate=1/" +
                    std::to_string(options.time_dilation) +
                    "-realtime timezone=guest");
    }
    // Interactive DeviceMonotonicTime is mapped to host steady time exactly
    // once. CPU execution accounting never advances this domain; after a slow
    // translated slice or host-backed syscall, the next synchronization moves
    // directly to the fixed mapping and services every due device without
    // rebasing it. Deterministic runs intentionally bypass this path.
    // Counter reads advance independently of scheduler rounds. Track the
    // device-service watermark separately so reads cannot skip due events.
    auto last_device_service_time =
        initial_runtime->kernel->current_absolute_time();
#if defined(__ANDROID__)
    JitPanelObserver jit_panel { !native_a32 && realtime_pacer && options.time_dilation == 1 };
    auto& panel_clock = native_a32 ? android_display_clock : jit_panel.clock;
    std::uint64_t next_panel_check {};
    std::int64_t last_panel_sample {};
    std::uint64_t last_panel_period {};
    unsigned panel_clock_reports {};
#endif
    std::uint64_t cached_sibling_local_timer_gen { };
    std::optional<std::uint64_t> next_sibling_local_timer_deadline;
    const auto service_sibling_devices_if_due = [&](std::uint64_t now) {
        if (indexed_polling) {
            auto shared = initial_runtime->kernel->shared_timer_deadline_snapshot();
            const auto local_gen =
                initial_runtime->kernel->local_device_timer_generation_snapshot();
            const bool shared_due = shared.deadline && *shared.deadline <= now;
            const bool local_due =
                cached_sibling_local_timer_gen != local_gen ||
                sibling_list_changed ||
                (next_sibling_local_timer_deadline &&
                    *next_sibling_local_timer_deadline <= now);
            if (!shared_due && !local_due)
                return;
            sibling_list_changed = false;
            std::optional<std::uint64_t> next_local;
            for (auto& runtime : runtimes) {
                if (runtime.get() == initial_runtime || runtime->kernel->process().exited)
                    continue;
                if (const auto due = runtime->kernel->service_sibling_devices_if_due(now, shared)) {
                    if (!next_local || *due < *next_local)
                        next_local = *due;
                }
            }
            next_sibling_local_timer_deadline = next_local;
            const auto after_gen =
                initial_runtime->kernel->local_device_timer_generation_snapshot();
            cached_sibling_local_timer_gen = after_gen == local_gen ? after_gen : 0U;
            return;
        }
        for (auto& runtime : runtimes) {
            if (runtime.get() == initial_runtime || runtime->kernel->process().exited)
                continue;
            runtime->kernel->service_time_dependent_devices(now);
        }
    };
    const auto synchronize_device_time_to_host = [&](std::uint64_t host_time) {
        const PerformanceLatencyScope latency { PerfLatencyKind::RuntimeDeviceService,
            performance_counters().cpu_source_diagnostics_enabled() };
        if (!realtime_pacer)
            return;
        const auto current_time = last_device_service_time;
        if (current_time >= host_time)
            return;
        const auto deficit = host_time - current_time;
        if (display_clock_window) {
            ++display_clock_window->host_sync_count;
            display_clock_window->host_sync_deficit_total_nanoseconds =
                deficit > std::numeric_limits<std::uint64_t>::max() -
                              display_clock_window
                                  ->host_sync_deficit_total_nanoseconds
                    ? std::numeric_limits<std::uint64_t>::max()
                    : display_clock_window
                              ->host_sync_deficit_total_nanoseconds +
                          deficit;
            display_clock_window->host_sync_deficit_max_nanoseconds = std::max(
                display_clock_window->host_sync_deficit_max_nanoseconds,
                deficit);
        }
        initial_runtime->kernel->advance_absolute_time(host_time);
        last_device_service_time = host_time;
#if defined(__ANDROID__)
        if (options.time_dilation == 1 && host_time >= next_panel_check) {
            next_panel_check = host_time + 40'000'000;
            const auto now = std::chrono::steady_clock::now();
            const auto observed = panel_clock.read(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count());
            if (observed.frame_ns != last_panel_sample) {
                // A nonzero sample also covers a verified nominal 60 Hz panel.
                // Re-enable presenter pacing if observations expire on pause.
                if (native_a32 && display_presenter &&
                    (observed.frame_ns != 0) != (last_panel_sample != 0))
                    display_presenter->set_source_paced(observed.frame_ns != 0);
                last_panel_sample = observed.frame_ns;
                const auto period = observed.period_ns ? observed.period_ns
                    : iokit_abi::display_vsync::period_absolute_time;
                // Project an observed edge forward before mapping so a sample
                // from before session start cannot clamp to the clock epoch.
                auto edge = std::chrono::steady_clock::time_point {
                    std::chrono::nanoseconds { observed.frame_ns } };
                const bool valid_edge = observed.frame_ns > 0;
                if (valid_edge) {
                    const auto step = std::chrono::nanoseconds { period };
                    if (edge < now)
                        edge += step * (1 + (now - edge) / step);
                }
                const auto anchor = valid_edge ? realtime_pacer->device_time_at(edge) : 0;
                initial_runtime->kernel->set_panel_cadence(period, anchor);
                if (!native_a32 && display_presenter && observed.period_ns != last_panel_period)
                    display_presenter->set_measured_display_period(
                        std::chrono::nanoseconds { observed.period_ns });
                if ((last_panel_period != observed.period_ns || !panel_clock_reports) &&
                    panel_clock_reports < 6) {
                    ++panel_clock_reports;
                    output.line(std::string(native_a32 ? "[native-a32] display-clock=" : "[jit] display-clock=") +
                        std::string(observed.period_ns ? "choreographer" :
                            (observed.frame_ns ? "nominal" : "fallback")) +
                        " period-ns=" + std::to_string(period));
                }
                last_panel_period = observed.period_ns;
            }
        }
#endif
        service_sibling_devices_if_due(host_time);
    };
    const auto synchronize_scheduler_time = [&](std::uint64_t guest_now) {
        const auto scheduler_time = duration_to_guest_ticks(
            guest_now,
            darwin::mach::thread_policy::absolute_time_units_per_second,
            guest_ticks_per_second);
        scheduler.synchronize_time(scheduler_time);
        scheduler.set_realtime_clock_ticks(scheduler_time);
    };
    auto last_interactive_host_activity = std::chrono::steady_clock::now();
    // The control owner is the sole publisher. Avoid locking the worker
    // queue again while the same display/control deadline remains in force.
    std::optional<HostResourceController::Clock::time_point> published_deadline;
    const auto publish_host_deadline = [&](auto deadline) {
        if (published_deadline != deadline) {
            published_deadline = deadline;
            host_resources.set_next_deadline(deadline);
        }
    };
    std::vector<JitWorkCandidate> candidates;
    const auto schedule_jit_profile_work = [&](
        std::optional<HostResourceController::Clock::time_point> host_compile_deadline,
        bool realtime_pending, bool guest_quiet, std::optional<std::uint64_t> guest_deadline = {}) {
        const auto now = std::chrono::steady_clock::now();
        const auto activity = jit_work_signal->snapshot();
        if (!jit_work_scheduler.observation_due({ now, activity.generation,
                guest_quiet, activity.activation_pending, activity.worker_active }))
            return;

        JitWorkObservation observation;
        observation.memory_pressure = jit_cache_pressure;
        observation.realtime_work_pending = realtime_pending;
        observation.display_started = observed_display_submissions != 0U;
        if (now >= last_display_submission)
            observation.display_quiet_for = now - last_display_submission;
        if (now >= last_interactive_host_activity)
            observation.interaction_quiet_for = now - last_interactive_host_activity;
        if (guest_quiet) {
            if (guest_idle_since && now >= *guest_idle_since)
                observation.guest_idle_for = now - *guest_idle_since;
            if (realtime_pacer) {
                auto available = guest_deadline ? realtime_pacer->delay_until(*guest_deadline)
                    : std::chrono::nanoseconds::max();
                available = realtime_pacer->limit_delay(available, host_control_deadline);
                if (available != std::chrono::nanoseconds::max())
                    observation.deadline_remaining = available;
            }
        } else if (host_compile_deadline) {
            observation.deadline_remaining = *host_compile_deadline > now
                ? std::chrono::duration_cast<std::chrono::nanoseconds>(*host_compile_deadline - now)
                : std::chrono::nanoseconds::zero();
        }
        observation.block_compile_p95_nanoseconds =
            performance_counters().jit_block_compile_p95_nanoseconds();
        observation.block_compile_p99_nanoseconds =
            performance_counters().jit_block_compile_p99_nanoseconds();
        const auto transition_destination =
            initial_runtime->kernel->foreground_application_process_id();
        const auto active_process =
            initial_runtime->kernel->active_client_process_id();
        const auto scanout_process =
            display_scanout_owner == nullptr
                ? std::optional<std::uint32_t> { }
                : std::optional<std::uint32_t> {
                      display_scanout_owner->kernel->process().pid
                  };

        candidates.clear();
        candidates.reserve(runtimes.size());
        for (const auto& runtime : runtimes) {
            std::erase_if(runtime->precompile_tasks,
                [](const auto& task) { return task.finished(); });
            const auto process_id = runtime->kernel->process().pid;
            JitWorkCandidate candidate;
            candidate.identity = process_id;
            candidate.exited = runtime->kernel->process().exited;
            candidate.image_activation_pending =
                runtime->image_activation_pending;
            candidate.foreground_transition_destination =
                transition_destination && *transition_destination == process_id;
            candidate.active_client =
                active_process && *active_process == process_id;
            candidate.scanout_owner =
                scanout_process && *scanout_process == process_id;
            candidate.guest_runnable =
                scheduler.process_runnable_count(process_id) != 0U;
            candidate.active_native_workers = static_cast<std::size_t>(
                std::count_if(runtime->precompile_tasks.begin(),
                    runtime->precompile_tasks.end(), [](const auto& task) {
                        return task.target == JitPrecompileTarget::NativeCode;
                    }));
            candidate.active_portable_workers =
                runtime->precompile_tasks.size() -
                candidate.active_native_workers;
            candidate.worker_capacity = runtime->cpus->precompile_lane_count();
            const auto interactive_role =
                candidate.image_activation_pending ||
                candidate.foreground_transition_destination ||
                candidate.active_client || candidate.scanout_owner;
            if (!candidate.exited && !lanes.has_active_lane(*runtime) &&
                runtime->precompile_tasks.size() < candidate.worker_capacity &&
                runtime->cpus->has_execution_resources() &&
                (interactive_role ||
                    (!guest_quiet && candidate.guest_runnable) ||
                    (guest_quiet && profile_offline_warming_enabled))) {
                // Current demand is merged only at a Guest-quiet safe
                // boundary. While Guest code is runnable, the independent
                // executor consumes only the frozen prior-image queue.
                if (guest_quiet && interactive_role)
                    runtime->cpus->refresh_translation_profile();
                if (interactive_role || !candidate.guest_runnable) {
                    if (const auto phase = runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::NativeCode,
                            JitPrecompileSource::DemandProfile)) {
                        candidate.native_phase_priority =
                            static_cast<std::size_t>(*phase);
                    }
                }
                if (candidate.image_activation_pending ||
                    (guest_quiet && profile_offline_warming_enabled)) {
                    if (const auto phase = runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::PortableIr,
                            JitPrecompileSource::DemandProfile)) {
                        candidate.portable_phase_priority =
                            static_cast<std::size_t>(*phase);
                    }
                }
            }
            candidates.push_back(candidate);
        }

        const auto schedule = jit_work_scheduler.schedule(
            JitWorkScheduleRequest { candidates, observation, true, true,
                guest_quiet, guest_quiet && profile_offline_warming_enabled,
                translation_lanes });
        record_jit_schedule_skips(schedule);
        for (const auto& planned : schedule.work()) {
            auto* runtime = runtime_index.find(
                static_cast<std::uint32_t>(planned.candidate_identity));
            if (runtime == nullptr || runtime->kernel->process().exited) {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::NoRuntime);
                continue;
            }
            if (runtime->precompile_tasks.size() >=
                runtime->cpus->precompile_lane_count()) {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::TaskBusy);
                continue;
            }
            if (planned.phase_priority >= jit_precompile_phase_count) {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::NoPhase);
                continue;
            }
            const auto phase =
                static_cast<JitPrecompilePhase>(planned.phase_priority);
            const auto target = planned.target == JitScheduledTarget::NativeCode
                                    ? JitPrecompileTarget::NativeCode
                                    : JitPrecompileTarget::PortableIr;
            const auto work_kind =
                planned.work_class == JitWorkClass::OfflinePortable
                    ? HostWorkKind::OfflineCompile
                    : HostWorkKind::BackgroundCompile;
            const auto expected_epoch = runtime->work_epoch.current();
            const auto decision = planned.decision;
            auto precompile_task = host_resources.submit_cancellable(
                work_kind, host_compile_deadline,
                [runtime, expected_epoch, decision, phase, target,
                    &precompile_blocks_by_phase, &precompile_blocks_by_target,
                    &record_precompile_outcomes,
                    jit_work_signal](const HostWorkToken& token) {
                    static thread_local const bool named = [] {
                        name_runtime_thread("ilemu-compile");
                        return true;
                    }();
                    static_cast<void>(named);
                    const auto source = JitPrecompileSource::DemandProfile;
                    const auto result = runtime->cpus->precompile_pending(
                        decision.maximum_blocks, decision.budget_nanoseconds,
                        target,
                        [runtime, expected_epoch, &token] {
                            return token.cancelled() ||
                                   runtime->precompile_stop_requested(
                                       expected_epoch);
                        },
                        source);
                    record_precompile_outcomes(result, source);
                    const auto compiled =
                        target == JitPrecompileTarget::NativeCode
                            ? result.native_compiled
                            : result.portable_generated;
                    precompile_blocks_by_phase[static_cast<std::size_t>(phase)]
                        .fetch_add(compiled, std::memory_order_relaxed);
                    precompile_blocks_by_target[static_cast<std::size_t>(
                                                    target)]
                        .fetch_add(compiled, std::memory_order_relaxed);
                    jit_work_signal->notify_work();
                },
                std::chrono::nanoseconds {
                    static_cast<std::chrono::nanoseconds::rep>(
                        decision.budget_nanoseconds) });
            if (precompile_task) {
                if (std::find(precompiling_runtimes.begin(), precompiling_runtimes.end(),
                        runtime) == precompiling_runtimes.end())
                    precompiling_runtimes.push_back(runtime);
                runtime->precompile_tasks.push_back(
                    RuntimePrecompileTask { std::move(precompile_task), target,
                        jit_work_signal->track(JitWorkActivityKind::Worker) });
                ++precompile_tasks_by_phase[static_cast<std::size_t>(phase)];
                ++precompile_tasks_by_target[static_cast<std::size_t>(target)];
            } else {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::HostRejected);
            }
        }
    };
    auto next_catalog_poll = std::chrono::steady_clock::now();
    // Dispatch leases use the guest timeline in bounded sessions. Cache
    // maintenance continues to measure actual host inactivity separately.
    const auto dispatch_clock = [&] {
        using Clock = std::chrono::steady_clock;
        if (lane_policy.host_mapped)
            return Clock::now();
        return Clock::time_point { std::chrono::nanoseconds {
            initial_runtime->kernel->current_absolute_time() } };
    };
    auto last_input_dispatch = dispatch_clock();
    auto last_frame_dispatch = last_input_dispatch;
    std::uint64_t interaction_generation { };
    std::optional<std::uint32_t> input_receiver_process;
    const auto cancel_idle_purge = [&] {
#if defined(__ANDROID__) && defined(M_PURGE)
        runtime_reaper.cancel_idle_purge();
#endif
    };
    const auto note_interactive_host_activity = [&]() {
        cancel_idle_purge();
        last_interactive_host_activity = std::chrono::steady_clock::now();
        last_input_dispatch = lane_policy.host_mapped ? last_interactive_host_activity : dispatch_clock();
        input_receiver_process =
            initial_runtime->kernel->graphics_input_receiver_process_id();
        if (++interaction_generation == 0U)
            ++interaction_generation;
        // Native execution has no compiler work to interrupt. Leave the
        // host pool asleep while still recording input activity above.
        if (native_a32)
            return;
        set_interaction_throttle(true);
        jit_work_signal->notify_work();
    };
    auto touch_deadline = std::chrono::steady_clock::time_point {};
    boost::container::small_vector<std::uint32_t, 2> active_contacts;
    const auto enqueue_sampled_touch = [&](const TouchInput& input) {
        const auto now = std::chrono::steady_clock::now();
        const auto sampled = std::min(input.host_sample_time.value_or(now), now);
        // Bridge consecutive 60 Hz samples, but let a stationary contact's
        // scheduling preference expire. Release still needs a commit turn.
        const bool tracking_sample = input.phase == TouchPhase::Down || input.phase == TouchPhase::Move;
        const auto tail = now + std::chrono::milliseconds { 16 };
        touch_deadline = tracking_sample ? std::max(sampled + std::chrono::milliseconds { 18 }, tail) : tail;
        if (input.phase == TouchPhase::Down) {
            const auto& kernel = *initial_runtime->kernel;
            // A compositor can own the panel while an app owns input. Prefer
            // the foreground client, then fall back to the actual scanout.
            auto owner = kernel.active_client_process_id();
            if (!owner)
                owner = kernel.foreground_application_process_id();
            if (!owner && display_scanout_owner &&
                display_scanout_owner->kernel->owns_display_scanout())
                owner = display_scanout_owner->kernel->process().pid;
            if (!owner)
                owner = kernel.display_content_owner_process_id();
            const auto* target = runtime_index.find(*owner);
            kernel.hid_event_queue().note_touch_target(target &&
                !target->kernel->process().exited && target->kernel->system_ui_process());
        }
        if (input.host_sample_time && now > *input.host_sample_time)
            frame_work.touch_delay_us += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    now - *input.host_sample_time).count());
        ++frame_work.touch_samples;
        if (native_a32) {
            const auto contact = std::ranges::find(active_contacts, input.contact_id);
            if (tracking_sample) {
                if (contact == active_contacts.end())
                    active_contacts.push_back(input.contact_id);
            } else if (contact != active_contacts.end()) {
                active_contacts.erase(contact);
            }
        }
        const auto timestamp = realtime_pacer && input.host_sample_time
            ? std::optional { realtime_pacer->device_time_at(
                  *input.host_sample_time) }
            : std::nullopt;
        initial_runtime->kernel->enqueue_touch_input(input, timestamp);
    };
    SessionDiagnostics diagnostics { *initial_runtime, runtimes, scheduler,
        display_presenter.get(), output };
    std::vector<XnuScheduledSlice> scheduled_batch;
    scheduled_batch.reserve(execution_channel_count + async_execution);
    // The control owner retains these heap pointers from reservation through
    // preparation. No runtime is retired within a dispatch or refill.
    std::vector<Runtime*> reserved_runtimes(async_execution ? execution_channel_count + 1 : guest_processor_count);
    // Async reservations can reuse virtual processors across independent VMs.
    std::vector<DiagnosticSchedulerDispatchContext> dispatch_contexts(synchronous_jit ? guest_processor_count : 0);
    std::optional<XnuThreadId> deferred_same_vm_thread;
    unsigned deferred_same_vm_skips = 0;
    std::vector<PreparedGuestSlice> prepared_slices;
    if (!async_execution)
        prepared_slices.reserve(execution_channel_count);
    std::vector<GuestExecutionRequest*> execution_requests;
    if (synchronous_jit)
        execution_requests.reserve(execution_channel_count);
    std::vector<XnuThreadId> input_receivers;
    std::optional<std::uint64_t> exclusive_input_generation;
    std::optional<std::tuple<std::uint64_t, std::uint64_t, std::size_t, bool>> input_snapshot_key;
    std::optional<XnuThreadId> native_consumer;
    std::uint32_t receiver_pid {};
    const std::function<void(std::size_t)> collect_input_receiver = [&](std::size_t processor) {
        input_receivers.push_back({ receiver_pid, static_cast<std::uint32_t>(processor) });
    };
    std::vector<std::uint32_t> providers;
    // Cache PID lists only. Neither runnable threads nor kernel/VM pointers
    // survive a dispatch. Each sender contributes once to the direct union.
    struct ProviderRange {
        std::uint32_t sender;
        std::size_t first, count;
        std::uint64_t included {};
    };
    boost::container::small_vector<ProviderRange, 8> provider_ranges;
    std::vector<std::uint32_t> provider_storage;
    std::uint64_t provider_pass {};
    std::uint64_t provider_deadline = EventPollGate::never;
    bool cohort_valid = false;
    // Keep queue order for scheduler arbitration, but index the common PID
    // range once for repeated membership tests during native admission.
    struct DispatchPidIndex {
        std::bitset<RuntimeIndex::fast_pid_limit> bits;
        const std::vector<std::uint32_t>& pids;
        explicit DispatchPidIndex(const std::vector<std::uint32_t>& source) : pids(source) { rebuild(); }
        void rebuild()
        {
            bits.reset();
            for (const auto pid : pids)
                if (pid < bits.size())
                    bits[pid] = true;
        }
        bool contains(std::uint32_t pid) const
        {
            return pid < bits.size() ? bits[pid] : std::ranges::find(pids, pid) != pids.end();
        }
        std::optional<XnuThreadId> oldest(const XnuScheduler& queue,
            std::optional<XnuThreadId> excluded = {}) const
        {
            if (queue.runnable_count() <= pids.size())
                return queue.oldest_runnable_matching([this](auto pid) { return contains(pid); }, excluded);
            return queue.oldest_runnable_thread(std::span<const std::uint32_t> { pids }, excluded);
        }
    };
    // Resample donations on Mach publication before deferring an occupied VM.
    std::optional<XnuThreadId> ipc_dependency_thread;
    std::vector<std::uint32_t> ipc_boosted_pids;
    DispatchPidIndex boost_index { ipc_boosted_pids };
    DispatchPidIndex provider_index { providers };
    DispatchPidIndex cohort_index { boot_cohort };
    // A joined worker can restart the outer loop before dispatch samples
    // donations. Carry that invalidation until an actual collection.
    bool deferred_boosts_dirty = false;
    const auto refresh_ipc_boosts = [&](std::chrono::steady_clock::time_point now) {
        initial_runtime->kernel->collect_foreground_ipc_boosts(now, ipc_boosted_pids);
        boost_index.rebuild();
        deferred_boosts_dirty = false;
    };
    std::vector<std::size_t> pending_event_candidates;
    bool retry_async_shared = false;
    unsigned consecutive_poll_epoch_retries { };
    PollDirtySet::Mask mach_subscribers {};
    std::uint64_t polled_page_completions { };
    std::uint64_t last_input_observed { };
    const auto& hid_queue = initial_runtime->kernel->hid_event_queue();
    std::uint64_t polled_hid_delivery { };
    std::uint64_t local_timer_gen_observed { };
    std::optional<std::uint64_t> local_timer_deadline_observed;
    auto last_async_housekeeping = std::chrono::steady_clock::time_point {};
    auto last_async_ui_poll = std::chrono::steady_clock::time_point {};
    bool interactive_window = false;
    const auto next_async_housekeeping = [&] {
        return last_async_housekeeping + (native_a32 ? NativeProcessRuntime::housekeeping_interval
            : JitLanePolicy::async_round_limit(interactive_window));
    };
    // Retain the type-erased callback as well as the batch buffers. Converting
    // its captured references to std::function on every run allocates a new
    // callback object at each CPU channel handoff.
    const auto collect_control_commands = [&] {
        for (auto& command : live_control->poll())
            pending_control_commands.push_back(std::move(command));
    };
    const auto collect_host_events = [&] {
        // The active window owns Guest state. Collect host events only;
        // Guest injection and commands wait until that ownership returns.
        if (display_presenter && !display_presenter->poll_events())
            hard_stop = true;
        if (live_control)
            collect_control_commands();
    };
    // An empty callback also disables the coordinator's per-window clock
    // samples and timed frontend polls in headless sessions.
    const std::function<void()> service_host = display_presenter || live_control
        ? std::function<void()> { std::cref(collect_host_events) } : std::function<void()> {};

    std::vector<std::uint32_t> active_ui;
    std::optional<std::tuple<std::uint64_t, std::uint32_t, bool, bool>> active_ui_key;
    std::vector<LiveControlCommand> commands;
    std::vector<TouchInput> scheduled_touches;
    std::vector<SystemButtonInput> scheduled_buttons;
    host.run_guest_control(!native_a32, [&](bool independent_event_owner) {
        control_owner = true;
        name_runtime_thread("ilemu-control");
#if defined(__ANDROID__)
        // Android's windowed session has a dedicated guest control thread.
        // Its first guest calls can construct lazy host worker pools.
        if (native_a32 && independent_event_owner)
            reset_android_child_nice();
#endif
        auto* physical_input = PhysicalInput::current;
        const auto next_async_ui_poll = [&] {
            if (!display_presenter && !live_control && !interactive_window)
                return std::chrono::steady_clock::time_point::max();
            return last_async_ui_poll + std::chrono::milliseconds { 1 };
        };
        PhysicalInput::Binding input_binding { physical_input,
            [execution = guest_execution_coordinator.get(), &cancel_idle_purge] {
                cancel_idle_purge();
                execution->notify_host_completion();
                interrupt_gles_host_wait();
            } };
        // Warm native turns can run on this owner. A combined
        // display/control loop can use the same bounded runner exchange
        // as a dedicated owner. The scope restores affinity on return.
        using ControlMode = execution::ExecutorFactory::ControlMode;
        const bool headless = native_a32 && !display_presenter && !live_control;
        const auto execution_scope = native_a32 || independent_event_owner
            ? options.executor_factory.enter_control(native_a32 ? 1U : execution_channel_count,
                  headless ? ControlMode::Headless
                      : native_a32 && guest_processor_count == 1
                          ? ControlMode::InteractiveUniprocessor
                          : ControlMode::Interactive)
            : nullptr;
        bool guest_frame_presented = false;
        bool background_isolated = false;
        bool prime_reserved = false;
        if (native_a32) {
            output.marker("[native-a32] initial-host-channels=" +
                std::to_string(execution_channel_count) +
                " guest-processors=" + std::to_string(guest_processor_count));
        } else if (independent_event_owner) {
            output.marker("[execution] separate-event-owner singleton-on-control=1 multi-control-lane=1");
        }
        if (touch_replay) {
            touch_replay->start();
            refresh_host_control_deadline();
        }

    const JitSliceAccounting jit_accounting { scheduler, guest_execution_policy,
        guest_parallelism_policy, guest_dispatch_policy };
    // Publish profile changes only at a VM-wide execution boundary.
    const auto observe_jit_entry = [&](const PreparedGuestSlice& prepared) {
        if (scheduler_handoff_thread == prepared.scheduled.thread)
            scheduler_handoff_thread.reset();
        auto& runtime = *prepared.runtime;
        const auto& slice_result = prepared.execution.result;
        const auto thread = prepared.scheduled.thread;
        // Only actual service by a different thread honors the callback's yield.
        frame_yield.executed(thread, slice_result.ticks_consumed);
        if (display_yielded_thread && *display_yielded_thread != thread &&
            slice_result.ticks_consumed != 0)
            display_yielded_thread.reset();
        performance_counters().record_diagnostic_input_execute(
            thread.process, thread.thread, prepared.admitted_at);
        if (synchronous_jit && lane_policy.host_mapped && slice_result.translated_code &&
            slice_result.host_execution_ns >
                static_cast<std::uint64_t>(std::chrono::nanoseconds { JitLanePolicy::late }.count()))
            runtime.peer_translation_cooldown =
                std::chrono::steady_clock::now() + JitLanePolicy::cooldown;
        const bool faulted = prepared.execution.error != nullptr ||
            slice_result.file_page_fault.has_value() ||
            slice_result.fault.has_value() ||
            slice_result.architectural_exception.has_value() ||
            !slice_result.exception.empty() ||
            slice_result.debug_breakpoint.has_value();
        if (runtime.shared_jit_lanes) {
            // A quantum or host checkpoint can retire independently. Join
            // only this VM before a deferred trap or other kernel boundary.
            using Reason = Dynarmic::HaltReason;
            if (!faulted && !slice_result.svc &&
                !(slice_result.reason & ~(Reason::UserDefined2 | Reason::CacheInvalidation)))
                return;
            lanes.quiesce_all_lanes(runtime);
        }
        // Faults can install a new exception continuation.
        if (faulted)
            runtime.kernel->invalidate_event_poll();
        const auto generation =
            runtime.memory->translation_profile_mapping_generation();
        if (generation != runtime.translation_profile_mapping_generation) {
            runtime.translation_profile_mapping_generation = generation;
            runtime.cpus->retry_deferred_translation_profile();
            if (runtime.jit_work_signal)
                runtime.jit_work_signal->notify_work();
        }
    };
    std::optional<XnuThreadId> input_preferred_thread;
    std::chrono::steady_clock::time_point input_preference_until {};
    std::optional<std::uint32_t> panel_handoff;
    const auto commit_slices = [&](std::span<PreparedGuestSlice> completed,
        std::size_t entered_lanes, bool display_callback_pending, bool display_callback_work_active,
        std::optional<XnuThreadId> display_inflight_callback_thread) {
        std::uint64_t scheduler_round_ticks = 0;
        // A remote callback can append a joined VM to this suffix. Pop the
        // current entry before dispatch so it cannot account for itself twice.
        pending_kernel_entries = completed;
        while (!pending_kernel_entries.empty()) {
            auto& prepared = pending_kernel_entries.front();
            pending_kernel_entries = pending_kernel_entries.subspan(1);
            if (native_a32) {
                // Direct calls can enter the kernel without returning an SVC.
                // A compute-only worker return just changes scheduler state.
                const auto& result = prepared.execution.result;
                using Reason = Dynarmic::HaltReason;
                if (!prepared.deferred_svc || prepared.runtime->pending_exec || prepared.execution.error ||
                    result.svc || result.fault || result.file_page_fault || result.architectural_exception ||
                    !result.exception.empty() ||
                    (result.reason & ~(Reason::UserDefined2 | Reason::CacheInvalidation)) != Reason {})
                    dispatch_observations_dirty = true;
            }
            // A collected result can outlive its slot. Cancel skipped turns
            // before activation so they never charge context switches or rotation.
            if (async_execution && prepared.execution.skipped_before_entry) {
                if (prepared.runtime->kernel->process().exited) {
                    scheduler.remove_process(prepared.runtime->kernel->process().pid);
                    guest_execution_policy.forget_process(prepared.runtime->kernel->process().pid);
                    guest_parallelism_policy.forget_process(prepared.runtime->kernel->process().pid);
                } else {
                    static_cast<void>(scheduler.cancel_native_slice(prepared.scheduled));
                }
                continue;
            }
            if (async_execution && prepared.deferred_svc &&
                !scheduler.activate_native_slice(prepared.scheduled))
                continue;
            if (!native_a32 && prepared.execution.error)
                std::rethrow_exception(prepared.execution.error);
            auto& runtime = *prepared.runtime;
            if (native_a32) {
                native_process_runtime.record_runner_started(runtime);
                native_process_runtime.record_low_address_assist(runtime,
                    prepared.execution.result.low_address_assisted_instructions);
                if (native_process_runtime.finish_failed_child(
                        prepared.execution.error, runtime, *initial_runtime, scheduler)) {
                    continue;
                }
            }
            const auto* scheduled = &prepared.scheduled;
            if (prepared.execution.skipped_before_entry && runtime.kernel->process().exited) {
                scheduler.remove_process(runtime.kernel->process().pid);
                guest_execution_policy.forget_process(runtime.kernel->process().pid);
                guest_parallelism_policy.forget_process(runtime.kernel->process().pid);
                continue;
            }
            // Direct turns can self-terminate in an immediate SVC. Retain their
            // session tick charge even though the thread has already retired.
            if (!(async_execution && prepared.deferred_svc) && !scheduler.contains(scheduled->thread)) {
                const auto slice_ticks = prepared.execution.result.ticks_consumed;
                scheduler_round_ticks = std::max(scheduler_round_ticks, slice_ticks);
                consumed_ticks += slice_ticks;
                if (bounded_execution)
                    remaining_ticks -= std::min(remaining_ticks, slice_ticks);
                continue;
            }
            if (synchronous_jit && !jit_accounting.commit_entry(*scheduled, prepared.execution,
                    prepared.budget, entered_lanes))
                continue;
            if (async_jit)
                observe_jit_entry(prepared);
            if (native_a32) {
                const auto slot = scheduled->thread.thread;
                auto& credit = runtime.native_compute_credits[slot];
                const auto& native_dispatch = *prepared.execution.native_dispatch;
                // An expired reservation is not evidence that a compute
                // thread has become safe to run on the control owner.
                if (native_dispatch.runs || prepared.execution.result.host_execution_ns ||
                    prepared.execution.result.svc)
                    credit = NativeProcessRuntime::compute_credit(credit, native_dispatch.watchdog_expired,
                        prepared.execution.result.host_execution_ns, native_dispatch.svc_exits,
                        prepared.execution.result.svc.has_value());
            } else if (async_jit) {
                const auto slot = scheduled->thread.thread;
                auto& credit = runtime.native_compute_credits[slot];
                const auto& r = prepared.execution.result;
                const bool pure_compute = !r.svc && !r.fault && !r.file_page_fault &&
                    !r.architectural_exception && r.exception.empty() &&
                    (r.host_yielded || r.ticks_consumed >= prepared.execution.tick_budget);
                credit = pure_compute && r.host_execution_ns >= 1'000'000
                    ? std::min<std::uint8_t>(3, static_cast<std::uint8_t>(credit + 1))
                    : 0;
            }
            const auto index = prepared.thread_index;
            const bool single_step = prepared.execution.single_step;
            auto& cpu = *prepared.execution.cpu;
            auto quantum_ticks = quantum_elapsed_ticks(prepared.execution);
            auto& result = prepared.execution.result;
            const bool entered_guest = !prepared.execution.skipped_before_entry &&
                (result.ticks_consumed || result.svc || result.low_address_assisted_instructions ||
                    (native_a32 && prepared.execution.native_dispatch->runs));
            if (entered_guest && input_preferred_thread == scheduled->thread)
                input_preferred_thread.reset();
            if (entered_guest && panel_handoff == scheduled->thread.process)
                panel_handoff.reset();
            auto host_execution_ns = result.host_execution_ns;
            if (prepared.host_tick_budget_limited &&
                result.ticks_consumed >= prepared.execution.tick_budget)
                result.host_yielded = true;
            if (performance_counters().cpu_source_diagnostics_enabled() &&
                result.svc_calls != 0 && result.ticks_consumed < 10'000U) {
                if (diagnostic_svc_spin_thread != scheduled->thread) {
                    diagnostic_svc_spin_thread = scheduled->thread;
                    diagnostic_svc_spin_calls = 0;
                    diagnostic_svc_spin_report_at = 1'000;
                }
                diagnostic_svc_spin_calls += result.svc_calls;
                if (diagnostic_svc_spin_calls >=
                    diagnostic_svc_spin_report_at) {
                    const auto& registers = cpu.registers();
                    output.line(
                        "[perf] svc-spin pid=" +
                        std::to_string(scheduled->thread.process) +
                        " thread=" + std::to_string(scheduled->thread.thread) +
                        " calls=" + std::to_string(diagnostic_svc_spin_calls) +
                        " r12=" + std::to_string(registers[12]) +
                        " r0=" + std::to_string(registers[0]) +
                        " pc=" + std::to_string(registers[15]) + " lr=" +
                        std::to_string(registers[14]) + " display-pending=" +
                        std::to_string(display_callback_pending));
                    diagnostic_svc_spin_report_at *= 10U;
                }
            } else {
                diagnostic_svc_spin_thread.reset();
                diagnostic_svc_spin_calls = 0;
                diagnostic_svc_spin_report_at = 1'000;
            }
            if (result.file_page_fault)
                runtime.kernel->wait_for_file_page(cpu, *result.file_page_fault);
            if (prepared.deferred_svc && result.svc) {
                // Only the host-mapped JIT policy charges wall time for a
                // deferred syscall. Native credit uses the runner time alone.
                const auto dispatch_started = synchronous_jit && lane_policy.host_mapped
                    ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
                const auto cpu_started = thread_cpu_time ? thread_cpu_time() : 0U;
                // Dispatch can join workers, but cannot admit new ones.
                const bool check_peers = native_a32 && lanes.outstanding() != 0;
                const auto pre_reads = check_peers ? runtime.memory->native_shared_read_mask() : 0U;
                const auto pre_writes = check_peers ? runtime.memory->native_shared_write_mask() : 0U;
                active_thread_accounting = std::pair {
                    scheduled->thread, result.ticks_consumed };
                runtime.kernel->dispatch(cpu, *result.svc);
                performance_counters().record_deferred_serial_svc();
                lanes.finish_suspend_quiesces(runtime_index);
                if (check_peers)
                    lanes.quiesce_conflicts(runtime, pre_reads, pre_writes);
                if (thread_cpu_time)
                    quantum_ticks += cpu_time_ticks(thread_cpu_time() - cpu_started);
                if (synchronous_jit && lane_policy.host_mapped)
                    host_execution_ns += static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - dispatch_started).count());
                active_thread_accounting.reset();
                // UserDefined2 is shared by deferred SVC and host cooperation.
                // The explicit host-only marker remains attached to the result;
                // only the reason explicitly requested by the serial kernel
                // dispatch represents the guest thread's scheduler state here.
                result.reason = cpu.consume_requested_halt_reason();
            }
            if (!runtime.shared_jit_lanes) {
                if (const auto handoff = runtime.kernel->consume_scheduler_handoff(index))
                    scheduler_handoff_thread = *handoff;
            }
            scheduler_round_ticks =
                std::max(scheduler_round_ticks, result.ticks_consumed);
            stopped_pid = runtime.kernel->process().pid;
            stopped_cpu = index;
            // SessionDiagnostics::stopped only reports these two fields.
            // Do not retain a file-page ticket or copy the entire CPU result.
            stopped_result.fault = result.fault;
            stopped_result.exception = result.exception;
            consumed_ticks += result.ticks_consumed;
            if (bounded_execution) {
                remaining_ticks -=
                    std::min(remaining_ticks, result.ticks_consumed);
            }
            bool debug_stop = result.debug_breakpoint.has_value() ||
                              (single_step && !result.file_page_fault);
            std::uint8_t debug_signal = gdb_signal::trap;
            const auto fatal_result = result.fault ||
                                      result.architectural_exception ||
                                      !result.exception.empty() ||
                                      Dynarmic::Has(result.reason,
                                          Dynarmic::HaltReason::UserDefined4);
            auto fatal_signal = gdb_signal::illegal_instruction;
            if (fatal_result) {
                if (result.fault)
                    fatal_signal = gdb_signal::segmentation_fault;
                else if (result.architectural_exception &&
                    result.architectural_exception->kind == CpuException::Kind::Breakpoint)
                    fatal_signal = gdb_signal::trap;
                const auto& registers = cpu.registers();
                std::ostringstream failure;
                failure << (result.fault || result.architectural_exception
                                   ? "[cpu] exception pid=" : "[cpu] fatal pid=")
                        << runtime.kernel->process().pid
                        << " cpu=" << index << " pc=0x" << std::hex
                        << registers[15] << " lr=0x" << registers[14];
                if (result.fault) {
                    failure << " fault=0x" << result.fault->address
                            << " access=0x"
                            << static_cast<unsigned>(result.fault->access)
                            << " size=0x" << result.fault->size;
                }
                if (!result.exception.empty())
                    failure << " exception=\"" << result.exception << '"';
                if (result.architectural_exception) {
                    failure << " exception-kind="
                            << static_cast<unsigned>(result.architectural_exception->kind)
                            << " exception-pc=0x" << result.architectural_exception->pc;
                }
                output.line(failure.str());
            }
            auto completion = native_a32 ? XnuSliceCompletion::HostCooperate
                                         : XnuSliceCompletion::Continue;
            bool scheduler_completed = false;
            if (Dynarmic::Has(
                    result.reason, Dynarmic::HaltReason::UserDefined5)) {
                completion = runtime.kernel->thread_awaits_host(index)
                    ? XnuSliceCompletion::HostAwait : XnuSliceCompletion::Block;
                if (completion == XnuSliceCompletion::HostAwait || result.file_page_fault) {
                    const auto display = runtime.kernel->display_vsync_scheduling_snapshot();
                    runtime.frame_continuation.park(display, index,
                        runtime.kernel->host_wait_ticket(index), std::chrono::steady_clock::now(),
                        result.file_page_fault ? result.file_page_fault->read : nullptr);
                }
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined6) &&
                       runtime.pending_exec) {
                quiesce_vm(runtime.kernel->process().pid);
                auto pending = std::move(*runtime.pending_exec);
                runtime.pending_exec.reset();
                const auto path = std::move(pending.image.requested_path);
                const auto image_epoch =
                    runtime.begin_image_transition(host_resources);
                std::erase(preparing_runtimes, &runtime);
                jit_classes_dirty = true;
                try {
                    if (catalog_maintenance)
                        catalog_maintenance->poll(*initial_runtime->kernel, true);
                    debug_target.notify_exec(runtime.kernel->process().pid);
                    runtime_reaper.retire_exec_image(*runtime.memory);
                    ProcessLoader exec_loader { rootfs, *runtime.memory,
                        guest_architecture, session_catalog ? session_catalog->index() : nullptr,
                        darwin_version, pie_floor };
                    auto loaded = exec_loader.load(
                        std::move(pending.image), pending.environment);
                    if (native_a32)
                        runtime.memory->set_native_image_probe_address(loaded.main_header);
                    runtime.kernel->set_process_arguments(
                        loaded.arguments, pending.environment);
                    runtime.kernel->set_process_image(path,
                        loaded.executable.code_signature_entitlements(),
                        &loaded.dynamic_linker, &loaded.executable);
                    observe_ui_image(runtime.kernel->process().pid, loaded.executable_path);
                    runtime.kernel->prepare_exec(pending.processor);
                    auto& exec_cpu = runtime.cpus->cpu(pending.processor);
                    exec_cpu.reset();
                    exec_cpu.registers()[13] = loaded.stack_pointer;
                    exec_cpu.registers()[15] = loaded.entry_point;
                    exec_cpu.set_cpsr(0x10);
                    const auto process_id = runtime.kernel->process().pid;
                    const auto exec_foreground = initial_runtime->kernel->foreground_activity();
                    const bool transition_destination =
                        exec_foreground.transitioning && exec_foreground.process == process_id;
                    const auto exec_active_process =
                        initial_runtime->kernel->active_client_process_id();
                    const auto interactive_activation =
                        transition_destination || exec_active_process == process_id;
                    apply_jit_runtime_class(runtime, JitClassTransition::ReplacedImage,
                        interactive_activation, std::chrono::steady_clock::now());
                    refresh_dispatch_task(runtime);
                    assign_jit_process_profile(runtime, loaded,
                        precompile_phase_for_lifecycle(interactive_activation));
                    runtime.kernel->install_loaded_image_hle(
                        exec_cpu, std::make_shared<MachOImage>(std::move(loaded.executable)));
                    runtime.kernel->install_loaded_image_hle(
                        exec_cpu, std::make_shared<MachOImage>(std::move(loaded.dynamic_linker)));
                    precompile_startup_profile(runtime, loaded.executable_path);
                    observe_runtime_jit_memory_counted(runtime);
                    runtime.activate_image_epoch(image_epoch);
                    static_cast<void>(scheduler.complete_slice(
                        scheduled->thread,
                        XnuSliceCharge { result.ticks_consumed, quantum_ticks },
                        XnuSliceCompletion::Block,
                        XnuTimeAccounting::Deferred));
                    static_cast<void>(scheduler.replace_process_threads(
                        scheduled->thread, runtime.kernel->process().thread_base_priority,
                        pending_thread_ticks));
                    if (native_thread_qos) {
                        const auto& policy = *runtime.kernel->process().execution_policy;
                        scheduler.set_task_qos_policy(process_id, policy.qos_policy());
                        static_cast<void>(scheduler.set_requested_qos(
                            scheduled->thread, policy.main_thread_qos()));
                    } else if (runtime.kernel->process().execution_policy->type() ==
                        DarwinProcessType::LegacyAppleDaemon) {
                        static_cast<void>(scheduler.set_legacy_daemon_background(
                            scheduled->thread, runtime.kernel->process().thread_base_priority,
                            true));
                    }
                    guest_execution_policy.forget_process(
                        runtime.kernel->process().pid);
                    guest_parallelism_policy.forget_process(
                        runtime.kernel->process().pid);
                    std::fill(runtime.allocated.begin(),
                        runtime.allocated.end(), false);
                    runtime.allocated[pending.processor] = true;
                    const bool prepare_launch = begin_native_launch(runtime, loaded.executable_path,
                        transition_destination, std::ranges::find(loaded.arguments, "--suspended") != loaded.arguments.end());
                    if (prepare_launch || native_boot.ui_ready)
                        prepare_execution(&runtime, image_epoch, scheduled->thread.thread, transition_destination, false,
                            !prepare_launch && !interactive_activation);
                    scheduler_completed = true;
                } catch (const std::exception& error) {
                    output.line("[process] exec failed pid=" +
                                std::to_string(runtime.kernel->process().pid) +
                                " path=" + path +
                                " error=" + error.what());
                    runtime.kernel->exit_process(127);
                    completion = XnuSliceCompletion::Terminate;
                }
            } else if (fatal_result) {
                if (gdb_server) {
                    debug_stop = true;
                    debug_signal = fatal_signal;
                } else if (runtime.kernel->handle_cpu_exception(cpu, result)) {
                    completion = runtime.kernel->process().exited
                        ? XnuSliceCompletion::Terminate
                        : runtime.kernel->cpu_exception_pending(index)
                            ? XnuSliceCompletion::Block : XnuSliceCompletion::Continue;
                } else if (runtime.kernel->process().pid !=
                           initial_runtime->kernel->process().pid) {
                    runtime.kernel->exit_process(
                        0, fatal_signal);
                    completion = XnuSliceCompletion::Terminate;
                } else {
                    if (native_a32)
                        runtime.kernel->exit_process(0, fatal_signal);
                    completion = XnuSliceCompletion::Terminate;
                    hard_stop = true;
                }
            } else if (Dynarmic::Has(result.reason,
                           Dynarmic::HaltReason::CacheInvalidation)) {
                // Dynarmic may return after completing a shared code-cache
                // invalidation at a safe host boundary. This is not a guest
                // wait or scheduler state transition; resume the same runnable
                // slice.
                completion = XnuSliceCompletion::Continue;
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined1)) {
                completion = XnuSliceCompletion::Terminate;
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined8)) {
                if (const auto request =
                        runtime.kernel->consume_scheduler_yield(index);
                    request) {
                    if (performance_counters()
                            .cpu_source_diagnostics_enabled() &&
                        display_callback_pending &&
                        diagnostic_display_yield_count++ < 32U) {
                        output.line(
                            "[perf] display-yield source=" +
                            std::to_string(scheduled->thread.process) + ":" +
                            std::to_string(scheduled->thread.thread) +
                            " handoff=" +
                            (scheduler_handoff_thread
                                    ? std::to_string(
                                          scheduler_handoff_thread->process) +
                                          ":" +
                                          std::to_string(
                                              scheduler_handoff_thread->thread)
                                    : "none") +
                            " depress=" + std::to_string(request->depress));
                    }
                    if (request->depress) {
                        const auto duration_ticks = duration_to_guest_ticks(
                            request->duration_milliseconds,
                            xnu::scheduler::milliseconds_per_second,
                            guest_ticks_per_second);
                        static_cast<void>(scheduler.depress(
                            scheduled->thread, duration_ticks));
                    }
                }
                completion = XnuSliceCompletion::Yield;
            } else if (result.host_yielded) {
                // Host cooperation is not a Guest AST or a guest scheduler
                // yield. Preserve the current quantum and priority while
                // releasing only the emulator's queue-head continuation so an
                // equal-priority peer can run after a wall-time-expensive
                // translation or immediate SVC.
                completion = XnuSliceCompletion::HostCooperate;
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined2)) {
                // XNU AST preemption retains the current quantum. The
                // scheduler requeues this thread at the head of its
                // priority, while a higher priority still wins selection.
                completion = XnuSliceCompletion::Continue;
            } else if (result.ticks_consumed == 0 && !debug_stop &&
                !(native_a32 && result.svc)) {
                // A runnable CPU returning without executing an instruction
                // and without a classified wait/exit/fault would otherwise
                // make the unbounded scheduler spin forever. This is an
                // internal emulation failure, not a normal stop condition.
                std::ostringstream error;
                error << "scheduler made no progress for pid="
                      << runtime.kernel->process().pid << " cpu=" << index
                      << " pc=0x" << std::hex << cpu.registers()[15]
                      << " halt_reason=0x"
                      << static_cast<std::uint64_t>(result.reason);
                throw std::runtime_error { error.str() };
            }
            if (!native_a32 && completion == XnuSliceCompletion::Yield &&
                (runtime.frame_continuation.resumed(index) ||
                    display_inflight_callback_thread == scheduled->thread)) {
                frame_yield.record(scheduled->thread, runtime.kernel->display_vsync_scheduling_snapshot());
            }
            if (native_a32 && completion == XnuSliceCompletion::Yield) {
                native_event_yielded_thread = scheduled->thread;
            } else if (completion == XnuSliceCompletion::Yield &&
                frame_yield.issuer() != scheduled->thread && display_callback_work_active &&
                ((display_urgent_thread &&
                     *display_urgent_thread == scheduled->thread) ||
                    (display_urgent_receiver_thread &&
                        *display_urgent_receiver_thread == scheduled->thread) ||
                    (display_inflight_callback_thread &&
                        *display_inflight_callback_thread ==
                            scheduled->thread))) {
                // A receiver can yield before any frame has begun. Keep
                // this short-lived handoff separate from a frame yield.
                display_yielded_thread = scheduled->thread;
            }
            if (!scheduler_completed) {
                if (async_jit) {
                    auto& empty = runtime.empty_cooperations[index];
                    if (completion == XnuSliceCompletion::HostCooperate && !result.ticks_consumed)
                        empty = std::min<std::uint8_t>(3, empty + 1);
                    else
                        empty = 0;
                } else if (synchronous_jit && lane_policy.host_mapped) {
                    completion = guest_execution_policy.observe(scheduled->thread,
                        completion, result.translated_code, host_execution_ns,
                        prepared.execution.host_slice_budget, result.ticks_consumed,
                        prepared.execution.host_deadline);
                }
                const auto slice_completed = scheduler.complete_slice(
                    scheduled->thread,
                    XnuSliceCharge { result.ticks_consumed, quantum_ticks }, completion,
                    XnuTimeAccounting::Deferred);
                if (slice_completed && completion == XnuSliceCompletion::Block) {
                    dispatch_observations_dirty = true;
                    runtime.kernel->notify_thread_blocked(index);
                    // A new wait can donate to a different provider between
                    // chunks. Revisit just this sender, including new children.
                    const auto pid = scheduled->thread.process;
                    if (!trim_senders.empty() && std::ranges::find(trim_senders, pid) == trim_senders.end())
                        trim_senders.push_back(pid);
                }
                if (completion == XnuSliceCompletion::Terminate &&
                    runtime.kernel->process().exited) {
                    quiesce_vm(runtime.kernel->process().pid);
                    scheduler.remove_process(runtime.kernel->process().pid);
                    guest_execution_policy.forget_process(
                        runtime.kernel->process().pid);
                    guest_parallelism_policy.forget_process(
                        runtime.kernel->process().pid);
                }
            }
            if (gdb_server && gdb_server->poll_interrupt()) {
                debug_stop = true;
                debug_signal = gdb_signal::interrupt;
            }
            if (debug_stop && gdb_server && !hard_stop) {
                const GdbThreadId stopped_thread {
                    runtime.kernel->process().pid,
                    static_cast<std::uint32_t>(index + 1U)
                };
                debug_target.set_current_thread(stopped_thread);
                auto request = gdb_server->command_loop(
                    debug_target, stopped_thread, debug_signal, true);
                if (request.kind == GdbResumeKind::Detach) {
                    debug_target.remove_all_breakpoints();
                    gdb_server->detach();
                    gdb_server.reset();
                    debug_request.reset();
                    for (auto& candidate : runtimes) {
                        for (std::size_t processor = 0;
                            processor < candidate->cpus->size(); ++processor) {
                            candidate->cpus->cpu(processor)
                                .set_debug_breakpoints_enabled(false);
                        }
                    }
                } else if (request.kind == GdbResumeKind::Kill) {
                    hard_stop = true;
                } else {
                    debug_request = request;
                    if (fatal_result &&
                        request.kind == GdbResumeKind::Continue &&
                        runtime.kernel->process().pid !=
                            initial_runtime->kernel->process().pid) {
                        runtime.kernel->exit_process(0,
                            fatal_signal);
                        scheduler.remove_process(
                            runtime.kernel->process().pid);
                        guest_execution_policy.forget_process(
                            runtime.kernel->process().pid);
                        guest_parallelism_policy.forget_process(
                            runtime.kernel->process().pid);
                    }
                }
            }
            if (hard_stop && !async_execution)
                break;
        }
        pending_kernel_entries = {};
        return scheduler_round_ticks;
    };
    const auto commit_ready = [&] {
        if (lanes.ready.empty())
            return;
        commit_slices(lanes.ready, 0, false, false, {});
        lanes.ready.clear();
    };
    const auto drain_all_and_commit = [&] {
        if (lanes.outstanding())
            lanes.drain();
        commit_ready();
    };
    const auto activation_prepare_lead =
        JitWorkScheduler::activation_preparation_window(translation_lanes);
    using DisplaySnapshot = CompatibilityKernel::DisplayVSyncSchedulingSnapshot;
    const DisplaySnapshot empty_display_snapshot;
    // SwapEnd retires the panel callback before the client gets its turn.
    // Keep only pulse timing across turns, never a runnable thread or VM.
    DisplaySnapshot last_panel_edge;
    std::uint32_t last_panel_pid {};
    // An ordinary panel turn offers one handoff. SwapEnd replaces it with
    // a bounded commit window that can span several client reservations.
    std::optional<std::uint32_t> completed_panel_turn;
    std::optional<std::uint32_t> swapped_panel;
    // NotifyFunc can retire before the run loop lays out and commits its
    // transaction. Retain timing by client, never a runnable-thread hint.
    struct ClientCommit {
        std::uint32_t pid;
        std::uint64_t edge {};
        std::chrono::steady_clock::time_point until {};
    };
    std::vector<ClientCommit> client_commits;
    std::chrono::steady_clock::time_point forwarded_input_until {};
    const auto client_commit = [&](std::uint32_t pid) -> ClientCommit& {
        for (auto& commit : client_commits)
            if (commit.pid == pid)
                return commit;
        return client_commits.emplace_back(ClientCommit { pid });
    };
    struct ProcessDisplaySnapshot {
        explicit ProcessDisplaySnapshot(CompatibilityKernel& kernel)
            : pid(kernel.process().pid), display(kernel.display_vsync_scheduling_snapshot()) {}

        std::uint32_t pid;
        DisplaySnapshot display;
    };
    boost::container::small_vector<ProcessDisplaySnapshot, 4> display_snapshots;
    std::optional<ProcessDisplaySnapshot> urgent_snapshot;
    std::uint64_t observed_mach_generation {};
    std::vector<std::uint32_t> resumed_native_frames;
    CompatibilityKernel::ForegroundActivity foreground;
    std::optional<std::uint32_t> active_process;
    // Only the control owner tracks parked images. They do not block other
    // threads of the same VM, including launchd's Mach receivers.
    struct DeferredImageRuntime {
        Runtime* runtime;
        bool retry {};
    };
    std::vector<DeferredImageRuntime> deferred_image_runtimes;
    bool defer_background_image = false;
    const auto ui_launch = [&](const NativeLaunch& launch, const Runtime& vm,
                               std::optional<std::uint32_t> destination) {
        return vm.spawn_boost_until && !vm.task_suspended &&
            (!native_boot.ui_ready || launch.ui_destination || launch.pid == destination ||
                app_type(vm.kernel->process().execution_policy->type()));
    };
    const auto critical_image_owner = [&](const Runtime& vm, const Runtime* panel,
                                          std::optional<std::uint32_t> active,
                                          std::optional<std::uint32_t> destination) {
        const auto& task = vm.kernel->process();
        const auto pid = task.pid;
        return pid == active || pid == destination || pid == springboard_pid || pid == backboardd_pid ||
            &vm == panel || app_type(task.execution_policy->type()) ||
            task.execution_policy->importance()->boosted() || boost_index.contains(pid) ||
            provider_index.contains(pid);
    };
    bool refill_workers = false;
    GuestDispatchObservation ordinary_dispatch {};
    GuestDispatchObservation hinted_dispatch {};
    while ((!bounded_execution || remaining_ticks != 0) &&
           !initial_runtime->kernel->process().exited && !hard_stop &&
           !host.stop_requested()) {
        SerialPhaseDiagnostics serial_phase { output };
        lanes.finish_suspend_quiesces(runtime_index);
        lanes.try_collect();
        commit_ready();
        if (!async_execution) {
            execution_requests.clear();
            prepared_slices.clear();
        }
        scheduled_batch.clear();
        serial_phase.detail("release-execution");
        {
            std::optional<PerformanceLatencyScope> latency;
            if (performance_counters().cpu_source_diagnostics_enabled())
                latency.emplace(PerfLatencyKind::RuntimeHostCompletions);
            guest_execution_coordinator->poll_host_completions();
        }
        // Sample before draining the mailbox. Never rebase at dispatch:
        // publication after the drain must interrupt even an unstarted turn.
        const auto current_host_activity = host_activity_generation.load(std::memory_order_acquire);
        const auto peer_observed = peer_activity_generation.load(std::memory_order_acquire);
        const auto input_observed = physical_input ? physical_input->generation.generation() : 0U;
        const auto presented_before_poll = display_state->presented_frames();
        const auto current_page_completions = indexed_polling
            ? poll_dirty->page_completions.load(std::memory_order_acquire) : 0U;
        auto& poll_kernel = *initial_runtime->kernel;
        auto loop_host_now = native_a32 ? poll_kernel.sample_host_time() : std::chrono::steady_clock::now();
        // A whole batch may finish together. Keep its refill window open
        // while there is runnable work, but always poll fully before idle.
        const bool worker_refill = native_a32
            ? NativeProcessRuntime::refill_candidate(refill_workers, lanes.outstanding(),
                scheduler.runnable_count(), loop_host_now, last_async_housekeeping)
            : async_jit && (lanes.outstanding() || (refill_workers && scheduler.runnable_count())) &&
                loop_host_now < next_async_housekeeping();
        const bool refill_candidate = worker_refill && indexed_polling && previous_poll_epoch &&
            !poll_reindex && indexed_runtime_count == runtimes.size() &&
            runtimes.size() <= PollDirtySet::capacity &&
            pending_control_commands.empty() && !quit_after_snapshots &&
            input_observed == last_input_observed &&
            presented_before_poll == observed_display_submissions &&
            (!next_retirement || loop_host_now < *next_retirement) &&
            !poll_dirty->exits_pending.load(std::memory_order_acquire) &&
            !poll_dirty->waits_pending.load(std::memory_order_acquire) &&
            (!native_a32 || (current_host_activity == polled_host_activity_generation &&
                current_page_completions == polled_page_completions &&
                (native_boot.ui_ready || poll_kernel.mach_message_generation() == previous_mach_poll) &&
                poll_kernel.poll_epoch() == *previous_poll_epoch));
        // Full turns sample the clock and deadlines after host service.
        const auto loop_guest_now_est = !refill_candidate ? 0U : realtime_pacer
            ? realtime_pacer->device_time_at(loop_host_now) : poll_kernel.current_absolute_time();
        const auto vsync_deadline_now = refill_candidate ? poll_kernel.next_display_vsync_deadline() : std::nullopt;
        bool fast_refill = refill_candidate &&
            (!native_a32 || poll_kernel.next_file_poll_deadline(loop_host_now) > loop_host_now) &&
            (!host_control_deadline || loop_host_now < *host_control_deadline) &&
            (!local_timer_deadline_observed || loop_guest_now_est < *local_timer_deadline_observed) &&
            (!vsync_deadline_now || loop_guest_now_est < *vsync_deadline_now) &&
            (!next_sibling_local_timer_deadline || loop_guest_now_est < *next_sibling_local_timer_deadline) &&
            poll_kernel.local_device_timer_generation_snapshot() == local_timer_gen_observed;
        if (fast_refill) {
            const auto shared = poll_kernel.shared_timer_deadline_snapshot();
            fast_refill = !shared.deadline || loop_guest_now_est < *shared.deadline;
        }
        if (input_preferred_thread && (loop_host_now >= input_preference_until ||
                !scheduler.contains(*input_preferred_thread)))
            input_preferred_thread.reset();
        const auto synchronize_turn = [&] {
            const auto loop_guest_now = realtime_pacer
                ? realtime_pacer->device_time_at(loop_host_now) : initial_runtime->kernel->current_absolute_time();
            synchronize_device_time_to_host(loop_guest_now);
            synchronize_scheduler_time(std::max(loop_guest_now, initial_runtime->kernel->last_absolute_time()));
        };
        bool host_phase_ran = false;
        if (!fast_refill) {
            last_input_observed = input_observed;
            last_async_housekeeping = loop_host_now;
            synchronize_turn();
            serial_phase.detail("host-completions-and-clock");
            observe_transition_stability();
            serial_phase.detail("transition");
        }
        // An empty frontend poll must not advance the shared poll epoch.
        const bool ui_refill = fast_refill && loop_host_now >= next_async_ui_poll();
        if (!fast_refill || ui_refill) {
            last_async_ui_poll = loop_host_now;
            if (display_presenter && !display_presenter->poll_events()) {
                hard_stop = true;
                break;
            }
            if (display_presenter) {
                for (const auto& input : display_presenter->take_text_events()) {
                    host_phase_ran = true;
                    note_interactive_host_activity();
                    static_cast<void>(
                        initial_runtime->kernel->enqueue_text_input(input.utf8));
                }
                for (const auto& input : display_presenter->take_touch_events()) {
                    host_phase_ran = true;
                    note_interactive_host_activity();
                    enqueue_sampled_touch(input);
                    if ((input.phase == TouchPhase::Up || input.phase == TouchPhase::Cancel) &&
                        active_contacts.empty())
                        mark_transition_input_complete("touch");
                }
                for (const auto& input : display_presenter->take_button_events()) {
                    host_phase_ran = true;
                    cancel_pending_unlock(input.button);
                    note_interactive_host_activity();
                    initial_runtime->kernel->enqueue_system_button(input);
                    if (input.phase == SystemButtonPhase::Up)
                        mark_transition_input_complete("button");
                }
                for (const auto& input :
                    display_presenter->take_ringer_switch_events()) {
                    static_cast<void>(input);
                    host_phase_ran = true;
                    note_interactive_host_activity();
                    initial_runtime->kernel->toggle_ringer_switch();
                }
            }
            if (ui_refill && live_control)
                collect_control_commands();
            if (host_phase_ran || !pending_control_commands.empty())
                fast_refill = false;
        }
        // The earliest scheduled input already bounds both execution and
        // wait. Skip per-queue clock reads when even the next full poll is
        // earlier. Always recheck near an edge or after a frontend call.
        const bool input_due = !native_a32 || !fast_refill || ui_refill || !host_control_deadline ||
            *host_control_deadline <= next_async_housekeeping();
        if (input_due && (touch_replay || !live_touch_scheduler.empty() || !live_button_scheduler.empty() ||
                pending_home_wake || pending_touch_input_completion || pending_button_input_completion)) {
            if (touch_replay && !touch_replay->empty()) {
                for (const auto& input : touch_replay->poll()) {
                    host_phase_ran = true;
                    note_interactive_host_activity();
                    enqueue_sampled_touch(input);
                }
            }
            live_touch_scheduler.poll(scheduled_touches);
            for (const auto& input : scheduled_touches) {
                host_phase_ran = true;
                note_interactive_host_activity();
                enqueue_sampled_touch(input);
            }
            if (pending_touch_input_completion && live_touch_scheduler.empty()) {
                host_phase_ran = true;
                mark_transition_input_complete(*pending_touch_input_completion);
                pending_touch_input_completion.reset();
            }
            if (pending_home_wake) {
                auto& wake = *pending_home_wake;
                // On a cold launch the first guest swap can arrive seconds
                // after the wake request. Start the settle delay only once
                // both the panel and a new guest frame are available.
                if (loop_host_now >= wake.deadline) {
                    if (wake.awaiting_frame_after) {
                        output.marker("[control] unlock cancelled: display wake timed out");
                    } else if (initial_runtime->kernel->display_powered_on()) {
                        live_button_scheduler.schedule_press(SystemButton::Home, {}, wake.hold);
                    }
                    pending_home_wake.reset();
                    host_phase_ran = true;
                } else if (wake.awaiting_frame_after &&
                           presented_before_poll != *wake.awaiting_frame_after &&
                           initial_runtime->kernel->display_powered_on()) {
                    wake.awaiting_frame_after.reset();
                    wake.deadline = loop_host_now + wake.delay;
                    host_phase_ran = true;
                }
            }
            live_button_scheduler.poll(scheduled_buttons);
            for (const auto& input : scheduled_buttons) {
                host_phase_ran = true;
                note_interactive_host_activity();
                initial_runtime->kernel->enqueue_system_button(input);
                output.marker("[control] scheduled button event queued");
            }
            if (pending_button_input_completion && !pending_home_wake && live_button_scheduler.empty()) {
                host_phase_ran = true;
                mark_transition_input_complete(*pending_button_input_completion);
                pending_button_input_completion.reset();
            }
            if (host_phase_ran)
                fast_refill = false;
        }
        if (!fast_refill) {
            serial_phase.detail("frontend");
            if (catalog_maintenance && loop_host_now >= next_catalog_poll) {
                host_phase_ran = true;
                const auto catalog_now = loop_host_now;
                const bool quiet =
                    (!physical_input || physical_input->generation.generation() == input_observed) &&
                    catalog_now - std::max(last_display_submission,
                        last_interactive_host_activity) >= std::chrono::seconds { 1 };
                catalog_maintenance->poll(*initial_runtime->kernel,
                    scheduler.runnable_count() == 0, quiet ? CatalogMaintenance::PollMode::Quiet
                                                           : CatalogMaintenance::PollMode::Interactive);
                next_catalog_poll = catalog_now + std::chrono::milliseconds { 16 };
            }
            serial_phase.detail("catalog");
            if (live_control && !quit_after_snapshots) {
                if (!ui_refill)
                    collect_control_commands();
                commands.swap(pending_control_commands);
                for (const auto& command : commands) {
                    host_phase_ran = true;
                    switch (command.kind) {
                    case LiveControlCommandKind::InstallApplication:
                        install_session_application(command.installation, rootfs,
                            darwin_version, guest_architecture, runtimes, output);
                        break;
                    case LiveControlCommandKind::Text:
                        note_interactive_host_activity();
                        output.marker(initial_runtime->kernel->enqueue_text_input(
                                          command.message)
                                          ? "[control] text queued"
                                          : "[control] text rejected: invalid text "
                                            "or unavailable input route");
                        break;
                    case LiveControlCommandKind::Touch:
                        note_interactive_host_activity();
                        enqueue_sampled_touch(command.touch);
                        output.marker("[control] touch queued");
                        mark_transition_input_complete("touch");
                        break;
                    case LiveControlCommandKind::Gesture:
                        note_interactive_host_activity();
                        // Display power does not prove that the firmware is awake.
                        // Keep unlock's physical HOME and swipe sequence together.
                        if (command.wake_display) {
                            initial_runtime->kernel->enqueue_system_button(
                                SystemButtonInput {
                                    SystemButton::Home, SystemButtonPhase::Down });
                            initial_runtime->kernel->enqueue_system_button(
                                SystemButtonInput {
                                    SystemButton::Home, SystemButtonPhase::Up });
                            output.marker(
                                "[control] home requested before unlock gesture");
                        }
                        pending_touch_input_completion = "gesture";
                        live_touch_scheduler.schedule(command.gesture);
                        // Preserve control command order. In particular, "tap"
                        // followed by "lock" begins the touch before the button
                        // barrier even though the remainder of the gesture is paced
                        // over later host iterations.
                        live_touch_scheduler.poll(scheduled_touches);
                        for (const auto& input : scheduled_touches) {
                            enqueue_sampled_touch(input);
                        }
                        output.marker("[control] gesture=" + command.message +
                                    " scheduled events=" +
                                    std::to_string(command.gesture.size()));
                        if (live_touch_scheduler.empty()) {
                            mark_transition_input_complete(
                                *pending_touch_input_completion);
                            pending_touch_input_completion.reset();
                        }
                        break;
                    case LiveControlCommandKind::Button:
                        cancel_pending_unlock(command.system_button.button);
                        note_interactive_host_activity();
                        initial_runtime->kernel->enqueue_system_button(
                            command.system_button);
                        output.marker("[control] button event queued");
                        mark_transition_input_complete("button");
                        break;
                    case LiveControlCommandKind::ButtonHold:
                        cancel_pending_unlock(command.system_button.button);
                        note_interactive_host_activity();
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput { command.system_button.button,
                                SystemButtonPhase::Down });
                        live_button_scheduler.schedule(
                            command.system_button, command.button_hold);
                        pending_button_input_completion = "button-hold";
                        output.marker("[control] button hold scheduled duration-ms=" +
                                    std::to_string(command.button_hold.count()));
                        if (live_button_scheduler.empty()) {
                            mark_transition_input_complete(
                                *pending_button_input_completion);
                            pending_button_input_completion.reset();
                        }
                        break;
                    case LiveControlCommandKind::ButtonClicks:
                        cancel_pending_unlock(command.system_button.button);
                        note_interactive_host_activity();
                        live_button_scheduler.schedule_clicks(
                            command.system_button.button, command.button_click_count);
                        pending_button_input_completion = "button-clicks";
                        output.marker("[control] button clicks scheduled count=" +
                            std::to_string(command.button_click_count));
                        break;
                    case LiveControlCommandKind::UnlockHome: {
                        note_interactive_host_activity();
                        const auto sequence = display_state->presented_frames();
                        const bool waking = !initial_runtime->kernel->display_powered_on();
                        initial_runtime->kernel->enqueue_system_button(
                            { SystemButton::Home, SystemButtonPhase::Down });
                        initial_runtime->kernel->enqueue_system_button(
                            { SystemButton::Home, SystemButtonPhase::Up });
                        pending_home_wake = PendingHomeWake {
                            waking ? std::optional { sequence } : std::nullopt,
                            loop_host_now + (waking ? std::chrono::seconds { 30 } : command.button_delay),
                            command.button_delay, command.button_hold };
                        pending_button_input_completion = "unlock";
                        output.marker("[control] unlock=press-home wake=1");
                        break;
                    }
                    case LiveControlCommandKind::Home:
                        cancel_pending_unlock(SystemButton::Home);
                        note_interactive_host_activity();
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput {
                                SystemButton::Home, SystemButtonPhase::Down });
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput {
                                SystemButton::Home, SystemButtonPhase::Up });
                        output.marker("[control] home requested");
                        mark_transition_input_complete("home");
                        break;
                    case LiveControlCommandKind::Lock:
                        cancel_pending_unlock(SystemButton::Lock);
                        note_interactive_host_activity();
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput {
                                SystemButton::Lock, SystemButtonPhase::Down });
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput {
                                SystemButton::Lock, SystemButtonPhase::Up });
                        output.marker("[control] display lock requested");
                        mark_transition_input_complete("lock");
                        break;
                    case LiveControlCommandKind::VolumeUp:
                    case LiveControlCommandKind::VolumeDown: {
                        note_interactive_host_activity();
                        const auto button =
                            command.kind == LiveControlCommandKind::VolumeUp
                                ? SystemButton::VolumeUp
                                : SystemButton::VolumeDown;
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput { button, SystemButtonPhase::Down });
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput { button, SystemButtonPhase::Up });
                        output.marker(command.kind == LiveControlCommandKind::VolumeUp
                                        ? "[control] volume up requested"
                                        : "[control] volume down requested");
                        mark_transition_input_complete("volume");
                        break;
                    }
                    case LiveControlCommandKind::RingerRing:
                    case LiveControlCommandKind::RingerSilent: {
                        note_interactive_host_activity();
                        const auto active =
                            command.kind == LiveControlCommandKind::RingerRing;
                        initial_runtime->kernel->set_ringer_switch_active(active);
                        output.marker(active ? "[control] ringer set to ring"
                                           : "[control] ringer set to silent");
                        break;
                    }
                    case LiveControlCommandKind::Snapshot: {
                        snapshots.submit(command.path,
                            initial_runtime->kernel->capture_display_frame());
                        break;
                    }
                    case LiveControlCommandKind::SnapshotSequence: {
                        if (command.snapshot_count >
                            SessionSnapshots::maximum_scheduled -
                                scheduled_snapshots.size()) {
                            output.marker("[control] error: snapshot schedule is full");
                            break;
                        }
                        const auto start = std::chrono::steady_clock::now();
                        for (std::size_t index = 0; index < command.snapshot_count;
                            ++index) {
                            std::ostringstream suffix;
                            suffix << '-' << std::setfill('0') << std::setw(4)
                                   << index << ".ppm";
                            scheduled_snapshots.emplace_back(
                                start + command.snapshot_interval * index,
                                command.path.string() + suffix.str());
                        }
                        std::stable_sort(scheduled_snapshots.begin(),
                            scheduled_snapshots.end(),
                            [](const auto& left, const auto& right) {
                                return left.first < right.first;
                            });
                        output.marker(
                            "[control] snapshot-sequence prefix=" +
                            command.path.string() + " interval-ms=" +
                            std::to_string(command.snapshot_interval.count()) +
                            " count=" + std::to_string(command.snapshot_count));
                        break;
                    }
                    case LiveControlCommandKind::PerfBegin:
                        if (!performance_counters().enabled()) {
                            output.marker("[control] error: perf-begin requires "
                                        "--perf-summary");
                        } else if (display_performance_window) {
                            output.marker("[control] error: perf window already "
                                        "active label=" +
                                        *display_performance_window);
                        } else {
                            if (display_presenter)
                                display_presenter->flush_presentation();
                            if (!native_code_map_output.empty())
                                capture_native_code_map_begin();
                            if (!performance_counters().begin_display_window()) {
                                output.marker(
                                    "[control] error: perf window could not begin");
                            } else {
                                if (performance_counters()
                                        .cpu_source_diagnostics_configured()) {
                                    scheduler.set_dispatch_diagnostics(true);
                                }
                                display_performance_window = command.message;
                                if (native_a32)
                                    native_process_runtime.begin_display_window();
                                frame_work.consume();
                                execution::native_traps.consume();
                                frame_work_active.store(native_a32, std::memory_order_relaxed);
                                execution::native_traps.active.store(native_a32, std::memory_order_relaxed);
                                // A formal no-content performance window must not
                                // fall back to the headless presenter's per-frame
                                // PNG writes. The first frame was already captured
                                // before the animation window, and explicit
                                // snapshots use their own presenter below.
                                if (frame_file_presenter &&
                                    command.message == "animation")
                                    frame_file_presenter->set_enabled(false);
                                if (realtime_pacer) {
                                    display_clock_window = DisplayClockWindow {
                                        std::chrono::steady_clock::now(),
                                        initial_runtime->kernel
                                            ->current_absolute_time(),
                                        realtime_pacer
                                            ->allowed_device_monotonic_time()
                                    };
                                }
                                output.marker("[control] perf-begin label=" +
                                              command.message);
                            }
                        }
                        break;
                    case LiveControlCommandKind::PerfEnd:
                        if (!display_performance_window) {
                            output.marker("[control] error: no active perf window");
                        } else {
                            const auto clock_ended_at =
                                std::chrono::steady_clock::now();
                            const auto guest_ended_at =
                                initial_runtime->kernel->current_absolute_time();
                            const auto pacer_ended_at =
                                realtime_pacer
                                    ? realtime_pacer
                                          ->allowed_device_monotonic_time()
                                    : 0U;
                            if (performance_counters()
                                    .cpu_source_diagnostics_configured()) {
                                scheduler.set_dispatch_diagnostics(false);
                            }
                            if (display_presenter)
                                display_presenter->flush_presentation();
                            const auto snapshot =
                                performance_counters().end_display_window();
                            if (snapshot) {
                                auto summary = format_display_performance_summary(
                                    *snapshot, *display_performance_window);
                                if (native_a32)
                                    summary += native_process_runtime.display_window_summary() + frame_work.consume() +
                                        execution::native_traps.consume();
                                output.line(summary);
                                if (native_a32)
                                    native_process_runtime.report_window();
                            } else {
                                output.marker(
                                    "[control] error: perf window could not end");
                            }
                            write_native_code_map(*display_performance_window,
                                clock_ended_at);
                            if (display_clock_window) {
                                const auto host_elapsed =
                                    static_cast<std::uint64_t>(
                                        std::chrono::duration_cast<
                                            std::chrono::nanoseconds>(
                                            clock_ended_at -
                                            display_clock_window->started_at)
                                            .count());
                                const auto guest_elapsed =
                                    guest_ended_at >=
                                            display_clock_window->guest_started_at
                                        ? guest_ended_at -
                                              display_clock_window->guest_started_at
                                        : 0U;
                                const auto pacer_elapsed =
                                    pacer_ended_at >=
                                            display_clock_window->pacer_started_at
                                        ? pacer_ended_at -
                                              display_clock_window->pacer_started_at
                                        : 0U;
                                output.marker(
                                    "[perf-clock] label=" +
                                    *display_performance_window +
                                    " host-ns=" + std::to_string(host_elapsed) +
                                    " guest-ns=" + std::to_string(guest_elapsed) +
                                    " pacer-ns=" + std::to_string(pacer_elapsed) +
                                    " host-sync=" +
                                    std::to_string(
                                        display_clock_window->host_sync_count) +
                                    " host-sync-deficit-total-ns=" +
                                    std::to_string(display_clock_window
                                            ->host_sync_deficit_total_nanoseconds) +
                                    " host-sync-deficit-max-ns=" +
                                    std::to_string(display_clock_window
                                            ->host_sync_deficit_max_nanoseconds));
                            }
                            if (frame_file_presenter)
                                frame_file_presenter->set_enabled(true);
                            report_tiered_statistics();
                            display_clock_window.reset();
                            frame_work_active.store(false, std::memory_order_relaxed);
                            execution::native_traps.active.store(false, std::memory_order_relaxed);
                            display_performance_window.reset();
                        }
                        break;
                    case LiveControlCommandKind::Status:
                        diagnostics.status();
                        break;
                    case LiveControlCommandKind::Camera:
                        runtime_detail::camera_control(*camera, command.message, output);
                        break;
                    case LiveControlCommandKind::Sensor:
                        runtime_detail::sensor_control(*sensors, command.message, output);
                        break;
                    case LiveControlCommandKind::Processes:
                        diagnostics.processes(command.message);
                        break;
                    case LiveControlCommandKind::Threads:
                        diagnostics.threads(command.message, quiesce_vm);
                        commit_ready();
                        break;
                    case LiveControlCommandKind::Help:
                        output.marker(
                            "[control] commands: text TEXT; key "
                            "backspace|return|tab; touch down|move|up|cancel x y; "
                            "tap x y [hold-ms]; unlock; "
                            "drag x1 y1 x2 y2 [duration-ms] [steps]; "
                            "button home|lock|volume-up|volume-down down|up; "
                            "hold BUTTON DURATION-MS; click BUTTON COUNT; home; lock [hold-ms]; "
                            "volume-up; volume-down; snapshot PATH; "
                            "ringer ring|silent; "
                            "snapshot-sequence PATH-PREFIX INTERVAL-MS COUNT; "
                            "perf-begin LABEL; perf-end; "
                            "camera status; "
                            "sensor [status|ambient LUX|acceleration X Y Z|gyro X Y Z|magnetic X Y Z]; "
                            "status; ps [PID|NAME]; threads PID|NAME; quit");
                        break;
                    case LiveControlCommandKind::Quit:
                        output.marker("[control] quit requested");
                        scheduled_snapshots.clear();
                        quit_after_snapshots = true;
                        break;
                    case LiveControlCommandKind::Error:
                        output.marker("[control] error: " + command.message);
                        break;
                    }
                    if (quit_after_snapshots)
                        break;
                }
                commands.clear();
                if (hard_stop)
                    break;
            }
            serial_phase.detail("control");
            while (!scheduled_snapshots.empty() &&
                   std::chrono::steady_clock::now() >=
                       scheduled_snapshots.front().first) {
                host_phase_ran = true;
                snapshots.submit(scheduled_snapshots.front().second,
                    initial_runtime->kernel->capture_display_frame(), true);
                scheduled_snapshots.erase(scheduled_snapshots.begin());
            }
            serial_phase.detail("snapshot-submit");
            if (host_phase_ran) {
                refresh_host_control_deadline();
                // A running HID consumer may have no parked receive in the
                // index yet. Select it for this poll so delivery can interrupt
                // its lanes as soon as a new report arrives.
                if (native_a32 && lanes.outstanding() && hid_queue.has_pending_events() &&
                    hid_queue.delivery_generation_snapshot() != polled_hid_delivery) {
                    if (const auto consumer = hid_queue.consumer()) {
                        auto* vm = runtime_index.find(consumer->process);
                        if (vm && lanes.has_active_lane(*vm))
                            vm->kernel->invalidate_event_poll();
                    }
                }
                loop_host_now = initial_runtime->kernel->sample_host_time();
                synchronize_turn();
            }
            snapshots.poll();
            if (async_execution) {
                local_timer_gen_observed = poll_kernel.local_device_timer_generation_snapshot();
                local_timer_deadline_observed = poll_kernel.next_local_device_timer_deadline();
            }
        }
        // Synchronization can queue VSync without a guest slice. Select its
        // owner after servicing the clock so the receive below follows the
        // oldest pending registration, even without a mapped scanout.
        auto next_display_owner =
            initial_runtime->kernel->next_display_vsync_process();
        if (!next_display_owner && display_scanout_owner != nullptr)
            next_display_owner = display_scanout_owner->kernel->process().pid;
        if (next_display_owner != display_urgent_process) {
            display_urgent_process = next_display_owner;
            display_urgent_thread.reset();
            display_urgent_receiver_thread.reset();
            display_urgent_lease_deadline.reset();
        }
        // JIT pacing needs the pre-delivery hint. Native dispatch can resolve
        // it once after copyout and retirement, alongside the other clients.
        if (!native_a32 || (urgent_snapshot && urgent_snapshot->pid != display_urgent_process))
            urgent_snapshot.reset();
        const auto lease_now = [&] { return native_a32 && lane_policy.host_mapped ? loop_host_now : dispatch_clock(); };
        const auto urgent_display = [&](Runtime& runtime) -> const DisplaySnapshot& {
            if (!urgent_snapshot)
                urgent_snapshot.emplace(*runtime.kernel);
            return urgent_snapshot->display;
        };
        bool display_receive_pending = false;
        const auto urgent_owner = [&] {
            return display_urgent_process ? runtime_index.find(*display_urgent_process) : nullptr;
        };
        const auto resolve_display_urgent_threads = [&](Runtime* runtime) {
            display_receive_pending = false;
            if (!display_urgent_process) {
                display_urgent_receiver_thread.reset();
                return;
            }
            if (runtime && !runtime->kernel->process().exited) {
                // Keep the Mach receiver and firmware NotifyFunc continuation
                // as distinct dependencies. After receive copyout, the former
                // remains the dependency processor until NotifyFunc advances
                // its watermark; storing it as the callback would discard the
                // last processor observed at the real callback boundary.
                const auto& display = urgent_display(*runtime);
                if (display_urgent_thread && display.callback != display_urgent_thread->thread &&
                    display.dependency != display_urgent_thread->thread &&
                    std::ranges::none_of(display.inflight, [&](const auto& frame) {
                        return frame.processor == display_urgent_thread->thread;
                    }))
                    display_urgent_thread.reset();
                if (const auto processor = display.dependency; processor) {
                    display_receive_pending = true;
                    const XnuThreadId receiver_thread { *display_urgent_process,
                        static_cast<std::uint32_t>(*processor) };
                    if (!display_urgent_receiver_thread ||
                        *display_urgent_receiver_thread != receiver_thread) {
                        display_urgent_receiver_thread = receiver_thread;
                        // Keep the receive itself preferred until the queued
                        // message has been materialized. The callback lease
                        // starts after delivery.
                        display_urgent_lease_deadline =
                            lease_now() +
                            std::chrono::milliseconds { 50 };
                    }
                }
                if (display.callback_pending) {
                    if (const auto processor = display.callback) {
                        const XnuThreadId callback_thread {
                            *display_urgent_process,
                            static_cast<std::uint32_t>(*processor)
                        };
                        if (!display_urgent_thread ||
                            *display_urgent_thread != callback_thread) {
                            display_urgent_thread = callback_thread;
                            display_urgent_lease_deadline =
                                lease_now() +
                                std::chrono::milliseconds { 50 };
                        }
                    }
                }
            }
            if (!display_receive_pending)
                display_urgent_receiver_thread.reset();
        };
        if (!native_a32)
            resolve_display_urgent_threads(urgent_owner());
        // Materialize a queued VSync receive before realtime pacing. If guest
        // execution is slightly ahead of the fixed host mapping, sleeping first
        // hides the already-due display callback and turns a small pacing lead
        // into a full submission interval. Delivery does not advance guest
        // time; the urgent display thread below is the only exception that may
        // execute while the guest is ahead.
        if (!fast_refill)
            serial_phase.detail("display-resolution-and-snapshot-poll");
        if (quit_after_snapshots && snapshots.empty()) {
            hard_stop = true;
            break;
        }
        if (!fast_refill || host_phase_ran) {
            lanes.finish_suspend_quiesces(runtime_index);
            commit_ready();
        }
        // Poll precedes dispatch. Reuse the last frame decision, but catch a new
        // touch, submission or panel edge before the next dispatch snapshot.
        // Sample live roles only for a ready non-application image.
        const auto protect_image_commit = [&](const Runtime& vm) {
            if (!launching_ui_pids.empty() || !poll_kernel.display_powered_on())
                return false;
            const auto current = poll_kernel.foreground_activity();
            if (current.launching || critical_image_owner(vm, display_scanout_owner,
                    poll_kernel.active_client_process_id(), current.process) ||
                (!display_scanout_owner && vm.kernel->process().pid == poll_kernel.display_content_owner_process_id()))
                return false;
            // An earlier spawn in this batch may have started a UI lease
            // since launching_ui_pids was built. Ignore proxy-only leases.
            if (std::ranges::any_of(native_launches, [&](const NativeLaunch& launch) {
                    const auto* child = runtime_index.find(launch.pid);
                    return child && !child->kernel->process().exited && loop_host_now < launch.until &&
                        ui_launch(launch, *child, current.process);
                }))
                return false;
            if (defer_background_image || loop_host_now < touch_deadline || input_preferred_thread ||
                (observed_display_submissions &&
                    loop_host_now - last_active_display_submission < recent_frame_window) ||
                poll_kernel.display_submitted_frames() != observed_display_submissions)
                return true;
            if (const auto edge = poll_kernel.next_display_vsync_deadline(); realtime_pacer && edge &&
                realtime_pacer->host_deadline_for(*edge) <= loop_host_now + NativeProcessRuntime::panel_reserve)
                return true;
            const auto* owner = urgent_owner();
            if (!owner || owner->kernel->process().exited)
                return false;
            const auto display = owner->kernel->display_vsync_scheduling_snapshot();
            return display.dependency || display.callback_pending || !display.inflight.empty();
        };
        // The caller owns this VM through both the scan and gate publication.
        // Delivery can append runtimes, so pass the stable heap pointer.
        bool delivered_events = false;
        const auto poll_runtime = [&](Runtime* runtime, std::size_t runtime_slot,
                                      bool file_changed) {
            auto& kernel = *runtime->kernel;
            const auto pid = kernel.process().pid;
            const bool deferred_poll = std::exchange(runtime->event_delivery_pending, false);
            using PollMode = CompatibilityKernel::PollMode;
            const auto scan = kernel.pending_event_poll_candidates(pending_event_candidates,
                indexed_polling ? PollMode::Indexed :
                runtime_slot == 0 ? PollMode::Shared : PollMode::Local, file_changed || deferred_poll);
            // Resolve the receiver before the first copyout. Empty scans need
            // neither the kernel/Mach lock pair nor a receive-queue walk.
            const auto display_vsync_receiver = !pending_event_candidates.empty() && display_urgent_process == pid
                ? kernel.display_vsync_receiver_processor() : std::nullopt;
            const auto parked = std::ranges::find(deferred_image_runtimes, runtime, &DeferredImageRuntime::runtime);
            const bool can_defer = native_a32 && native_boot.ui_ready &&
                (parked == deferred_image_runtimes.end() || !parked->retry);
            bool image_deferred = false;
            bool attempted_delivery = false;
            for (const auto processor : pending_event_candidates) {
                if (processor >= runtime->cpus->size() ||
                    !runtime->allocated[processor]) {
                    continue;
                }
                if (can_defer) {
                    const auto deadline = kernel.deferrable_process_image_deadline(processor, loop_host_now);
                    if (deadline && protect_image_commit(*runtime) &&
                        kernel.defer_process_image_delivery(processor, *deadline)) {
                        image_deferred = true;
                        continue;
                    }
                }
                attempted_delivery = true;
                const XnuThreadId thread { pid, static_cast<std::uint32_t>(processor) };
                auto& waiting_cpu = runtime->cpus->cpu(processor);
                const auto delivered_display_vsync =
                    display_vsync_receiver &&
                    *display_vsync_receiver == processor;
                auto& continuation = runtime->frame_continuation;
                const bool waiting = continuation.waiting(processor);
                const auto ticket = waiting
                    ? kernel.host_wait_ticket(processor) : HostCompletionTicket { };
                const auto delivery = kernel.deliver_pending_event_outcome(waiting_cpu);
                if (waiting)
                    continuation.delivered(processor, ticket, delivery,
                        kernel.host_wait_ticket(processor));
                if (delivery == EventDelivery::CompletedRunnable) {
                    // Exception replies and failed signal-frame copyout can
                    // terminate a task during continuation completion. Retire
                    // it before selecting a dead queue head with live peers.
                    if (kernel.process().exited) {
                        scheduler.remove_process(thread.process);
                        guest_execution_policy.forget_process(thread.process);
                        guest_parallelism_policy.forget_process(thread.process);
                        break;
                    }
                    if (delivered_display_vsync) {
                        auto callback_processor =
                            kernel.display_vsync_callback_processor();
                        if (!callback_processor ||
                            !scheduler.contains(
                                XnuThreadId { pid,
                                    static_cast<std::uint32_t>(
                                        *callback_processor) })) {
                            callback_processor = processor;
                        }
                        display_urgent_thread = XnuThreadId {
                            pid,
                            static_cast<std::uint32_t>(*callback_processor)
                        };
                        // The callback can be a continuation of a different
                        // thread than the one that consumed the Mach receive.
                        // If the callback thread is still waiting, schedule
                        // this exact receiver once instead of guessing with
                        // same-process thread age.
                        display_urgent_receiver_thread = thread;
                        display_urgent_lease_deadline =
                            lease_now() +
                            std::chrono::milliseconds { 50 };
                    }
                    const auto delivered_input =
                        kernel.take_last_delivered_graphics_input(processor);
                    // Every delivered event wakes its blocked guest receiver.
                    // Input attribution is a separate diagnostic concern;
                    // keeping the wake inside that conditional left pure
                    // Mach/VSync receivers Waiting.
                    const auto made_runnable = scheduler.make_runnable(thread);
                    // Start short leases at copyout. A full poll can itself
                    // take a significant fraction of a client frame.
                    const auto delivered_at = made_runnable && (delivered_input ||
                        (native_a32 && delivered_display_vsync)) ? std::chrono::steady_clock::now() : loop_host_now;
                    if (native_a32 && made_runnable && delivered_display_vsync)
                        client_commit(pid).until = delivered_at +
                            NativeProcessRuntime::client_commit_window;
                    if (native_a32 && made_runnable && waiting && continuation.resumed(processor) &&
                        std::ranges::find(resumed_native_frames, pid) == resumed_native_frames.end())
                        resumed_native_frames.push_back(pid);
                    if (synchronous_jit && made_runnable &&
                        scheduler.host_continuation_allowed(thread))
                        guest_execution_policy.host_completed(thread);
                    if (made_runnable && delivered_input &&
                        (native_a32 || delivered_input->physical_sequence)) {
                        // A just-delivered input event is a generic interactive
                        // wakeup, not a process-specific priority. Let its
                        // receiver run once before ordinary runnable
                        // continuations consume another slice. A poll retry or
                        // skipped reservation must not consume this preference.
                        input_preferred_thread = thread;
                        input_preference_until = delivered_at + std::chrono::milliseconds { 12 };
                        if (native_a32) {
                            const auto until = delivered_at + NativeProcessRuntime::client_commit_window;
                            client_commit(pid).until = until;
                            if (pid == backboardd_pid || runtime == display_scanout_owner ||
                                pid == poll_kernel.display_content_owner_process_id())
                                forwarded_input_until = until;
                        }
                        if (const auto sequence = delivered_input->physical_sequence)
                            performance_counters().record_diagnostic_input_runnable(
                                *sequence, thread.process, thread.thread);
                    }
                }
            }
            if (image_deferred && !kernel.process().exited) {
                if (parked == deferred_image_runtimes.end())
                    deferred_image_runtimes.push_back({ runtime });
                dispatch_context_dirty = true;
            } else if (parked != deferred_image_runtimes.end()) {
                deferred_image_runtimes.erase(parked);
            }
            if (attempted_delivery) {
                delivered_events = true;
                if (display_urgent_process == pid)
                    urgent_snapshot.reset();
            }
            if (indexed_polling) {
                const auto outcome = pending_event_candidates.empty()
                    ? scan : kernel.finish_event_poll_delivery();
                poll_index.record(runtime_slot, kernel.event_poll_gate(), outcome);
                if (runtime_slot < PollDirtySet::capacity) {
                    auto& word = mach_subscribers[runtime_slot / 64];
                    const auto bit = std::uint64_t { 1 } << (runtime_slot % 64);
                    word = kernel.has_mach_poll_subscriptions() ? word | bit : word & ~bit;
                }
            }
        };
        const bool host_io_changed =
            current_host_activity != polled_host_activity_generation ||
            current_page_completions != polled_page_completions;
        polled_host_activity_generation = current_host_activity;
        polled_page_completions = current_page_completions;
        bool poll_complete = false;
        bool runtime_polled = false;
        bool display_poll_deferred = false;
        // The previous IPC hint can also influence whether a busy receiver
        // is interrupted during polling. Apply the same validity check there
        // and preserve any worker change until the next actual dispatch.
        const auto observations_current = [&](std::uint64_t generation, bool policy_pending) {
            if (!lanes.unchanged_native_services())
                dispatch_observations_dirty = true;
            return fast_refill && !dispatch_observations_dirty && !jit_classes_dirty && !policy_pending &&
                !runtime_polled && !delivered_events && !display_poll_deferred && !host_phase_ran &&
                !poll_dirty->exits_pending.load(std::memory_order_acquire) &&
                !poll_dirty->waits_pending.load(std::memory_order_acquire) &&
                observed_mach_generation == generation;
        };
        const auto provider_current = [&](std::uint32_t pid) {
            if (!ipc_dependency_thread || ipc_dependency_thread->process != pid)
                return false;
            return !native_a32 || (observations_current(poll_kernel.mach_message_generation(),
                    poll_dirty->policy_changed.load(std::memory_order_acquire)) &&
                (provider_deadline == EventPollGate::never ||
                    (provider_deadline && poll_kernel.current_absolute_time() < provider_deadline)));
        };
        std::optional<std::uint64_t> sampled_boost_generation;
        std::size_t workers_at_poll {};
        // Bound retries so a continuously busy producer cannot starve host input.
        for (unsigned retry = 0; retry < 8; ++retry) {
            workers_at_poll = lanes.outstanding();
            if (retry) {
                loop_host_now = initial_runtime->kernel->sample_host_time();
                if (!native_a32)
                    resolve_display_urgent_threads(urgent_owner());
            }
            const auto polled_mach_generation = poll_kernel.mach_message_generation();
            deferred_boosts_dirty |= native_a32 && workers_at_poll && polled_mach_generation != previous_mach_poll;
            // A completed syscall can publish a child runtime. Keep the current
            // poll batch fixed and retain heap pointers across vector growth.
            const auto polled_runtime_count = runtimes.size();
            // A Mach generation precedes its last dirty bit. If publication
            // is in flight, recheck after shared service before falling back
            // to an all-task scan.
            const bool mach_changed = previous_mach_poll != polled_mach_generation;
            const bool refill_mach = native_a32 && mach_changed;
            const bool publishing = indexed_polling &&
                !poll_kernel.mach_notification_complete_for(polled_mach_generation);
            bool full_poll = !indexed_polling || poll_reindex ||
                polled_runtime_count > PollDirtySet::capacity;
            const auto hid_delivery = async_execution ? hid_queue.delivery_generation_snapshot() : 0U;
            if (fast_refill && (full_poll || publishing ||
                    (refill_mach && poll_kernel.mach_topology_changed_since(previous_mach_poll)) ||
                    hid_delivery != polled_hid_delivery ||
                    hid_queue.receiver_generation_snapshot() != previous_poll_epoch->receivers))
                fast_refill = false;

            bool file_changed = false;
            bool hid_changed = false;
            bool graphics_changed = false;
            bool service_async_shared = false;
            if (fast_refill) {
                // A completed enqueue already published every tracked
                // receiver. Include broad Mach observers too, and refresh
                // donations even if the only receiver is on a worker.
                if (refill_mach) {
                    previous_mach_poll = polled_mach_generation;
                    dispatch_context_dirty = dispatch_observations_dirty = true;
                }
                const auto host_ns = EventPollGate::host_ns(loop_host_now);
                const bool probe_due = host_ns >= poll_index.next_host_deadline() ||
                    loop_guest_now_est >= poll_index.next_guest_deadline();
                service_async_shared = host_io_changed || retry_async_shared ||
                    poll_kernel.indexed_io_generation() != previous_poll_epoch->io;
                bool io_changed = false;
                if (service_async_shared) {
                    poll_kernel.service_shared_events();
                    const auto io = poll_kernel.indexed_io_generation();
                    const auto file = poll_kernel.indexed_file_generation();
                    io_changed = std::exchange(previous_poll_epoch->io, io) != io;
                    file_changed = std::exchange(previous_poll_epoch->file, file) != file;
                }
                // Account for every generation above, even with no broad
                // observers. Object-specific publications still use dirty.
                io_changed &= poll_index.watches_io();
                const bool broad_mach = refill_mach && poll_index.watches_mach();
                if (io_changed || file_changed || probe_due || broad_mach) {
                    poll_index.begin(*poll_dirty, false, io_changed, false, file_changed,
                        false, false, false, false, broad_mach, polled_runtime_count);
                    if (probe_due)
                        poll_index.include_deadlines(loop_guest_now_est, host_ns);
                } else if (!poll_index.begin_dirty(*poll_dirty, polled_runtime_count) && !service_async_shared &&
                    poll_kernel.mach_message_generation() == polled_mach_generation) {
                    serial_phase.checkpoint(PerfLatencyKind::RuntimePacing);
                    poll_complete = true;
                    break;
                }
            } else if (indexed_polling) {
                // Sample before service so changes during the traversal remain pending.
                const bool mach_topology = poll_kernel.mach_topology_changed_since(previous_mach_poll);
                polled_hid_delivery = hid_delivery;
                const auto poll_epoch = poll_kernel.poll_epoch();
                const bool io_changed = !previous_poll_epoch || previous_poll_epoch->io != poll_epoch.io;
                const bool vnode_changed = !previous_poll_epoch || previous_poll_epoch->vnode != poll_epoch.vnode;
                const bool process_changed = !previous_poll_epoch || previous_poll_epoch->process != poll_epoch.process;
                const bool fsevents_changed = !previous_poll_epoch || previous_poll_epoch->fsevents != poll_epoch.fsevents;
                hid_changed = !previous_poll_epoch || previous_poll_epoch->hid != poll_epoch.hid;
                file_changed = !previous_poll_epoch || previous_poll_epoch->file != poll_epoch.file;
                graphics_changed = !previous_poll_epoch || previous_poll_epoch->graphics != poll_epoch.graphics;
                full_poll = full_poll || !previous_poll_epoch || previous_poll_epoch->receivers != poll_epoch.receivers;
                previous_mach_poll = polled_mach_generation;
                previous_poll_epoch = poll_epoch;
                retry_async_shared = false;
                poll_kernel.service_shared_events();
                full_poll |= publishing && !poll_kernel.mach_notification_complete_for(polled_mach_generation);
                // An unresolved topology change affects every subscribed object.
                // Untracked waits use the index's broad Mach interest instead.
                if (poll_reindex)
                    mach_subscribers.fill(0);
                if (poll_reindex || indexed_runtime_count != polled_runtime_count) {
                    // reindex acquires any notification sent before the slot
                    // existed. Force its first visit even without a producer.
                    for (auto slot = poll_reindex ? 0U : indexed_runtime_count;
                         slot < polled_runtime_count; ++slot) {
                        runtimes[slot]->kernel->set_event_poll_slot(slot);
                        if (!full_poll)
                            poll_dirty->words[slot / 64].fetch_or(
                                std::uint64_t { 1 } << (slot % 64), std::memory_order_release);
                    }
                    indexed_runtime_count = polled_runtime_count;
                    poll_reindex = false;
                }
                const auto guest_now = poll_kernel.last_absolute_time();
                const auto host_ns = EventPollGate::host_ns(loop_host_now);
                const bool broad_io = io_changed && poll_index.watches_io();
                const bool broad_mach = (mach_topology || mach_changed) && poll_index.watches_mach();
                if (!full_poll && !mach_topology && !broad_io && !broad_mach && !hid_changed &&
                    !file_changed && !vnode_changed && !process_changed && !fsevents_changed && !graphics_changed &&
                    guest_now < poll_index.next_guest_deadline() && host_ns < poll_index.next_host_deadline()) {
                    static_cast<void>(poll_index.begin_dirty(*poll_dirty, polled_runtime_count));
                } else {
                    poll_index.begin(*poll_dirty, full_poll, broad_io, hid_changed, file_changed,
                        vnode_changed, process_changed, fsevents_changed, graphics_changed,
                        broad_mach, polled_runtime_count, mach_topology ? &mach_subscribers : nullptr);
                    if (!full_poll)
                        poll_index.include_deadlines(guest_now, host_ns);
                }
            }
            if (full_poll)
                poll_index.selections.full += polled_runtime_count;
            const auto first_slot = full_poll ? 0 : poll_index.next();
            const bool check_display = native_a32 && workers_at_poll && first_slot < polled_runtime_count;
            const auto poll_client = check_display ? poll_kernel.active_client_process_id() : std::nullopt;
            const auto poll_owner = check_display ? poll_kernel.display_content_owner_process_id() : 0U;
            const auto boosted_waiter = [&](std::uint32_t pid) {
                // Most Mach publications do not defer a worker. Only collect
                // donations if they can change an interrupt decision.
                if (deferred_boosts_dirty) {
                    refresh_ipc_boosts(loop_host_now);
                    sampled_boost_generation = polled_mach_generation;
                }
                return boost_index.contains(pid);
            };
            for (auto runtime_slot = first_slot;
                runtime_slot < polled_runtime_count;
                runtime_slot = full_poll ? runtime_slot + 1 : poll_index.next()) {
                // Only an in-flight worker can be joined by a preceding delivery.
                if (workers_at_poll)
                    commit_ready();
                auto* runtime = runtimes[runtime_slot].get();
                if (workers_at_poll && lanes.has_active_lane(*runtime)) {
                    runtime->event_delivery_pending = true;
                    poll_index.defer(runtime_slot);
                    if (native_a32 || full_poll || poll_index.was_dirty(runtime_slot) || hid_changed || graphics_changed) {
                        const auto& task = runtime->kernel->process();
                        const bool known_display = native_a32 &&
                            (display_urgent_process == task.pid || runtime == display_scanout_owner ||
                                springboard_pid == task.pid || poll_client == task.pid || poll_owner == task.pid ||
                                runtime->kernel->system_ui_process());
                        const bool urgent = known_display || display_urgent_process == task.pid ||
                            input_receiver_process == task.pid ||
                            (input_preferred_thread && input_preferred_thread->process == task.pid) ||
                            task.execution_policy->role() == DarwinProcessRole::FocalUi || task.pid == 1 ||
                            provider_current(task.pid);
                        // An unclassified client can share the edge. The kernel
                        // checks its atomic registration mask before locking.
                        // Skip the probe when neither decision can change.
                        const bool display_waiter = known_display || (native_a32 &&
                            (!urgent || !display_poll_deferred) &&
                            runtime->kernel->display_vsync_scheduling_snapshot().pending_pulse.edge != 0);
                        display_poll_deferred |= display_waiter;
                        if (urgent || display_waiter ||
                            (native_a32 && hid_queue.has_pending_events() && hid_queue.pending_processor(task.pid)) ||
                            boosted_waiter(task.pid))
                            lanes.interrupt_all_lanes(*runtime);
                    }
                    continue;
                }
                // Only the batch snapshot owns dirty bits. A publication
                // during delivery must survive even for an already selected VM.
                runtime_polled = true;
                poll_runtime(runtime, runtime_slot, file_changed);
            }
            commit_ready();
            serial_phase.checkpoint(PerfLatencyKind::RuntimePacing, "event-poll-and-delivery");
            if (fast_refill) {
                // FIFO retirement and unindexed descriptors (e.g. virtual UDP)
                // can wake peers without a host completion. Indexed pipe and
                // socket-pair notifications use dirty bits, outside epoch.io.
                if (service_async_shared || first_slot < polled_runtime_count) {
                    retry_async_shared = poll_kernel.indexed_io_generation() != previous_poll_epoch->io ||
                        poll_kernel.indexed_file_generation() != previous_poll_epoch->file;
                }
            }
            // Delivery can complete a blocked send after a receiver was
            // scanned or deferred. Only a new pass may consume that generation.
            if (poll_kernel.mach_message_generation() != polled_mach_generation) {
                fast_refill = false;
                continue;
            }
            if (!fast_refill && indexed_polling && poll_kernel.poll_epoch() != *previous_poll_epoch) {
                if (consecutive_poll_epoch_retries < 2U) {
                    ++consecutive_poll_epoch_retries;
                    continue;
                }
                if (scheduler.runnable_count() == 0)
                    continue;
                // Keep the sampled epoch so the next pass sees the pending change.
            }
            poll_complete = true;
            break;
        }
        // Pacing or a joined lane can restart the loop before dispatch.
        // A retained input preference alone cannot change foreground or IPC
        // ownership. A delivery on a refill can change either one.
        if (!fast_refill || delivered_events)
            dispatch_context_dirty = true;
        if (!fast_refill || runtime_polled || delivered_events || display_poll_deferred || !poll_complete)
            dispatch_observations_dirty = true;
        if (!poll_complete) {
            // A busy producer must not keep a finished worker uncollected.
            if (lanes.outstanding()) {
                lanes.try_collect();
                commit_ready();
            }
            continue;
        }
        consecutive_poll_epoch_retries = 0;
        // Host-mapped counter reads cannot run ahead of their source. Only
        // an already advanced guest clock can require pacing on a refill.
        if (!native_a32 && realtime_pacer &&
            (!fast_refill || poll_kernel.last_absolute_time() > loop_guest_now_est)) {
            const auto display_urgent_runnable = [&]() {
                const auto is_runnable = [&](const auto& thread) {
                    return thread && scheduler.is_runnable(*thread);
                };
                // A waiting callback can have a runnable receive dependency. Do
                // not let realtime pacing sleep through that handoff; the
                // receiver must execute before the callback can become
                // runnable.
                return is_runnable(display_urgent_thread) ||
                       is_runnable(display_urgent_receiver_thread);
            }();
            const auto guest_ahead_delay =
                display_urgent_runnable
                    ? std::chrono::nanoseconds::zero()
                    : realtime_pacer->delay_until(
                          initial_runtime->kernel->current_absolute_time());
            if (guest_ahead_delay > std::chrono::nanoseconds::zero()) {
                const auto sleep_delay = realtime_pacer->limit_delay(
                    guest_ahead_delay, host_control_deadline);
                if (sleep_delay > std::chrono::nanoseconds::zero()) {
                    if (lanes.outstanding()) {
                        auto deadline = std::chrono::steady_clock::now() + sleep_delay;
                        if (host_control_deadline)
                            deadline = std::min(deadline, *host_control_deadline);
                        lanes.wait(deadline);
                        commit_ready();
                    } else {
                        wait_for_host_activity(sleep_delay);
                    }
                }
                // A due host control should wake the polling loop, not make a
                // guest that is still ahead appear eligible to execute.
                continue;
            }
        }
        serial_phase.checkpoint(PerfLatencyKind::RuntimeLifecycle);
        // XNU keeps a compact zombie process record until its parent waits, but
        // the dead task's translated host code has no guest-visible lifetime.
        // Give the compositor a short, generic grace interval before background
        // reclamation: destroying a large JIT immediately after Home otherwise
        // competes with the exit animation for host CPU. Retire the entire
        // Runtime together so its CPU, AddressSpace and exclusive monitor keep
        // their normal ownership order without a second queue admission.
        constexpr auto execution_reclaim_grace =
            std::chrono::milliseconds { 1500 };
        const auto reclaim_now = loop_host_now;
        std::erase_if(precompiling_runtimes, [](Runtime* runtime) {
            std::erase_if(runtime->precompile_tasks,
                [](const auto& task) { return task.finished(); });
            return runtime->precompile_tasks.empty();
        });
        // Keep the completed token until the activation hold is released.
        // A deferred release must remain eligible on the next pass.
        std::erase_if(preparing_runtimes, [&](Runtime* runtime) {
            if (!runtime->execution_prepare_task)
                return true;
            if (!runtime->execution_prepare_task->finished())
                return false;
            if (runtime->kernel->process().exited)
                poll_dirty->exits_pending.store(true, std::memory_order_release);
            if (runtime->resume_after_execution_prepare &&
                !runtime->kernel->process().exited) {
                if (runtime->image_activation_pending) {
                    const auto foreground_destination =
                        initial_runtime->kernel->launching_application_process_id() ==
                        runtime->kernel->process().pid;
                    if (!runtime->activation_release_deadline) {
                        runtime->activation_release_deadline =
                            reclaim_now + activation_prepare_lead;
                    }
                    const auto activation_work_remaining =
                        runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::NativeCode,
                            JitPrecompileSource::DemandProfile) ||
                        runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::PortableIr,
                            JitPrecompileSource::DemandProfile);
                    const auto activation_ready =
                        runtime->precompile_tasks.empty() &&
                        (foreground_destination || !activation_work_remaining);
                    if (!activation_ready && !interaction_throttle_active &&
                        reclaim_now < *runtime->activation_release_deadline)
                        return false;
                    runtime->set_image_activation_pending(false);
                    jit_classes_dirty = true;
                    runtime->activation_release_deadline.reset();
                }
                if (native_a32 && !lanes.has_active_lane(*runtime) &&
                    runtime->memory->native_runner_state_atomic() == NativeRunnerState::Attached)
                    native_process_runtime.record_runner_started(*runtime);
                static_cast<void>(scheduler.resume_thread(
                    XnuThreadId { runtime->kernel->process().pid, runtime->preparation_thread },
                    XnuThreadSuspension::Preparation));
            }
            runtime->execution_prepare_task.reset();
            runtime->resume_after_execution_prepare = false;
            return true;
        });
        const auto precompile_finished = [&](Runtime& runtime) {
            std::erase_if(runtime.precompile_tasks,
                [](const auto& task) { return task.finished(); });
            if (runtime.precompile_tasks.empty())
                return true;
            static_cast<void>(runtime.begin_image_transition(host_resources));
            return false;
        };
        if (!indexed_polling || consume_poll_flag(poll_dirty->exits_pending)) {
            jit_classes_dirty = true;
            std::erase_if(deferred_image_runtimes, [](const auto& item) {
                return item.runtime->kernel->process().exited;
            });
            for (auto& runtime : runtimes) {
                if (runtime->kernel->process().exited &&
                    (native_a32 || runtime->cpus->has_execution_resources())) {
                    if (runtime->execution_prepare_task &&
                        !runtime->execution_prepare_task->finished()) {
                        if (!runtime->execution_prepare_task->cancelled()) {
                            static_cast<void>(runtime->work_epoch.begin_transition());
                            runtime->execution_prepare_task->cancel();
                            host_resources.wake();
                        }
                        continue;
                    }
                    if (!runtime->retirement_after) {
                        if (runtime->kernel->process().termination_signal != 0)
                            diagnostics.threads(std::to_string(
                                runtime->kernel->process().pid));
                        runtime->retirement_after = native_a32
                            ? reclaim_now : reclaim_now + execution_reclaim_grace;
                        if (!next_retirement || *runtime->retirement_after < *next_retirement)
                            next_retirement = runtime->retirement_after;
                    }
                }
            }
        }
        // Every new wait publishes note_wait(). Rebuild in runtime order only
        // on registration, retaining busy parents until their maps are safe.
        if (!indexed_polling || consume_poll_flag(poll_dirty->waits_pending)) {
            dispatch_observations_dirty = true;
            waiting_parents.clear();
            for (const auto& parent : runtimes)
                if (lanes.has_active_lane(*parent) || !parent->kernel->pending_waits().empty())
                    waiting_parents.push_back(parent.get());
        }
        std::erase_if(waiting_parents, [&](Runtime* parent) {
            if (lanes.has_active_lane(*parent))
                return false;
            const auto& pending_waits = parent->kernel->pending_waits();
            for (auto wait = pending_waits.begin(); wait != pending_waits.end();) {
                // Completion erases only this invocation. Advance first.
                const auto processor = (wait++)->first;
                if (parent->kernel->complete_wait(parent->cpus->cpu(processor))) {
                    dispatch_observations_dirty = true;
                    static_cast<void>(scheduler.make_runnable(
                        XnuThreadId { parent->kernel->process().pid,
                            static_cast<std::uint32_t>(processor) }));
                }
            }
            return pending_waits.empty() || parent->kernel->process().exited;
        });
        if (!indexed_polling || (next_retirement && reclaim_now >= *next_retirement)) {
            // Guest exit and parent notification have already committed.
            // Retain a busy VM until its own last result is collected.
            commit_ready();
            next_retirement.reset();
            for (auto runtime = runtimes.begin(); runtime != runtimes.end();) {
                if (runtime->get() != initial_runtime &&
                    (*runtime)->kernel->process().exited &&
                    !lanes.has_active_lane(**runtime) &&
                    (*runtime)->retirement_after &&
                    reclaim_now >= *(*runtime)->retirement_after &&
                    scheduler.process_runnable_count(
                        (*runtime)->kernel->process().pid) == 0 &&
                    (!(*runtime)->execution_prepare_task ||
                        (*runtime)->execution_prepare_task->finished())) {
                    if (runtime->get() == display_scanout_owner)
                        display_scanout_owner = nullptr;
                    if (!precompile_finished(**runtime)) {
                        next_retirement = reclaim_now;
                        ++runtime;
                        continue;
                    }
                    const auto slot = static_cast<std::size_t>(runtime - runtimes.begin());
                    (*runtime)->kernel->set_event_poll_slot(PollDirtySet::capacity);
                    if (!poll_reindex && indexed_runtime_count <= PollDirtySet::capacity) {
                        if (slot < indexed_runtime_count) {
                            // Move low to high so no new publication can be
                            // cleared by the old occupant of its destination.
                            for (auto i = slot + 1; i < indexed_runtime_count; ++i)
                                runtimes[i]->kernel->set_event_poll_slot(i - 1);
                            poll_index.erase(slot, indexed_runtime_count, mach_subscribers);
                            --indexed_runtime_count;
                        }
                    } else {
                        poll_reindex = true;
                    }
                    account_runtime_jit_memory(**runtime);
                    native_process_runtime.forget_task((*runtime)->kernel->process().pid);
                    runtime_index.erase(**runtime);
                    std::erase(precompiling_runtimes, runtime->get());
                    std::erase(preparing_runtimes, runtime->get());
                    std::erase(waiting_parents, runtime->get());
                    std::erase_if(deferred_image_runtimes, [&](const auto& item) {
                        return item.runtime == runtime->get();
                    });
                    runtime_reaper.retire(std::move(*runtime));
                    runtime = runtimes.erase(runtime);
                    sibling_list_changed = true;
                    jit_classes_dirty = true;
                } else {
                    const auto deadline = (*runtime)->retirement_after;
                    if (deadline && (!next_retirement || *deadline < *next_retirement))
                        next_retirement = deadline;
                    ++runtime;
                }
            }
        }
        lanes.finish_suspend_quiesces(runtime_index);
        // Collect without joining a still-running worker. Last-lane retirement
        // republishes its deferred poll, including on the fast refill path.
        if (display_poll_deferred)
            lanes.try_collect();
        commit_ready();
        // Delivery or retirement can join a VM whose poll was deferred.
        // Consume its republished dirty bit before admitting its next slice.
        if (workers_at_poll != lanes.outstanding())
            continue;
        serial_phase.checkpoint(PerfLatencyKind::RuntimeDispatch);
        // Event delivery may have advanced NotifyFunc or SwapEnd. Validate
        // the parked identity on every decision, including after an epoch
        // retry. An unrelated submission cannot renew or retire this lease.
        const auto dispatch_host_now = fast_refill && !runtime_polled && !delivered_events
            ? loop_host_now : native_a32 ? poll_kernel.sample_host_time() : std::chrono::steady_clock::now();
        // Bounded device time cannot advance between selection and execution.
        // Use the same guest sample for dispatch leases and both VSync limits.
        const auto dispatch_guest_now = lane_policy.host_mapped ? 0U
            : initial_runtime->kernel->current_absolute_time();
        const auto dispatch_now = lane_policy.host_mapped ? dispatch_host_now
            : std::chrono::steady_clock::time_point { std::chrono::nanoseconds { dispatch_guest_now } };
        std::optional<XnuThreadId> display_inflight_callback_thread;
        std::optional<XnuThreadId> frame_continuation_thread;
        const auto frame_now = dispatch_host_now;
        const bool policy_change_pending = async_execution && poll_dirty->policy_changed.load(std::memory_order_acquire);
        const auto dispatch_submissions = native_a32 || !fast_refill || runtime_polled
            ? poll_kernel.display_submitted_frames() : observed_display_submissions;
        const bool submitted_frame = dispatch_submissions != observed_display_submissions;
        const auto mach_generation = native_a32 ? poll_kernel.mach_message_generation() : 0U;
        const bool reuse_observations = native_a32 &&
            observations_current(mach_generation, policy_change_pending) && !submitted_frame;
        observed_mach_generation = mach_generation;
        dispatch_observations_dirty = false;
        if (!reuse_observations) {
            display_snapshots.clear();
            if (native_a32)
                urgent_snapshot.reset();
        }
        auto* urgent_runtime = urgent_owner();
        if (native_a32)
            resolve_display_urgent_threads(urgent_runtime);
        const auto display_snapshot = [&](Runtime& runtime) -> const DisplaySnapshot& {
            const auto pid = runtime.kernel->process().pid;
            if (display_urgent_process == pid)
                return urgent_display(runtime);
            for (const auto& item : display_snapshots)
                if (item.pid == pid)
                    return item.display;
            return display_snapshots.emplace_back(*runtime.kernel).display;
        };
        if (const auto yielded = frame_yield.issuer()) {
            if (auto* owner = runtime_index.find(yielded->process); owner && !owner->kernel->process().exited)
                frame_yield.observe(display_snapshot(*owner));
            else
                frame_yield = { };
        }
        const auto observe_frame = [&](Runtime& runtime, const auto& display) {
            auto& continuation = runtime.frame_continuation;
            const auto current = continuation.observe(display, frame_now);
            const auto pid = runtime.kernel->process().pid;
            if (current && display_urgent_process == pid)
                display_inflight_callback_thread = XnuThreadId { pid, static_cast<std::uint32_t>(*current) };
            if (!frame_continuation_thread) {
                if (const auto resumed = continuation.preferred()) {
                    const XnuThreadId thread { pid, static_cast<std::uint32_t>(*resumed) };
                    if (scheduler.is_runnable(thread))
                        frame_continuation_thread = thread;
                }
            }
        };
        // Resolve owners after retirement. Their addresses stay stable through
        // selection even if several hints refer to the same process.
        const bool live_urgent = urgent_runtime && !urgent_runtime->kernel->process().exited;
        const auto& display_dispatch_snapshot = live_urgent
            ? urgent_display(*urgent_runtime) : empty_display_snapshot;
        if (live_urgent)
            observe_frame(*urgent_runtime, display_dispatch_snapshot);
        // A client can finish a host wait after the urgent display owner
        // changed. Revalidate only actual resumptions, never the whole VM list.
        std::erase_if(resumed_native_frames, [&](std::uint32_t pid) {
            auto* vm = runtime_index.find(pid);
            if (!vm || vm->kernel->process().exited)
                return true;
            if (vm != urgent_runtime)
                observe_frame(*vm, display_snapshot(*vm));
            return !vm->frame_continuation.preferred();
        });
        const auto display_callback_pending = display_dispatch_snapshot.callback_pending;
        const bool display_inflight_callback_active = display_inflight_callback_thread.has_value();
        const auto display_callback_work_active =
            display_receive_pending || display_callback_pending ||
            display_inflight_callback_active;
        if (!display_callback_work_active)
            display_yielded_thread.reset();
        const auto yielded_thread = frame_yield.issuer() ? frame_yield.issuer() : display_yielded_thread;
        if (performance_counters().cpu_source_diagnostics_enabled() &&
            display_callback_pending) {
            const auto now = dispatch_host_now;
            if (!display_callback_pending_since)
                display_callback_pending_since = now;
            if (!display_callback_pending_reported &&
                now - *display_callback_pending_since >=
                    std::chrono::milliseconds { 100 }) {
                const auto format_thread = [&](const auto& thread) {
                    if (!thread)
                        return std::string { "none" };
                    const auto* info = scheduler.find_info(*thread);
                    return std::to_string(thread->process) + ":" +
                           std::to_string(thread->thread) + ":" +
                           (info ? std::to_string(
                                       static_cast<unsigned>(info->state))
                                 : "missing");
                };
                output.line("[perf] display-callback-pending duration-ms=100 "
                            "callback=" +
                            format_thread(display_urgent_thread) +
                            " receiver=" +
                            format_thread(display_urgent_receiver_thread));
                display_callback_pending_reported = true;
            }
        } else {
            display_callback_pending_since.reset();
            display_callback_pending_reported = false;
        }
        if (display_urgent_lease_deadline && !display_receive_pending &&
            !display_callback_pending &&
            dispatch_now >= *display_urgent_lease_deadline) {
            display_urgent_thread.reset();
            display_urgent_receiver_thread.reset();
            display_urgent_lease_deadline.reset();
        }
        const auto debugger_thread =
            debug_request && debug_request->thread &&
                    debug_request->thread->thread != 0
                ? std::optional<XnuThreadId> { XnuThreadId {
                      debug_request->thread->process,
                      debug_request->thread->thread - 1U } }
                : std::nullopt;
        const bool refresh_dispatch = dispatch_context_dirty || submitted_frame || jit_classes_dirty ||
            policy_change_pending || deferred_boosts_dirty;
        if (refresh_dispatch) {
            foreground = initial_runtime->kernel->foreground_activity();
            if ((native_a32 || lane_policy.host_mapped) && (!sampled_boost_generation ||
                    delivered_events || policy_change_pending ||
                    *sampled_boost_generation != mach_generation))
                refresh_ipc_boosts(frame_now);
            dispatch_context_dirty = false;
        }
        observe_transition(foreground);
        if (foreground.transitioning && !foreground_transition_throttle_started)
            foreground_transition_throttle_started = native_a32 ? frame_now : dispatch_now;
        auto transition_process = foreground.launching ? foreground.process : std::nullopt;
        // A queued VSync can outlive its receiver's scheduling lease when
        // the run loop is busy waiting for another guest thread. Keep the
        // receiver identity until delivery, but stop preferring it through
        // either the frame dependency or the realtime dispatch path.
        const bool display_lease_expired = display_urgent_lease_deadline &&
            dispatch_now >= *display_urgent_lease_deadline;
        const auto callback_hint = !display_lease_expired &&
                (!native_a32 || NativeProcessRuntime::current_callback_hint(display_dispatch_snapshot, frame_now))
            ? display_urgent_thread : std::nullopt;
        if (transition_process) {
            if (const auto* runtime = runtime_index.find(*transition_process)) {
                const auto role = runtime->kernel->process().execution_policy->role();
                if (role != DarwinProcessRole::Default)
                    transition_process.reset();
            }
        }
        // A physical callback can outlive its queue entry. A queued report
        // can also depend on completion of an ordinary sensor callback.
        const bool hid_pending = hid_queue.has_pending_events();
        const auto callbacks = indexed_polling
            ? poll_dirty->interactive_callbacks.load(std::memory_order_acquire)
            : hid_queue.delivery_generation_snapshot();
        if (input_preferred_thread && frame_now >= input_preference_until)
            input_preferred_thread.reset();
        std::optional<XnuThreadId> queued_input_thread;
        if (!reuse_observations)
            input_snapshot_key.reset();
        if (!input_preferred_thread && scheduler.runnable_count() && (hid_pending || callbacks)) {
            const auto generation = hid_queue.receiver_generation_snapshot();
            const auto key = std::tuple { generation, hid_queue.delivery_generation_snapshot(), callbacks, hid_pending };
            if (input_snapshot_key != key) {
                input_snapshot_key = key;
                input_receivers.clear();
                const auto visit = [&](Runtime& runtime) {
                    receiver_pid = runtime.kernel->process().pid;
                    runtime.kernel->visit_interactive_input_processors(collect_input_receiver);
                };
                // Opening a native queue removes observers. Callbacks from the
                // previous routing can outlive that change, so prove they have
                // drained once per receiver generation, then visit only the owner.
                const auto consumer = hid_queue.consumer();
                const bool exclusive = consumer &&
                    consumer->client_delivery == HidEventQueue::ClientDelivery::NativeQueues;
                auto* owner = exclusive ? runtime_index.find(consumer->process) : nullptr;
                native_consumer.reset();
                if (owner) {
                    native_consumer = XnuThreadId { consumer->process, static_cast<std::uint32_t>(consumer->processor) };
                    visit(*owner);
                }
                const auto owner_count = input_receivers.size();
                // A pending report can also promote a sensor callback, which
                // isn't counted by interactive_callbacks. Equality alone would
                // then conceal an older physical callback on another task.
                const bool complete = indexed_polling && owner &&
                    (!callbacks || (!hid_pending && owner_count == callbacks) ||
                        (exclusive_input_generation == generation && owner_count >= callbacks));
                if (!complete) {
                    for (const auto& runtime : runtimes) {
                        if (runtime.get() != owner)
                            visit(*runtime);
                        if (indexed_polling && !hid_pending && input_receivers.size() == callbacks)
                            break;
                    }
                }
                if (indexed_polling && owner && input_receivers.size() == owner_count &&
                    owner_count >= callbacks && generation == hid_queue.receiver_generation_snapshot())
                    exclusive_input_generation = generation;
            }
            // A continuously active receiver must not hide later receivers.
            // Reuse their scheduler FIFO age within the existing input share.
            input_preferred_thread = scheduler.oldest_runnable_thread(
                std::span<const XnuThreadId> { input_receivers });
            if (input_preferred_thread)
                input_preference_until = frame_now + std::chrono::milliseconds { 12 };
            if (!input_preferred_thread && hid_pending) {
                const auto consider = [&](std::uint32_t pid, std::size_t processor) {
                    const XnuThreadId thread { pid, static_cast<std::uint32_t>(processor) };
                    if (scheduler.is_runnable(thread))
                        queued_input_thread = thread;
                };
                if (native_consumer) {
                    consider(native_consumer->process, native_consumer->thread);
                } else {
                    for (const auto& runtime : runtimes) {
                        const auto pid = runtime->kernel->process().pid;
                        if (!scheduler.process_runnable_count(pid))
                            continue;
                        if (const auto processor = hid_queue.pending_processor(pid))
                            consider(pid, *processor);
                        if (queued_input_thread)
                            break;
                    }
                }
            }
        }
        if (refresh_dispatch)
            active_process = initial_runtime->kernel->active_client_process_id();
        // backboardd forwards HID over Mach. Resolve the destination after
        // polling refreshes the scene, including shell overlays above an app.
        // A poll retry must not restart the window or replace the HID hint.
        if (forwarded_input_until != std::chrono::steady_clock::time_point {}) {
            for (const auto target : { active_process, foreground.process, springboard_pid }) {
                if (target && frame_now < forwarded_input_until) {
                    auto& commit = client_commit(*target);
                    commit.until = std::max(commit.until, forwarded_input_until);
                }
            }
            forwarded_input_until = {};
        }
        auto* active_runtime = active_process == display_urgent_process ? urgent_runtime
            : active_process ? runtime_index.find(*active_process) : nullptr;
        auto* foreground_runtime = foreground.process == active_process ? active_runtime
            : foreground.process == display_urgent_process ? urgent_runtime
            : foreground.process ? runtime_index.find(*foreground.process) : nullptr;
        auto* springboard_runtime = springboard_pid == active_process ? active_runtime
            : springboard_pid == foreground.process ? foreground_runtime
            : springboard_pid == display_urgent_process ? urgent_runtime
            : springboard_pid ? runtime_index.find(*springboard_pid) : nullptr;
        const auto resolve_owner = [&](std::uint32_t pid) {
            if (pid == active_process)
                return active_runtime;
            if (pid == foreground.process)
                return foreground_runtime;
            if (pid == springboard_pid)
                return springboard_runtime;
            if (pid == display_urgent_process)
                return urgent_runtime;
            return runtime_index.find(pid);
        };
        if (native_a32 && refresh_dispatch) {
            // An active scene identifies an application even on images that
            // did not set an app type. Exclude shell and compositor tasks.
            auto* app = active_runtime;
            if (!app && foreground.process) {
                auto* candidate = foreground_runtime;
                if (candidate && app_type(candidate->kernel->process().execution_policy->type()) &&
                    candidate->kernel->process().execution_policy->role() == DarwinProcessRole::FocalUi)
                    app = candidate;
            }
            recent_apps.observe(app && app != initial_runtime && !app->kernel->system_ui_process() &&
                    !app->task_suspended && !app->kernel->process().exited
                ? app->kernel->process().pid : 0U, frame_now);
            // Keep the recent-spawn scan off the worker-only refill path.
            launching_ui_pids.clear();
            std::erase_if(native_launches, [&](const NativeLaunch& launch) {
                auto* vm = runtime_index.find(launch.pid);
                if (!vm || vm->kernel->process().exited)
                    return true;
                // A dyld wait or preparation hold is not an idle application.
                const bool idle = !vm->spawn_boost_until && vm->last_native_run && !vm->worker_processors &&
                    !scheduler.process_runnable_count(launch.pid) &&
                    frame_now >= *vm->last_native_run + std::chrono::milliseconds { 50 };
                if (frame_now >= launch.until || idle || (vm->task_suspended && vm->last_native_run)) {
                    vm->spawn_boost_until.reset();
                    return true;
                }
                if (!vm->spawn_boost_until && boost_index.contains(launch.pid))
                    vm->spawn_boost_until = launch.until;
                // A proxy or extension lease alone must not grant rank 4 or
                // exempt every pending exec from frame protection.
                if (ui_launch(launch, *vm, foreground.process))
                    launching_ui_pids.push_back(launch.pid);
                return false;
            });
        }
        // The kernel attempt can outlive the short dyld/spawn lease.
        const bool launching_ui = native_a32 && (foreground.launching || !launching_ui_pids.empty());
        const bool launching = launching_ui || !native_launches.empty();
        std::optional<XnuThreadId> frame_dependency_thread;
        const auto prefer_display_dependency = [&](Runtime& runtime,
                                                    bool follow_inflight) {
            const auto pid = runtime.kernel->process().pid;
            if (display_lease_expired && display_urgent_process == pid)
                return;
            // Actual native resumptions were revalidated above. A blocked
            // task cannot supply any new runnable hint on this decision.
            if (native_a32 && !scheduler.process_runnable_count(pid))
                return;
            const auto prefer_runnable = [&](std::optional<std::size_t> processor) {
                if (!processor)
                    return;
                const XnuThreadId thread { pid,
                    static_cast<std::uint32_t>(*processor) };
                if (scheduler.is_runnable(thread))
                    frame_dependency_thread = thread;
            };
            const auto& display = display_urgent_process == pid
                ? display_dispatch_snapshot
                : display_snapshot(runtime);
            if (display_urgent_process != pid)
                observe_frame(runtime, display);
            if (native_a32)
                prefer_runnable(display.preceding_receiver);
            if (!frame_dependency_thread)
                prefer_runnable(display.dependency);
            if (!frame_dependency_thread && display.callback_pending &&
                (!native_a32 || NativeProcessRuntime::current_callback_hint(display, frame_now)))
                prefer_runnable(display.callback);
            if (!frame_dependency_thread && follow_inflight) {
                if (native_a32 && !display.inflight.empty())
                    prefer_runnable(display.inflight.front().processor);
                else if (display_inflight_callback_thread &&
                    display_inflight_callback_thread->process == pid && !frame_continuation_thread)
                    prefer_runnable(display_inflight_callback_thread->thread);
            }
        };
        const bool interacting = interaction_generation != 0U &&
            dispatch_now - last_input_dispatch < std::chrono::milliseconds { 300 };
        // Host cooperation and optional compilation can stay quiet longer
        // than the XNU dispatch preference.
        const bool recent_input = interaction_generation != 0U &&
            dispatch_now - last_input_dispatch < std::chrono::milliseconds { 600 };
        const bool scheduled_input = !live_touch_scheduler.empty() || !live_button_scheduler.empty() ||
            pending_home_wake.has_value();
        const auto active_submission = [&](std::chrono::steady_clock::time_point now) {
            return !native_a32 || NativeResidencyPolicy::active_display_submission(now,
                last_display_submission, last_interactive_host_activity,
                launching_ui || foreground.transitioning || !active_contacts.empty() || scheduled_input);
        };
        const bool submitted_active_frame = submitted_frame && active_submission(frame_now);
        const bool recently_submitted_frame = submitted_active_frame || (observed_display_submissions != 0U &&
            (native_a32 ? frame_now - last_active_display_submission : dispatch_now - last_frame_dispatch) <
                recent_frame_window);
        const bool bounded_transition_throttle = foreground.transitioning &&
            foreground_transition_throttle_started &&
            (native_a32 ? frame_now : dispatch_now) - *foreground_transition_throttle_started <
                std::chrono::milliseconds { 2500 };
        // Bound the animation tail to the originating interaction. Continuous
        // boot frames and passive refreshes cannot renew the compiler throttle.
        constexpr auto interaction_window = std::chrono::milliseconds { 1500 };
        const JitActivity activity {
            .submitted_frame = recently_submitted_frame,
            .display_callback = display_inflight_callback_active ||
                (!display_lease_expired && (display_receive_pending || display_callback_pending)),
            .recent_input = recent_input,
            .transition = bounded_transition_throttle,
            .urgent_input = input_preferred_thread || queued_input_thread,
            .interactive_animation = interaction_generation && recently_submitted_frame &&
                dispatch_now - last_input_dispatch < interaction_window,
        };
        // Active submissions renew native animation priority independently of input.
        // A passive VSync callback does not renew the post-gesture window.
        const bool native_input_window = native_a32 && interaction_generation &&
            frame_now - last_interactive_host_activity < interaction_window;
        const bool native_activity = native_a32 && (scheduled_input || !active_contacts.empty() ||
            activity.urgent_input || recently_submitted_frame || bounded_transition_throttle ||
            activity.display_callback);
        const bool native_interaction = native_activity || (native_a32 && (native_input_window || recent_input));
        const bool display_on = initial_runtime->kernel->display_powered_on();
        // Power-off also advances the sequence. Only a guest present clears the boot logo.
        if (!guest_frame_presented && observed_display_submissions != 0)
            guest_frame_presented = !display_state->showing_boot_logo();
        if (native_a32 && !native_boot.ui_ready && guest_frame_presented) {
            native_boot.observe(frame_now, guest_frame_presented, observed_display_submissions, display_on);
            if (native_boot.ui_ready)
                next_native_trim = next_native_detach =
                    *native_boot.ui_ready_at + NativeProcessRuntime::BootState::settle_interval;
        }
        const bool boot_priority = native_a32 && !native_boot.ui_ready;
        const auto runnable_before = scheduler.runnable_count();
        const bool boost_ui = (native_a32 ? native_interaction : activity.prioritize_display()) &&
            runnable_before > 1U && display_on;
        set_interaction_throttle(!native_a32 && activity.throttle());
        interactive_window = !native_a32 && activity.bounded_interaction();
        // Observe runnable peers before choose_next removes this batch from
        // the run queues. Never restrict the only work that can make progress.
        const auto runnable = [&](std::optional<std::uint32_t> pid) {
            return pid && scheduler.process_runnable_count(*pid) != 0U;
        };
        const bool has_foreground_runnable = synchronous_jit && interactive_window &&
            (runnable(active_process) || runnable(foreground.process) ||
                runnable(input_receiver_process) ||
                (display_scanout_owner && runnable(display_scanout_owner->kernel->process().pid)) ||
                std::any_of(visible_processes.begin(), visible_processes.end(), runnable));
        // Direct CoreSurface scanout and IOMFB layer composition have
        // different owners. The latter publishes the submitting PID with the
        // display content. Never use that fallback to refresh a raw mapping.
        auto* panel_owner = display_scanout_owner;
        if (!panel_owner && native_a32 && display_on) {
            const auto pid = initial_runtime->kernel->display_content_owner_process_id();
            auto* owner = pid ? runtime_index.find(pid) : nullptr;
            if (owner && !owner->kernel->process().exited)
                panel_owner = owner;
            // Before the first SwapEnd there may be no content owner and
            // SpringBoard may hold the oldest registration on the same edge.
            else if (boot_priority && runnable(backboardd_pid)) {
                auto* compositor = runtime_index.find(*backboardd_pid);
                if (compositor && !compositor->kernel->process().exited) {
                    const auto& tick = display_snapshot(*compositor);
                    if (tick.queued_at || !tick.inflight.empty())
                        panel_owner = compositor;
                }
            }
        }
        // A remote client can receive its own VSync without producing panel
        // pixels. Give the real scanout owner's pending receiver or callback
        // the existing bounded frame dependency turns while it services the
        // panel. Retain the active client's hint when the panel has no work.
        if ((native_a32 || boost_ui) && panel_owner &&
            panel_owner->kernel->process().pid != active_process &&
            !panel_owner->kernel->process().exited &&
            display_on) {
            prefer_display_dependency(*panel_owner, true);
        }
        if (!frame_dependency_thread && active_runtime)
            prefer_display_dependency(*active_runtime, false);
        // Native launch membership and active_process change only during
        // refresh_dispatch. Keep the ordered role list on worker-only refills.
        if (refresh_dispatch || !boost_ui || !native_a32)
            active_ui_key.reset();
        const auto ui_key = std::tuple { runtime_class_epoch,
            panel_owner ? panel_owner->kernel->process().pid : 0U, boot_priority, recent_input };
        if (boost_ui && active_ui_key != ui_key) {
            active_ui_key = ui_key;
            active_ui = foreground_processes;
            const auto include = [&](std::optional<std::uint32_t> pid) {
                if (pid && std::find(active_ui.begin(), active_ui.end(), *pid) == active_ui.end())
                    active_ui.push_back(*pid);
            };
            if (panel_owner)
                include(panel_owner->kernel->process().pid);
            include(active_process);
            if (native_interaction) {
                include(springboard_pid);
                if (!boot_priority)
                    for (const auto pid : launching_ui_pids)
                        include(pid);
            }
            if (recent_input)
                include(input_receiver_process);
            if (interactive_window) {
                if (refresh_dispatch)
                    sample_input_owners();
                include(system_input_owner);
                include(digitizer_owner);
            }
        }
        ipc_dependency_thread.reset();
        providers.clear();
        // Queue generation covers enqueues and topology, not wait expiry,
        // copyout, send-once transfers or policy changes. Reuse only across
        // a clean indexed worker refill. The sender's published gate bounds
        // both send and receive deadlines, even for a negative provider list.
        // A deferred/invalid gate cannot certify another turn.
        const auto cached_until = provider_deadline;
        const auto before_expiry = [&] {
            return cached_until == EventPollGate::never ||
                (cached_until && poll_kernel.current_absolute_time() < cached_until);
        };
        const bool reuse_providers = reuse_observations && before_expiry();
        if (!reuse_providers) {
            provider_ranges.clear();
            provider_storage.clear();
            provider_deadline = EventPollGate::never;
            cohort_valid = false;
        }
        ++provider_pass;
        // A lone UI owner already has provider rank. A parked image still
        // needs the dependency list, even when every UI thread is blocked.
        const bool watch_ui_providers = native_interaction || launching_ui || !deferred_image_runtimes.empty();
        const bool need_providers = [&] {
            if (!native_a32 || boot_priority || launching_ui || !deferred_image_runtimes.empty() ||
                runnable_before > 1 || !native_activity)
                return true;
            if (!runnable_before)
                return false;
            const auto sole = scheduler.oldest_runnable_thread_except();
            return !sole || (sole->process != active_process && sole->process != springboard_pid &&
                sole->process != foreground.process &&
                (!panel_owner || sole->process != panel_owner->kernel->process().pid));
        }();
        const auto load_providers = [&](Runtime& sender, bool direct) -> std::span<const std::uint32_t> {
            const auto pid = sender.kernel->process().pid;
            auto range = std::ranges::find(provider_ranges, pid, &ProviderRange::sender);
            if (range == provider_ranges.end()) {
                if (native_a32) {
                    const auto until = sender.event_delivery_pending ? 0U :
                        sender.kernel->event_poll_gate().guest_deadline();
                    provider_deadline = std::min(provider_deadline, until);
                }
                sender.kernel->queued_mach_dependency_providers(queued_providers);
                const auto first = provider_storage.size();
                provider_storage.insert(provider_storage.end(), queued_providers.begin(), queued_providers.end());
                provider_ranges.push_back({ pid, first, queued_providers.size() });
                range = provider_ranges.end() - 1;
            }
            // No range into provider_storage is retained over another lookup.
            const auto list = std::span<const std::uint32_t> { provider_storage }.subspan(range->first, range->count);
            if (direct && range->included != provider_pass) {
                range->included = provider_pass;
                providers.insert(providers.end(), list.begin(), list.end());
            }
            return list;
        };
        const auto oldest_provider = [&](std::span<const std::uint32_t> pids,
                                         std::optional<XnuThreadId> excluded = {}) -> std::optional<XnuThreadId> {
            if (pids.empty() || !runnable_before)
                return {};
            return scheduler.oldest_runnable_thread(pids, excluded);
        };
        if (need_providers && foreground_runtime)
            ipc_dependency_thread = oldest_provider(load_providers(*foreground_runtime, true));
        if (need_providers && !ipc_dependency_thread && frame_continuation_thread &&
            frame_continuation_thread->process != foreground.process) {
            if (auto* issuer = resolve_owner(frame_continuation_thread->process))
                ipc_dependency_thread = oldest_provider(load_providers(*issuer, true));
        }
        // A miss without exclusions is also a miss with the yielded thread
        // excluded. Only newly appended providers can change that result.
        const auto checked_providers = providers.size();
        // The launch can outlive the tap and precede a scene binding. Keep
        // each launching application's live dependencies through dyld.
        const auto collect_sender = [&](Runtime* sender) {
            if (sender && !sender->kernel->process().exited)
                load_providers(*sender, true);
        };
        for (const auto pid : launching_ui_pids)
            collect_sender(resolve_owner(pid));
        if (need_providers && watch_ui_providers) {
            if (active_runtime != foreground_runtime)
                collect_sender(active_runtime);
            if (springboard_runtime != active_runtime && springboard_runtime != foreground_runtime)
                collect_sender(springboard_runtime);
            if (!ipc_dependency_thread && providers.size() > checked_providers)
                ipc_dependency_thread = oldest_provider(
                    std::span<const std::uint32_t> { providers }.subspan(checked_providers), native_event_yielded_thread);
        }
        std::optional<XnuThreadId> panel_provider;
        if (need_providers && (native_a32 || (boost_ui && !ipc_dependency_thread)) && panel_owner &&
            (watch_ui_providers || !scheduler.process_runnable_count(panel_owner->kernel->process().pid))) {
            const auto previous_count = providers.size();
            const auto panel_providers = load_providers(*panel_owner, true);
            if (ipc_dependency_thread || providers.size() != previous_count)
                panel_provider = oldest_provider(panel_providers, native_event_yielded_thread);
            if (!ipc_dependency_thread)
                ipc_dependency_thread = panel_provider;
        }
        const auto downstream_providers = [&](std::uint32_t pid) -> std::span<const std::uint32_t> {
            auto* sender = runtime_index.find(pid);
            if (!sender || sender->kernel->process().exited)
                return {};
            return load_providers(*sender, false);
        };
        const bool blocked_ui = native_a32 && (!providers.empty() || !ipc_boosted_pids.empty()) &&
            ((springboard_pid && !runnable(springboard_pid)) || (foreground.process && !runnable(foreground.process)));
        if (!providers.empty() && (launching_ui || boot_priority || (watch_ui_providers && blocked_ui))) {
            const auto direct_count = providers.size();
            NativeProcessRuntime::extend_provider_hop(providers, downstream_providers);
            if (!ipc_dependency_thread && providers.size() > direct_count)
                ipc_dependency_thread = scheduler.oldest_runnable_thread(
                    std::span<const std::uint32_t> { providers }.subspan(direct_count), native_event_yielded_thread);
        }
        const auto direct_dependency_thread = ipc_dependency_thread;
        // The direct and downstream provider union is complete for this
        // turn. Share the index across protection, placement and ranking.
        provider_index.rebuild();
        std::optional<XnuThreadId> boot_thread;
        if (boot_priority && runnable_before) {
            if (!cohort_valid) {
                NativeProcessRuntime::collect_boot_cohort(boot_processes, boot_cohort, downstream_providers);
                cohort_index.rebuild();
                cohort_valid = true;
            }
            // Age roots and providers together, including downstream servers.
            boot_thread = cohort_index.oldest(scheduler, native_event_yielded_thread);
        }
        // A worker can enter the kernel between the preflight and the last
        // cached lookup. Retry once with fresh observations, even if it only
        // moved a right or retired a wait and no new message was enqueued.
        if (reuse_observations && (!lanes.unchanged_native_services() ||
                poll_kernel.mach_message_generation() != mach_generation ||
                poll_dirty->waits_pending.load(std::memory_order_acquire) ||
                poll_dirty->policy_changed.load(std::memory_order_acquire) ||
                poll_dirty->exits_pending.load(std::memory_order_acquire) ||
                (reuse_providers && !before_expiry()))) {
            dispatch_observations_dirty = true;
            dispatch_context_dirty = true;
            continue;
        }
        // Keep Prime available to boot workers until the guest UI is live.
        const bool reserve_prime = display_presenter && display_on && !boot_priority && guest_frame_presented;
        if (native_a32 && reserve_prime != prime_reserved) {
            if (execution_scope)
                execution_scope->set_prime_reserved(reserve_prime);
            prime_reserved = reserve_prime;
        }
#if defined(__ANDROID__)
        // Sample after the reservation change. A failed re-pin can also
        // return Prime to the worker pool between dispatches.
        lanes.refresh_worker_placement();
#endif
        // The worker's affinity alone does not place the ARM32 carrier. At
        // boot fill Gold first, then place overflow carriers on Silver.
        const bool isolate_background = display_presenter && display_on &&
            (boot_priority ? lanes.split_clusters() : guest_frame_presented);
        if (native_a32 && isolate_background != background_isolated) {
            if (execution_scope)
                execution_scope->set_background_isolated(isolate_background);
            background_isolated = isolate_background;
        }
        if (need_providers && runnable_before && !ipc_dependency_thread && !ipc_boosted_pids.empty() &&
            (((native_a32 || foreground.process) && !runnable(foreground.process)) ||
                (boost_ui && panel_owner &&
                    !runnable(panel_owner->kernel->process().pid)))) {
            ipc_dependency_thread = boost_index.oldest(scheduler);
        }
        const auto host_continuation = !synchronous_jit || !lane_policy.host_mapped
            ? std::nullopt : guest_execution_policy.host_continuation(scheduler, dispatch_now);
        auto dispatch_active_process = active_process;
        if (native_a32 && !dispatch_active_process && panel_owner &&
            !panel_owner->kernel->process().exited &&
            display_on) {
            dispatch_active_process = panel_owner->kernel->process().pid;
        }
        // Pair only architectural UI owners and direct, queued dependencies.
        // A generic importance donation or transient spawn boost is insufficient.
        const auto lane_role = [&](const Runtime& runtime) {
            const auto& task = runtime.kernel->process();
            const auto pid = task.pid;
            return JitLaneRole {
                .role = task.execution_policy->role(),
                .scanout = &runtime == panel_owner,
                .foreground = active_process == pid ||
                    (bounded_transition_throttle && foreground.process == pid),
                .input = owns_input(pid) ||
                    (input_preferred_thread && input_preferred_thread->process == pid) ||
                    (queued_input_thread && queued_input_thread->process == pid),
                .callback = display_callback_work_active && display_urgent_process == pid,
                .provider = provider_index.contains(pid),
            };
        };
        const auto display_vsync_deadline = fast_refill && !delivered_events
            ? vsync_deadline_now : initial_runtime->kernel->next_display_vsync_deadline();
        const auto panel_host_deadline = realtime_pacer && display_vsync_deadline
            ? std::optional { realtime_pacer->host_deadline_for(*display_vsync_deadline) } : std::nullopt;
        const bool near_panel = panel_host_deadline &&
            *panel_host_deadline <= frame_now + NativeProcessRuntime::panel_reserve;
        const bool imminent_panel = panel_host_deadline &&
            *panel_host_deadline <= frame_now + NativeProcessRuntime::client_panel_guard;
        // The global urgent registration may belong to a client while the
        // panel is still drawing the preceding pulse.
        const bool panel_runnable = native_a32 && display_on && panel_owner &&
            runnable(panel_owner->kernel->process().pid);
        if (panel_handoff && (!panel_runnable || *panel_handoff != panel_owner->kernel->process().pid))
            panel_handoff.reset();
        const auto panel_work_pending = [&] {
            // A blocked compositor can still have an unfinished callback.
            if (!native_a32 || !display_on || !panel_owner || panel_owner->kernel->process().exited)
                return false;
            const auto& tick = display_snapshot(*panel_owner);
            return tick.queued_at || tick.callback_pending || !tick.inflight.empty();
        };
        const auto last_activity = std::max(last_interactive_host_activity, last_active_display_submission);
        const auto attached = native_a32
            ? execution::native_memory_census.active_runners.load(std::memory_order_relaxed) : 0U;
        const auto quiet_at = last_activity + NativeResidencyPolicy::quiet_period;
        const auto first_detach_at = attached > NativeResidencyPolicy::early_attachment
            ? last_activity + NativeResidencyPolicy::fast_quiet_period : quiet_at;
        // Only a suspended task can be detached during the input tail.
        const bool protect_interaction = frame_now >= first_detach_at ? native_activity : native_interaction;
        bool client_committing = native_a32 && !boot_priority && panel_owner &&
            std::ranges::any_of(client_commits, [&](const ClientCommit& commit) {
                return frame_now < commit.until && commit.pid != panel_owner->kernel->process().pid &&
                    (commit.pid == springboard_pid || commit.pid == foreground.process || commit.pid == active_process) &&
                    scheduler.process_runnable_count(commit.pid);
            });
        const bool protect_native = native_a32 && display_on &&
            (near_panel || protect_interaction || interacting || panel_handoff || client_committing ||
                (panel_runnable && panel_work_pending()) ||
                (!display_lease_expired && (display_receive_pending || display_callback_pending)));
        // Let an already executing compositor finish on Gold. Don't refill
        // its siblings while promoting it back to control. A real delivery
        // can still request its own interrupt in the poll above.
        const bool panel_on_worker = !boot_priority && native_a32 && display_on && panel_owner &&
            lanes.has_active_lane(*panel_owner);
        const bool split_isolated = native_a32 && background_isolated && lanes.split_clusters();
        // Pressure can use the quiet tail, but never an active gesture, a
        // callback or the panel reserve. Descriptor probes do not veto trims.
        const bool active_work = panel_on_worker || protect_native || protect_interaction || launching_ui ||
            (hid_pending && interacting) || frame_now < touch_deadline ||
            display_callback_work_active || display_poll_deferred;
#if defined(__ANDROID__)
        // Latch pressure across boot and active animation. Start the burst
        // at the first safe opportunity, even if input lasts several seconds.
        if (native_a32 && native_trim_requested.load(std::memory_order_relaxed) &&
            native_boot.maintenance_allowed(frame_now, active_work, panel_host_deadline) &&
            native_trim_requested.exchange(false, std::memory_order_acq_rel)) {
            native_pressure_until = frame_now + NativeResidencyPolicy::pressure_window;
            next_native_trim = next_native_detach = frame_now;
        }
#endif
        const bool pressure = frame_now < native_pressure_until;
        const bool maintenance_allowed = native_a32 &&
            native_boot.maintenance_allowed(frame_now, active_work, panel_host_deadline);
        // Pressure lowers the idle age, but a wakeable daemon still needs
        // the full quiet period between animations.
        const auto sweep_quiet_at = last_activity + NativeResidencyPolicy::sweep_quiet_period;
        const bool sweep_allowed = maintenance_allowed && !launching &&
            frame_now >= sweep_quiet_at;
        const bool detach_allowed = maintenance_allowed && frame_now >= first_detach_at;
        const bool early_detach = detach_allowed && frame_now < quiet_at;
#if defined(__ANDROID__) && defined(M_PURGE)
        const bool defer_idle_purge = native_a32 && (!detach_allowed || early_detach);
        if (defer_idle_purge)
            cancel_idle_purge();
#endif
        if (!trim_senders.empty() && active_work)
            trim_senders.clear();
        if (native_a32 && frame_now >= next_native_trim && !maintenance_allowed)
            next_native_trim = frame_now + (near_panel ? NativeProcessRuntime::panel_reserve
                                                       : NativeResidencyPolicy::sweep_interval);
        if (maintenance_allowed && frame_now >= next_native_trim) {
            using Clock = std::chrono::steady_clock;
            // Give coincident deadlines separate turns. A sweep neither waits
            // for the detach quiet period nor advances the detach cursor.
            const auto start = Clock::now();
            // The deadline passed down to both trim paths must also protect
            // the panel if a sender scan or a kernel lock consumes the slice.
            static_assert(NativeProcessRuntime::panel_reserve >= std::chrono::milliseconds { 4 });
            auto deadline = start + NativeResidencyPolicy::slice;
            if (panel_host_deadline)
                deadline = std::min(deadline, *panel_host_deadline - NativeProcessRuntime::panel_reserve);
            const bool trim_due = start < deadline;
            const bool detach_due = trim_due && detach_allowed && frame_now >= next_native_detach;
            const bool sweep_due = trim_due && sweep_allowed && frame_now >= next_native_sweep &&
                (!detach_due || next_native_sweep <= next_native_detach);
            const bool pending_sweep = sweep_due && std::ranges::any_of(runtimes, [](const auto& vm) {
                return vm->native_compression_pending && vm->memory && vm->memory->native_runner_hibernated_atomic();
            });
            if (sweep_due)
                next_native_sweep = pending_sweep ? start + NativeResidencyPolicy::sweep_interval
                                                  : Clock::time_point::max();
            const bool detach_tick = detach_due && !pending_sweep;
            const auto target = pressure ? NativeResidencyPolicy::pressure_target
                                         : NativeResidencyPolicy::runner_target;
            if (detach_tick) {
                const auto private_pages = GuestPageBacking::owned_backing_pages.load(std::memory_order_relaxed) +
                    GuestPageBacking::canonical_slot_pages.load(std::memory_order_relaxed);
                next_native_detach = start + (early_detach ? NativeResidencyPolicy::sweep_interval
                    : NativeResidencyPolicy::interval(pressure, attached, private_pages));
            }
            // A sleeping sender can acquire a new provider after detach.
            // Protect the complete union on sweeps too, and resume a partial
            // scan on a separate bounded tick before touching any VM.
            bool providers_ready = false;
            if (pending_sweep || (detach_tick && attached > target)) {
                if (trim_senders.empty()) {
                    trim_providers.clear();
                    for (const auto& sender : runtimes)
                        if (!sender->kernel->process().exited)
                            trim_senders.push_back(sender->kernel->process().pid);
                }
                const auto scan_end = std::min(deadline, start + NativeResidencyPolicy::slice / 3);
                while (!trim_senders.empty() && Clock::now() < scan_end) {
                    const auto* sender = runtime_index.find(trim_senders.back());
                    trim_senders.pop_back();
                    if (!sender || sender->kernel->process().exited)
                        continue;
                    sender->kernel->queued_mach_dependency_providers(queued_providers);
                    trim_providers.insert(trim_providers.end(), queued_providers.begin(), queued_providers.end());
                }
                if (!trim_senders.empty()) {
                    (pending_sweep ? next_native_sweep : next_native_detach) =
                        start + NativeProcessRuntime::housekeeping_interval;
                } else if (Clock::now() < deadline) {
                    poll_kernel.collect_foreground_ipc_boosts(frame_now, queued_providers);
                    trim_providers.insert(trim_providers.end(), queued_providers.begin(), queued_providers.end());
                    providers_ready = true;
                }
            } else if (detach_tick) {
                trim_senders.clear();
            }
            auto& cursor = pending_sweep ? sweep_cursor : trim_cursor;
            const auto age = NativeResidencyPolicy::idle_age(pressure, attached);
            if (providers_ready && Clock::now() < deadline)
                sample_input_owners();
            bool trimmed = false;
            for (auto remaining = providers_ready ? runtimes.size() : 0U;
                 remaining && Clock::now() < deadline; --remaining) {
                cursor %= runtimes.size();
                auto& task = *runtimes[cursor++];
                if (!task.memory || lanes.has_active_lane(task) || task.pending_exec ||
                    task.execution_prepare_task || task.event_delivery_pending || task.image_activation_pending ||
                    std::ranges::find(deferred_image_runtimes, &task, &DeferredImageRuntime::runtime) !=
                        deferred_image_runtimes.end() ||
                    frame_now < task.native_trim_retry)
                    continue;
                if (pending_sweep) {
                    if (!task.native_compression_pending || !task.memory->native_runner_hibernated_atomic())
                        continue;
                } else if (!task.warm_native_runner() || (!task.task_suspended &&
                    (early_detach || !native_boot.ui_ready_at ||
                        frame_now < *native_boot.ui_ready_at + NativeResidencyPolicy::daemon_settle_interval ||
                        !task.last_native_run || frame_now < *task.last_native_run + age))) {
                    continue;
                }
                const auto& daemon = task.kernel->process();
                const auto& policy = *daemon.execution_policy;
                const auto pid = daemon.pid;
                if (task.spawn_boost_until ||
                    std::ranges::find(native_launches, pid, &NativeLaunch::pid) != native_launches.end())
                    continue;
                if (daemon.exited || pid == 1 || &task == initial_runtime || task.kernel->system_ui_process() ||
                    pid == active_process || pid == foreground.process || recent_apps.retains(pid, frame_now) ||
                    pid == input_receiver_process || owns_input(pid) || &task == panel_owner || &task == urgent_runtime ||
                    task.frame_continuation.preferred() ||
                    policy.visible().value_or(false) || policy.importance()->boosted() ||
                    provider_index.contains(pid) ||
                    boost_index.contains(pid) ||
                    std::ranges::find(trim_providers, pid) != trim_providers.end() ||
                    (!task.task_suspended && app_type(policy.type())) || !lanes.eligible(task))
                    continue;
                bool idle = true;
                for (std::size_t slot = 0; slot < task.allocated.size(); ++slot) {
                    if (!task.allocated[slot])
                        continue;
                    if (!scheduler.idle_waiter({ pid, static_cast<std::uint32_t>(slot) })) {
                        idle = false;
                        break;
                    }
                }
                if (!idle)
                    continue;
                // Scheduler and lane state are control-owned. Recheck this VM's
                // producer notifications, not unrelated Mach queue traffic.
                const auto slot = task.kernel->event_poll_slot();
                const auto now = Clock::now();
                if (now >= deadline ||
                    (slot < PollDirtySet::capacity && (poll_dirty->words[slot / 64].load(std::memory_order_acquire) &
                        (std::uint64_t { 1 } << (slot % 64)))) ||
                    task.kernel->needs_event_poll(poll_kernel.last_absolute_time(), EventPollGate::host_ns(now)) ||
                    policy.importance()->boosted())
                    continue;
                if (native_boot.maintenance_allowed(now, active_work, panel_host_deadline) &&
                    (!physical_input || physical_input->generation.generation() == input_observed) &&
                    poll_kernel.display_submitted_frames() == observed_display_submissions &&
                    (!realtime_pacer || poll_kernel.next_display_vsync_deadline() == display_vsync_deadline) &&
                    NativeResidencyPolicy::can_trim(task.memory->native_runner_state_atomic(), pending_sweep) &&
                    Clock::now() < deadline) {
                    trim_native(task, deadline, pending_sweep);
                    trimmed = true;
                }
                break;
            }
            const auto sweep_at = std::max(next_native_sweep, sweep_quiet_at);
            next_native_trim = std::min(!sweep_allowed && sweep_at <= frame_now
                    ? start + NativeResidencyPolicy::sweep_interval : sweep_at,
                std::max(next_native_detach, first_detach_at));
            if (next_native_trim <= frame_now)
                next_native_trim = start + (trim_due ? NativeProcessRuntime::housekeeping_interval
                                                      : NativeProcessRuntime::panel_reserve);
            if (trimmed)
                continue; // Resample clocks and collect workers before reserving a slice.
        }
        const bool protect_frame = interactive_window &&
            (display_callback_work_active || recently_submitted_frame || activity.urgent_input);
        std::optional<XnuThreadId> frame_preference;
        bool client_vsync_preference = false;
        bool panel_input_pending = false;
        bool panel_pending = false;
        bool panel_pulse = false;
        const bool tracking = frame_now < touch_deadline;
        auto client_commit_until = std::chrono::steady_clock::time_point {};
        constexpr auto client_pulse_budget = std::chrono::milliseconds { 13 };
        std::optional<std::chrono::steady_clock::time_point> client_deadline;
        std::optional<XnuThreadId> scanout_preference;
        std::optional<XnuThreadId> panel_delivery, client_delivery, client_worker;
        const bool after_swap = !boot_priority && panel_owner && (submitted_frame ||
            (swapped_panel == panel_owner->kernel->process().pid &&
                frame_now < last_display_submission + NativeProcessRuntime::client_commit_window));
        const bool after_panel = after_swap || (!boot_priority && panel_owner &&
            completed_panel_turn == panel_owner->kernel->process().pid);
        bool swap_handoff = false;
        boost::container::small_vector<XnuThreadId, 4> display_deliveries;
        if (!client_commits.empty() && refresh_dispatch) {
            std::erase_if(client_commits, [&](const ClientCommit& commit) {
                return !display_on || (panel_owner && commit.pid == panel_owner->kernel->process().pid) ||
                    (commit.pid != active_process && commit.pid != springboard_pid && commit.pid != foreground.process);
            });
        }
        if (panel_owner && protect_native && runnable_before) {
            // Bound shared-edge preference by the represented pulse, even
            // when the Mach notification has retained an older queue position.
            const auto scanout = panel_owner->kernel->process().pid;
            std::optional<std::size_t> panel_input_processor;
            if (input_preferred_thread && input_preferred_thread->process == scanout)
                panel_input_processor = input_preferred_thread->thread;
            else if (queued_input_thread && queued_input_thread->process == scanout)
                panel_input_processor = queued_input_thread->thread;
            else if (hid_pending)
                panel_input_processor = hid_queue.pending_processor(scanout);
            panel_input_pending = panel_input_processor.has_value();
            // Keep the panel reference stable while adding the active client
            // and at most one snapshot per foreground process.
            display_snapshots.reserve(display_snapshots.size() + foreground_processes.size() + 4);
            const auto& panel = display_urgent_process == scanout
                ? display_dispatch_snapshot : display_snapshot(*panel_owner);
            panel_pending = panel.queued_at || panel.callback_pending || !panel.inflight.empty();
            const bool live_pulse = panel.pending_pulse.edge || !panel.inflight.empty();
            auto& edge = last_panel_edge.pending_pulse;
            if (live_pulse) {
                last_panel_pid = scanout;
                edge = panel.pending_pulse;
                for (const auto& frame : panel.inflight)
                    if (frame.pulse.edge > edge.edge)
                        edge = frame.pulse;
            } else if (last_panel_pid != scanout ||
                frame_now >= std::max(edge.queued, edge.refreshed) + client_pulse_budget) {
                edge = {};
            }
            const auto shared_deadline = [&](const DisplaySnapshot::Pulse& pulse) {
                return NativeProcessRuntime::shared_pulse_deadline(
                    live_pulse ? panel : last_panel_edge, pulse, frame_now, client_pulse_budget);
            };
            // The global urgent owner describes just one registration. Keep
            // an exact leader for each other VM on the edge, including a
            // client whose panel counterpart has already reached SwapEnd.
            const auto pending_delivery = [&](std::uint32_t pid, const DisplaySnapshot& tick, bool live_callback = false)
                -> std::optional<XnuThreadId> {
                if (!live_callback && (!tick.queued_at ||
                        frame_now - std::max(*tick.queued_at, tick.pending_pulse.refreshed) >=
                            std::chrono::nanoseconds { iokit_abi::display_vsync::period_absolute_time }))
                    return {};
                for (const auto processor : { tick.preceding_receiver, tick.dependency,
                         NativeProcessRuntime::current_callback_hint(tick, frame_now) ? tick.callback : std::nullopt }) {
                    if (!processor)
                        continue;
                    const XnuThreadId thread { pid, static_cast<std::uint32_t>(*processor) };
                    if (thread != native_event_yielded_thread && scheduler.is_runnable(thread)) {
                        display_deliveries.push_back(thread);
                        return thread;
                    }
                }
                // Mach copyout can leave the run loop waiting on another
                // thread in this VM before NotifyFunc has begun.
                if (live_callback)
                    return scheduler.highest_priority_runnable_thread(pid, native_event_yielded_thread);
                return {};
            };
            panel_delivery = pending_delivery(scanout, panel, !boot_priority && panel.callback_pending &&
                NativeProcessRuntime::current_callback_hint(panel, frame_now));
            // Resolve each named UI owner once, even when several roles
            // coincide. Reuse its snapshot for the shared-edge pass below.
            struct FrameClient {
                std::uint32_t pid;
                const DisplaySnapshot* tick;
                std::chrono::steady_clock::time_point until;
            };
            boost::container::small_vector<FrameClient, 3> frame_clients;
            std::optional<std::chrono::steady_clock::time_point> callback_deadline;
            const auto observe_client = [&](std::optional<std::uint32_t> pid) {
                if (!pid || *pid == scanout || !scheduler.process_runnable_count(*pid))
                    return;
                auto* runtime = resolve_owner(*pid);
                if (!runtime || runtime->kernel->process().exited)
                    return;
                const auto& tick = display_snapshot(*runtime);
                const auto delivery_deadline = shared_deadline(tick.pending_pulse);
                const auto thread = pending_delivery(*pid, tick,
                    !boot_priority && tick.callback_pending && delivery_deadline);
                auto& commit = client_commit(*pid);
                // A delayed receiver gets one window on first observation.
                // Polling the same notification or parked callback cannot renew it.
                if ((thread || tick.callback_pending) && tick.pending_pulse.edge > commit.edge) {
                    commit.edge = tick.pending_pulse.edge;
                    commit.until = frame_now + NativeProcessRuntime::client_commit_window;
                }
                for (const auto& frame : tick.inflight) {
                    commit.until = std::max(commit.until, frame.started + NativeProcessRuntime::client_commit_window);
                    if (!boot_priority && !client_worker && !thread && frame_now < commit.until &&
                        (!client_delivery || (after_swap && !client_deadline))) {
                        const auto end = shared_deadline(frame.pulse);
                        if (!end)
                            continue;
                        const XnuThreadId callback { *pid, static_cast<std::uint32_t>(frame.processor) };
                        if (callback != native_event_yielded_thread && scheduler.is_runnable(callback)) {
                            client_worker = callback;
                            callback_deadline = end;
                        }
                    }
                }
                frame_clients.push_back({ *pid, &tick, commit.until });
                if (!boot_priority && frame_now < commit.until)
                    client_committing = true;
                if (thread && (!client_delivery || (after_panel && !client_deadline))) {
                    // A scene and the shell can both have a runnable
                    // receiver. Hand SwapEnd to the client on this edge
                    // before an unrelated notification from another edge.
                    if (!client_delivery || delivery_deadline) {
                        client_delivery = thread;
                        client_deadline = delivery_deadline;
                    }
                }
            };
            observe_client(active_process);
            if (springboard_pid != active_process)
                observe_client(springboard_pid);
            if (foreground.process != active_process && foreground.process != springboard_pid)
                observe_client(foreground.process);
            // The commit can outlive both touch tracking and NotifyFunc.
            // A new panel pulse, wake, HID report or imminent edge always wins.
            swap_handoff = after_swap && !panel_pending && !panel_handoff && !imminent_panel &&
                !panel_input_pending && ((client_delivery && client_deadline) || client_worker || client_committing);
            const auto prefer = [&](std::uint32_t pid, std::optional<std::size_t> processor) {
                if (!processor || frame_preference)
                    return;
                const XnuThreadId thread { pid, static_cast<std::uint32_t>(*processor) };
                if (thread != native_event_yielded_thread && scheduler.is_runnable(thread))
                    frame_preference = thread;
            };
            // Keep the receiver and the in-flight compositor on control from
            // the first pulse. The client can issue its SVCs on a fast lane.
            frame_preference = panel_delivery;
            // Mach copyout retains the receiver pulse until NotifyFunc.
            // Keep its dependency eligible even if the pulse has aged out.
            if (!swap_handoff)
                NativeProcessRuntime::prefer_panel(panel, scanout, frame_now, prefer,
                    near_panel || panel.callback_pending || !panel.inflight.empty());
            if (!swap_handoff && frame_dependency_thread && frame_dependency_thread->process == scanout)
                prefer(scanout, frame_dependency_thread->thread);
            if (panel_input_pending && !frame_preference)
                prefer(scanout, panel_input_processor);
            // A blocked or yielding callback may need a same-VM lock owner.
            if (panel_runnable && (panel_handoff || panel_pending) && !frame_preference) {
                if (scheduler_handoff_thread && scheduler_handoff_thread->process == scanout)
                    prefer(scanout, scheduler_handoff_thread->thread);
                if (!frame_preference)
                    frame_preference = scheduler.highest_priority_runnable_thread(scanout, native_event_yielded_thread);
            }
            if (imminent_panel && panel_provider && (panel_runnable || !client_delivery))
                prefer(panel_provider->process, panel_provider->thread);
            scanout_preference = frame_preference;
            const bool handoff_callback = swap_handoff && callback_deadline && !client_deadline;
            if (frame_preference)
                client_deadline.reset();
            else if (handoff_callback) {
                frame_preference = client_worker;
                client_deadline = callback_deadline;
                client_vsync_preference = true;
            } else if (client_delivery) {
                frame_preference = client_delivery;
                client_vsync_preference = true;
            }
            if (tracking && !frame_preference && !swap_handoff) {
                for (auto thread : { input_preferred_thread, queued_input_thread })
                    if (thread)
                        prefer(thread->process, thread->thread);
                if (frame_preference)
                    client_deadline = touch_deadline;
            }
            panel_pulse = live_pulse || edge.edge;
            std::optional<XnuThreadId> client_fallback;
            const auto client = [&](const FrameClient& candidate) {
                const auto pid = candidate.pid;
                if (panel_pulse) {
                    const auto& tick = *candidate.tick;
                    if (const auto end = shared_deadline(tick.pending_pulse)) {
                        prefer(pid, tick.preceding_receiver);
                        prefer(pid, tick.dependency);
                        if (NativeProcessRuntime::current_callback_hint(tick, frame_now))
                            prefer(pid, tick.callback);
                        if (frame_preference)
                            client_deadline = end;
                    }
                    for (const auto& frame : tick.inflight) {
                        if (frame_preference)
                            break;
                        if (const auto end = shared_deadline(frame.pulse)) {
                            prefer(pid, frame.processor);
                            if (frame_preference)
                                client_deadline = end;
                        }
                    }
                    client_vsync_preference = frame_preference.has_value();
                }
                // Preserve guest QoS after HID copyout or NotifyFunc. Another
                // client's exact callback still takes precedence over this hint.
                if (!frame_preference && !client_fallback && (!swap_handoff || frame_now < candidate.until) &&
                    (tracking || ((!panel_runnable || after_panel) && frame_now < candidate.until)))
                    client_fallback = scheduler.highest_priority_runnable_thread(pid,
                        runnable_before > 1 ? native_event_yielded_thread : std::nullopt);
            };
            for (const auto& candidate : frame_clients) {
                if (frame_preference)
                    break;
                client(candidate);
            }
            if ((tracking || panel_pulse) && !frame_preference) {
                for (const auto pid : foreground_processes) {
                    if (pid == scanout || pid == active_process || pid == springboard_pid ||
                        pid == foreground.process || !scheduler.process_runnable_count(pid))
                        continue;
                    auto* runtime = runtime_index.find(pid);
                    if (runtime && !runtime->kernel->process().exited)
                        client({ pid, panel_pulse ? &display_snapshot(*runtime) : nullptr, {} });
                    if (frame_preference)
                        break;
                }
            }
            // Once the receiver has copied out its notification it may
            // already be in NotifyFunc. Reserve the same-edge callback
            // before giving a fast worker to a generic commit-window peer.
            if (client_delivery && !handoff_callback)
                client_worker = client_delivery;
            else if (!boot_priority && client_vsync_preference)
                client_worker = frame_preference;
            if (!boot_priority && !client_worker) {
                for (const auto& candidate : frame_clients) {
                    if (frame_now >= candidate.until)
                        continue;
                    client_worker = scheduler.highest_priority_runnable_thread(
                        candidate.pid, native_event_yielded_thread);
                    if (client_worker)
                        break;
                }
            }
            if (!frame_preference)
                frame_preference = client_fallback;
            if (frame_preference && frame_preference->process != scanout) {
                for (const auto& candidate : frame_clients)
                    if (candidate.pid == frame_preference->process)
                        client_commit_until = candidate.until;
                if (tracking && !client_vsync_preference)
                    client_commit_until = std::max(touch_deadline, client_commit_until);
                if (frame_preference == client_fallback)
                    client_deadline = client_commit_until;
            }
        }
        if (frame_preference) {
            if (frame_preference->process == panel_owner->kernel->process().pid)
                ++frame_work.panel_turns;
            else
                ++frame_work.client_turns;
        }
        if (protect_frame) {
            const auto critical = [&](XnuThreadId thread) {
                const auto* runtime = runtime_index.find(thread.process);
                return runtime && thread != yielded_thread && lane_role(*runtime).critical();
            };
            frame_preference = scheduler.peek_matching_any_processor(critical);
        }
        // A targeted join can append a deferred result. Commit it at the top
        // of the loop before choosing a new control owner or staging workers.
        if (native_a32 && !lanes.ready.empty())
            continue;
        const bool panel_frame = panel_owner && protect_native &&
            (panel_runnable || panel_input_pending || panel_pending || client_worker ||
                display_callback_work_active || near_panel);
        // Image installation runs on control at commit. A lone exec can use
        // a quiet gap in a frame only with enough slack before the next edge.
        const bool protect_image_work = protect_native && !boot_priority && !launching_ui;
        const bool defer_background_exec = protect_image_work &&
            (tracking || near_panel || panel_pending || (panel_frame && runnable_before > 1) ||
                (panel_host_deadline && *panel_host_deadline <= frame_now + std::chrono::milliseconds { 12 }));
        defer_background_image = defer_background_exec || (protect_image_work &&
            (recently_submitted_frame || display_callback_work_active || activity.urgent_input));
        // Recheck against this turn's complete UI and IPC observations. Publish
        // once on release. A busy VM then uses the normal last-lane redrive.
        // The kernel already armed each image's absolute age limit in the index.
        bool retry_images = false;
        for (auto& item : deferred_image_runtimes) {
            if (!item.retry && (!defer_background_image ||
                    critical_image_owner(*item.runtime, panel_owner, active_process, foreground.process))) {
                item.retry = true;
                item.runtime->kernel->invalidate_event_poll();
                retry_images = true;
            }
        }
        if (retry_images)
            continue;
        bool exec_deferred = false;
        const auto defer_exec = [&](const Runtime& vm) {
            if (!vm.pending_exec || !defer_background_exec)
                return false;
            const auto& task = vm.kernel->process();
            const auto pid = task.pid;
            const auto queued = vm.pending_exec->queued_at;
            // The foreground PID includes the transition destination.
            if (pid == active_process || pid == foreground.process || pid == springboard_pid ||
                pid == backboardd_pid || &vm == panel_owner || provider_index.contains(pid) ||
                app_type(task.execution_policy->type()) ||
                (queued != std::chrono::steady_clock::time_point {} &&
                    frame_now - queued >= std::chrono::milliseconds { 1200 }))
                return false;
            exec_deferred = true;
            return true;
        };
        const bool panel_urgent = panel_delivery || scanout_preference || panel_handoff || imminent_panel ||
            (panel_pending && (boot_priority || panel_runnable));
        const bool client_commit_ready = tracking || frame_now < client_commit_until || panel_pulse;
        std::optional<XnuThreadId> client_direct;
        const Runtime* client_on_worker = nullptr;
        if (protect_native && (!panel_runnable || after_panel) && !panel_urgent && !panel_input_pending &&
            frame_preference && (client_vsync_preference || client_commit_ready) &&
            (client_commit_until == std::chrono::steady_clock::time_point {} || frame_now < client_commit_until) &&
            (!panel_host_deadline || *panel_host_deadline > frame_now + NativeProcessRuntime::client_panel_guard)) {
            const auto pid = frame_preference->process;
            const auto* client_vm = resolve_owner(pid);
            if (client_vm && client_vm != panel_owner) {
                const auto role = client_vm->kernel->process().execution_policy->role();
                if (pid == active_process || pid == springboard_pid || pid == foreground.process ||
                    role == DarwinProcessRole::FocalUi || role == DarwinProcessRole::Ui ||
                    role == DarwinProcessRole::NonFocalUi) {
                    if (NativeProcessRuntime::direct_ready(*client_vm)) {
                        client_direct = frame_preference;
                    } else if (lanes.has_active_lane(*client_vm)) {
                        // Let the existing Gold turn finish. Do not interrupt
                        // the client to move it to control or add a sibling.
                        client_on_worker = client_vm;
                    }
                }
            }
        }
        // Do not give unrelated panel work the control slot back immediately
        // after SwapEnd. A new panel wake still cuts the client turn short.
        const auto ui_on_worker = [&](const Runtime* vm) {
            return (panel_on_worker && vm == panel_owner) || vm == client_on_worker;
        };
        const auto* direct_panel = !client_direct && panel_runnable && !panel_on_worker && !client_on_worker &&
            (!boot_priority || protect_native) && NativeProcessRuntime::direct_ready(*panel_owner)
            ? panel_owner : nullptr;
        // Use the same client set for admission, placement and slice length.
        // The compositor can itself own an input queue.
        const auto ui_worker = [&](const Runtime& vm, std::uint32_t pid) {
            return &vm != panel_owner && (pid == springboard_pid || pid == active_process ||
                (protect_native && !boot_priority && pid == foreground.process) ||
                (client_delivery && client_delivery->process == pid) ||
                (input_preferred_thread && input_preferred_thread->process == pid) ||
                (queued_input_thread && queued_input_thread->process == pid));
        };
        std::optional<XnuThreadId> reserved_thread;
        const Runtime* reserved_owner = nullptr;
        // Never interrupt a frame owner, the input path or a live RPC
        // dependency. Rebuild the barrier from runnable UI owners each turn:
        // no stale waiter can survive a block, exec, exit or end of a frame.
        // The role/type projection is refreshed by the policy gate. A
        // pending change may precede the next class refresh by one turn.
        const bool live_rank = policy_change_pending ||
            (native_a32 && poll_dirty->policy_changed.load(std::memory_order_acquire));
        const auto base_rank = [&](const Runtime& vm) {
            return live_rank ? static_peer_rank(vm) : vm.static_peer_rank;
        };
        const auto background = [&](const Runtime& vm) {
            const auto& task = vm.kernel->process();
            const auto pid = task.pid;
            return &vm != panel_owner && &vm != urgent_runtime && pid != 1 && pid != backboardd_pid &&
                pid != springboard_pid && pid != active_process && pid != foreground.process &&
                pid != input_receiver_process && !owns_input(pid) && !ui_worker(vm, pid) &&
                !provider_index.contains(pid) && !boost_index.contains(pid) && !vm.kernel->system_ui_process() &&
                !vm.frame_continuation.preferred() && (!vm.spawn_boost_until || frame_now >= *vm.spawn_boost_until) &&
                base_rank(vm) < 2 &&
                !task.execution_policy->importance()->boosted();
        };
        std::uint64_t protected_reads = 0, protected_writes = 0;
        if (!boot_priority && protect_native && runnable_before) {
            const auto protect = [&](const Runtime* vm) {
                if (!vm || vm->task_suspended || vm->kernel->process().exited ||
                    !NativeProcessRuntime::control_available(*vm) ||
                    !scheduler.has_native_candidate(vm->kernel->process().pid))
                    return;
                const auto reads = vm->memory->native_shared_read_mask();
                const auto writes = vm->memory->native_shared_write_mask();
                if (!(reads | writes))
                    return;
                protected_reads |= reads;
                protected_writes |= writes;
                if (lanes.outstanding())
                    lanes.drain_conflicts(*vm, background);
            };
            if (panel_runnable)
                protect(panel_owner);
            if (active_runtime != panel_owner)
                protect(active_runtime);
            const auto scanout = panel_owner ? panel_owner->kernel->process().pid : 0U;
            if (springboard_pid && springboard_pid != active_process && springboard_pid != scanout)
                protect(springboard_runtime);
            if (foreground.process && foreground.process != active_process && foreground.process != scanout &&
                foreground.process != springboard_pid)
                protect(foreground_runtime);
        }
        const auto overlaps_frame = [&](const Runtime& vm) {
            // These owners can never be background blockers. Avoid even
            // the stripe mask loads for the two sides of a UI handoff.
            if (!(protected_reads | protected_writes) || &vm == panel_owner || &vm == active_runtime ||
                &vm == springboard_runtime || &vm == foreground_runtime)
                return false;
            return (vm.memory->native_shared_write_mask() & (protected_reads | protected_writes)) ||
                (vm.memory->native_shared_read_mask() & protected_writes);
        };
        const auto blocked_provider = blocked_ui ? ipc_dependency_thread : std::nullopt;
        if (runnable_before && (blocked_provider || (!boot_priority && protect_native))) {
            // A direct compositor already has its own slot. Offer the first
            // free fast worker to the client receiving this pulse.
            const bool client_first = direct_panel || !panel_runnable;
            const auto first_delivery = client_first ? client_worker : scanout_preference;
            const auto second_delivery = client_first ? scanout_preference : client_worker;
            // Do not fill the last lane with an unrelated sibling from the
            // same process. A blocked receiver can instead donate to its IPC provider.
            for (const auto& candidate : { first_delivery, second_delivery, blocked_provider, input_preferred_thread,
                     queued_input_thread, frame_preference, frame_dependency_thread,
                     display_urgent_receiver_thread, callback_hint,
                     frame_continuation_thread, direct_dependency_thread, display_inflight_callback_thread }) {
                if (!candidate || candidate == native_event_yielded_thread || !scheduler.is_runnable(*candidate))
                    continue;
                auto* owner = resolve_owner(candidate->process);
                if (owner == direct_panel || (client_direct && candidate->process == client_direct->process))
                    continue; // Control already reserves this VM exclusively.
                if (owner && !ui_on_worker(owner) && !owner->event_delivery_pending && !defer_exec(*owner) &&
                    lanes.eligible(*owner) && !(overlaps_frame(*owner) && background(*owner))) {
                    reserved_thread = candidate;
                    reserved_owner = owner;
                    break;
                }
            }
        }
        using Admission = NativeProcessRuntime::Admission;
        auto admission = Admission::WorkersOnly;
        bool short_direct_turn = false;
        // Keep the policy's priority/FIFO arbitration even on a hint-free
        // turn. Its empty observation needs only the current lease clock.
        const bool ordinary = async_execution && !boot_thread && !boost_ui && !interaction_generation &&
            !protect_native && !scheduler_handoff_thread && !display_callback_work_active && !display_urgent_thread &&
            !display_urgent_lease_deadline && !yielded_thread && !native_event_yielded_thread &&
            !frame_dependency_thread && !frame_continuation_thread && !activity.urgent_input &&
            !ipc_dependency_thread && !transition_process && !dispatch_active_process &&
            foreground_processes.empty();
        if (ordinary)
            ordinary_dispatch.now = dispatch_now;
        else
            hinted_dispatch = {
            .now = dispatch_now,
            .debugger_thread = debugger_thread,
            .explicit_handoff_thread = scheduler_handoff_thread,
            .realtime_process = display_urgent_process,
            .realtime_callback_thread = callback_hint,
            .realtime_receiver_thread =
                display_lease_expired ? std::nullopt : display_urgent_receiver_thread,
            .realtime_yielded_thread = native_a32
                ? native_event_yielded_thread : yielded_thread,
            .realtime_inflight_thread = display_inflight_callback_thread,
            .frame_dependency_thread = frame_dependency_thread,
            .frame_continuation_thread = frame_continuation_thread,
            .input_target_thread = input_preferred_thread,
            .queued_input_thread = queued_input_thread,
            .ipc_dependency_thread = ipc_dependency_thread,
            .frame_preference_thread = frame_preference,
            .deferred_thread = synchronous_jit && deferred_same_vm_skips >= 2U
                ? deferred_same_vm_thread : boot_thread,
            .input_receiver_process = input_receiver_process,
            .foreground_transition_process = transition_process,
            .active_process = dispatch_active_process,
            .foreground_processes = boost_ui ? active_ui : foreground_processes,
            .interaction_generation = interaction_generation,
            .realtime_notification_pending =
                display_receive_pending || display_callback_pending,
            .realtime_work_pending = display_callback_work_active,
            .realtime_inflight = display_inflight_callback_active,
            .realtime_lease_active = display_urgent_lease_deadline &&
                dispatch_now < *display_urgent_lease_deadline,
            .boost_ui = boost_ui,
            .protect_native = protect_native,
            };
        const auto& dispatch_observation = ordinary ? ordinary_dispatch : hinted_dispatch;
        const auto dispatch = !synchronous_jit ? GuestDispatchDecision { }
            : guest_dispatch_policy.decide(scheduler, dispatch_observation,
                host_continuation);
        if (dispatch.explicit_handoff_stale)
            scheduler_handoff_thread.reset();
        if (dispatch.reason == GuestDispatchReason::Debugger ||
            dispatch.reason == GuestDispatchReason::ExplicitHandoff)
            static_cast<void>(guest_execution_policy.host_continuation(
                scheduler, dispatch_now, true));
        const auto preferred_thread = dispatch.preferred_thread;
        const auto urgent_receiver = [&](XnuThreadId thread) {
            return input_preferred_thread == thread || queued_input_thread == thread ||
                (!display_lease_expired && display_receive_pending &&
                    display_urgent_receiver_thread == thread) ||
                (dispatch.preferred_thread == thread &&
                    dispatch.reason == GuestDispatchReason::RealtimeReceiver);
        };
        const auto is_interactive_or_essential_process = [&](const Runtime& runtime) {
            const auto& task = runtime.kernel->process();
            const auto pid = task.pid;
            const auto& policy = *task.execution_policy;
            return &runtime == initial_runtime || &runtime == panel_owner ||
                input_receiver_process == pid || active_process == pid ||
                foreground.process == pid ||
                runtime.image_activation_pending || policy.visible().value_or(false) ||
                (runtime.spawn_boost_until && dispatch_now < *runtime.spawn_boost_until) ||
                boost_index.contains(pid) ||
                (preferred_thread && preferred_thread->process == pid) ||
                provider_index.contains(pid) ||
                policy.importance()->boosted() || owns_input(pid) ||
                runtime.jit_cache_class == JitCodeCacheClass::BootCritical;
        };
        const bool debugger_only =
            dispatch.reason == GuestDispatchReason::Debugger;
        const bool explicit_handoff = dispatch.reason == GuestDispatchReason::ExplicitHandoff;
        const auto* preferred_info =
            preferred_thread ? scheduler.find_info(*preferred_thread) : nullptr;
        const auto preferred_processor = preferred_info &&
                preferred_info->bound_processor
            ? *preferred_info->bound_processor
            : 0U;
        const auto selection_time = synchronous_jit && lane_policy.host_mapped
            ? std::chrono::steady_clock::now() : dispatch_host_now;
        // Include the next live/replay sample in both execution and wait
        // deadlines, even when the next frontend poll is later.
        auto lane_deadline = host_control_deadline.value_or(JitLanePolicy::Clock::time_point::max());
        if (panel_host_deadline)
            lane_deadline = std::min(lane_deadline, *panel_host_deadline);
        const bool host_awaiting = scheduler.host_await_count() != 0;
        guest_execution_coordinator->arm_host_completions(host_awaiting);
        if (!synchronous_jit) {
            // A completed channel still counts as outstanding until collection.
            // The control slot is independent even when all workers are busy.
            const auto direct_policy = native_a32 && !panel_frame && runnable_before &&
                    !panel_on_worker && !client_on_worker
                ? NativeProcessRuntime::direct_policy_for(boot_priority, lanes.outstanding() != 0,
                    guest_execution_coordinator->has_completed_async(),
                    panel_host_deadline ? *panel_host_deadline - frame_now
                                        : std::chrono::steady_clock::duration::max())
                : NativeProcessRuntime::DirectPolicy::Disabled;
            if (runnable_before && (lanes.available() || direct_panel || client_direct ||
                    direct_policy != NativeProcessRuntime::DirectPolicy::Disabled)) {
                const auto launching_pid = [&](std::uint32_t pid) {
                    return launching_ui && ((foreground.launching && foreground.process == pid) ||
                        std::ranges::find(launching_ui_pids, pid) != launching_ui_pids.end());
                };
                const auto fast_only = [&](std::uint32_t pid) {
                    return launching_ui && (provider_index.contains(pid) || launching_pid(pid));
                };
                const auto peer_rank = [&](const Runtime& peer, std::uint32_t pid) -> unsigned {
                    const auto task = native_process_runtime.dispatch_task(peer, pid);
                    const bool provider = native_a32 && provider_index.contains(pid);
                    if (launching_pid(pid) || (launching_ui && provider))
                        return 4;
                    if (!boot_priority && (native_interaction || launching_ui) &&
                        (&peer == panel_owner || foreground.process == pid))
                        return 4;
                    if (native_a32 && (pid == 1 || task.system_ui))
                        return boot_priority ? 4U : 3U;
                    if (boot_priority && cohort_index.contains(pid))
                        return 4;
                    if (native_a32 && ((panel_provider && panel_provider->process == pid) ||
                            (frame_preference && frame_preference->process == pid) ||
                            (scanout_preference && scanout_preference->process == pid) ||
                            peer.frame_continuation.preferred()))
                        return 3;
                    if (&peer == panel_owner || &peer == urgent_runtime || &peer == active_runtime)
                        return 3;
                    if (input_receiver_process == pid || foreground.process == pid ||
                        (protect_native && (owns_input(pid) || pid == backboardd_pid)))
                        return 3;
                    const bool launch = native_a32 && peer.spawn_boost_until &&
                        frame_now < *peer.spawn_boost_until && !peer.task_suspended &&
                        (boot_priority || !protect_native || app_type(peer.kernel->process().execution_policy->type()));
                    if (launch || provider || (native_a32 && ipc_dependency_thread &&
                            ipc_dependency_thread->process == pid))
                        return 3;
                    const auto rank = base_rank(peer);
                    if (rank >= 2)
                        return rank;
                    if ((ipc_dependency_thread && ipc_dependency_thread->process == pid) ||
                        boost_index.contains(pid) || task.importance->boosted())
                        return 2;
                    return rank || (!native_a32 && peer.spawn_boost_until &&
                        dispatch_now < *peer.spawn_boost_until) ? 1U : 0U;
                };
                const auto placement = [&](const Runtime& peer, std::uint32_t pid) {
                    return NativeProcessRuntime::Placement { peer_rank(peer, pid), native_a32 && ui_worker(peer, pid) };
                };
                // Count runnable siblings of shared JIT workers in the rank
                // bound. Exclusive workers cannot supply a peer.
                const auto ready_peer = [&](std::optional<std::uint32_t> pid) {
                    if (!runnable(pid))
                        return false;
                    const auto* vm = runtime_index.find(*pid);
                    return vm && lanes.eligible(*vm);
                };
                const auto max_peer_rank = [&]() -> unsigned {
                    if (boot_priority || native_interaction || launching_ui)
                        return 4;
                    if (async_jit && scheduler.runnable_count() == 1)
                        return 0;
                    if (native_a32 || live_rank || jit_classes_dirty || ready_peer(active_process) ||
                        ready_peer(display_urgent_process) || ready_peer(foreground.process) ||
                        ready_peer(input_receiver_process) ||
                        (panel_owner && ready_peer(panel_owner->kernel->process().pid)) ||
                        std::ranges::any_of(foreground_processes, ready_peer))
                        return 3;
                    if (interactive_window || boost_ui || ipc_dependency_thread ||
                        std::ranges::any_of(ipc_boosted_pids, ready_peer))
                        return 2;
                    return 0;
                };
                const auto fast_available = native_a32 ? lanes.available_fast() : lanes.available();
                // Keep one background Silver turn progressing during a
                // dual-owner frame. Providers, donations and input are
                // independent of this limit, as are already running lanes.
                const bool dual_owner = split_isolated && !boot_priority && panel_frame &&
                    (client_worker || client_direct || client_on_worker || client_committing || tracking);
                const auto background_slots = dual_owner ? std::size_t { !lanes.has_silver_background() } : SIZE_MAX;
                // Only hold a lane for a known, runnable dependency.
                const bool reserve = reserved_thread && execution_channel_count > 1 &&
                    fast_available == lanes.available();
                admission = native_process_runtime.admit_async(scheduler, scheduler_handoff_thread,
                    guest_dispatch_policy, dispatch_observation, runtime_index, scheduled_batch,
                    lanes.available(), [&](const Runtime& vm, unsigned rank) {
                        // Also applies to the FIFO fairness probe, which passes rank zero.
                        if (defer_exec(vm))
                            return false;
                        // No lane or mapping mutation between the urgent
                        // reservation probe and this batch's owner walk.
                        if (&vm == reserved_owner)
                            return true;
                        // Only probe the extra barrier after checking Silver
                        // capacity. Rank includes UI, input, providers and
                        // live donations. All ranks still check active lanes.
                        const bool blocks_frame = rank < 2 &&
                            (!vm.spawn_boost_until || frame_now >= *vm.spawn_boost_until) && overlaps_frame(vm);
                        return !blocks_frame && !ui_on_worker(&vm) &&
                            !(native_a32 && vm.event_delivery_pending) && lanes.eligible(vm);
                    }, placement, nullptr, reserved_runtimes, native_a32, !lanes.outstanding(),
                    max_peer_rank(), reserve, reserved_thread, fast_available,
                    split_isolated,
                    protect_native || native_interaction || display_callback_work_active ||
                        bounded_transition_throttle || launching_ui || !ipc_boosted_pids.empty(),
                    direct_policy, launching, boot_priority,
                    { display_deliveries.data(), display_deliveries.size() }, direct_panel, nullptr,
                    client_direct, fast_only, background_slots);
                if (admission == Admission::DirectWithWorkers)
                    short_direct_turn = native_interaction && native_process_runtime.direct_rank() < 3;
            }
            if (native_event_yielded_thread && !scheduled_batch.empty() &&
                (scheduled_batch.size() > 1 || scheduled_batch.front().thread != native_event_yielded_thread))
                native_event_yielded_thread.reset();
            // The diagnostic's default timestamp samples the host clock.
            auto& counters = performance_counters();
            if (native_a32 && counters.display_window_active() &&
                (counters.frame_content_diagnostics_enabled() || counters.cpu_source_diagnostics_enabled())) {
                for (const auto& next : scheduled_batch)
                    counters.record_diagnostic_input_execute(next.thread.process, next.thread.thread);
            }
        }
        if (fast_refill && scheduled_batch.empty() && !lanes.outstanding()) {
            refill_workers = false;
            continue;
        }
        const auto hard_serial = [&](XnuThreadId thread) {
            return debugger_only || (debug_request && debug_request->kind == GdbResumeKind::Step) ||
                explicit_handoff || urgent_receiver(thread) ||
                guest_execution_policy.needs_progress_step(thread) ||
                guest_parallelism_policy.should_serialize(thread);
        };
        auto lane_limit = !synchronous_jit ? execution_channel_count
            : lane_policy.width(execution_channel_count, interactive_window, selection_time, lane_deadline);
        if (synchronous_jit && !lane_policy.host_mapped && display_vsync_deadline) {
            const auto reserve = interactive_window ? JitLanePolicy::interactive_reserve
                : std::chrono::microseconds { 1000 };
            if (*display_vsync_deadline - std::min(dispatch_guest_now, *display_vsync_deadline) <
                static_cast<std::uint64_t>(std::chrono::nanoseconds { reserve }.count()))
                lane_limit = 1;
        }
        const auto primary_serial = [&](const XnuScheduledSlice& slice) {
            const auto thread = slice.thread;
            if (lane_limit == 1 || hard_serial(thread))
                return true;
            if (!interactive_window)
                return false;
            const auto* runtime = reserved_runtimes[slice.processor];
            return !runtime || !lane_role(*runtime).critical();
        };
        const auto has_ui_peer = [&](const AddressSpace* memory) {
            if (!scheduler.runnable_count())
                return false;
            const auto peer = [&](XnuThreadId thread) {
                const auto* runtime = runtime_index.find(thread.process);
                return runtime && runtime->memory.get() != memory &&
                    (interactive_window ? lane_role(*runtime).relevant_peer()
                                        : is_interactive_or_essential_process(*runtime));
            };
            return scheduler.any_runnable_matching(peer);
        };
        const auto reserve_guest_slice = [&](std::size_t processor,
                                             std::optional<XnuThreadId> hint,
                                             std::optional<XnuThreadId> ordinary_head) {
            const bool cpu_diagnostics = performance_counters().cpu_source_diagnostics_enabled();
            const auto* ordinary_info = cpu_diagnostics && ordinary_head
                ? scheduler.find_info(*ordinary_head) : nullptr;
            const auto ordinary_priority = ordinary_info ? ordinary_info->scheduled_priority : -1;
            auto scheduled = scheduler.reserve_slice(processor, hint);
            if (!scheduled && hint && !debugger_only && scheduled_batch.empty())
                scheduled = scheduler.reserve_slice(processor);
            if (scheduled && cpu_diagnostics) {
                const auto* info = scheduler.find_info(scheduled->thread);
                dispatch_contexts[processor] = {
                    .dispatched_at = std::chrono::steady_clock::now(),
                    .selected_priority = info ? info->scheduled_priority : -1,
                    .processor = static_cast<std::uint32_t>(processor),
                    .ordinary_process = ordinary_head ? ordinary_head->process : 0U,
                    .ordinary_thread = ordinary_head ? ordinary_head->thread : 0U,
                    .ordinary_priority = ordinary_priority,
                    .reason = static_cast<std::uint32_t>(dispatch.reason),
                    .preferred = preferred_thread == scheduled->thread,
                };
            }
            return scheduled;
        };
        auto reservable_ticks = remaining_ticks;
        std::optional<XnuThreadId> skipped_same_vm;
        std::array<const AddressSpace*, maximum_virtual_processors> selected_memories;
        bool global_peer_exhausted = false;
        for (std::size_t lane = 0;
            synchronous_jit && lane < guest_processor_count; ++lane) {
            if (bounded_execution && reservable_ticks == 0)
                break;
            // Admit a bound preference first so a serial cut cannot skip
            // its processor. Visit the remaining processors in queue order.
            const auto processor = lane == 0U ? preferred_processor
                : lane <= preferred_processor ? lane - 1U : lane;
            auto hint = processor == preferred_processor ? preferred_thread : std::nullopt;
            const bool cpu_diagnostics =
                performance_counters().cpu_source_diagnostics_enabled();
            const auto ordinary_head = cpu_diagnostics || !scheduled_batch.empty()
                ? scheduler.peek_next_for_processor(processor) : std::nullopt;
            if (!scheduled_batch.empty()) {
                if (!ordinary_head)
                    continue;
                const auto eligible = [&](XnuThreadId thread) {
                    if (thread == yielded_thread)
                        return false;
                    const auto* runtime = runtime_index.find(thread.process);
                    if (!runtime)
                        return false;
                    const auto* memory = runtime->memory.get();
                    for (std::size_t i = 0; i < scheduled_batch.size(); ++i) {
                        const auto* used = selected_memories[i];
                        if (!used || used == memory) {
                            if (thread == ordinary_head && !skipped_same_vm)
                                skipped_same_vm = thread;
                            return false;
                        }
                    }
                    const bool cold = lane_policy.host_mapped &&
                        selection_time < runtime->peer_translation_cooldown;
                    if (interactive_window && cold)
                        return false;
                    const auto role = interactive_window ? lane_role(*runtime) : JitLaneRole { };
                    if (interactive_window && !role.relevant_peer())
                        return false;
                    return JitLanePolicy::admit_peer(interactive_window, true,
                        hard_serial(thread), role, cold);
                };
                // Look past an ineligible head without dequeuing it. A bound
                // thread on a later processor may still own an independent VM.
                if (eligible(*ordinary_head)) {
                    hint = ordinary_head;
                } else {
                    hint = scheduler.peek_matching_for_processor(
                        processor, eligible, SIZE_MAX, !global_peer_exhausted);
                    if (!hint) {
                        // Only the local queue changes until the next admission.
                        global_peer_exhausted = true;
                        continue;
                    }
                }
            }
            const auto scheduled = reserve_guest_slice(processor, hint, ordinary_head);
            if (scheduled) {
                scheduled_batch.push_back(*scheduled);
                auto* admitted_runtime = runtime_index.find(scheduled->thread.process);
                reserved_runtimes[processor] = admitted_runtime;
                if (bounded_execution) {
                    reservable_ticks -=
                        std::min(reservable_ticks, scheduled->tick_budget);
                }
                if (scheduled_batch.size() >= lane_limit ||
                    (scheduled_batch.size() == 1U && primary_serial(*scheduled))) {
                    break;
                }
                selected_memories[scheduled_batch.size() - 1] =
                    admitted_runtime ? admitted_runtime->memory.get() : nullptr;
                global_peer_exhausted = false;
                if (interactive_window) {
                    // The dispatch hint can belong to another UI client.
                    // Only the admitted primary can nominate a provider.
                    admitted_runtime->kernel->queued_mach_dependency_providers(providers);
                }
            }
            // A debugger-selected thread is the only thread allowed to make
            // progress for this resume request. Other handoff hints consume
            // one processor; the remaining processors still select from XNU's
            // run queues independently.
            if (debugger_only)
                break;
        }
        if (synchronous_jit) {
            // A singleton input turn cannot consume a deferred grant.
            if (deferred_same_vm_thread && !scheduled_batch.empty() &&
                scheduled_batch.front().thread != deferred_same_vm_thread &&
                primary_serial(scheduled_batch.front())) {
                if (scheduler.is_runnable(*deferred_same_vm_thread))
                    skipped_same_vm = deferred_same_vm_thread;
            }
            if (deferred_same_vm_thread != skipped_same_vm)
                deferred_same_vm_skips = 0;
            deferred_same_vm_thread = skipped_same_vm;
            if (skipped_same_vm && deferred_same_vm_skips < 2U)
                ++deferred_same_vm_skips;
        }

        std::optional<std::uint64_t> display_vsync_tick_budget;
        if (!native_a32 && !scheduled_batch.empty() && display_vsync_deadline) {
            const auto now = lane_policy.host_mapped
                ? initial_runtime->kernel->current_absolute_time() : dispatch_guest_now;
            if (*display_vsync_deadline > now) {
                display_vsync_tick_budget = std::max<std::uint64_t>(
                    1, duration_to_guest_ticks(*display_vsync_deadline - now,
                           darwin::mach::thread_policy::
                               absolute_time_units_per_second,
                           guest_ticks_per_second));
            }
        }
        auto batch_ticks = remaining_ticks;
        const bool plan_jit_budget = synchronous_jit && lane_policy.host_mapped;
        const auto host_control_delay =
            plan_jit_budget && host_control_deadline
                ? std::optional<std::chrono::nanoseconds> { std::chrono::
                          duration_cast<std::chrono::nanoseconds>(
                              *host_control_deadline - std::chrono::steady_clock::now()) }
                : std::nullopt;
        const auto display_deadline_delay =
            plan_jit_budget && realtime_pacer && display_vsync_deadline
                ? std::optional<std::chrono::nanoseconds> { realtime_pacer
                          ->delay_until(*display_vsync_deadline) }
                : std::nullopt;
        const auto measured_jit_block = std::chrono::nanoseconds {
            static_cast<std::chrono::nanoseconds::rep>(
                plan_jit_budget ? performance_counters().jit_block_compile_p99_nanoseconds() : 0)
        };
        const auto report_jit_dispatch = [&](const PreparedGuestSlice& prepared) {
            if (performance_counters().cpu_source_diagnostics_enabled() &&
                prepared.scheduled.runnable_since != std::chrono::steady_clock::time_point { }) {
                const auto* scheduled = &prepared.scheduled;
                const auto context = async_jit
                    ? DiagnosticSchedulerDispatchContext {
                        .dispatched_at = prepared.admitted_at,
                        .selected_priority = scheduler.find_info(scheduled->thread)->scheduled_priority,
                        .processor = static_cast<std::uint32_t>(scheduled->processor),
                    }
                    : dispatch_contexts[scheduled->processor];
                const auto dispatched_at = context.dispatched_at;
                const auto nanoseconds = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        dispatched_at - scheduled->runnable_since).count());
                performance_counters().record_diagnostic_scheduler_dispatch(
                    scheduled->thread.process, scheduled->thread.thread,
                    scheduled->runnable_generation,
                    scheduled->front_continuation, nanoseconds, &context);
                // Transition-localization probe. It records only severe
                // runnable starvation while CPU source diagnostics are
                // explicitly active.
                if (nanoseconds >= 50'000'000U) {
                    const auto* info = scheduler.find_info(scheduled->thread);
                    const auto transition =
                        initial_runtime->kernel
                            ->foreground_transition_snapshot();
                    output.line(
                        "[perf] scheduler-stall pid=" +
                        std::to_string(scheduled->thread.process) +
                        " thread=" +
                        std::to_string(scheduled->thread.thread) +
                        " wait-ns=" + std::to_string(nanoseconds) +
                        " dispatched-ns=" + std::to_string(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                dispatched_at.time_since_epoch()).count()) +
                        " runnable-generation=" +
                        std::to_string(scheduled->runnable_generation) +
                        " dispatch-reason=" +
                        std::to_string(static_cast<unsigned>(dispatch.reason)) +
                        " priority=" +
                        (info ? std::to_string(info->scheduled_priority)
                              : "none") +
                        " base-priority=" +
                        (info ? std::to_string(info->base_priority)
                              : "none") +
                        " transition-destination=" +
                        (transition && transition->destination
                                ? std::to_string(
                                      transition->destination->process_id)
                                : "none") +
                        " preferred=" +
                        std::to_string(
                            preferred_thread &&
                            *preferred_thread == scheduled->thread) +
                        " display-pending=" +
                        std::to_string(display_callback_pending) +
                        " receive-pending=" +
                        std::to_string(display_receive_pending) +
                        " realtime-process=" +
                        (display_urgent_process
                                ? std::to_string(*display_urgent_process)
                                : "none") +
                        " receiver-thread=" +
                        (display_urgent_receiver_thread
                                ? std::to_string(
                                      display_urgent_receiver_thread->thread)
                                : "none") +
                        " callback-thread=" +
                        (display_urgent_thread
                                ? std::to_string(
                                      display_urgent_thread->thread)
                                : "none") +
                        " dependency-processor=" +
                        (display_dispatch_snapshot.dependency
                                ? std::to_string(
                                      *display_dispatch_snapshot.dependency)
                                : "none") +
                        " transition-terminal=" +
                        (transition
                                ? std::to_string(static_cast<unsigned>(
                                      transition->terminal_state))
                                : "none"));
                }
            }
        };
        bool direct = admission == Admission::DirectWithWorkers ||
            (async_jit && scheduled_batch.size() == 1 && !lanes.outstanding() &&
                !reserved_runtimes.front()->pending_exec);
        const auto prepare_guest_slice = [&](PreparedGuestSlice& prepared,
                                             const XnuScheduledSlice& scheduled_value,
                                             Runtime* selected_runtime, std::size_t batch_index) {
            const auto index = static_cast<std::size_t>(scheduled_value.thread.thread);
            auto slice = native_a32 ? std::numeric_limits<std::uint64_t>::max()
                : bounded_execution ? std::min(batch_ticks,
                                                 scheduled_value.tick_budget)
                                           : scheduled_value.tick_budget;
            if (display_vsync_tick_budget &&
                *display_vsync_tick_budget < slice) {
                performance_counters().record_display_vsync_budget(
                    slice, *display_vsync_tick_budget);
                slice = *display_vsync_tick_budget;
            }
            if (bounded_execution)
                batch_ticks -= slice;
            prepared.scheduled = scheduled_value;
            prepared.runtime = selected_runtime;
            prepared.thread_index = index;
            auto& execution = prepared.execution;
            execution.cpu = &selected_runtime->cpus->cpu(index);
            execution.tick_budget = slice;
            if (async_jit) {
                const bool urgent = interactive_window || display_callback_work_active ||
                    urgent_receiver(scheduled_value.thread);
                execution.host_slice_budget = std::chrono::microseconds {
                    urgent ? 1500 : direct ? 8000 : 4000 };
                auto deadline = dispatch_host_now + execution.host_slice_budget;
                if (host_control_deadline && *host_control_deadline > dispatch_host_now)
                    deadline = std::min(deadline, *host_control_deadline);
                if (panel_host_deadline && *panel_host_deadline > dispatch_host_now)
                    deadline = std::min(deadline, *panel_host_deadline);
                execution.host_deadline = deadline;
                execution.new_host_turn = true;
                execution.progress_step = selected_runtime->empty_cooperations[index] >= 3;
                prepared.admitted_at = dispatch_host_now;
                report_jit_dispatch(prepared);
                return;
            }
            execution.execution_slot = scheduled_value.processor;
            execution.single_step = debug_request && debug_request->kind == GdbResumeKind::Step;
            if (native_a32) {
                // A single runnable thread can still be competing with all
                // the other workers. Keep long compute leases out of bursts.
                const bool compute = selected_runtime->native_compute_credits[index] >= 2 &&
                    !protect_native && !launching_ui && runnable_before == 1 && !lanes.outstanding();
                const bool responsive = !boot_priority && (protect_native || launching_ui);
                const auto pid = scheduled_value.thread.process;
                if (native_process_runtime.ui_worker_at(batch_index) || (protect_native && (pid == foreground.process ||
                        std::ranges::find(display_deliveries, scheduled_value.thread) != display_deliveries.end())))
                    execution.host_slice_budget = NativeProcessRuntime::ui_worker_budget;
                else if (compute)
                    execution.host_slice_budget = NativeProcessRuntime::compute_checkpoint_interval;
                else if (!responsive)
                    execution.host_slice_budget = NativeProcessRuntime::checkpoint_interval;
                else
                    execution.host_slice_budget = near_panel || display_callback_work_active
                        ? std::chrono::milliseconds { 1 } : std::chrono::milliseconds { 2 };
                return;
            }
            execution.progress_step = guest_execution_policy.needs_progress_step(scheduled_value.thread);
            if (plan_jit_budget) {
                const bool background_throttled = interactive_window &&
                    (protect_frame || has_foreground_runnable) &&
                    !lane_role(*selected_runtime).critical() &&
                    scheduled_value.thread != direct_dependency_thread;
                prepared.budget = guest_execution_policy.plan_budget(scheduler, GuestExecutionBudgetRequest {
                    .thread = scheduled_value.thread,
                    .jit_block_p99 = measured_jit_block,
                    .host_control_delay = host_control_delay,
                    .guest_realtime_deadline_delay = display_deadline_delay,
                    .latency_sensitive = display_callback_work_active ||
                        (input_preferred_thread && *input_preferred_thread == scheduled_value.thread),
                    .now = std::chrono::steady_clock::now(),
                    .interacting = interacting && has_foreground_runnable,
                    .background_throttled = background_throttled,
                });
                execution.host_slice_budget = prepared.budget.duration;
                execution.new_host_turn = prepared.budget.new_turn;
            }
        };
        // Keep the direct owner first through immediate SVCs, joins and commit.
        for (std::size_t i = 0; i < scheduled_batch.size(); ++i) {
            const auto& scheduled_value = scheduled_batch[i];
            // Async reservation and preparation are contiguous on the
            // control owner. Commit still validates the exact execution token.
            if (synchronous_jit && !scheduler.contains(scheduled_value.thread))
                continue;
            auto* selected_runtime = async_execution ? reserved_runtimes[i]
                : reserved_runtimes[scheduled_value.processor];
            if (selected_runtime == nullptr ||
                scheduled_value.thread.thread >=
                    selected_runtime->cpus->size()) {
                throw std::runtime_error {
                    "scheduler selected an unknown guest thread"
                };
            }
            // Async admission already checked the owner. No guest execution
            // or lifecycle work intervenes between reservation and preparation.
            if (!async_execution && selected_runtime->kernel->process().exited) {
                scheduler.remove_process(
                    selected_runtime->kernel->process().pid);
                guest_execution_policy.forget_process(
                    selected_runtime->kernel->process().pid);
                guest_parallelism_policy.forget_process(
                    selected_runtime->kernel->process().pid);
                continue;
            }
            const bool on_control = direct && i == 0;
            auto& prepared = !async_execution ? prepared_slices.emplace_back()
                : on_control ? lanes.ready.emplace_back()
                             : lanes.stage(native_a32 && native_process_runtime.fast_lane_required(i), background_isolated);
            prepare_guest_slice(prepared, scheduled_value, selected_runtime, i);
            if (native_a32 && !on_control) {
                prepared.urgent_worker = native_process_runtime.urgent_worker_at(i);
                prepared.silver_background = !boot_priority && native_process_runtime.silver_background(i);
                if (prepared.silver_background && protect_native)
                    prepared.execution.host_slice_budget = NativeProcessRuntime::checkpoint_interval;
            }
        }

        // Serial selection can stop after its first lane. Bound that lane too,
        // including syscall-density recovery, so short compute phases do not
        // finish before the policy can reconsider parallel execution. When
        // probing a batch, bound stable peers as well.
        std::optional<std::uint64_t> measurement_tick_limit;
        if (synchronous_jit && guest_processor_count > 1U) {
            for (const auto& prepared : prepared_slices) {
                if (prepared_slices.size() == 1U &&
                    !guest_parallelism_policy.should_serialize(
                        prepared.scheduled.thread))
                    continue;
                if (const auto limit =
                        guest_parallelism_policy.measurement_tick_limit(
                            prepared.scheduled.thread))
                    measurement_tick_limit =
                        measurement_tick_limit
                            ? std::min(*measurement_tick_limit, *limit)
                            : *limit;
            }
        }
        if (measurement_tick_limit) {
            for (auto& prepared : prepared_slices) {
                if (prepared.execution.tick_budget > *measurement_tick_limit) {
                    prepared.execution.tick_budget = *measurement_tick_limit;
                    prepared.host_tick_budget_limited = true;
                }
            }
        }

        // Check the final batch again before granting exclusive VM leases.
        // An SVC-dense thread always uses the immediate serial path.
        const auto independent_memory = [&] {
            for (auto current = prepared_slices.begin();
                current != prepared_slices.end(); ++current) {
                if (std::any_of(prepared_slices.begin(), current,
                        [&](const auto& earlier) {
                            return earlier.runtime->memory == current->runtime->memory;
                        }))
                    return false;
            }
            return true;
        };
        // A recovery step, like a debugger step, runs without a parallel
        // memory lease. Keep it out of concurrent JIT batches.
        const bool parallel_safe = synchronous_jit && prepared_slices.size() > 1 &&
            prepared_slices.size() <= execution_channel_count && independent_memory() &&
            std::none_of(prepared_slices.begin(), prepared_slices.end(), [&](const auto& prepared) {
                return hard_serial(prepared.scheduled.thread);
            });
        const auto admission_time = !synchronous_jit
            ? dispatch_host_now : std::chrono::steady_clock::now();
        if (synchronous_jit)
            lane_policy.finalize_batch(scheduler, prepared_slices, parallel_safe,
                interactive_window, admission_time, lane_deadline);
        // Preparation can consume the last part of a client or panel window.
        // Workers are already staged against dispatch slots 1..N. Keep that
        // offset even if the independent control reservation is withdrawn.
        const auto native_batch_now = native_a32 && !scheduled_batch.empty()
            ? std::chrono::steady_clock::now() : dispatch_host_now;
        const bool ui_direct = native_a32 && direct && native_process_runtime.direct_rank() >= 3;
        const bool client_reserved = native_a32 && direct && lanes.ready.front().scheduled.thread == client_direct;
        const bool client_expired = client_reserved &&
            ((client_commit_until != std::chrono::steady_clock::time_point {} && native_batch_now >= client_commit_until) ||
                (client_deadline && native_batch_now >= *client_deadline));
        const bool guard_panel = native_a32 && direct && lanes.ready.front().runtime != direct_panel &&
            panel_host_deadline &&
            ((client_reserved && *panel_host_deadline <= native_batch_now + NativeProcessRuntime::client_panel_guard) ||
                (ui_direct ? *panel_host_deadline < native_batch_now + NativeProcessRuntime::ui_direct_guard
                           : *panel_host_deadline <= native_batch_now + NativeProcessRuntime::direct_guard));
        if (client_expired || guard_panel) {
            if (!scheduler.cancel_native_slice(scheduled_batch.front()))
                throw std::logic_error { "lost direct panel reservation" };
            lanes.ready.pop_back();
            direct = false;
            if (!lanes.staged_count())
                continue;
        } else if (native_a32 && !scheduled_batch.empty() &&
            native_process_runtime.defer_for_panel(scheduler, scheduled_batch,
                panel_host_deadline && *panel_host_deadline <= native_batch_now)) {
            if (direct)
                lanes.ready.pop_back();
            lanes.discard_staged();
            continue;
        }
        // Preserve the swap across HID forwarding and short client turns
        // without extending its original deadline.
        if (after_swap && !panel_pending && !panel_handoff && !imminent_panel &&
            (panel_input_pending || client_delivery || client_worker || client_direct || client_committing))
            swapped_panel = panel_owner->kernel->process().pid;
        else
            swapped_panel.reset();
        // Only a non-swap handoff is consumed on admission. A cancelled
        // reservation stays in scheduled_batch to preserve worker offsets.
        const auto admitted = std::span { scheduled_batch }.subspan(client_expired || guard_panel ? 1 : 0);
        if (after_panel && !after_swap && client_worker && !panel_urgent && !panel_input_pending &&
            std::ranges::none_of(admitted, [&](const auto& slice) {
                return slice.thread.process == client_worker->process;
            }))
            completed_panel_turn = panel_owner->kernel->process().pid;
        else
            completed_panel_turn.reset();
        const bool async_turn = async_execution && !direct;
        const auto parallel_guest_batch = async_turn || (!direct && prepared_slices.size() > 1U);
        const bool interactive_pair = synchronous_jit && lane_policy.host_mapped &&
            interactive_window && parallel_guest_batch;
        if (physical_input && parallel_guest_batch)
            guest_execution_coordinator->arm_host_completions(true);
        if (synchronous_jit && parallel_guest_batch) {
            // A nearly exhausted Guest quantum must not leave its lane idle
            // for a full peer quantum before the kernel commit window closes.
            // Bound work at admission; native time budgets and channel entry
            // remain independent. A shortened slice is host cooperation, not
            // Guest quantum expiration, and consumed ticks are never padded.
            const auto shortest = std::min_element(prepared_slices.begin(),
                prepared_slices.end(), [](const auto& left, const auto& right) {
                    return left.execution.tick_budget <
                        right.execution.tick_budget;
                })->execution.tick_budget;
            for (auto& prepared : prepared_slices) {
                if (prepared.execution.tick_budget > shortest) {
                    prepared.execution.tick_budget = shortest;
                    prepared.host_tick_budget_limited = true;
                }
            }
        }
        const bool direct_panel_frame = native_a32 && direct && protect_native &&
            lanes.ready.front().runtime == panel_owner;
        const bool direct_client_turn = direct && client_reserved;
        const bool direct_frame = direct_panel_frame || direct_client_turn;
        // Admission already considered queued UI work. Only a new wake can
        // justify interrupting a frame to put another VM on a fast lane.
        struct UiPeer {
            std::uint32_t pid;
            std::size_t slot;
            std::size_t runnable_at_entry {};
            bool dirty_at_entry {}, conflicts_direct {}, is_panel {};
        };
        const auto peer_dirty = [&](std::size_t slot) {
            return slot < PollDirtySet::capacity && (poll_dirty->words[slot / 64].load(std::memory_order_acquire) &
                (std::uint64_t { 1 } << (slot % 64)));
        };
        boost::container::small_vector<UiPeer, 6> ui_peers;
        if (native_a32 && direct) {
            const auto owner = lanes.ready.front().scheduled.thread.process;
            const auto& memory = lanes.ready.front().runtime->memory;
            const auto include = [&](std::optional<std::uint32_t> pid) {
                if (!pid || *pid == owner || std::ranges::find(ui_peers, *pid, &UiPeer::pid) != ui_peers.end())
                    return;
                const auto* vm = resolve_owner(*pid);
                if (!vm)
                    return;
                UiPeer peer { *pid, vm->kernel->event_poll_slot() };
                if (direct_frame) {
                    peer.runnable_at_entry = scheduler.process_runnable_count(*pid);
                    peer.dirty_at_entry = peer_dirty(peer.slot);
                    peer.conflicts_direct = !vm->memory || memory == vm->memory ||
                        memory->native_shared_conflicts_with(*vm->memory);
                    peer.is_panel = vm == panel_owner;
                }
                ui_peers.push_back(peer);
            };
            if (panel_owner)
                include(panel_owner->kernel->process().pid);
            include(springboard_pid);
            include(backboardd_pid);
            include(active_process);
            include(foreground.process);
            for (auto pid : foreground_processes)
                include(pid);
        }
        const auto urgent_peer = [&] {
            // Dispatch hints predate admission and can still name a runnable
            // receiver that lost to the frame owner or shares its surfaces.
            if (peer_activity_generation.load(std::memory_order_acquire) != peer_observed ||
                (!direct_frame && NativeProcessRuntime::has_runnable_peer(scheduler, dispatch_observation)))
                return true;
            if (!native_a32 || !direct)
                return false;
            if (display_state->presented_frames() != dispatch_submissions ||
                (physical_input && physical_input->generation.generation() != input_observed) ||
                (indexed_polling && hid_queue.delivery_generation_snapshot() != polled_hid_delivery))
                return true;
            for (const auto& peer : ui_peers) {
                if (!direct_frame) {
                    if (scheduler.has_native_candidate(peer.pid) || peer_dirty(peer.slot))
                        return true;
                    continue;
                }
                // A Mach notification can precede the runnable panel wake
                // checked by panel_woke(). Either needs control immediately.
                if (direct_client_turn && peer.is_panel) {
                    if ((!peer.dirty_at_entry && peer_dirty(peer.slot)) ||
                        (hid_queue.has_pending_events() && hid_queue.pending_processor(peer.pid)))
                        return true;
                    continue;
                }
                if (peer.conflicts_direct)
                    continue;
                const bool woke = scheduler.process_runnable_count(peer.pid) > peer.runnable_at_entry ||
                    (!peer.dirty_at_entry && peer_dirty(peer.slot));
                if (woke && lanes.available_fast() != 0)
                    return true;
            }
            return false;
        };
        // Graphics continuations and both inline SVC paths share the same
        // direct checkpoint, including joins and newly published completions.
        const auto peer_runnable = [&] {
            return native_a32 && direct ? lanes.refill_due() : urgent_peer();
        };
        const auto configure_slice = [&](PreparedGuestSlice& prepared, bool worker) {
            auto& cpu = *prepared.execution.cpu;
            if (!native_a32) {
                prepared.admitted_at = admission_time;
                cpu.set_parallel_svc_handler({});
            }
            cpu.clear_halt();
            // A completed image preparation resumes at the lifecycle commit,
            // before any further instruction from the old address space.
            if (prepared.runtime->pending_exec &&
                prepared.runtime->pending_exec->processor == prepared.thread_index)
                cpu.halt(Dynarmic::HaltReason::UserDefined6);
            if (!native_a32 && !options.executor_factory && !tiered_execution) {
                auto& execution = prepared.execution;
                execution.host_channel = prepared.scheduled.processor;
                execution.scheduled_processor = prepared.scheduled.processor;
                // Each runtime owns a single CpuCluster. Serial windows reuse
                // slot zero even when a recovery step split a selected batch.
                execution.execution_slot = 0;
                if (parallel_guest_batch) {
                    for (const auto& prior : prepared_slices) {
                        if (&prior == &prepared)
                            break;
                        if (prior.runtime->cpus == prepared.runtime->cpus)
                            ++execution.execution_slot;
                    }
                }
            }
            // Concurrent workers publish execution state and dirty memory.
            // The control owner enters its own syscalls directly.
            prepared.deferred_svc = parallel_guest_batch || worker;
            // Independent processes can each own their address space for this
            // slice. Only threads executing in the same VM need lane-local
            // memory tables. Shared writable backings still use checked access.
            const auto shared_vm = !native_a32 && parallel_guest_batch &&
                std::any_of(prepared_slices.begin(), prepared_slices.end(),
                    [&](const auto& peer) {
                        return &peer != &prepared &&
                            peer.runtime->memory == prepared.runtime->memory;
                    });
            prepared.execution.exclusive_memory =
                !native_a32 && !shared_vm && !tiered_execution &&
                    prepared.runtime->precompile_tasks.empty()
                ? prepared.runtime->memory.get() : nullptr;
            prepared.execution.cpu->set_parallel_memory_allowed(
                !native_a32 && (shared_vm || tiered_execution) &&
                prepared.runtime->precompile_tasks.empty());
            prepared.execution.cpu->set_svc_dispatch_mode(
                prepared.deferred_svc ? SvcDispatchMode::Deferred
                                     : SvcDispatchMode::Immediate);
            if (native_a32) {
                const auto now = native_batch_now;
                const auto panel = panel_host_deadline.value_or(std::chrono::steady_clock::time_point {});
                if (native_process_runtime.switch_thread(prepared.scheduled.thread,
                        prepared.scheduled.processor, prepared.deferred_svc))
                    prepared.execution.cpu->clear_exclusive_state(
                        prepared.scheduled.processor);
                // Only a mapped scanout can use the continuation's ownership
                // check. An IOMFB compositor resumes under its normal deadline.
                const bool serial_scanout = native_interaction && !prepared.deferred_svc &&
                    prepared.runtime == display_scanout_owner && !gdb_server &&
                    panel > now &&
                    (!host_control_deadline || *host_control_deadline > now) &&
                    !urgent_peer();
                prepared.execution.continue_until_host_deadline = serial_scanout;
                const bool client_slice = !worker && direct_client_turn;
                if (client_slice) {
                    // Use the whole remaining commit interval, even with no
                    // registered panel. Admission rechecked the guard at now.
                    auto limit = panel_host_deadline ? panel - NativeProcessRuntime::client_panel_guard
                                                     : now + client_pulse_budget;
                    if (now < client_commit_until)
                        limit = std::min(limit, client_commit_until);
                    prepared.execution.host_slice_budget = limit - now;
                } else if (!worker) {
                    prepared.execution.host_slice_budget = direct_panel_frame
                        ? NativeProcessRuntime::panel_callback_target
                        : boot_priority ? NativeProcessRuntime::boot_direct_budget
                        : short_direct_turn ? NativeProcessRuntime::background_direct_budget
                                            : NativeProcessRuntime::direct_budget;
                }
                prepared.execution.host_deadline = now + prepared.execution.host_slice_budget;
                if (client_deadline && prepared.scheduled.thread == frame_preference)
                    prepared.execution.host_deadline = std::min(
                        prepared.execution.host_deadline, *client_deadline);
                if (host_control_deadline)
                    prepared.execution.host_deadline = std::min(
                        prepared.execution.host_deadline, *host_control_deadline);
                // Hardware execution uses a wall-clock checkpoint. Give the
                // control owner the same upcoming panel deadline as the JIT.
                // A Silver daemon cannot occupy a display lane. Preserve its
                // 4 ms checkpoint across the panel edge to avoid a refill burst.
                if (!client_slice && panel_host_deadline && !(protect_native && prepared.silver_background)) {
                    // A long compute turn admitted just outside the reserve
                    // must release its lane before the next panel edge.
                    auto limit = panel;
                    if (panel <= now) {
                        // The bounded panel retries are exhausted. Allow a
                        // short turn for progress before polling the edge again.
                        limit = now + std::chrono::milliseconds { !worker && direct_panel_frame ? 2 : 1 };
                    } else if (!worker && prepared.runtime != panel_owner) {
                        // Keep a handoff for scanout without expiring a UI
                        // client's turn if it entered inside the usual reserve.
                        const std::chrono::steady_clock::duration reserve = NativeProcessRuntime::direct_reserve;
                        limit -= ui_direct ? std::min(reserve, (panel - now) / 2) : reserve;
                    } else if (worker && (native_boot.ui_ready || protect_native)) {
                        constexpr auto minimum = std::chrono::microseconds { 200 };
                        if (!protect_native && prepared.execution.host_slice_budget ==
                                NativeProcessRuntime::compute_checkpoint_interval &&
                            panel >= now + NativeProcessRuntime::panel_reserve + minimum)
                            limit -= NativeProcessRuntime::panel_reserve;
                        else if (panel >= now + NativeProcessRuntime::worker_reserve + minimum)
                            limit -= NativeProcessRuntime::worker_reserve;
                    }
                    prepared.execution.host_deadline = std::min(prepared.execution.host_deadline, limit);
                }
                if (!worker)
                    prepared.execution.host_slice_budget = std::max(prepared.execution.host_deadline - now,
                        std::chrono::steady_clock::duration::zero());
            } else if (lane_policy.host_mapped) {
                // Dispatch and the memory lease must not consume a fresh
                // cooperation budget. Continuations keep their fixed turn.
                auto& execution = prepared.execution;
                if (!execution.new_host_turn || execution.single_step)
                    execution.host_deadline = prepared.budget.deadline;
                execution.host_deadline = std::min(execution.host_deadline, lane_deadline);
            }
        };
        const auto configure_continuation = [&](PreparedGuestSlice& prepared) {
            if (lane_policy.host_mapped && !gdb_server && (direct || !host_awaiting)) {
                prepared.host_continuation.emplace(*prepared.runtime->kernel,
                    scheduler, prepared.scheduled.thread,
                    prepared.execution.continue_until_host_deadline, disable_scheduler_preemption);
                if (synchronous_jit) {
                    prepared.host_continuation->peer_runnable =
                        [&has_ui_peer, memory = prepared.runtime->memory.get()] {
                            return has_ui_peer(memory);
                        };
                } else {
                    prepared.host_continuation->peer_runnable = std::cref(peer_runnable);
                }
                prepared.execution.continuation = &*prepared.host_continuation;
            }
        };
        if (native_a32) {
            if (direct)
                configure_slice(lanes.ready.front(), false);
            for (std::size_t i = 0; i < lanes.staged_count(); ++i)
                configure_slice(lanes.staged(i), true);
        } else if (!async_jit) {
            for (auto& prepared : prepared_slices)
                configure_slice(prepared, false);
        }
        if (synchronous_jit)
            lane_policy.configure_execution(prepared_slices, interactive_window, admission_time);

        // Retain the accumulated prefix while a serial window resumes. Kernel
        // statistics and retirement queries reuse the existing pending-tick view.
        if (direct) {
            lanes.set_direct_owner(lanes.ready.front().runtime);
            pending_kernel_entries = lanes.ready;
            if (native_a32)
                lanes.submit(1);
            configure_continuation(lanes.ready.front());
        } else if (!async_turn) {
            pending_kernel_entries = prepared_slices;
            if (prepared_slices.size() == 1)
                configure_continuation(prepared_slices.front());
        }
        serial_phase.checkpoint(PerfLatencyKind::RuntimeGuestExecution);
        const Cpu::SerialInput serial_input {
            physical_input ? &physical_input->generation : nullptr, input_observed };
        struct RestoreInput {
            const Cpu::SerialInput* previous { Cpu::serial_input };
            ~RestoreInput() { Cpu::serial_input = previous; }
        };
        refill_workers = async_turn || (native_a32 && lanes.outstanding()) || (!boot_priority && direct_frame);
        if (async_turn) {
            lanes.submit(admission == Admission::DirectWithWorkers ? 1U : 0U);
            lanes.try_collect();
            if (lanes.outstanding() && lanes.ready.empty()) {
                auto deadline = std::min({ lane_deadline, next_async_housekeeping(), next_async_ui_poll() });
                if (next_retirement && *next_retirement > loop_host_now)
                    deadline = std::min(deadline, *next_retirement);
                if (realtime_pacer) {
                    auto guest_deadline = poll_index.next_guest_deadline();
                    if (next_sibling_local_timer_deadline)
                        guest_deadline = std::min(guest_deadline, *next_sibling_local_timer_deadline);
                    const auto local_timer = poll_kernel.local_device_timer_generation_snapshot() == local_timer_gen_observed
                        ? local_timer_deadline_observed : poll_kernel.next_local_device_timer_deadline();
                    if (local_timer)
                        guest_deadline = std::min(guest_deadline, *local_timer);
                    if (const auto timer = initial_runtime->kernel->shared_timer_deadline_snapshot().deadline)
                        guest_deadline = std::min(guest_deadline, *timer);
                    if (guest_deadline != EventPollGate::never)
                        deadline = std::min(deadline, realtime_pacer->host_deadline_for(guest_deadline));
                }
                deadline = std::min(deadline, indexed_host_deadline(loop_host_now));
                if (native_a32 && indexed_batch()) {
                    if ((!physical_input || physical_input->generation.generation() == input_observed) &&
                        display_state->presented_frames() == presented_before_poll)
                        EventPollIndex::wait_if_clean(*poll_dirty,
                            lanes.available() != 0 || protect_native || launching_ui,
                            poll_pending, [&] { lanes.wait(deadline); });
                } else {
                    lanes.wait(deadline);
                }
            }
            if (lanes.ready.empty() && lanes.outstanding())
                continue;
        } else if (direct) {
            auto& first = lanes.ready.front();
            auto& request = first.execution;
            // Until the coordinator actually enters, cancellation must still
            // be able to restore the exact native reservation and FIFO age.
            const auto activate_direct = [&] {
                if (!scheduler.activate_native_slice(first.scheduled))
                    throw std::logic_error { "invalid control-owner reservation" };
            };
            request.on_serial_entry = std::cref(activate_direct);
            GlesCopyAssist assist { request.continuation != nullptr };
            const RestoreInput restore;
            if (physical_input && request.continuation && (native_a32 || !host_awaiting))
                Cpu::serial_input = &serial_input;
            if (native_a32) {
                lanes.start_direct_turn(std::cref(urgent_peer), direct_frame,
                    direct_client_turn ? panel_owner : nullptr, boot_priority, native_batch_now);
                auto* kernel = first.runtime->kernel.get();
                auto& entry = native_process_runtime.entry(0);
                const bool install_service = !gdb_server && !request.single_step && !request.progress_step;
                if (install_service)
                    kernel->prepare_thread_entry(*request.cpu, entry);
                {
                    // Keep the callable small enough for std::function's inline storage.
                    struct DirectService {
                        CompatibilityKernel* kernel;
                        Cpu* cpu;
                        AsyncExecutionLanes* lanes;
                        std::optional<XnuThreadQosPolicy> qos;
                        const std::atomic_bool& policy_changed;
                    } direct_service { kernel, request.cpu, &lanes, std::nullopt, direct_policy_changed };
                    struct ClearService {
                        execution::KernelEntry& entry;
                        ~ClearService() { entry.service = {}; }
                    } clear_service { entry };
                    if (install_service) {
                        direct_policy_thread = first.scheduled.thread;
                        direct_policy_changed.store(false, std::memory_order_release);
                        if (const auto* info = scheduler.find_info(direct_policy_thread))
                            direct_service.qos = info->requested_qos;
                        entry.service = [&direct_service](std::uint32_t svc) {
                            const auto& [owner, cpu, active_lanes, qos, changed] = direct_service;
                            const bool handled = owner->try_thread_dispatch(*cpu, svc,
                                changed.load(std::memory_order_acquire) ? std::nullopt : qos);
                            if (handled) {
                                active_lanes->recheck_direct_mappings();
                                if (active_lanes->refill_due())
                                    cpu->request_host_checkpoint();
                            }
                            return handled;
                        };
                    }
                    native_process_runtime.run_singleton(*guest_execution_coordinator, request, service_host);
                }
                // Keep this wake urgent across poll retries, even if the
                // client's next notification is already pending.
                if (direct_client_turn && lanes.panel_woke()) {
                    panel_handoff = panel_owner->kernel->process().pid;
                    swapped_panel.reset();
                } else if (direct_client_turn && after_panel && !after_swap && request.skipped_before_entry) {
                    completed_panel_turn = panel_owner->kernel->process().pid;
                }
                if (!request.skipped_before_entry) {
                    if (direct_panel_frame && !swapped_panel && !panel_pending)
                        completed_panel_turn = first.scheduled.thread.process;
                    first.runtime->last_native_run = std::chrono::steady_clock::now();
                    native_process_runtime.account_calls(*kernel, request);
                    if (native_turn_timing)
                        native_process_runtime.report_turn(first.scheduled.thread.process, request);
                }
            } else {
                lanes.configure_jit(first);
                request.host_channel = 0;
                guest_execution_coordinator->execute_direct_on_control_owner(request, service_host);
                if (!request.skipped_before_entry)
                    first.runtime->jit_cache_activity.note_execution(std::chrono::steady_clock::now());
            }
            request.on_serial_entry = {};
            lanes.set_direct_owner(nullptr);
            lanes.finish_suspend_quiesces(runtime_index);
            lanes.try_collect();
        } else if (parallel_guest_batch) {
            for (auto& prepared : prepared_slices)
                execution_requests.push_back(&prepared.execution);
            if (independent_event_owner)
                guest_execution_coordinator->run_with_control_lane(
                    execution_requests, service_host);
            else
                guest_execution_coordinator->run(execution_requests, service_host);
        } else if (!prepared_slices.empty()) {
            auto& prepared = prepared_slices.front();
            const auto* info = scheduler.find_info(prepared.scheduled.thread);
            if (!info || info->state != XnuThreadState::Running ||
                prepared.runtime->kernel->process().exited) {
                prepared.execution.skipped_before_entry = true;
            } else {
                auto& execution = prepared.execution;
                const auto enter_serial = [&] {
                    jit_accounting.activate(prepared.scheduled);
                    // A skipped turn cannot invalidate the previous ARM exclusive monitor.
                    if ((options.executor_factory || tiered_execution) && guest_processor_count == 1 &&
                        last_serial_thread != prepared.scheduled.thread) {
                        execution.cpu->clear_exclusive_state(prepared.scheduled.processor);
                        last_serial_thread = prepared.scheduled.thread;
                    }
                };
                execution.on_serial_entry = std::cref(enter_serial);
                GlesCopyAssist assist { execution.continuation != nullptr && independent_event_owner };
                std::array<GuestExecutionRequest*, 1> request { &execution };
                if (independent_event_owner) {
                    // Preserve the coordinator's own signal whenever armed.
                    // Its absence permits serial graphics/file continuations.
                    const RestoreInput restore;
                    if (physical_input && !host_awaiting && execution.continuation)
                        Cpu::serial_input = &serial_input;
                    else if (physical_input)
                        guest_execution_coordinator->arm_host_completions(true);
                    guest_execution_coordinator->run_on_control_owner(execution, service_host);
                } else
                    guest_execution_coordinator->run(request, service_host);
                execution.on_serial_entry = {};
            }
        }

        if (interactive_pair)
            lane_policy.observe(prepared_slices.front().execution.completed_at,
                std::chrono::steady_clock::now());
        serial_phase.checkpoint(PerfLatencyKind::RuntimeKernelCommit);
        std::size_t entered_lanes = 0;
        if (synchronous_jit) {
            for (auto& prepared : prepared_slices) {
                jit_accounting.resolve(prepared.scheduled, prepared.execution, parallel_guest_batch);
                if (prepared.execution.skipped_before_entry)
                    continue;
                ++entered_lanes;
                report_jit_dispatch(prepared);
                observe_jit_entry(prepared);
            }
        }

        auto& completed_slices = async_execution ? lanes.ready : prepared_slices;
        const bool ran_thread = !completed_slices.empty() && (!native_a32 ||
            std::ranges::any_of(completed_slices, [](const auto& slice) { return !slice.execution.skipped_before_entry; }));
        const auto scheduler_round_ticks = commit_slices(completed_slices, entered_lanes,
            display_callback_pending, display_callback_work_active, display_inflight_callback_thread);
        if (!ran_thread && !completed_slices.empty() && scheduler.runnable_count()) {
            // All native tokens were restored. Resample deadlines instead
            // of entering the idle wait with newly runnable work.
            lanes.ready.clear();
            refill_workers = false;
            continue;
        }
        const bool ran_scanout_owner = display_scanout_owner != nullptr &&
            std::ranges::any_of(completed_slices, [&](const auto& slice) {
                return !slice.execution.skipped_before_entry && slice.runtime == display_scanout_owner;
            });
        lanes.ready.clear();
        serial_phase.checkpoint(PerfLatencyKind::RuntimeDisplayRefresh);
        if (device_time_policy == DeviceTimePolicy::DeterministicExecution) {
            // Bounded runs derive DeterministicTime from executed guest ticks.
            // CPU usage and quantum accounting already happened in
            // complete_slice(); this advances only their deterministic
            // scheduler/device timeline.
            scheduler.advance_time(scheduler_round_ticks);
            if (scheduler_round_ticks != 0) {
                initial_runtime->kernel->advance_time_by(
                    guest_tick_clock.absolute_time_units(
                        scheduler_round_ticks));
                const auto advanced_time =
                    initial_runtime->kernel->current_absolute_time();
                service_sibling_devices_if_due(advanced_time);
            }
        }
        if ((!fast_refill || ran_scanout_owner || !display_scanout_owner) &&
            (scheduler_round_ticks != 0 || (native_a32 && ran_thread))) {
            // IOMobileFramebuffer scans its reserved CoreSurface directly;
            // firmware does not unlock or swap that front buffer. Cache the
            // publishing task after the first lookup; imported task-local
            // mappings retain the producer provenance and cannot steal
            // ownership.
            if (display_scanout_owner == nullptr ||
                display_scanout_owner->kernel->process().exited ||
                !display_scanout_owner->kernel->owns_display_scanout()) {
                display_scanout_owner = nullptr;
                const auto producer =
                    initial_runtime->kernel->display_scanout_producer();
                auto* runtime = producer ? runtime_index.find(*producer) : nullptr;
                // Importers can keep a shared backing alive after the producer
                // releases its own mapping or exits.
                if (runtime != nullptr && !runtime->kernel->process().exited &&
                    runtime->kernel->owns_display_scanout()) {
                    display_scanout_owner = runtime;
                    output.line("[display] scanout-owner pid=" +
                        std::to_string(*producer));
                }
            }
            if (display_scanout_owner != nullptr && !lanes.has_active_lane(*display_scanout_owner))
                static_cast<void>(
                    display_scanout_owner->kernel->refresh_display_scanout());
        }
        if ((!fast_refill && !native_a32) || jit_classes_dirty ||
            (indexed_polling && poll_dirty->policy_changed.load(std::memory_order_relaxed)))
            refresh_jit_runtime_classes();
        const auto display_submissions =
            initial_runtime->kernel->display_submitted_frames();
        if (display_submissions != observed_display_submissions) {
            // Classify against the preceding raw submission before advancing
            // it. The display and JIT clocks still observe every frame.
            const auto submitted_at = std::chrono::steady_clock::now();
            if (submitted_active_frame || active_submission(submitted_at)) {
                last_active_display_submission = submitted_at;
                cancel_idle_purge();
            }
            dispatch_context_dirty = true;
            observed_display_submissions = display_submissions;
            if (native_a32 && !native_launches.empty()) {
                const auto owner = initial_runtime->kernel->display_content_owner_process_id();
                if (auto* vm = runtime_index.find(owner))
                    vm->spawn_boost_until.reset();
                std::erase_if(native_launches, [owner](const auto& item) { return item.pid == owner; });
            }
            last_display_submission = submitted_at;
            last_frame_dispatch = lane_policy.host_mapped ? last_display_submission : dispatch_clock();
            if (native_a32) {
                // A swap already visible at dispatch was handled above.
                // Only a newer submission can start another commit window.
                if (panel_owner && display_submissions != dispatch_submissions) {
                    completed_panel_turn.reset();
                    swapped_panel = panel_owner->kernel->process().pid;
                }
                display_urgent_process.reset();
            }
            display_urgent_thread.reset();
            display_urgent_receiver_thread.reset();
            display_yielded_thread.reset();
            display_urgent_lease_deadline.reset();
        }
        // Async activity is recorded at direct return or worker collection.
        const auto quota_now = async_execution ? dispatch_host_now : std::chrono::steady_clock::now();
        for (const auto& prepared : prepared_slices)
            if (synchronous_jit && !prepared.execution.skipped_before_entry)
                prepared.runtime->jit_cache_activity.note_execution(quota_now);
        if (!native_a32 && quota_now - last_jit_quota_refresh >= jit_quota_refresh_period) {
            last_jit_quota_refresh = quota_now;
            latest_host_memory_budget = host.memory_budget_snapshot();
            const auto memory_pressured =
                host_memory_is_pressured(latest_host_memory_budget);
#if defined(__ANDROID__)
            if (memory_pressured && !native_retention_pressure_applied) {
                JitArtifactStore::suspend_native_session_retention();
                native_retention_reclaim_pending = true;
            }
            native_retention_pressure_applied = memory_pressured;
            if (native_retention_reclaim_pending) {
                // Immutable, unexecuted templates can be dropped while Guest
                // tasks are runnable; existing active-JIT reclamation keeps
                // its separate idle/quiescence requirements below.
                if (host_resources.submit(HostWorkKind::Maintenance,
                        std::nullopt, [] {
                            JitArtifactStore::reclaim_native_session_retention();
                        }))
                    native_retention_reclaim_pending = false;
            }
#endif
            jit_code_cache_governor.set_pressure_limited(memory_pressured);
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            if (immutable_code_cache && immutable_code_cache->loaded.load())
                jit_code_cache_governor.refresh_actual(*immutable_code_cache->reservation,
                    immutable_code_cache->slab->code_cache_used());
#endif
            for (const auto& runtime : runtimes) {
                if (runtime->jit_cache_reservation &&
                    runtime->cpus->has_execution_resources()) {
                    jit_code_cache_governor.refresh_actual(
                        *runtime->jit_cache_reservation,
                        runtime->cpus->jit_code_cache_bytes());
                }
            }
            const auto shared_cache = options.executor_factory.shared_cache();
            const auto pending_retirement =
                runtime_reaper.pending_jit_code_bytes();
            const auto pending_bytes = pending_retirement.value_or(0U);
            const auto budget = jit_code_cache_governor.total_budget();
            const auto runtime_code = jit_code_cache_governor.total_actual();
            const std::uint64_t available =
                budget - std::min(budget, runtime_code);
            const auto shared_bytes =
                shared_cache ? shared_cache->retained_bytes() : 0U;
            jit_cache_pressure = memory_pressured || runtime_code > budget ||
                pending_bytes > available ||
                shared_bytes > available - std::min(available, pending_bytes);
            if (shared_cache)
                shared_cache->set_pressure_limited(jit_cache_pressure);
            // Resample endpoint ownership and sustained eligibility even when
            // neither the foreground identity nor the runtime list changed.
            refresh_jit_runtime_classes(true, jit_cache_pressure ? 0U
                : available - pending_bytes - shared_bytes);

            jit_artifacts->set_writeback_pressure(memory_pressured);
            if (memory_pressured && !ran_thread &&
                !pressure_reclamation_applied) {
                // Host memory pressure also calls for optional work and
                // artifact cleanup at the existing global idle boundary.
                for (auto& runtime : runtimes) {
                    bool active_precompile { };
                    for (const auto& task : runtime->precompile_tasks) {
                        if (!task.finished()) {
                            task.cancel();
                            active_precompile = true;
                        }
                    }
                    if (active_precompile) {
                        runtime->cpus->quiesce_precompilation();
                        for (const auto& task : runtime->precompile_tasks)
                            task.wait_finished();
                    }
                    runtime->precompile_tasks.clear();
                }
                pressure_trim.emplace();
                pressure_reclamation_applied = true;
            } else if (!memory_pressured) {
                pressure_reclamation_applied = false;
                pressure_trim.reset();
            }

            const bool over_budget = memory_pressured || runtime_code > budget;
#if defined(__ANDROID__)
            const bool check_suspended = !hid_queue.has_pending_events() &&
                live_touch_scheduler.empty() && live_button_scheduler.empty() &&
                (!physical_input || physical_input->generation.generation() == input_observed);
#else
            constexpr bool check_suspended = false;
#endif
            if (!pending_retirement && (over_budget || check_suspended)) {
                Runtime* victim = nullptr;
                std::size_t victim_bytes { };
                bool victim_segment_only { };
                std::tuple<bool, bool, bool, std::size_t> victim_rank { };
                for (const auto& runtime : runtimes) {
                    const bool cold_suspended = check_suspended &&
                        runtime->jit_cache_class == JitCodeCacheClass::Background &&
                        runtime->jit_cache_activity.suspended_retirement_due(
                            quota_now, runtime->task_suspended);
                    if (!over_budget && !cold_suspended)
                        continue;
                    const auto& candidate_process = runtime->kernel->process();
                    if (lanes.has_active_lane(*runtime) || !runtime->jit_cache_reservation ||
                        !runtime->cpus->has_execution_resources() ||
                        candidate_process.exited || runtime->pending_exec ||
                        (runtime->execution_prepare_task &&
                            !runtime->execution_prepare_task->finished()) ||
                        runtime->jit_cache_activity.idle_for(quota_now) <
                            jit_quota_refresh_period ||
                        scheduler.process_runnable_count(candidate_process.pid) != 0U) {
                        continue;
                    }
                    const auto bytes = cold_suspended
                        ? runtime->cpus->jit_code_cache_bytes()
                        : jit_code_cache_governor.reclaimable_bytes(
                              *runtime->jit_cache_reservation);
                    if (bytes == 0U ||
                        std::ranges::any_of(runtime->precompile_tasks,
                            [](const auto& task) { return !task.finished(); })) {
                        continue;
                    }
                    const auto full_retirement =
                        runtime->jit_cache_activity.full_retirement_due(
                            quota_now);
                    // A suspended app cannot execute its private slab. Retire it
                    // with its indexes on the reaper, preserving shared code.
                    const auto segment_bytes = cold_suspended ? 0U :
                        runtime->cpus->reclaimable_jit_code_segment_bytes();
                    const auto segment_only = segment_bytes != 0U;
                    if (!segment_only && !full_retirement)
                        continue;
                    const auto candidate_bytes =
                        segment_only ? segment_bytes : bytes;
                    // Exhaust cold segments before retiring whole slabs. Within
                    // each group prefer tasks past their refault grace period.
                    const auto rank = std::tuple { segment_only, full_retirement,
                        runtime->task_suspended, candidate_bytes };
                    if (rank > victim_rank) {
                        victim_rank = rank;
                        victim = runtime.get();
                        victim_bytes = candidate_bytes;
                        victim_segment_only = segment_only;
                    }
                }
                if (victim) {
                    if (victim_segment_only) {
                        victim_bytes = victim->cpus->reclaim_jit_code_segment();
                    } else {
                        auto retired = victim->cpus->retire_jit_code_cache();
                        victim->jit_cache_activity.note_full_retirement(
                            quota_now);
                        if (retired) {
                            victim_bytes = retired->code_cache_used();
                            runtime_reaper.retire_jit_code_cache(
                                std::move(retired), victim_bytes);
                        }
                    }
                    victim->last_recycled_code_bytes = victim->cpus->jit_recycled_code_bytes();
                    jit_code_cache_governor.refresh_actual(
                        *victim->jit_cache_reservation,
                        victim->cpus->jit_code_cache_bytes());
                    if (victim_bytes != 0U)
                        output.line(std::string { victim_segment_only
                                ? "[jit-pressure] native-segment-retired-pid="
                                : "[jit-pressure] native-retired-pid=" } +
                            std::to_string(victim->kernel->process().pid) +
                            " native-retired-bytes=" + std::to_string(victim_bytes) +
                            " live-code-bytes=" +
                            std::to_string(jit_code_cache_governor.total_actual()) +
                            " live-code-budget-bytes=" + std::to_string(budget));
                }
            }
        }
        if (pressure_trim && quota_now >= next_pressure_trim) {
            // Re-arm even when input defers this slice.
            next_pressure_trim = quota_now + std::chrono::milliseconds { 4 };
            if (!hid_queue.has_pending_events() && live_touch_scheduler.empty() &&
                live_button_scheduler.empty() &&
                jit_artifacts->trim_resident_bytes(*pressure_trim, [&] {
                    return physical_input &&
                        physical_input->generation.generation() != input_observed;
                })) {
                output.line("[jit-pressure] writeback=throttled artifact-reclaimed-bytes=" +
                    std::to_string(pressure_trim->reclaimed) +
                    " target-resident-bytes=" + std::to_string(*pressure_trim->target));
                pressure_trim.reset();
            }
        }
        if (ran_thread) {
            guest_idle_since.reset();
        } else if (!guest_idle_since) {
            guest_idle_since = std::chrono::steady_clock::now();
#if defined(__ANDROID__) && defined(M_PURGE)
            if (native_a32 && !defer_idle_purge &&
                observed_display_submissions && display_on && (active_process || foreground.process) &&
                *guest_idle_since - std::max(last_active_display_submission, last_interactive_host_activity) >=
                    std::chrono::seconds { 3 }) {
                runtime_reaper.request_idle_purge(physical_input, input_observed);
            }
#endif
            // A blocked display client can resume as soon as its compositor
            // replies. Keep the bounded handoff window across short gaps in
            // input and animation, but withdraw it during sustained idle.
            constexpr auto interactive_gap = std::chrono::nanoseconds {
                3 * iokit_abi::display_vsync::period_absolute_time };
            if (execution_scope && *guest_idle_since -
                    std::max(last_display_submission, last_interactive_host_activity) >=
                    interactive_gap)
                execution_scope->on_idle();
        }
        if (ran_thread && profile_background_warming_enabled && !interaction_throttle_active) {
            std::optional<HostResourceController::Clock::time_point>
                host_compile_deadline = host_control_deadline;
            if (realtime_pacer) {
                const auto display_deadline =
                    initial_runtime->kernel->next_display_vsync_deadline();
                if (display_deadline) {
                    const auto host_display_deadline =
                        realtime_pacer->host_deadline_for(*display_deadline);
                    if (!host_compile_deadline ||
                        host_display_deadline < *host_compile_deadline) {
                        host_compile_deadline = host_display_deadline;
                    }
                }
            }
            publish_host_deadline(host_compile_deadline);
            schedule_jit_profile_work(host_compile_deadline,
                display_callback_work_active || input_preferred_thread, false);
        }
        serial_phase.checkpoint(PerfLatencyKind::Count);
        if (!ran_thread) {
            if (gdb_server && gdb_server->poll_interrupt()) {
                const auto stopped_thread =
                    debug_target.current_thread().value_or(
                        GdbThreadId { 1, 1 });
                auto request = gdb_server->command_loop(
                    debug_target, stopped_thread, gdb_signal::interrupt, true);
                if (request.kind == GdbResumeKind::Detach) {
                    debug_target.remove_all_breakpoints();
                    gdb_server->detach();
                    gdb_server.reset();
                    debug_request.reset();
                    for (auto& runtime : runtimes) {
                        for (std::size_t processor = 0;
                            processor < runtime->cpus->size(); ++processor) {
                            runtime->cpus->cpu(processor)
                                .set_debug_breakpoints_enabled(false);
                        }
                    }
                } else if (request.kind == GdbResumeKind::Kill) {
                    hard_stop = true;
                } else {
                    debug_request = request;
                }
                continue;
            }
            // Sample live execution pools at most 20 Hz. Lifecycle transitions
            // and final retirement take immediate snapshots so short-lived
            // runtimes are still represented without turning the idle loop into
            // a queue probe.
            observe_runtime_jit_memory_if_due();
            std::optional<std::uint64_t> next_deadline;
            const auto shared_timer_deadline =
                initial_runtime->kernel->shared_timer_deadline_snapshot();
            if (indexed_batch()) {
                if (poll_pending())
                    continue;
                next_deadline = shared_timer_deadline.deadline;
                const auto local = poll_index.next_guest_deadline();
                if (local != EventPollGate::never && (!next_deadline || local < *next_deadline))
                    next_deadline = local;
            } else {
                for (const auto& runtime : runtimes) {
                    if (runtime->kernel->process().exited)
                        continue;
                    const auto deadline = runtime->kernel->timer_deadline_snapshot(shared_timer_deadline).deadline;
                    if (deadline && (!next_deadline || *deadline < *next_deadline))
                        next_deadline = deadline;
                }
            }
            // Device publications invalidate the whole batch before sleeping.
            if (initial_runtime->kernel->shared_timer_deadline_snapshot()
                    .generation != shared_timer_deadline.generation)
                continue;
            const bool image_idle = !deferred_image_runtimes.empty() && !scheduler.runnable_count() &&
                (realtime_pacer || !next_deadline);
            if (((exec_deferred && scheduled_batch.empty()) || image_idle) && !lanes.outstanding()) {
                // A parked image may be the only work left. Reassess frame
                // protection without dirtying its gate on every idle turn.
                refill_workers = false;
                const auto now = std::chrono::steady_clock::now();
                auto deadline = std::min(lane_deadline, now + std::chrono::milliseconds { 4 });
                if (tracking)
                    deadline = std::min(deadline, touch_deadline);
                if (realtime_pacer && next_deadline)
                    deadline = std::min(deadline, realtime_pacer->host_deadline_for(*next_deadline));
                wait_for_host_activity(deadline - now);
                continue;
            }
            std::optional<HostResourceController::Clock::time_point>
                host_compile_deadline;
            if (realtime_pacer && next_deadline) {
                const auto delay = realtime_pacer->delay_until(*next_deadline);
                if (delay > std::chrono::nanoseconds::zero()) {
                    host_compile_deadline =
                        realtime_pacer->host_deadline_for(*next_deadline);
                }
            }
            if (host_control_deadline &&
                (!host_compile_deadline || *host_control_deadline < *host_compile_deadline)) {
                host_compile_deadline = *host_control_deadline;
            }
            // Host maintenance remains deadline-aware even when profile warming
            // is disabled. The profile branch may submit optional compile work,
            // but it must not own publication of the deadline used by the
            // controller.
            publish_host_deadline(host_compile_deadline);
            const auto schedule_artifact_compaction = [&]() {
                const auto now = std::chrono::steady_clock::now();
                const auto input_deadline_pending =
                    (touch_replay &&
                        touch_replay->next_deadline().has_value()) ||
                    live_button_scheduler.next_deadline().has_value() ||
                    live_touch_scheduler.next_deadline().has_value();
                const ArtifactCompactionAdmissionSnapshot admission_snapshot {
                    now, scheduler.runnable_count(), input_deadline_pending,
                    host_compile_deadline &&
                        *host_compile_deadline <=
                            now + artifact_compaction_deadline_reserve,
                    host_memory_is_pressured(latest_host_memory_budget),
                    host_resources.accepting_work()
                };
                if (artifact_compaction_task) {
                    if (!artifact_compaction_task->finished()) {
                        if (artifact_compaction_admission.observe(
                                admission_snapshot, true) ==
                            ArtifactCompactionAdmissionDecision::CancelActive) {
                            if (!artifact_compaction_task->cancelled()) {
                                const auto requested = steady_nanoseconds();
                                if (artifact_compaction_record &&
                                    artifact_compaction_record
                                        ->request_cancellation(requested)) {
                                    artifact_compaction_task->cancel();
                                    artifact_compaction_admission
                                        .note_cancellation_request(now);
                                    artifact_compaction_telemetry
                                        .cancellation_requests.fetch_add(
                                            1U, std::memory_order_relaxed);
                                }
                            }
                            host_resources.wake();
                        }
                        return;
                    }
                    if (artifact_compaction_record &&
                        artifact_compaction_record->state() ==
                            ArtifactCompactionTaskState::Queued &&
                        artifact_compaction_task->cancelled()) {
                        const auto terminal_time = steady_nanoseconds();
                        if (artifact_compaction_record->publish_terminal(
                                ArtifactCompactionTaskState::
                                    CancelledBeforeStart,
                                terminal_time)) {
                            observe_compaction_terminal(
                                *artifact_compaction_record,
                                ArtifactCompactionTaskState::
                                    CancelledBeforeStart,
                                terminal_time, terminal_time, 0U, 0U, 0U, 0U,
                                0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U);
                        }
                    }
                    artifact_compaction_task.reset();
                    artifact_compaction_record.reset();
                    artifact_compaction_admission.note_task_terminal(now);
                }
                if (artifact_compaction_admission.observe(
                        admission_snapshot, false) !=
                        ArtifactCompactionAdmissionDecision::Eligible ||
                    !artifact_compaction_admission.store_probe_due(now)) {
                    return;
                }
                if (!jit_artifacts->compaction_needed()) {
                    artifact_compaction_admission.note_store_probe_miss(now);
                    return;
                }
                const auto task_id =
                    artifact_compaction_telemetry.next_task_id.fetch_add(
                        1U, std::memory_order_relaxed);
                const auto task_record =
                    std::make_shared<ArtifactCompactionTaskRecord>(
                        task_id, steady_nanoseconds());
                artifact_compaction_telemetry.admitted.fetch_add(
                    1U, std::memory_order_relaxed);
                artifact_compaction_telemetry.outstanding.fetch_add(
                    1U, std::memory_order_relaxed);
                const auto task = host_resources.submit_cancellable(
                    HostWorkKind::ArtifactCompaction, host_compile_deadline,
                    [jit_artifacts, &observe_compaction_execution,
                        &observe_compaction_terminal, &steady_nanoseconds,
                        task_record](const HostWorkToken& token) {
                        const auto started = std::chrono::steady_clock::now();
                        const auto started_nanoseconds = steady_nanoseconds();
                        if (!task_record->mark_running(started_nanoseconds))
                            return;
                        const auto result = jit_artifacts->compact_with_result(
                            [&token] { return token.cancelled(); });
                        const auto elapsed = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<
                                std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count());
                        observe_compaction_execution(elapsed);
                        const auto terminal_time = steady_nanoseconds();
                        const auto terminal =
                            result.cancelled
                                ? ArtifactCompactionTaskState::
                                      CancelledInProgress
                                : (result.completed
                                          ? ArtifactCompactionTaskState::
                                                Completed
                                          : ArtifactCompactionTaskState::
                                                Failed);
                        if (task_record->publish_terminal(
                                terminal, terminal_time)) {
                            const auto cancellation_observed =
                                result.first_cancellation_observed_nanoseconds !=
                                        0U
                                    ? result
                                          .first_cancellation_observed_nanoseconds
                                    : terminal_time;
                            observe_compaction_terminal(*task_record, terminal,
                                terminal_time, cancellation_observed,
                                result.bytes_before_cancel,
                                result.records_before_cancel,
                                result.temporary_cleanup_attempts,
                                result.temporary_cleanup_successes,
                                result.temporary_cleanup_failures,
                                result.temporary_residues,
                                result.lock_wait_nanoseconds,
                                result.snapshot_nanoseconds,
                                result.save_nanoseconds,
                                result.cleanup_nanoseconds,
                                result.rename_nanoseconds,
                                result.return_nanoseconds);
                        }
                    },
                    artifact_compaction_deadline_reserve);
                if (task) {
                    artifact_compaction_admission.note_task_admitted();
                    artifact_compaction_task = task;
                    artifact_compaction_record = task_record;
                } else {
                    artifact_compaction_telemetry.admitted.fetch_sub(
                        1U, std::memory_order_relaxed);
                    artifact_compaction_telemetry.outstanding.fetch_sub(
                        1U, std::memory_order_relaxed);
                    artifact_compaction_admission.note_submission_rejected(now);
                    artifact_compaction_telemetry.rejected.fetch_add(
                        1U, std::memory_order_relaxed);
                }
            };
            if (profile_background_warming_enabled && !interaction_throttle_active)
                schedule_jit_profile_work(host_compile_deadline,
                    display_callback_work_active || input_preferred_thread, true, next_deadline);
            // Artifact maintenance is independent of profile warming.
            if (jit_artifacts)
                schedule_artifact_compaction();
            // Host maintenance can race a new shared device deadline.
            if (indexed_batch() && initial_runtime->kernel->shared_timer_deadline_snapshot().generation !=
                    shared_timer_deadline.generation)
                continue;
            if (next_deadline) {
                if (realtime_pacer) {
                    const auto guest_ahead_delay =
                        realtime_pacer->delay_until(*next_deadline);
                    if (guest_ahead_delay <= std::chrono::nanoseconds::zero()) {
                        if (!observed_guest_timer_deadline ||
                            *observed_guest_timer_deadline != *next_deadline) {
                            const auto allowed =
                                realtime_pacer->allowed_device_monotonic_time();
                            if (allowed > *next_deadline) {
                                const auto overshoot = allowed - *next_deadline;
                                ++guest_timer_overshoot_samples;
                                guest_timer_overshoot_total_nanoseconds =
                                    overshoot >
                                            std::numeric_limits<
                                                std::uint64_t>::max() -
                                                guest_timer_overshoot_total_nanoseconds
                                        ? std::numeric_limits<
                                              std::uint64_t>::max()
                                        : guest_timer_overshoot_total_nanoseconds +
                                              overshoot;
                                guest_timer_overshoot_max_nanoseconds =
                                    std::max(
                                        guest_timer_overshoot_max_nanoseconds,
                                        overshoot);
                            }
                            observed_guest_timer_deadline = *next_deadline;
                        }
                    } else {
                        observed_guest_timer_deadline.reset();
                    }
                    if (guest_ahead_delay > std::chrono::nanoseconds::zero()) {
                        const auto sleep_delay = realtime_pacer->limit_delay(
                            guest_ahead_delay, host_control_deadline);
                        if (sleep_delay > std::chrono::nanoseconds::zero()) {
                            wait_for_host_activity(sleep_delay, true);
                        }
                        // Keep guest-time advancement gated by the raw pacing
                        // result. A clipped host sleep only makes input polling
                        // responsive.
                        continue;
                    }
                }
                if (indexed_batch() && (poll_pending() ||
                        initial_runtime->kernel->shared_timer_deadline_snapshot().generation !=
                            shared_timer_deadline.generation))
                    continue;
                initial_runtime->kernel->advance_absolute_time(*next_deadline);
                service_sibling_devices_if_due(*next_deadline);
                continue;
            }
            constexpr auto touch_replay_quiet_period =
                std::chrono::seconds { 2 };
            if (bounded_execution && touch_replay &&
                !touch_replay->settled(touch_replay_quiet_period)) {
                // A finite headless run must not terminate during a guest idle
                // window while host-time UI automation still has events
                // scheduled or the guest is draining the final event. Keep the
                // same low-overhead idle behavior as the unbounded interactive
                // loop.
                auto replay_deadline = touch_replay->next_deadline();
                if (!replay_deadline) {
                    replay_deadline = touch_replay->settled_deadline(
                        touch_replay_quiet_period);
                }
                if (replay_deadline) {
                    const auto now = std::chrono::steady_clock::now();
                    wait_for_host_activity(
                        *replay_deadline > now
                            ? std::chrono::duration_cast<
                                  std::chrono::nanoseconds>(
                                  *replay_deadline - now)
                            : std::chrono::nanoseconds::zero());
                }
                continue;
            }
            if (bounded_execution) {
                // A host-backed syscall/HLE can be the last runnable thread.
                // Finish its existing wait protocol before declaring the
                // finite guest run idle; do not invent instruction ticks.
                const auto host_call_pending =
                    std::ranges::any_of(runtimes, [](const auto& runtime) {
                        if (runtime->kernel->process().exited)
                            return false;
                        for (std::size_t slot = 0;
                            slot < runtime->allocated.size(); ++slot)
                            if (runtime->allocated[slot] &&
                                runtime->kernel->thread_wait_uninterruptible(
                                    slot))
                                return true;
                        return false;
                    });
                if (!host_call_pending)
                    break;
            }
            // An interactive emulator remains alive while every guest thread
            // is blocked: wait for the next automation deadline or control
            // input. Standalone window sessions block on host events; GDB
            // and mixed control sessions retain the bounded compatibility
            // fallback.
            auto delay = std::chrono::nanoseconds::max();
            if (const auto deadline = host_control_deadline) {
                const auto now = std::chrono::steady_clock::now();
                if (*deadline > now) {
                    delay =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            *deadline - now);
                } else {
                    delay = std::chrono::nanoseconds::zero();
                }
            } else if ((!live_control || live_control->closed()) &&
                       (display_presenter || gdb_server)) {
                delay = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    host_event_poll_fallback);
            }
            if (realtime_pacer)
                delay = realtime_pacer->limit_delay(
                    delay, host_control_deadline);
            wait_for_host_activity(delay, true);
        }
    }
    cancel_idle_purge();
    drain_all_and_commit();
    });
    snapshots.cancel();
    output.line(
        "[display-attribution] vsync-pulses=" +
        std::to_string(initial_runtime->kernel->display_vsync_pulse_count()) +
        " content-revision=" +
        std::to_string(initial_runtime->kernel->display_content_revision()) +
        " submitted-frames=" +
        std::to_string(initial_runtime->kernel->display_submitted_frames()) +
        " stability-active=" +
        (transition_attribution.internal_stability_active.load(
             std::memory_order_relaxed)
                ? "1"
                : "0") +
        " active-transition-id=" +
        std::to_string(transition_attribution.active_transition_id) +
        " stability-observations=" +
        std::to_string(transition_attribution.stability_observation_count) +
        " stability-resets=" +
        std::to_string(transition_attribution.stability_content_reset_count) +
        " stability-baseline-vsync=" +
        std::to_string(transition_attribution.stability_baseline_vsync_pulses) +
        " stability-baseline-display-time=" +
        std::to_string(transition_attribution.stability_baseline_display_time) +
        " stability-last-vsync=" +
        std::to_string(
            transition_attribution.stability_last_observed_vsync_pulses) +
        " stability-last-content=" +
        std::to_string(
            transition_attribution.stability_last_observed_content_revision));
    diagnostics.stopped(stopped_pid, stopped_cpu, consumed_ticks, stopped_result);
    if (native_a32) {
        native_process_runtime.report();
        output.line("[ilemu-mem] " + native_memory_census_summary());
    }
    if (baseband_capture_stream) {
        baseband_capture_stream->flush();
        if (!*baseband_capture_stream) {
            throw std::runtime_error {
                "cannot flush baseband capture output: " + *baseband_output_path
            };
        }
        output.line("[baseband] capture output=" + *baseband_output_path +
                    " bytes=" + std::to_string(baseband_capture_bytes));
    }
    const auto report_performance = options.report_performance;
    if (display_presenter)
        display_presenter->flush_presentation();
    PerformanceSnapshot stopped_guest;
    FilePageCacheStats file_cache_stats;
    std::uint64_t file_page_cache_bytes { };
    // Guest and display pacing have stopped, so the last interactive deadline
    // is no longer meaningful. Let already-admitted bounded host work drain
    // instead of leaving it permanently ineligible behind a stale deadline.
    host_resources.set_next_deadline(std::nullopt);
    host_resources.wait_idle();
    if (catalog_maintenance) {
        catalog_maintenance->poll(*initial_runtime->kernel, true, CatalogMaintenance::PollMode::Drain);
        catalog_maintenance->publish_stable(*initial_runtime->kernel);
    }
    host_resources.wait_idle();
    report_tiered_statistics();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    if (immutable_code_cache) {
        const auto& slab = *immutable_code_cache->slab;
        std::fprintf(stderr,
            "[jit-immutable-slab] used-bytes=%zu hits=%llu imports=%llu sealed=%u"
            " domain-verified=%llu domain-retry=%llu domain-rejected=%llu"
            " cert-failed=%llu excluded-pages-marked=%llu active-revoked=%llu excluded-already=%llu\n",
            static_cast<std::size_t>(slab.code_cache_used()),
            static_cast<unsigned long long>(slab.immutable_hit_count()),
            static_cast<unsigned long long>(slab.immutable_import_count()),
            static_cast<unsigned>(slab.immutable_sealed()),
            static_cast<unsigned long long>(immutable_code_cache->domain_verified_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->domain_retry_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->domain_rejected_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->cert_failed_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->excluded_pages_marked.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->active_revoked_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->excluded_already_count.load(std::memory_order_relaxed)));
    }
#endif
    if (artifact_compaction_task && artifact_compaction_record &&
        artifact_compaction_record->state() ==
            ArtifactCompactionTaskState::Queued &&
        artifact_compaction_task->cancelled()) {
        const auto terminal_time = steady_nanoseconds();
        if (artifact_compaction_record->publish_terminal(
                ArtifactCompactionTaskState::CancelledBeforeStart,
                terminal_time)) {
            observe_compaction_terminal(*artifact_compaction_record,
                ArtifactCompactionTaskState::CancelledBeforeStart,
                terminal_time, terminal_time, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U,
                0U, 0U, 0U, 0U);
        }
    }
    artifact_compaction_task.reset();
    artifact_compaction_record.reset();
    const auto compaction_terminal_count =
        artifact_compaction_telemetry.completed.load(
            std::memory_order_relaxed) +
        artifact_compaction_telemetry.cancelled_before_start.load(
            std::memory_order_relaxed) +
        artifact_compaction_telemetry.cancelled_in_progress.load(
            std::memory_order_relaxed) +
        artifact_compaction_telemetry.failures.load(std::memory_order_relaxed);
    const auto compaction_admitted =
        artifact_compaction_telemetry.admitted.load(std::memory_order_relaxed);
    const auto compaction_outstanding =
        artifact_compaction_telemetry.outstanding.load(
            std::memory_order_relaxed);
    if (compaction_admitted != compaction_terminal_count ||
        compaction_outstanding != 0U) {
        throw std::runtime_error {
            "artifact compaction terminal accounting invariant failed"
        };
    }
    if (report_performance) {
        stopped_guest = performance_counters().snapshot();
        file_cache_stats = initial_runtime->memory->file_page_cache_stats();
        file_page_cache_bytes =
            static_cast<std::uint64_t>(
                initial_runtime->memory->cached_file_page_count()) *
            AddressSpace::page_size;
    }
    if (catalog_maintenance)
        catalog_maintenance->report_watch_stats();
    output.line(
        "[host-maintenance] artifact-compaction-admitted=" +
        std::to_string(artifact_compaction_telemetry.admitted.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-rejected=" +
        std::to_string(artifact_compaction_telemetry.rejected.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-cancel-requests=" +
        std::to_string(artifact_compaction_telemetry.cancellation_requests.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-cancelled=" +
        std::to_string(
            artifact_compaction_telemetry.cancelled_before_start.load(
                std::memory_order_relaxed) +
            artifact_compaction_telemetry.cancelled_in_progress.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cancelled-before-start=" +
        std::to_string(
            artifact_compaction_telemetry.cancelled_before_start.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cancelled-in-progress=" +
        std::to_string(artifact_compaction_telemetry.cancelled_in_progress.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-completed=" +
        std::to_string(artifact_compaction_telemetry.completed.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-failures=" +
        std::to_string(artifact_compaction_telemetry.failures.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-outstanding=" +
        std::to_string(artifact_compaction_telemetry.outstanding.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-terminal-conserved=" +
        std::to_string(compaction_admitted == compaction_terminal_count &&
                               compaction_outstanding == 0U
                           ? 1U
                           : 0U) +
        " artifact-compaction-worker-execution-count=" +
        std::to_string(
            artifact_compaction_telemetry.worker_execution_count.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-worker-execution-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.worker_execution_total_nanoseconds
                .load(std::memory_order_relaxed)) +
        " artifact-compaction-worker-execution-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.worker_execution_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-count=" +
        std::to_string(artifact_compaction_telemetry.lifecycle_count.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lifecycle_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lifecycle_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::lifecycle_samples)) +
        " artifact-compaction-cancel-observed-count=" +
        std::to_string(
            artifact_compaction_telemetry.cancellation_observed_count.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cancel-request-to-observed-ns=" +
        std::to_string(artifact_compaction_telemetry
                .cancellation_request_to_observed_nanoseconds.load(
                    std::memory_order_relaxed)) +
        " artifact-compaction-cancel-request-to-observed-max-ns=" +
        std::to_string(artifact_compaction_telemetry
                .cancellation_request_to_observed_max_nanoseconds.load(
                    std::memory_order_relaxed)) +
        " artifact-compaction-cancel-request-to-observed-p95-ns=" +
        std::to_string(timing_p95(&ArtifactCompactionTelemetry::
                cancellation_request_to_observed_samples)) +
        " artifact-compaction-bytes-before-cancel=" +
        std::to_string(artifact_compaction_telemetry.bytes_before_cancel.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-records-before-cancel=" +
        std::to_string(artifact_compaction_telemetry.records_before_cancel.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-temporary-cleanup-attempted=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_cleanup_attempted.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-temporary-cleanup-succeeded=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_cleanup_succeeded.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-temporary-cleanup-failed=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_cleanup_failed.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-temporary-residue-found=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_residue_found.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lock-wait-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lock_wait_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lock-wait-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lock_wait_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lock-wait-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::lock_wait_samples)) +
        " artifact-compaction-snapshot-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.snapshot_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-snapshot-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.snapshot_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-snapshot-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::snapshot_samples)) +
        " artifact-compaction-save-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.save_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-save-max-ns=" +
        std::to_string(artifact_compaction_telemetry.save_max_nanoseconds.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-save-p95-ns=" +
        std::to_string(timing_p95(&ArtifactCompactionTelemetry::save_samples)) +
        " artifact-compaction-cleanup-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.cleanup_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cleanup-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.cleanup_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cleanup-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::cleanup_samples)) +
        " artifact-compaction-rename-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.rename_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-rename-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.rename_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-rename-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::rename_samples)) +
        " artifact-compaction-return-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.return_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-return-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.return_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-return-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::return_samples)) +
        " controller-rejected=" + std::to_string(host_resources.rejected()) +
        " controller-completed=" + std::to_string(host_resources.completed()));
    output.line("[host-timing] guest-timer-overshoot-samples=" +
                std::to_string(guest_timer_overshoot_samples) +
                " guest-timer-overshoot-total-ns=" +
                std::to_string(guest_timer_overshoot_total_nanoseconds) +
                " guest-timer-overshoot-max-ns=" +
                std::to_string(guest_timer_overshoot_max_nanoseconds));
    output.line(
        "[precompile] loader=" + std::to_string(precompile_tasks_by_phase[0]) +
        "/" +
        std::to_string(
            precompile_blocks_by_phase[0].load(std::memory_order_relaxed)) +
        " system-ui=" + std::to_string(precompile_tasks_by_phase[1]) + "/" +
        std::to_string(
            precompile_blocks_by_phase[1].load(std::memory_order_relaxed)) +
        " startup-service=" + std::to_string(precompile_tasks_by_phase[2]) +
        "/" +
        std::to_string(
            precompile_blocks_by_phase[2].load(std::memory_order_relaxed)) +
        " foreground-application=" +
        std::to_string(precompile_tasks_by_phase[3]) + "/" +
        std::to_string(
            precompile_blocks_by_phase[3].load(std::memory_order_relaxed)) +
        " remaining=" + std::to_string(precompile_tasks_by_phase[4]) + "/" +
        std::to_string(
            precompile_blocks_by_phase[4].load(std::memory_order_relaxed)) +
        " native=" + std::to_string(precompile_tasks_by_target[0]) + "/" +
        std::to_string(
            precompile_blocks_by_target[0].load(std::memory_order_relaxed)) +
        " portable-ir=" + std::to_string(precompile_tasks_by_target[1]) + "/" +
        std::to_string(
            precompile_blocks_by_target[1].load(std::memory_order_relaxed)));
    output.line(
        "[precompile-outcomes] elapsed-ns=" +
        std::to_string(precompile_outcomes.elapsed_nanoseconds.load(
            std::memory_order_relaxed)) +
        " attempted=" +
        std::to_string(
            precompile_outcomes.attempted.load(std::memory_order_relaxed)) +
        " native-compiled=" +
        std::to_string(precompile_outcomes.native_compiled.load(
            std::memory_order_relaxed)) +
        " portable-generated=" +
        std::to_string(precompile_outcomes.portable_generated.load(
            std::memory_order_relaxed)) +
        " portable-artifact-hits=" +
        std::to_string(precompile_outcomes.portable_artifact_hits.load(
            std::memory_order_relaxed)) +
        " artifact-imported=" +
        std::to_string(precompile_outcomes.artifact_imported.load(
            std::memory_order_relaxed)) +
        " artifact-probe-hits=" +
        std::to_string(precompile_outcomes.artifact_probe_hits.load(
            std::memory_order_relaxed)) +
        " shared-slab-hits=" +
        std::to_string(precompile_outcomes.shared_slab_hits.load(
            std::memory_order_relaxed)) +
        " deferred=" +
        std::to_string(
            precompile_outcomes.deferred.load(std::memory_order_relaxed)) +
        " unstable=" +
        std::to_string(
            precompile_outcomes.unstable.load(std::memory_order_relaxed)) +
        " cache-full=" +
        std::to_string(
            precompile_outcomes.cache_full.load(std::memory_order_relaxed)) +
        " failed=" +
        std::to_string(
            precompile_outcomes.failed.load(std::memory_order_relaxed)) +
        " cancelled=" +
        std::to_string(
            precompile_outcomes.cancelled.load(std::memory_order_relaxed)) +
        " deadline-stops=" +
        std::to_string(precompile_outcomes.deadline_stops.load(
            std::memory_order_relaxed)));
    const auto schedule_skip = [&precompile_schedule_skips](
                                   PrecompileScheduleSkip reason) {
        return std::to_string(
            precompile_schedule_skips[static_cast<std::size_t>(reason)]);
    };
    output.line(
        "[precompile-schedule] no-runtime=" +
        schedule_skip(PrecompileScheduleSkip::NoRuntime) +
        " task-busy=" + schedule_skip(PrecompileScheduleSkip::TaskBusy) +
        " no-phase=" + schedule_skip(PrecompileScheduleSkip::NoPhase) +
        " memory-pressure=" +
        schedule_skip(PrecompileScheduleSkip::MemoryPressure) +
        " display-quiet=" +
        schedule_skip(PrecompileScheduleSkip::DisplayQuiet) +
        " guest-not-idle=" +
        schedule_skip(PrecompileScheduleSkip::GuestNotIdle) +
        " deadline-reserve=" +
        schedule_skip(PrecompileScheduleSkip::DeadlineReserve) +
        " zero-budget=" + schedule_skip(PrecompileScheduleSkip::ZeroBudget) +
        " host-rejected=" +
        schedule_skip(PrecompileScheduleSkip::HostRejected));
    if (catalog_maintenance)
        catalog_maintenance->report_refresh_stats();
    if (session_catalog && session_catalog->available()) {
        output.line("[catalog] mapped-executable-ranges=" +
                    std::to_string(catalog_mapped_executable_ranges) +
                    " mapped-entry-hints=" +
                    std::to_string(catalog_mapped_entry_hints));
        output.line("[catalog] mapped-entry-phases=loader:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[0]) +
                    ",system-ui:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[1]) +
                    ",startup-service:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[2]) +
                    ",foreground-application:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[3]) +
                    ",remaining:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[4]));
    }
    if (session_catalog)
        session_catalog->save();
    if (runtime_jit_memory) {
        observe_all_runtime_jit_memory();
        concurrent_live_current_at_stop =
            runtime_jit_memory->concurrent_live_current;
    }
    for (auto& runtime : runtimes) {
        account_runtime_jit_memory(*runtime, true);
        native_process_runtime.forget_task(runtime->kernel->process().pid);
        runtime_index.erase(*runtime);
    }
    runtime_reaper.finish(std::move(runtimes));
    if (report_performance) {
        const auto& reclamation = runtime_reaper.statistics();
        output.line("[perf-reclamation] runtimes=" +
            std::to_string(reclamation.runtimes) + " mappings=" +
            std::to_string(reclamation.mappings) + " synchronous-clears=" +
            std::to_string(reclamation.synchronous_clears) + " peak-runtimes=" +
            std::to_string(reclamation.peak_runtimes) + " drain-ns=" +
            std::to_string(reclamation.drain_nanoseconds));
    }
    persist_session_device_state(rootfs, configured_device_state, output);
    if (report_performance) {
        // Make the reported disk footprint include artifacts generated during
        // the run. The store still performs the same atomic save again at
        // destruction.
        if (jit_artifacts)
            static_cast<void>(jit_artifacts->save());
        if (profile_saving_enabled && translation_profiles) {
            translation_profiles->save();
        }
        const auto artifact_stats = jit_artifacts
            ? jit_artifacts->stats() : JitArtifactStoreStats { };
        output.line(
            "[perf-artifact] lookup=" + std::to_string(artifact_stats.lookups) +
            " memory-hit=" + std::to_string(artifact_stats.memory_hits) +
            " disk-hit=" + std::to_string(artifact_stats.disk_hits) +
            " disk-hit-fingerprints=" +
            disk_hit_fingerprint_text(artifact_stats) +
            " lookup-memory-published=" +
            std::to_string(artifact_stats.memory_published_lookups) +
            " lookup-native-pack=" +
            std::to_string(artifact_stats.native_pack_lookups) +
            " lookup-disk-demand=" +
            std::to_string(artifact_stats.disk_demand_lookups) +
            " lookup-disk-prefetched=" +
            std::to_string(artifact_stats.disk_prefetched_lookups) +
            " validation-successes=" +
            std::to_string(artifact_stats.validation_successes) + " staged=" +
            std::to_string(artifact_stats.staged) + " native-imported=" +
            std::to_string(artifact_stats.native_imported) +
            " already-present=" +
            std::to_string(artifact_stats.already_present) +
            " demand-native-emitted=" +
            std::to_string(artifact_stats.demand_native_emitted) +
            " demand-emit-failed=" +
            std::to_string(artifact_stats.demand_emit_failed) +
            " demand-consumed=" +
            std::to_string(artifact_stats.demand_consumed) +
            " staged-unused=" + std::to_string(artifact_stats.staged_unused) +
            " duplicate-consumptions=" +
            std::to_string(artifact_stats.duplicate_consumptions) +
            " unique-stage-attempt=" +
            std::to_string(artifact_stats.unique_stage_attempts) +
            " negative-probe-hit=" +
            std::to_string(artifact_stats.negative_probe_hits) +
            " generation-retry=" +
            std::to_string(artifact_stats.generation_retries) +
            " transient-retry=" +
            std::to_string(artifact_stats.transient_retries) +
            " probe-fingerprint-hit=" +
            std::to_string(artifact_stats.probe_fingerprint_hits) +
            " probe-fingerprint-collision=" +
            std::to_string(artifact_stats.probe_fingerprint_collisions) +
            " probe-evictions=" +
            std::to_string(artifact_stats.probe_evictions) + " probe-entries=" +
            std::to_string(artifact_stats.probe_table_entries) +
            " probe-peak-entries=" +
            std::to_string(artifact_stats.probe_table_peak_entries) +
            " disk-retry=" + std::to_string(artifact_stats.disk_read_retries) +
            " disk-wait=" + std::to_string(artifact_stats.disk_read_waits) +
            " miss=" + std::to_string(artifact_stats.misses) +
            " publish=" + std::to_string(artifact_stats.publish_calls) +
            " dedup=" + std::to_string(artifact_stats.deduplicated_publishes) +
            " disk-indexed=" +
            std::to_string(artifact_stats.disk_records_indexed) +
            " index-bytes=" + std::to_string(artifact_stats.index_bytes) +
            " hotset-candidates=" +
            std::to_string(artifact_stats.hotset_candidates) +
            " hotset-selected=" +
            std::to_string(artifact_stats.hotset_selected) +
            " hotset-skipped-byte-limit=" +
            std::to_string(artifact_stats.hotset_skipped_byte_limit) +
            " startup-prefetch=" +
            std::to_string(artifact_stats.startup_payloads_prefetched) +
            " startup-prefetch-bytes=" +
            std::to_string(artifact_stats.startup_prefetch_bytes) +
            " prefetched-useful=" +
            std::to_string(artifact_stats.prefetched_useful) +
            " prefetched-unused=" +
            std::to_string(artifact_stats.prefetched_unused) +
            " saved-translation-ns=" +
            std::to_string(artifact_stats.saved_translation_nanoseconds) +
            " load-cost-ns=" +
            std::to_string(artifact_stats.load_cost_nanoseconds) +
            " net-benefit-ns=" +
            std::to_string(artifact_stats.net_benefit_nanoseconds) +
            " demand-payload-loads=" +
            std::to_string(artifact_stats.demand_payload_disk_loads) +
            " background-prepare-requests=" +
            std::to_string(artifact_stats.background_prepare_requests) +
            " background-prepare-deduplicated=" +
            std::to_string(artifact_stats.background_prepare_deduplicated) +
            " background-prepare-rejected=" +
            std::to_string(artifact_stats.background_prepare_rejected) +
            " background-prepare-completed=" +
            std::to_string(artifact_stats.background_prepare_completed) +
            " background-prepare-failed=" +
            std::to_string(artifact_stats.background_prepare_failed) +
            " background-prepare-unused=" +
            std::to_string(artifact_stats.background_prepare_unused) +
            " background-prepare-queue=" +
            std::to_string(artifact_stats.background_prepare_queue_entries) +
            " background-prepare-queue-peak=" +
            std::to_string(
                artifact_stats.background_prepare_queue_peak_entries) +
            " background-prepared=" +
            std::to_string(artifact_stats.background_prepared_entries) +
            " background-prepared-peak=" +
            std::to_string(artifact_stats.background_prepared_peak_entries) +
            " background-ir-ns=" +
            std::to_string(
                artifact_stats.background_ir_deserialization_nanoseconds) +
            " admission-attempts=" +
            std::to_string(artifact_stats.admission_attempts) +
            " admission-rejected=" +
            std::to_string(artifact_stats.admission_rejected) +
            " admission-positive=" +
            std::to_string(artifact_stats.admission_positive) +
            " admission-low-confidence=" +
            std::to_string(artifact_stats.admission_low_confidence) +
            " admission-estimated-load-ns=" +
            std::to_string(
                artifact_stats.admission_estimated_load_nanoseconds) +
            " admission-estimated-saved-ns=" +
            std::to_string(
                artifact_stats.admission_estimated_saved_nanoseconds) +
            " demand-deserialization-ns=" +
            std::to_string(artifact_stats.demand_deserialization_nanoseconds) +
            " initialization-ns=" +
            std::to_string(artifact_stats.initialization_nanoseconds) +
            " disk-load=" + std::to_string(artifact_stats.disk_loaded_entries) +
            " evict=" + std::to_string(artifact_stats.evictions) +
            " payload-evict=" +
            std::to_string(artifact_stats.payload_evictions) + " compactions=" +
            std::to_string(artifact_stats.compactions) + " quota-evictions=" +
            std::to_string(artifact_stats.quota_evictions) +
            " boot-working-set=" +
            std::to_string(artifact_stats.boot_working_set_artifacts) +
            " writeback-enqueued=" +
            std::to_string(artifact_stats.writeback_enqueued) +
            " writeback-saved=" +
            std::to_string(artifact_stats.writeback_saved) +
            " writeback-dropped=" +
            std::to_string(artifact_stats.writeback_dropped) +
            " writeback-failures=" +
            std::to_string(artifact_stats.writeback_failures) +
            " writeback-cancellations=" +
            std::to_string(artifact_stats.writeback_cancellations) +
            " resident-bytes=" + std::to_string(artifact_stats.resident_bytes) +
            " writeback-pending-bytes=" +
            std::to_string(artifact_stats.writeback_pending_bytes) +
            " disk-bytes=" + std::to_string(artifact_stats.disk_bytes));
        const auto profile_stats = translation_profiles
                                       ? translation_profiles->stats()
                                       : JitTranslationProfileStats { };
        const auto demand_latency =
            stopped_guest.latencies[static_cast<std::size_t>(
                PerfLatencyKind::JitDemandTranslation)];
        const auto saturating_add = [](std::uint64_t left,
                                        std::uint64_t right) noexcept {
            return right > std::numeric_limits<std::uint64_t>::max() - left
                       ? std::numeric_limits<std::uint64_t>::max()
                       : left + right;
        };
        const auto profile_native_used = profile_stats.native_preimport_used;
        const auto profile_portable_used =
            profile_stats.profile_portable_artifact_consumed;
        const auto ordinary_artifact_used =
            profile_stats.ordinary_demand_artifact_consumed;
        const auto profile_avoided_demand_translations =
            saturating_add(profile_native_used, profile_portable_used);
        const auto avoided_demand_translations = saturating_add(
            profile_avoided_demand_translations, ordinary_artifact_used);
        const auto actually_used_total = avoided_demand_translations;
        const auto estimated_avoided_demand_total_ns =
            demand_latency.p50_nanoseconds != 0U &&
                    avoided_demand_translations >
                        std::numeric_limits<std::uint64_t>::max() /
                            demand_latency.p50_nanoseconds
                ? std::numeric_limits<std::uint64_t>::max()
                : avoided_demand_translations * demand_latency.p50_nanoseconds;
        output.line(
            "[perf-jit-profile] newly-recorded-descriptors=" +
            std::to_string(profile_stats.newly_recorded_descriptors) +
            " recorder-deduplicated=" +
            std::to_string(profile_stats.recorder_deduplicated) +
            " recorder-dropped-capacity=" +
            std::to_string(profile_stats.recorder_dropped_capacity) +
            " deduplicated=" + std::to_string(profile_stats.deduplicated) +
            " dropped-capacity=" +
            std::to_string(profile_stats.dropped_capacity) +
            " working-set-evicted=" +
            std::to_string(profile_stats.working_set_evicted) +
            " unstable-dropped=" +
            std::to_string(profile_stats.unstable_dropped) +
            " disk-descriptors-loaded=" +
            std::to_string(profile_stats.disk_descriptors_loaded) +
            " disk-files-loaded=" +
            std::to_string(profile_stats.disk_files_loaded) +
            " native-enqueued=" +
            std::to_string(profile_stats.profile_native_enqueued) +
            " portable-enqueued=" +
            std::to_string(profile_stats.profile_enqueued_portable) +
            " native-attempted=" +
            std::to_string(profile_stats.profile_native_attempted) +
            " native-executed=" +
            std::to_string(profile_stats.profile_native_executed) +
            " portable-attempted=" +
            std::to_string(profile_stats.profile_portable_attempted) +
            " portable-executed=" +
            std::to_string(profile_stats.profile_portable_executed) +
            " portable-generated=" +
            std::to_string(profile_stats.profile_portable_generated) +
            " portable-existence-hit=" +
            std::to_string(profile_stats.portable_existence_hits) +
            " native-preimport-attempted=" +
            std::to_string(profile_stats.native_preimport_attempted) +
            " native-preimport-imported=" +
            std::to_string(profile_stats.native_preimport_imported) +
            " native-preimport-already-present=" +
            std::to_string(profile_stats.native_preimport_already_present) +
            " native-preimport-before-first-demand=" +
            std::to_string(profile_stats.native_preimport_before_first_demand) +
            " native-preimport-used=" +
            std::to_string(profile_stats.native_preimport_used) +
            " actually-used-profile-native-preimport=" +
            std::to_string(profile_native_used) +
            " actually-used-demandprofile-portable-ir=" +
            std::to_string(profile_portable_used) +
            " actually-used-ordinary-demand-artifact=" +
            std::to_string(ordinary_artifact_used) +
            " actually-used-total=" + std::to_string(actually_used_total) +
            " first-use-distance-samples=" +
            std::to_string(
                profile_stats.native_preimport_first_use_distance_samples) +
            " first-use-distance-total=" +
            std::to_string(
                profile_stats.native_preimport_first_use_distance_total) +
            " demand-translation-p50-ns=" +
            std::to_string(demand_latency.p50_nanoseconds) +
            " avoided-demand-translations-profile-native=" +
            std::to_string(profile_native_used) +
            " avoided-demand-translations-demandprofile-portable-ir=" +
            std::to_string(profile_portable_used) +
            " avoided-demand-translations-ordinary-demand-artifact=" +
            std::to_string(ordinary_artifact_used) +
            " profile-avoided-demand-translations=" +
            std::to_string(profile_avoided_demand_translations) +
            " avoided-demand-translations-total=" +
            std::to_string(avoided_demand_translations) +
            " estimated-avoided-demand-total-ns=" +
            std::to_string(estimated_avoided_demand_total_ns) +
            " demand-artifact-staged=" +
            std::to_string(profile_stats.demand_artifact_staged) +
            " demand-artifact-consumed=" +
            std::to_string(profile_stats.demand_artifact_consumed) +
            " profile-portable-artifact-consumed=" +
            std::to_string(profile_stats.profile_portable_artifact_consumed) +
            " ordinary-demand-artifact-consumed=" +
            std::to_string(profile_stats.ordinary_demand_artifact_consumed) +
            " demand-artifact-stage-unused=" +
            std::to_string(profile_stats.demand_artifact_stage_unused) +
            " imported-before-first-run=" +
            std::to_string(profile_stats.profile_imported_before_first_run) +
            " merge-calls=" + std::to_string(profile_stats.merge_calls) +
            " merge-ns=" + std::to_string(profile_stats.merge_nanoseconds) +
            " save-calls=" + std::to_string(profile_stats.save_calls) +
            " save-ns=" + std::to_string(profile_stats.save_nanoseconds) +
            " load-ns=" + std::to_string(profile_stats.load_nanoseconds) +
            " profile-bytes=" + std::to_string(profile_stats.profile_bytes) +
            " resident-bytes-est=" +
            std::to_string(profile_stats.resident_bytes) + " save-failures=" +
            std::to_string(profile_stats.profile_save_failures));
        // Native execution skips JIT observation. Materialize a zeroed
        // summary only after retirement to preserve the common perf format.
        if (!runtime_jit_memory)
            runtime_jit_memory.emplace();
        const auto& runtime_final_memory =
            runtime_jit_memory->final_before_retirement;
        const auto& concurrent_live_current = concurrent_live_current_at_stop;
        const auto& concurrent_live_peak =
            runtime_jit_memory->concurrent_live_peak;
        const auto& per_runtime_peak_sum_upper_bound =
            runtime_jit_memory->per_runtime_peak_sum_upper_bound;
        const auto format_queue_memory =
            [](std::string_view prefix, const JitPrecompileMemoryStats& stats) {
                return std::string { prefix } + "-profile-entries=" +
                       std::to_string(stats.profile_queue_entries) +
                       "-profile-capacity-entries=" +
                       std::to_string(stats.profile_queue_capacity_entries) +
                       "-catalog-entries=" +
                       std::to_string(stats.catalog_queue_entries) +
                       "-generic-entries=" +
                       std::to_string(stats.generic_queue_entries) +
                       "-pending-entries=" +
                       std::to_string(stats.pending_entries) +
                       "-inflight-entries=" +
                       std::to_string(stats.inflight_entries) +
                       "-deferred-entries=" +
                       std::to_string(stats.deferred_entries) +
                       "-completed-entries=" +
                       std::to_string(stats.completed_entries) +
                       "-queue-bytes-est=" +
                       std::to_string(stats.estimated_queue_entry_bytes) +
                       "-queue-bucket-bytes-est=" +
                       std::to_string(stats.queue_bucket_bytes) +
                       "-queue-node-bytes-est=" +
                       std::to_string(stats.queue_node_bytes) +
                       "-queue-block-bytes-est=" +
                       std::to_string(stats.queue_block_bytes) +
                       "-recorder-bytes=" +
                       std::to_string(stats.profile_recorder_bytes) +
                       "-native-prediction-bytes=" +
                       std::to_string(stats.native_profile_prediction_bytes) +
                       "-tracker-bytes=" +
                       std::to_string(stats.native_preimport_tracker_bytes);
            };
        for (std::size_t source_index = 0;
            source_index < jit_precompile_source_count; ++source_index) {
            const auto source = static_cast<JitPrecompileSource>(source_index);
            const auto& final_source =
                runtime_final_memory.by_source[source_index];
            const auto& current_source =
                concurrent_live_current.by_source[source_index];
            const auto& peak_source =
                concurrent_live_peak.by_source[source_index];
            const auto& upper_bound_source =
                per_runtime_peak_sum_upper_bound.by_source[source_index];
            const auto used =
                source == JitPrecompileSource::DemandProfile
                    ? std::to_string(profile_avoided_demand_translations)
                    : std::string { "unavailable" };
            output.line(
                "[perf-jit-queue-source] source=" +
                std::string { jit_precompile_source_name(source) } +
                " final-queued=" + std::to_string(final_source.queued_entries) +
                " final-pending=" +
                std::to_string(final_source.pending_entries) +
                " final-inflight=" +
                std::to_string(final_source.inflight_entries) +
                " final-deferred=" +
                std::to_string(final_source.deferred_entries) +
                " final-completed=" +
                std::to_string(final_source.completed_entries) +
                " final-bytes-est=" +
                std::to_string(final_source.estimated_queue_entry_bytes) +
                " concurrent-live-current-queued=" +
                std::to_string(current_source.queued_entries) +
                " concurrent-live-current-pending=" +
                std::to_string(current_source.pending_entries) +
                " concurrent-live-current-inflight=" +
                std::to_string(current_source.inflight_entries) +
                " concurrent-live-current-deferred=" +
                std::to_string(current_source.deferred_entries) +
                " concurrent-live-current-completed=" +
                std::to_string(current_source.completed_entries) +
                " concurrent-live-current-bytes-est=" +
                std::to_string(current_source.estimated_queue_entry_bytes) +
                " concurrent-live-peak-queued=" +
                std::to_string(peak_source.queued_entries) +
                " concurrent-live-peak-bytes-est=" +
                std::to_string(peak_source.estimated_queue_entry_bytes) +
                " per-runtime-peak-sum-upper-bound-queued=" +
                std::to_string(upper_bound_source.queued_entries) +
                " per-runtime-peak-sum-upper-bound-bytes-est=" +
                std::to_string(upper_bound_source.estimated_queue_entry_bytes) +
                " attempted=" +
                std::to_string(
                    precompile_source_outcomes[source_index].attempted.load(
                        std::memory_order_relaxed)) +
                " executed=" +
                std::to_string(saturating_add(
                    saturating_add(
                        saturating_add(precompile_source_outcomes[source_index]
                                           .native_compiled.load(
                                               std::memory_order_relaxed),
                            precompile_source_outcomes[source_index]
                                .portable_generated.load(
                                    std::memory_order_relaxed)),
                        precompile_source_outcomes[source_index]
                            .portable_artifact_hits.load(
                                std::memory_order_relaxed)),
                    saturating_add(
                        saturating_add(precompile_source_outcomes[source_index]
                                           .artifact_imported.load(
                                               std::memory_order_relaxed),
                            precompile_source_outcomes[source_index]
                                .artifact_probe_hits.load(
                                    std::memory_order_relaxed)),
                        precompile_source_outcomes[source_index]
                            .shared_slab_hits.load(
                                std::memory_order_relaxed)))) +
                " used=" + used + " cancelled=" +
                std::to_string(
                    precompile_source_outcomes[source_index].cancelled.load(
                        std::memory_order_relaxed)) +
                " deferred=" +
                std::to_string(
                    precompile_source_outcomes[source_index].deferred.load(
                        std::memory_order_relaxed)) +
                " failed=" +
                std::to_string(
                    precompile_source_outcomes[source_index].failed.load(
                        std::memory_order_relaxed)));
        }
        output.line(
            "[perf-jit-observer] mode=full-summary runtime-scan-iterations=" +
            std::to_string(runtime_jit_memory->runtime_scan_iterations) +
            " stats-samples=" +
            std::to_string(runtime_jit_memory->stats_samples) +
            " queue-lock-acquisitions-invariant=" +
            std::to_string(runtime_jit_memory->queue_lock_acquisitions) +
            " queue-container-scans-invariant=0 "
            "queue-entry-visits-invariant=0");
        output.line(
            "[perf-jit-memory] profile-object-bytes=" +
            std::to_string(profile_stats.profile_object_bytes) +
            " profile-vector-bytes=" +
            std::to_string(profile_stats.location_vector_bytes) +
            " profile-known-buckets-bytes=" +
            std::to_string(profile_stats.known_set_bucket_bytes) +
            " profile-known-nodes-est-bytes=" +
            std::to_string(profile_stats.known_set_node_bytes) +
            " profile-discarded-buckets-bytes=" +
            std::to_string(profile_stats.discarded_set_bucket_bytes) +
            " profile-discarded-nodes-est-bytes=" +
            std::to_string(profile_stats.discarded_set_node_bytes) +
            " profile-portable-ready-buckets-bytes=" +
            std::to_string(profile_stats.portable_ready_set_bucket_bytes) +
            " profile-portable-ready-nodes-est-bytes=" +
            std::to_string(profile_stats.portable_ready_set_node_bytes) +
            " catalog-bytes-est=" +
            std::to_string(session_catalog ? session_catalog->resident_bytes_estimate() : 0) +
            " runtime-count=" +
            std::to_string(runtime_jit_memory->runtime_count) + " " +
            format_queue_memory(
                "final-before-retirement", runtime_final_memory) +
            " " +
            format_queue_memory(
                "concurrent-live-current", concurrent_live_current) +
            " " +
            format_queue_memory("concurrent-live-peak", concurrent_live_peak) +
            " " +
            format_queue_memory("per-runtime-peak-sum-upper-bound",
                per_runtime_peak_sum_upper_bound) +
            " native-slab-used-bytes=" +
            std::to_string(stopped_guest.jit_shared_used_bytes));
        const auto& validation = artifact_stats.validation_rejections;
        output.line("[perf-artifact-validation] unavailable=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::Unavailable)]) +
                    " no-exact-artifact=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::NoExactArtifact)]) +
                    " empty-ir=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::EmptyIr)]) +
                    " dependency-mismatch=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::DependencyMismatch)]) +
                    " deserialize-failed=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::DeserializeFailed)]) +
                    " descriptor-mismatch=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::DescriptorMismatch)]) +
                    " exception=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::Exception)]));
        const auto graphics_resource_bytes =
            gles_renderer ? gles_renderer->resource_bytes() : 0U;
        std::uint64_t host_resource_total = stopped_guest.jit_code_cache_bytes;
        const auto add_host_resource = [&host_resource_total](
                                           std::uint64_t bytes) {
            host_resource_total =
                bytes > std::numeric_limits<std::uint64_t>::max() -
                            host_resource_total
                    ? std::numeric_limits<std::uint64_t>::max()
                    : host_resource_total + bytes;
        };
        const auto shared_cache = options.executor_factory.shared_cache();
        const auto shared_compilation_bytes =
            shared_cache ? shared_cache->retained_bytes() : 0U;
        add_host_resource(shared_compilation_bytes);
        add_host_resource(artifact_stats.resident_bytes);
        add_host_resource(artifact_stats.writeback_pending_bytes);
        add_host_resource(file_page_cache_bytes);
        add_host_resource(graphics_resource_bytes);
        output.line(
            "[perf-host-resources] jit-native-bytes=" +
            std::to_string(stopped_guest.jit_code_cache_bytes) +
            " shared-compilation-bytes=" + std::to_string(shared_compilation_bytes) +
            " artifact-resident-bytes=" +
            std::to_string(artifact_stats.resident_bytes) +
            " artifact-writeback-bytes=" +
            std::to_string(artifact_stats.writeback_pending_bytes) +
            " file-page-cache-bytes=" + std::to_string(file_page_cache_bytes) +
            " graphics-bytes=" + std::to_string(graphics_resource_bytes) +
            " total-bytes=" + std::to_string(host_resource_total));
        const auto host_memory = host.memory_snapshot();
        output.line(
            "[perf-host-memory] rss-bytes=" +
            std::to_string(host_memory.rss_bytes) +
            " rss-peak-bytes=" + std::to_string(host_memory.peak_rss_bytes) +
            " virtual-bytes=" + std::to_string(host_memory.virtual_bytes) +
            " mmap-file-bytes=" +
            std::to_string(host_memory.file_mapped_bytes));
        output.line(
            "[perf-file-cache] identity-queries=" +
            std::to_string(file_cache_stats.identity_queries) +
            " sha-computations=" +
            std::to_string(file_cache_stats.sha_computations) +
            " sha-bytes=" + std::to_string(file_cache_stats.sha_bytes) +
            " identity-hits=" + std::to_string(file_cache_stats.identity_hits) +
            " generation-invalidations=" +
            std::to_string(file_cache_stats.generation_invalidations));
        const auto snapshot_stats = immutable_snapshot_stats();
        output.line(
            "[perf-snapshots] entries=" +
            std::to_string(snapshot_stats.entries) + " bytes=" +
            std::to_string(snapshot_stats.bytes) + " runtime-hot-entries=" +
            std::to_string(snapshot_stats.runtime_hot_entries) +
            " runtime-hot-bytes=" +
            std::to_string(snapshot_stats.runtime_hot_bytes) +
            " catalog-scan-entries=" +
            std::to_string(snapshot_stats.catalog_scan_entries) +
            " catalog-scan-bytes=" +
            std::to_string(snapshot_stats.catalog_scan_bytes) +
            " budget-bytes=" + std::to_string(snapshot_stats.budget_bytes) +
            " catalog-scan-budget-bytes=" +
            std::to_string(snapshot_stats.catalog_scan_budget_bytes) +
            " hits=" + std::to_string(snapshot_stats.hits) +
            " evictions=" + std::to_string(snapshot_stats.evictions));
        const auto dyld_stats = DyldSharedCache::parse_stats();
        output.line(
            "[perf-dyld] generation-builds=" +
            std::to_string(dyld_stats.generation_builds) +
            " generation-hits=" + std::to_string(dyld_stats.generation_hits) +
            " generation-artifact-builds=" +
            std::to_string(dyld_stats.generation_artifact_builds) +
            " generation-artifact-hits=" +
            std::to_string(dyld_stats.generation_artifact_hits) +
            " file-view-builds=" + std::to_string(dyld_stats.file_view_builds) +
            " file-view-hits=" + std::to_string(dyld_stats.file_view_hits) +
            " image-builds=" + std::to_string(dyld_stats.image_builds) +
            " image-hits=" + std::to_string(dyld_stats.image_hits));
        const auto hle_stats = userland_hle_stats();
        output.line(
            "[perf-hle] generation-plan-builds=" +
            std::to_string(hle_stats.generation_plan_builds) +
            " generation-plan-hits=" +
            std::to_string(hle_stats.generation_plan_hits) +
            " generation-plan-artifact-builds=" +
            std::to_string(hle_stats.generation_plan_artifact_builds) +
            " generation-plan-artifact-hits=" +
            std::to_string(hle_stats.generation_plan_artifact_hits) +
            " image-plan-builds=" +
            std::to_string(hle_stats.image_plan_builds) +
            " image-plan-hits=" + std::to_string(hle_stats.image_plan_hits) +
            " relevant-images=" + std::to_string(hle_stats.relevant_images) +
            " expected-patches=" + std::to_string(hle_stats.expected_patches) +
            " installed-patches=" +
            std::to_string(hle_stats.installed_patches) + " batch-applies=" +
            std::to_string(hle_stats.batch_applies) + " invalidation-ranges=" +
            std::to_string(hle_stats.invalidation_ranges) +
            " batch-failures=" + std::to_string(hle_stats.batch_failures));
        const auto write_stats = address_space_write_stats();
        output.line(
            "[perf-memory-writes] batch-calls=" +
            std::to_string(write_stats.batch_calls) + " batch-operations=" +
            std::to_string(write_stats.batch_operations) +
            " batch-failures=" + std::to_string(write_stats.batch_failures) +
            " touched-pages=" + std::to_string(write_stats.touched_pages) +
            " copy-on-write-detaches=" +
            std::to_string(write_stats.copy_on_write_detaches));
        // Preserve stopped-guest live/current values, then include Runtime
        // destructor latency measured by the reaper in the final snapshot.
        auto final_snapshot = performance_counters().snapshot();
        final_snapshot.jit_live_instances = stopped_guest.jit_live_instances;
        final_snapshot.jit_code_cache_bytes =
            stopped_guest.jit_code_cache_bytes;
        final_snapshot.jit_shared_reserved_bytes =
            stopped_guest.jit_shared_reserved_bytes;
        final_snapshot.jit_shared_committed_bytes =
            stopped_guest.jit_shared_committed_bytes;
        final_snapshot.jit_shared_used_bytes =
            stopped_guest.jit_shared_used_bytes;
        final_snapshot.jit_executor_local_bytes =
            stopped_guest.jit_executor_local_bytes;
        final_snapshot.jit_executor_local_peak_bytes =
            stopped_guest.jit_executor_local_peak_bytes;
        final_snapshot.jit_cache_slots = stopped_guest.jit_cache_slots;
        const auto& polls = poll_index.selections;
        const auto& rearms = poll_index.rearms;
        output.line(format_performance_summary(final_snapshot) +
            " poll-select=" + std::to_string(polls.full) + "/" + std::to_string(polls.dirty) +
            "/" + std::to_string(polls.epoch) + "/" + std::to_string(polls.deadline) +
            "/" + std::to_string(polls.self_rearm) +
            " poll-rearm-reason=repark:" + std::to_string(rearms.repark) +
            "/negative:" + std::to_string(rearms.negative) +
            "/topology:" + std::to_string(rearms.topology) +
            "/race:" + std::to_string(rearms.race) +
            "/other:" + std::to_string(rearms.other) +
            " interactive-pairs=" + std::to_string(lane_policy.pairs) + "/" +
            std::to_string(lane_policy.late_pairs) + "/" + std::to_string(lane_policy.backoffs));
    }
    if (jit_observer_only && runtime_jit_memory) {
        const auto& queue = concurrent_live_current_at_stop;
        output.line(
            "[perf-jit-observer] mode=observer-only sampling=lifecycle-final "
            "runtime-count=" +
            std::to_string(runtime_jit_memory->runtime_count) +
            " runtime-scan-iterations=" +
            std::to_string(runtime_jit_memory->runtime_scan_iterations) +
            " stats-samples=" +
            std::to_string(runtime_jit_memory->stats_samples) +
            " queue-lock-acquisitions-invariant=0 "
            "queue-container-scans-invariant=0 queue-entry-visits-invariant=0 "
            "atomic-queue-snapshot-profile-entries=" +
            std::to_string(queue.profile_queue_entries) +
            " atomic-queue-snapshot-catalog-entries=" +
            std::to_string(queue.catalog_queue_entries) +
            " atomic-queue-snapshot-generic-entries=" +
            std::to_string(queue.generic_queue_entries) +
            " atomic-queue-snapshot-pending-entries=" +
            std::to_string(queue.pending_entries) +
            " atomic-queue-snapshot-inflight-entries=" +
            std::to_string(queue.inflight_entries) +
            " atomic-queue-snapshot-deferred-entries=" +
            std::to_string(queue.deferred_entries) +
            " atomic-queue-snapshot-completed-entries=" +
            std::to_string(queue.completed_entries) +
            " atomic-queue-snapshot-bytes=" +
            std::to_string(queue.estimated_queue_entry_bytes) +
            " atomic-queue-snapshot-recorder-bytes=" +
            std::to_string(queue.profile_recorder_bytes) +
            " atomic-queue-snapshot-native-prediction-bytes=" +
            std::to_string(queue.native_profile_prediction_bytes) +
            " atomic-queue-snapshot-tracker-bytes=" +
            std::to_string(queue.native_preimport_tracker_bytes));
    }
}

} // namespace ilemu
