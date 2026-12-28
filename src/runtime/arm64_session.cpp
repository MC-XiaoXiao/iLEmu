// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_session.hpp"

#include "arm64_execution_round.hpp"
#include "arm64_wait_index.hpp"
#include "arm64_gles_bridge.hpp"
#include "arm64_host_gles.hpp"
#include "arm64_perf.hpp"
#include "arm64_slice_continuation.hpp"
#include "arm64_process_image.hpp"
#include "arm64_thread_contexts.hpp"
#include "bluetooth/bluetooth_manager_hle.hpp"
#include "debug/control_channel.hpp"
#include "device_state/darwin_configuration.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/file_page_cache.hpp"
#include "foundation/memory_routine_hle64.hpp"
#include "foundation/output.hpp"
#include "foundation/process_loader.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/sensor_input.hpp"
#include "foundation/userland_hle64.hpp"
#include "graphics/display_presenter.hpp"
#include "graphics/frame_file_presenter.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "kernel/arm64_commpage.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/arm64_file_sync.hpp"
#include "kernel/kernel_clock.hpp"
#include "kernel/mach_timer.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_iokit_hid.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/kevent_notifications.hpp"
#include "mach/xnu_scheduler.hpp"
#include "network/host_socket_events.hpp"
#include "process.hpp"
#include "runtime/application_installation.hpp"
#include "runtime/boot_options.hpp"
#include "runtime/live_button_scheduler.hpp"
#include "runtime/live_touch_scheduler.hpp"
#include "runtime/realtime_pacer.hpp"
#include "runtime/session_host.hpp"
#include "sensor_control.hpp"
#include "session_device_state.hpp"
#include "storage/lockdown_hle64.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace ilemu::runtime_detail {
namespace {

    DeviceModel arm64_session_device(
        DeviceModel device, std::optional<std::size_t> processors)
    {
        auto& topology = device.processor.topology;
        if (!topology.valid()) {
            throw std::runtime_error {
                "device profile has invalid guest CPU topology"
            };
        }
        if (!processors)
            return device;
        if (*processors == 0 || *processors > maximum_virtual_processors) {
            throw std::runtime_error { "--cores must be in the range 1.." +
                                       std::to_string(maximum_virtual_processors) };
        }
        const auto& cluster = topology.clusters.front();
        topology = GuestCpuTopology::symmetric_cores(
            static_cast<std::uint32_t>(*processors), cluster.frequency_hz,
            cluster.performance_class, topology.isa_feature_mask,
            topology.cache_topology_id, topology.l2_cache_bytes);
        return device;
    }

    constexpr auto slice_local_window = std::chrono::microseconds { 200 };
    constexpr auto control_interval = std::chrono::microseconds { 900 };
    constexpr auto busy_input_interval = std::chrono::microseconds { 3'000 };
    constexpr auto host_poll_interval = std::chrono::milliseconds { 1 };
    constexpr auto fallback_poll_interval = std::chrono::milliseconds { 4 };
    constexpr auto counter_frequency = arm64_counter_frequency;
    constexpr auto nanoseconds_per_second =
        VirtualClock::nanoseconds_per_second;
    constexpr std::uint32_t initial_pid = 1U;
    constexpr std::int32_t shared_region_check = 294;
    constexpr std::int32_t shared_region_map_and_slide = 438;
    constexpr std::uint32_t bad_executable = 85U;
    constexpr std::uint32_t bad_architecture = 86U;
    constexpr std::uint32_t carry_flag = 1U << 29U;

    void publish_executable_metadata(KernelSharedState& state,
        std::uint32_t pid, Arm64ProcessStart& image)
    {
        const std::lock_guard lock { state.mach_mutex };
        auto& record = state.processes.at(pid);
        record.executable_uuid = image.executable_uuid;
        record.code_signing_flags = 0;
        record.code_signing_identity.clear();
        record.code_signature_entitlements.clear();
        auto& signature = image.code_signature;
        if (signature && state.platform_trust_cache &&
            state.platform_trust_cache->contains(signature->hash)) {
            // XNU retains this subset of CodeDirectory policy bits at exec.
            constexpr auto executable_policy_flags = 0x00701300U;
            record.code_signing_flags =
                1U | (signature->flags & executable_policy_flags);
            record.code_signing_identity = std::move(signature->identifier);
            record.code_signature_entitlements = std::move(signature->entitlements);
        }
    }

    std::uint64_t counter_nanoseconds(std::uint64_t ticks)
    {
        return VirtualClock::counter_nanoseconds(ticks, counter_frequency);
    }

    struct ThreadCpuLedger {
        std::uint64_t installed_at;
        std::uint64_t refill_at;
        std::uint64_t period;
        std::uint64_t allowance;
        std::uint64_t charged { };
        bool held { };

        void refill(std::uint64_t now)
        {
            if (now < refill_at || allowance == 0)
                return;
            const auto periods = 1 + (now - refill_at) / period;
            charged = periods > charged / allowance ? 0 : charged - periods * allowance;
            refill_at = charged == 0 ? now + period : refill_at + periods * period;
        }
    };

    struct SupervisorCall {
        std::int32_t number;
        std::uint32_t immediate;
        std::uint64_t pc;
        std::uint32_t thread;
    };

    std::string_view access_name(MemoryPermission access)
    {
        switch (access) {
        case MemoryPermission::Read:
            return "read";
        case MemoryPermission::Write:
            return "write";
        case MemoryPermission::Execute:
            return "execute";
        case MemoryPermission::None:
            break;
        }
        return "unknown";
    }

    std::string_view exception_name(Cpu64Exception::Kind kind)
    {
        switch (kind) {
        case Cpu64Exception::Kind::UndefinedInstruction:
            return "undefined-instruction";
        case Cpu64Exception::Kind::UnpredictableInstruction:
            return "unpredictable-instruction";
        case Cpu64Exception::Kind::Breakpoint:
            return "breakpoint";
        case Cpu64Exception::Kind::UnsupportedInstruction:
            return "unsupported-instruction";
        }
        return "unknown";
    }

    std::string describe_cpu_error(XnuThreadId thread, const Arm64State& state,
        const Cpu64RunResult& result, const std::optional<SupervisorCall>& svc)
    {
        std::ostringstream diagnostic;
        diagnostic << "arm64 pid=" << thread.process
                   << " thread=" << thread.thread << ' ';
        if (const auto& fault = result.fault) {
            diagnostic << "memory fault pc=0x" << std::hex << state.pc
                       << " address=0x" << fault->address << std::dec
                       << " size=" << fault->size
                       << " access=" << access_name(fault->access);
        } else if (const auto& exception = result.exception) {
            diagnostic << exception_name(exception->kind) << " pc=0x"
                       << std::hex << exception->pc << std::dec;
        } else {
            diagnostic << "stalled pc=0x" << std::hex << state.pc << std::dec
                       << " halt=" << static_cast<std::uint32_t>(result.reason);
        }
        if (svc) {
            diagnostic << " last-syscall=" << svc->number
                       << " svc-thread=" << svc->thread << " svc=0x" << std::hex
                       << svc->immediate << " svc-pc=0x" << svc->pc;
        }
        return diagnostic.str();
    }

    Arm64State initial_state(const Arm64ProcessStart& start)
    {
        return { .sp = start.sp, .pc = start.pc };
    }

    struct Arm64Process {
        Arm64Process(XnuScheduler& scheduler, std::uint32_t pid,
            std::unique_ptr<AddressSpace64> address_space,
            const Arm64State& state, std::uint32_t execution_frequency,
            const std::shared_ptr<SharedA64CodeCache>& cache)
            : memory { std::move(address_space) }
            , cpu { *memory, counter_frequency, execution_frequency, cache }
            , threads { scheduler, pid, state }
        {
        }

        std::unique_ptr<AddressSpace64> memory;
        Cpu64 cpu;
        Arm64ThreadContexts threads;
        Arm64GlesBridge gles;
        std::uint64_t observed_wait_revision {};
        std::unique_ptr<UserlandHleRegistry64> public_api;
        std::set<std::pair<PublicStateReadSource, std::string_view>>
            public_read_sources;
        std::unique_ptr<Arm64DarwinKernel> kernel;
        std::optional<SupervisorCall> last_svc;
        std::optional<XnuThreadId> vfork_caller;
        std::uint64_t dyld_image_info { };
    };

    struct Arm64RunProgress {
        Arm64Process* active { };
        std::size_t processor { };
        std::uint64_t ticks { };
        std::optional<XnuThreadId> preferred { };
        std::optional<Arm64ShutdownRequest> shutdown { };
        std::vector<XnuScheduledSlice> continued_lanes {};
    };

    struct PendingTaskWakes {
        // The flag avoids locking for a slice that did not complete a receive.
        // Access to the target list still requires the Mach mutex.
        std::atomic_bool pending { false };
        std::vector<std::uint32_t> tasks;
        bool scan_all { };

        void note(std::uint32_t task)
        {
            if (!scan_all && std::ranges::find(tasks, task) == tasks.end()) {
                try {
                    tasks.push_back(task);
                } catch (const std::bad_alloc&) {
                    // The message is already delivered. Recover its wake by scanning.
                    scan_all = true;
                }
            }
            pending.store(true, std::memory_order_release);
        }

        bool take(std::vector<std::uint32_t>& result)
        {
            tasks.swap(result);
            pending.store(false, std::memory_order_relaxed);
            return std::exchange(scan_all, false);
        }
    };

    class Arm64Session {
    public:
        Arm64Session(const BootOptions& options,
            const DarwinConfiguration& configuration, DeviceModel device,
            std::shared_ptr<const LockdownPublicModel> public_model,
            DisplayPresenter* display_presenter, SessionHost& host, Output& output);
        void run();

    private:
        std::chrono::steady_clock::time_point execute_slice(const XnuScheduledSlice& slice,
            std::uint64_t origin, Arm64RunProgress& progress, std::chrono::steady_clock::time_point round_start);
        void fork(Arm64Process& parent, XnuThreadId caller, Arm64ForkKind kind);
        void release_vfork_caller(Arm64Process& child);
        void retire_exited_process(std::uint32_t pid, Arm64Process& process);
        std::uint32_t launch_image(Arm64Process& parent, XnuThreadId caller,
            const Arm64ProcessRequest& request);
        std::uint32_t spawn(Arm64Process& parent,
            const Arm64ProcessRequest& request,
            std::unique_ptr<AddressSpace64> memory,
            Arm64ProcessStart& mapped);
        [[nodiscard]] std::uint64_t counter_ticks() const;
        [[nodiscard]] std::uint64_t scheduler_ticks() const;
        void advance_device_time(std::uint64_t execution_deadline);
        void synchronize_realtime_scheduler(std::uint64_t now);
        bool service_next_idle_deadline();
        [[nodiscard]] bool has_pending_task_wakes() const;
        bool wake_threads(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now(),
            bool coalesce = false,
            std::optional<XnuThreadId> preferred = std::nullopt);
        void wake_process(std::uint32_t pid, Arm64Process& process,
            std::uint64_t timestamp, Arm64WakeMask mask);
        void wake_file_sync();
        bool poll_host_graphics(std::uint32_t pid, Arm64Process& process);
        void clear_cpu_limits(std::uint32_t pid);
        std::size_t resident_guest_pages() const;
        void update_vm_pressure_locked(std::uint64_t now);
        void configure_kernel(Arm64Process& process);
        void install_gles(Arm64Process& process, std::uint32_t slide);
        void install_public_api(Arm64Process& process, std::uint32_t slide);
        void register_host_io_wake();
        void present_frame();
        void deliver_input(const kernel_iokit::hid::Arm64Input& input);
        void press(SystemButton button);
        std::vector<LiveControlCommand> poll_input(std::chrono::steady_clock::time_point now);
        void control_command(const LiveControlCommand& command);
        bool wait_for_host_input(
            std::optional<std::uint64_t> guest_deadline = std::nullopt);

        const BootOptions& options_;
        DeviceModel device_;
        SessionHost& host_;
        Output& output_;
        std::shared_ptr<KernelSharedState> shared_;
        std::shared_ptr<const LockdownPublicModel> public_model_;
        std::optional<LockdownPublicFunctions64> public_functions_;
        MemoryRoutineFunctions64 memory_functions_ {};
        std::optional<CoreBluetoothTransport64> bluetooth_transport_;
        bool public_functions_probed_ { };
        std::optional<Arm64GlesBridge::Functions> gles_functions_;
        bool gles_profile_probed_ { };
        bool use_host_gles_ { };
        const std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
        std::optional<Arm64PerfWindow> perf_;
        std::uint64_t perf_shared_clears_ {};
        std::optional<DisplayFrame> pending_frame_;
        DisplayPresenter* display_presenter_;
        std::unique_ptr<FrameFilePresenter> frame_file_presenter_;
        std::unique_ptr<ControlChannel> control_;
        LiveTouchScheduler touch_scheduler_;
        LiveButtonScheduler button_scheduler_;
        bool control_quit_ { };
        const std::uint32_t execution_frequency_;
        XnuScheduler scheduler_ { execution_frequency_ /
                                       xnu::scheduler::default_preemption_rate,
            execution_frequency_ / xnu::scheduler::scheduler_ticks_per_second,
            device_.processor.topology.logical_cpu_count, execution_frequency_,
            arm64_minimum_user_base_priority };
        std::shared_ptr<SharedA64CodeCache> code_cache_ = std::make_shared<SharedA64CodeCache>();
        std::map<std::uint32_t, std::unique_ptr<Arm64Process>> processes_;
        std::array<Arm64Process*, 256> small_pids_ {};
        Arm64Process* lookup_process(std::uint32_t pid) const
        {
            if (pid < small_pids_.size())
                return small_pids_[pid];
            const auto it = processes_.find(pid);
            return it == processes_.end() ? nullptr : it->second.get();
        }
        void erase_process(std::uint32_t pid)
        {
            if (pid < small_pids_.size())
                small_pids_[pid] = nullptr;
            processes_.erase(pid);
        }
        Arm64FileSync file_sync_;
        std::map<XnuThreadId, ThreadCpuLedger> cpu_limits_;
        std::uint64_t vm_pressure_sample_at_ { };
        std::uint32_t next_pid_ { initial_pid + 1U };
        // Absolute CPU-rate time. Transfer it between CPU contexts to
        // preserve sub-counter-tick time in deterministic sessions.
        std::uint64_t execution_clock_ { VirtualClock::scale_ticks(
            VirtualClock::default_initial_time, nanoseconds_per_second,
            execution_frequency_, true) };
        std::uint64_t host_idle_fraction_ { };
        std::optional<std::chrono::steady_clock::time_point> next_wait_poll_;
        Arm64WaitIndex waits_;
        std::vector<Arm64ThreadWake> wake_buffer_;
        std::chrono::steady_clock::time_point next_wait_refresh_ {};
        std::chrono::steady_clock::time_point next_input_ {};
        std::chrono::steady_clock::time_point next_control_ {};
        std::chrono::steady_clock::time_point next_device_ {};
        std::uint64_t observed_gles_completion_ { };
        // Retain a task until its ticket completes, even if its thread exits.
        std::vector<std::uint32_t> gles_waiting_tasks_;
        std::chrono::steady_clock::time_point graphics_deadline_ { std::chrono::steady_clock::time_point::max() };
        std::shared_ptr<PendingTaskWakes> pending_task_wakes_;
        std::vector<std::uint32_t> targeted_tasks_;
        std::vector<Arm64WaitIndex::Wake> ready_tasks_;
        std::optional<RealtimePacer> realtime_pacer_;
    };

    Arm64Session::Arm64Session(const BootOptions& options,
        const DarwinConfiguration& configuration, DeviceModel device,
        std::shared_ptr<const LockdownPublicModel> public_model,
        DisplayPresenter* display_presenter, SessionHost& host, Output& output)
        : options_ { options }
        , device_ { std::move(device) }
        , host_ { host }
        , output_ { output }
        , shared_ { std::make_shared<KernelSharedState>(configuration.version,
              configuration.identity.operating_system_release,
              configuration.version_name) }
        , public_model_ { std::move(public_model) }
        , display_presenter_ { display_presenter }
        , execution_frequency_ { device_.processor.frequency_hz() }
    {
        scheduler_.synchronize_time(execution_clock_);
        shared_->darwin_kernel_identity = configuration.identity;
        shared_->sensors = host.sensors();
        if (!shared_->sensors)
            shared_->sensors = std::make_shared<SensorInput>();
        shared_->arm64_display =
            std::make_shared<Arm64DisplayResources>(device_.screen.panel);
        if (options.windowed || options.frame_output) {
            shared_->arm64_display->display().set_presenter(
                [this](
                    DisplayFrame frame) { pending_frame_ = std::move(frame); });
        }
        if (!options.ticks && (options.windowed || options.control_enabled)) {
            realtime_pacer_.emplace(shared_->clock.now(), options.time_dilation);
            shared_->clock.set_counter_source([pacer = *realtime_pacer_] {
                return pacer.allowed_device_monotonic_time();
            });
            next_wait_poll_.emplace();
            pending_task_wakes_ = std::make_shared<PendingTaskWakes>();
            const std::lock_guard lock { shared_->mach_mutex };
            shared_->task_wait_handler = [targets = pending_task_wakes_](std::uint32_t task) {
                targets->note(task);
            };
            shared_->mach_receive_waiters.set_completion_handler(shared_->task_wait_handler);
        }
        const auto host_wall_time =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        if (host_wall_time > 0)
            shared_->clock.set_wall_time(
                static_cast<std::uint64_t>(host_wall_time));
        shared_->task_runnable_handler = [this](
                                             std::uint32_t pid, bool runnable) {
            if (runnable)
                scheduler_.resume_process(pid);
            else
                scheduler_.suspend_process(pid);
        };
        auto memory = std::make_unique<AddressSpace64>();
        shared_->platform_trust_cache.emplace(
            PlatformTrustCache::from_kernel_file(options.rootfs.parent_path() /
                                                 "firmware" / "kernelcache.macho"));
        auto mapped = load_arm64_process(*memory, options, &*shared_->platform_trust_cache);
        initialize_arm64_commpage(*memory, device_);
        auto process = std::make_unique<Arm64Process>(
            scheduler_, initial_pid, std::move(memory), initial_state(mapped),
            execution_frequency_, code_cache_);
        process->kernel = std::make_unique<Arm64DarwinKernel>(*process->memory,
            output, options.rootfs, shared_, ProcessContext { }, device_, nullptr, options_.network);
        configure_kernel(*process);
        auto& record = shared_->processes.at(initial_pid);
        record.command =
            std::filesystem::path(options.binary).filename().string();
        record.executable_path = options.binary;
        process->dyld_image_info = mapped.dyld_image_info;
        publish_executable_metadata(*shared_, initial_pid, mapped);
        record.arguments = options.initial_arguments();
        record.has_executed = true;
        process->threads.activate(0, process->cpu);
        small_pids_[initial_pid] = processes_.emplace(initial_pid, std::move(process)).first->second.get();
        if (options.control_enabled) {
            control_ = host_.create_control(device_);
            if (!control_)
                throw std::runtime_error {
                    "host did not provide a control channel"
                };
            output_.marker("[control] ready; use help for commands");
        }

        const auto cores = std::to_string(scheduler_.processor_count());
        if (options.cores) {
            output_.line("[cpu] mode=stress/dev cores=" + cores +
                " profile-cores=" +
                std::to_string(options.device.processor.topology.logical_cpu_count) +
                " execution=serial warning=\"--cores overrides the device topology\"");
        } else {
            output_.line("[cpu] mode=faithful guest-cores=" + cores +
                " physical-cores=" +
                std::to_string(device_.processor.topology.physical_core_count) +
                " execution=serial");
        }
        std::ostringstream startup;
        startup << "[boot] architecture=arm64 product="
                << options.device.identity.product_type
                << " binary=" << options.binary << " pc=0x" << std::hex
                << mapped.pc << " sp=0x" << mapped.sp << " mh=0x"
                << mapped.main_header;
        output_.marker(startup.str());
    }

    void Arm64Session::install_gles(Arm64Process& process, std::uint32_t slide)
    {
        if (shared_->graphics_accelerator !=
            GraphicsAcceleratorKind::PowerVrG6430)
            return;
        if (!gles_profile_probed_) {
            gles_profile_probed_ = true;
            const auto cache = DyldSharedCache::parse(
                options_.rootfs /
                "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64");
            if (cache)
                gles_functions_ = Arm64GlesBridge::resolve(*cache, true);
            use_host_gles_ = options_.gles_backend != GlesBackend::Auto;
            if (gles_functions_ && gles_functions_->host) {
                if (!use_host_gles_) {
                    try {
                        use_host_gles_ = shared_gles_renderer()->hardware_accelerated();
                    } catch (const std::runtime_error& error) {
                        output_.marker(std::string { "[gles] auto probe: " } + error.what());
                    }
                }
                output_.marker(std::string { "[gles] ARM64 context path=" } +
                    (use_host_gles_ ? "host" : "guest") + " requested=" +
                    std::string { gles_backend_name(options_.gles_backend) });
            } else if (use_host_gles_) {
                output_.marker("[gles] ARM64 host context ABI unavailable");
            }
        }
        if (gles_functions_)
            process.gles.install(*process.memory, *gles_functions_, slide,
                use_host_gles_, &output_, &process.cpu);
    }

    void Arm64Session::install_public_api(
        Arm64Process& process, std::uint32_t slide)
    {
        if (process.public_api)
            return;
        if (!public_functions_probed_) {
            public_functions_probed_ = true;
            const auto cache = DyldSharedCache::parse(
                options_.rootfs /
                "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64");
            if (cache) {
                memory_functions_ = resolve_memory_routines64(*cache);
                bluetooth_transport_ =
                    resolve_core_bluetooth64(*cache, shared_->darwin_version);
                // Preserve mode leaves all Lockdown queries in firmware.
                if (public_model_)
                    public_functions_ = resolve_lockdown_public_functions64(*cache);
            }
        }
        auto registry = std::make_unique<UserlandHleRegistry64>(
            *process.memory, process.cpu, process.kernel->pid());
        register_memory_routines64(*registry, *process.memory, memory_functions_, slide);
        if (bluetooth_transport_)
            register_bluetooth_manager_hle64(
                *registry, *bluetooth_transport_, slide);
        if (public_functions_)
            register_lockdown_hle64(*registry, public_model_, *public_functions_,
                slide,
                [this](const UserlandHleCall64& call, PublicStateReadSource source,
                    std::string_view property) {
                    const auto current = processes_.find(call.process_id());
                    if (current == processes_.end() ||
                        !current->second->public_read_sources
                            .emplace(source, property)
                            .second)
                        return;
                    output_.line(
                        "[device-state] public-read-source=" +
                        std::string {
                            source == PublicStateReadSource::ConfiguredModel
                                ? "simulated"
                                : "stock-path" } +
                        " abi=arm64 pid=" + std::to_string(call.process_id()) +
                        " property=" + std::string { property });
                });
        if (registry->size() != 0)
            process.public_api = std::move(registry);
    }

    bool Arm64Session::has_pending_task_wakes() const
    {
        return pending_task_wakes_ &&
            pending_task_wakes_->pending.load(std::memory_order_acquire);
    }

    bool Arm64Session::wake_threads(std::chrono::steady_clock::time_point now, bool coalesce,
        std::optional<XnuThreadId> preferred)
    {
        // The scheduler timestamp can precede advance_device_time(). Start
        // profiling here so that work stays in the caller's phase.
        const Arm64Timer poll { Arm64Phase::Poll };
        const auto device_now = realtime_pacer_
            ? shared_->clock.observe_counter(realtime_pacer_->device_time_at(now))
            : shared_->clock.now();
        const auto scheduler_now = realtime_pacer_
            ? VirtualClock::scale_ticks(device_now, nanoseconds_per_second, execution_frequency_)
            : execution_clock_;
        if (realtime_pacer_)
            synchronize_realtime_scheduler(scheduler_now);
        for (auto& [thread, ledger] : cpu_limits_) {
            ledger.refill(scheduler_now);
            const bool exhausted = ledger.charged >= ledger.allowance;
            if (exhausted && !ledger.held)
                ledger.held = scheduler_.suspend_thread(thread, XnuThreadSuspension::CpuLimit);
            else if (!exhausted && ledger.held) {
                scheduler_.resume_thread(thread, XnuThreadSuspension::CpuLimit);
                ledger.held = false;
            }
        }
        if (file_sync_.pending())
            wake_file_sync();
        const bool periodic = !next_wait_poll_ || now >= *next_wait_poll_;
        const auto timestamp = realtime_pacer_
            ? VirtualClock::scale_ticks(device_now, nanoseconds_per_second, counter_frequency)
            : counter_ticks();
        const auto earliest = waits_.deadlines.next_deadline();
        const bool due = earliest && timestamp >= *earliest;
        if (gles_waiting_tasks_.empty()) {
            graphics_deadline_ = std::chrono::steady_clock::time_point::max();
        } else {
            const auto epoch = gles_completion_generation();
            if (periodic || epoch != observed_gles_completion_ || now >= graphics_deadline_) {
                graphics_deadline_ = std::chrono::steady_clock::time_point::max();
                observed_gles_completion_ = epoch;
                std::erase_if(gles_waiting_tasks_, [&](std::uint32_t pid) {
                    auto* process = lookup_process(pid);
                    return !process || !poll_host_graphics(pid, *process);
                });
            }
        }
        const bool deliver = !realtime_pacer_ || now >= next_device_ || !coalesce;
        // Publish socket events before the readiness snapshot, outside the IPC lock.
        if (deliver)
            kernel_network::deliver_due_arm64_wifi_scan(*shared_, device_now);
        std::unique_lock lock { shared_->mach_mutex, std::defer_lock };
        if (deliver) {
            lock.lock();
            mach_timer::deliver_due_locked(
                *shared_, device_now, output_);
            deliver_due_clock_alarms_locked(*shared_, device_now);
            kernel_iokit::display::deliver_due_vsync_locked(*shared_, device_now);
            kernel_iokit::display::deliver_due_arm64_swap_waits_locked(
                *shared_, device_now);
            kernel_iokit::hid::deliver_arm64_ambient_light_locked(
                *shared_, timestamp,
                [&](std::uint32_t pid) -> AddressSpace64* {
                    auto* process = lookup_process(pid);
                    return process ? process->memory.get() : nullptr;
                });
            update_vm_pressure_locked(scheduler_now);
            if (realtime_pacer_) {
                next_device_ = now + fallback_poll_interval;
                const auto consider = [&](std::optional<std::uint64_t> deadline) {
                    if (deadline)
                        next_device_ = std::min(next_device_,
                            realtime_pacer_->host_deadline_for(*deadline));
                };
                consider(shared_->mach_timer_deadlines.next_deadline());
                consider(next_clock_alarm_deadline_locked(*shared_));
                if (!shared_->iokit_display_vsync_deadlines.empty())
                    consider(shared_->iokit_display_vsync_deadlines.begin()->first);
                consider(kernel_iokit::display::next_arm64_swap_wait_deadline_locked(*shared_));
                consider(shared_->ambient_light_input.next_deadline());
            }
        }
        // Recovery must include direct-only and unindexed waits. A sweep of
        // sources alone cannot repair a missing registration.
        bool scan_all = !realtime_pacer_ || now >= next_wait_refresh_;
        ready_tasks_.clear();
        const bool targeted = has_pending_task_wakes();
        const bool snapshot_due = realtime_pacer_ && (scan_all || periodic || deliver ||
            shared_->mach_queue_generation_snapshot() != waits_.observed.mach);
        if (targeted || snapshot_due) {
            if (!lock.owns_lock())
                lock.lock();
            if (targeted) {
                targeted_tasks_.clear();
                scan_all |= pending_task_wakes_->take(targeted_tasks_);
                if (!scan_all) {
                    for (const auto pid : targeted_tasks_)
                        ready_tasks_.push_back({ pid, Arm64WakeMask::All });
                }
            }
            // A handoff and the queue mutation that caused it can use one
            // lock acquisition. Snapshot before any task can publish again.
            const Arm64WaitIndex::Snapshot snapshot {
                shared_->guest_io_event_generation_snapshot(),
                shared_->mach_queue_generation_snapshot(),
                shared_->kevent_notifications ? shared_->kevent_notifications->generation() : 0,
                shared_->guest_file_generation_registry->mutation_generation()
            };
            if (scan_all) {
                waits_.observed = snapshot;
                waits_.registered.clear();
            } else if (snapshot_due || snapshot.mach != waits_.observed.mach) {
                waits_.collect(snapshot, shared_->mach_queue_generation, periodic, ready_tasks_);
            } else {
                waits_.collect_registered(ready_tasks_);
            }
        } else if (!waits_.registered.empty()) {
            // New guest waits need a first probe even between snapshots.
            // Draining the session-owned list requires no IPC lock.
            waits_.collect_registered(ready_tasks_);
        }
        if (lock.owns_lock())
            lock.unlock();
        if (scan_all) {
            next_wait_refresh_ = now + std::chrono::milliseconds { 64 };
            for (auto& [pid, process] : processes_)
                wake_process(pid, *process, timestamp, Arm64WakeMask::All);
        } else if (due || preferred || !ready_tasks_.empty()) {
            if (due) {
                waits_.deadlines.for_each_due(timestamp, [&](auto pid) {
                    ready_tasks_.push_back({ pid, Arm64WakeMask::Deadline });
                });
            }
            if (preferred)
                ready_tasks_.push_back({ preferred->process, Arm64WakeMask::All });
            // Preserve PID order and fold all reasons before any callback.
            if (ready_tasks_.size() == 2) {
                if (ready_tasks_[1].pid < ready_tasks_[0].pid)
                    std::swap(ready_tasks_[0], ready_tasks_[1]);
            } else if (ready_tasks_.size() > 2) {
                std::ranges::sort(ready_tasks_, {}, &Arm64WaitIndex::Wake::pid);
            }
            for (std::size_t i = 0; i < ready_tasks_.size();) {
                auto [task, mask] = ready_tasks_[i++];
                while (i < ready_tasks_.size() && ready_tasks_[i].pid == task)
                    mask = mask | ready_tasks_[i++].mask;
                if (auto* process = lookup_process(task))
                    wake_process(task, *process, timestamp, mask);
            }
        }
        // A slice or a probe can install the first host wait while a slower
        // poll is armed. Shorten that deadline without sliding it forward.
        if (next_wait_poll_) {
            if (periodic)
                *next_wait_poll_ = now + fallback_poll_interval;
            if (waits_.host_count || !gles_waiting_tasks_.empty())
                *next_wait_poll_ = std::min(*next_wait_poll_, now + host_poll_interval);
        }
        return scan_all || !ready_tasks_.empty() || deliver;
    }

    bool Arm64Session::poll_host_graphics(std::uint32_t pid, Arm64Process& process)
    {
        for (const auto slot : process.gles.complete_host_calls())
            static_cast<void>(scheduler_.make_runnable({ pid, slot }));
        graphics_deadline_ = std::min(graphics_deadline_, process.gles.host_wait_deadline());
        return process.gles.has_pending_host_call() || process.gles.has_pipelined_work();
    }

    void Arm64Session::wake_file_sync()
    {
        while (const auto wake = file_sync_.take_completion()) {
            const XnuThreadId thread { wake->pid, wake->slot };
            const auto scheduled = scheduler_.dispatch_info(thread);
            if (!scheduled || scheduled->state != XnuThreadState::Waiting)
                continue;
            auto& process = *lookup_process(wake->pid);
            process.threads.complete_wait(wake->slot, process.cpu,
                wake->error, wake->error != 0U);
            static_cast<void>(scheduler_.wake_thread(thread));
        }
    }

    void Arm64Session::wake_process(std::uint32_t pid, Arm64Process& process,
        std::uint64_t timestamp, Arm64WakeMask mask)
    {
        const Arm64PollSample sample { &Arm64PerfStats::waiter_collection };
        if (!realtime_pacer_ && (process.gles.has_pending_host_call() || process.gles.has_pipelined_work()) &&
            !poll_host_graphics(pid, process))
            std::erase(gles_waiting_tasks_, pid);
        process.kernel->collect_ready_threads(timestamp, mask, wake_buffer_);
        for (const auto& wake : wake_buffer_) {
            const XnuThreadId thread { pid, wake.slot };
            if (!scheduler_.contains(thread))
                continue;
            process.threads.complete_wait(
                wake.slot, process.cpu, wake.x0, wake.carry);
            static_cast<void>(scheduler_.wake_thread(thread));
        }
        while (const auto start = process.kernel->take_workqueue_start(scheduler_)) {
            if (start->reuse)
                process.threads.restart(*start, process.cpu);
            else
                process.threads.add(*start);
        }
        if (realtime_pacer_) {
            waits_.update(pid, process.kernel->wait_sources(),
                process.kernel->next_thread_deadline(), Arm64WaitIndex::Update::AfterProbe);
            process.observed_wait_revision = process.kernel->wait_summary_revision();
        }
    }

    void Arm64Session::clear_cpu_limits(std::uint32_t pid)
    {
        std::erase_if(cpu_limits_, [pid](const auto& entry) {
            return entry.first.process == pid;
        });
    }

    std::size_t Arm64Session::resident_guest_pages() const
    {
        std::vector<const AddressSpace64*> spaces;
        spaces.reserve(processes_.size());
        for (const auto& [pid, process] : processes_)
            spaces.push_back(process->memory.get());
        return AddressSpace64::resident_page_count(spaces);
    }

    void Arm64Session::update_vm_pressure_locked(std::uint64_t now)
    {
        if (now < vm_pressure_sample_at_)
            return;
        vm_pressure_sample_at_ = now + execution_frequency_;
        const auto& notes = shared_->kevent_notifications;
        if (!notes || !notes->has_vm_pressure_watches())
            return;
        const auto total_pages = shared_->device_ram_bytes / AddressSpace64::page_size;
        auto resident_pages = GuestPageBacking::live_count();
        // Below the pressure threshold, even the upper bound guarantees
        // recovery. Only a possible pressure episode needs the exact count.
        if (notes->under_vm_pressure(total_pages, resident_pages))
            resident_pages = resident_guest_pages();
        notes->update_vm_pressure(total_pages, resident_pages,
            [this](std::uint32_t pid) -> std::size_t {
                const auto task = processes_.find(pid);
                const auto record = shared_->processes.find(pid);
                if (task == processes_.end() || record == shared_->processes.end() ||
                    record->second.exited || record->second.pid_suspended ||
                    record->second.signal_stopped)
                    return 0;
                return task->second->memory->resident_page_count();
            });
    }

    void Arm64Session::configure_kernel(Arm64Process& process)
    {
        if (realtime_pacer_)
            process.cpu.set_counter_source([this] { return counter_ticks(); });
        auto& kernel = *process.kernel;
        kernel.attach_scheduler(scheduler_);
        kernel.set_thread_state_query([&process](std::uint32_t slot) {
            return process.threads.saved_state(slot);
        });
        kernel.set_diagnostic_task_query([this](std::uint32_t pid,
                                             std::uint32_t slot)
            -> std::optional<Arm64DarwinKernel::DiagnosticTask> {
            const auto entry = processes_.find(pid);
            if (entry == processes_.end())
                return std::nullopt;
            const auto& task = *entry->second;
            return Arm64DarwinKernel::DiagnosticTask {
                task.threads.saved_state(slot), task.dyld_image_info };
        });
        kernel.set_thread_cpu_limit_handler(
            [this, &process](std::uint32_t slot, std::uint32_t percent,
                std::uint32_t interval_ns) {
                const XnuThreadId thread { process.kernel->pid(), slot };
                if (!scheduler_.contains(thread))
                    return false;
                const auto period = VirtualClock::scale_ticks(interval_ns,
                    nanoseconds_per_second, execution_frequency_, true);
                const auto allowance_ns = static_cast<std::uint64_t>(interval_ns) *
                    percent / 100U;
                const auto allowance = VirtualClock::scale_ticks(
                    allowance_ns, nanoseconds_per_second, execution_frequency_);
                try {
                    cpu_limits_.insert_or_assign(thread, ThreadCpuLedger {
                        execution_clock_, scheduler_ticks() + period,
                        period, allowance });
                } catch (const std::bad_alloc&) {
                    return false;
                }
                return true;
            });
        kernel.set_resident_guest_pages_query([this] { return resident_guest_pages(); });
        kernel.set_scheduler_runnable_query([this, &process] {
            const auto slot = process.threads.active_slot();
            return slot && scheduler_.should_yield({ process.kernel->pid(), *slot });
        });
        kernel.set_thread_signal_query([this](XnuThreadId thread) {
            const auto target = processes_.find(thread.process);
            return target != processes_.end() &&
                   target->second->kernel->accepts_thread_signal(thread.thread);
        });
        kernel.set_task_priority_handler(
            [this](std::uint32_t pid, std::int32_t priority) {
                const auto target = processes_.find(pid);
                if (target != processes_.end())
                    target->second->threads.set_task_priority(priority);
            });
        process.threads.set_task_priority(kernel.task_base_priority());
        scheduler_.set_task_background(kernel.pid(), kernel.task_backgrounded());
    }

    void Arm64Session::register_host_io_wake()
    {
        const auto wake_frontend = [display = display_presenter_, control = control_.get()] {
            if (display)
                display->wake_event_wait();
            if (control)
                control->wake_event_wait();
        };
        // Initialize the shared publication before exposing it to the socket
        // worker, even if this session has never submitted a file operation.
        file_sync_.set_wake(wake_frontend);
        if (uses_host_sockets(options_.network)) {
            HostSocketEvents::instance().set_wake(
                [wake_frontend, files = &file_sync_, interactive = !options_.ticks] {
                    if (interactive)
                        files->notify_host_activity();
                    wake_frontend();
                });
        }
    }

    void Arm64Session::present_frame()
    {
        if (!pending_frame_)
            return;
        next_input_ = {};
        const Arm64Timer present { Arm64Phase::Present };
        const bool refresh = pending_frame_->panel_refresh;
        if (options_.frame_output) {
            if (!frame_file_presenter_)
                frame_file_presenter_ = std::make_unique<FrameFilePresenter>(
                    *options_.frame_output);
            frame_file_presenter_->present(*pending_frame_);
        }
        if (display_presenter_)
            display_presenter_->present(std::move(*pending_frame_));
        pending_frame_.reset();
        if (perf_ && !refresh)
            perf_->frame();
    }

    void Arm64Session::deliver_input(const kernel_iokit::hid::Arm64Input& input)
    {
        bool queued = false;
        const auto timestamp = counter_ticks();
        for (auto& [pid, process] : processes_) {
            queued = kernel_iokit::hid::enqueue_arm64_input(
                         *process->memory, *shared_, pid, input, timestamp) ||
                     queued;
        }
        output_.marker(queued
                           ? "[input] queued to ARM64 HID"
                           : "[input] no ARM64 HID queue accepted the event");
        if (queued)
            wake_threads();
    }

    void Arm64Session::press(SystemButton button)
    {
        deliver_input(SystemButtonInput { button, SystemButtonPhase::Down });
        deliver_input(SystemButtonInput { button, SystemButtonPhase::Up });
    }

    void Arm64Session::control_command(const LiveControlCommand& command)
    {
        switch (command.kind) {
        case LiveControlCommandKind::InstallApplication:
            if (command.installation)
                command.installation->result.set_value(
                    ApplicationInstallStatus::Unsupported);
            break;
        case LiveControlCommandKind::Touch:
            deliver_input(command.touch);
            break;
        case LiveControlCommandKind::Gesture:
            if (command.wake_display)
                press(SystemButton::Home);
            touch_scheduler_.schedule(command.gesture);
            for (const auto& touch : touch_scheduler_.poll())
                deliver_input(touch);
            break;
        case LiveControlCommandKind::Button:
            deliver_input(command.system_button);
            break;
        case LiveControlCommandKind::ButtonHold:
            deliver_input(SystemButtonInput {
                command.system_button.button, SystemButtonPhase::Down });
            button_scheduler_.schedule(
                command.system_button, command.button_hold);
            break;
        case LiveControlCommandKind::ButtonClicks:
            button_scheduler_.schedule_clicks(
                command.system_button.button, command.button_click_count);
            break;
        case LiveControlCommandKind::UnlockHome:
            press(SystemButton::Home);
            button_scheduler_.schedule_press(
                SystemButton::Home, command.button_delay, command.button_hold);
            break;
        case LiveControlCommandKind::Home:
            press(SystemButton::Home);
            break;
        case LiveControlCommandKind::Lock:
            press(SystemButton::Lock);
            break;
        case LiveControlCommandKind::VolumeUp:
            press(SystemButton::VolumeUp);
            break;
        case LiveControlCommandKind::VolumeDown:
            press(SystemButton::VolumeDown);
            break;
        case LiveControlCommandKind::Snapshot:
            if (shared_->arm64_display->display().presented_frames() == 0) {
                output_.marker("[control] no guest frame to capture");
            } else {
                FrameFilePresenter { command.path }.present(
                    shared_->arm64_display->display().snapshot());
                output_.marker("[control] snapshot=" + command.path.string());
            }
            break;
        case LiveControlCommandKind::Status: {
            const auto frames = shared_->arm64_display->display().presented_frames();
            const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - started_;
            const auto shared = code_cache_->stats();
            std::ostringstream status;
            status << "[control] arm64 processes=" << processes_.size() << " frames=" << frames
                   << " shared_hits=" << shared.hits << " shared_misses=" << shared.misses
                   << " shared_domains=" << shared.domains_registered
                   << " shared_mib=" << std::fixed << std::setprecision(2)
                   << static_cast<double>(shared.bytes_emitted) / (1024 * 1024)
                   << " shared_clears=" << shared.clears
                   << " presented_frames=" << frames << " elapsed_s=" << std::fixed
                   << std::setprecision(3) << elapsed.count() << " perf_active=" << perf_.has_value();
            output_.marker(status.str());
            break;
        }
        case LiveControlCommandKind::PerfBegin:
            if (perf_) {
                output_.marker("[control] error: perf window already active");
            } else {
                perf_.emplace(command.message);
                perf_shared_clears_ = code_cache_->stats().clears;
                if (!options_.windowed && !options_.frame_output)
                    shared_->arm64_display->display().set_headless_observer([this] { perf_->frame(); });
                output_.marker("[control] perf-begin label=" + command.message);
            }
            break;
        case LiveControlCommandKind::PerfEnd:
            if (!perf_) {
                output_.marker("[control] error: no active perf window");
            } else {
                if (!options_.windowed && !options_.frame_output)
                    shared_->arm64_display->display().set_headless_observer({});
                arm64_perf_detail->shared_clears = code_cache_->stats().clears - perf_shared_clears_;
                const auto report = perf_->finish();
                perf_.reset();
                output_.marker(report);
            }
            break;
        case LiveControlCommandKind::Sensor:
            sensor_control(*shared_->sensors, command.message, output_);
            break;
        case LiveControlCommandKind::Help:
            output_.marker(
                "[control] touch, tap, drag/swipe x1 y1 x2 y2 [duration-ms] [steps], button, home, lock, "
                "volume-up, volume-down, unlock, sensor ambient LUX, "
                "snapshot, status, perf-begin [label], perf-end, quit");
            break;
        case LiveControlCommandKind::Quit:
            control_quit_ = true;
            break;
        case LiveControlCommandKind::Error:
            output_.marker("[control] " + command.message);
            break;
        default:
            output_.marker("[control] command unavailable in ARM64 session");
            break;
        }
    }

    std::vector<LiveControlCommand> Arm64Session::poll_input(std::chrono::steady_clock::time_point now)
    {
        bool control_only = false;
        if (realtime_pacer_) {
            const bool busy = scheduler_.runnable_count() != 0 ||
                scheduler_.host_await_count() != 0;
            const bool pending_present = display_presenter_ && display_presenter_->has_pending_presentation();
            control_only = busy && !pending_present && now < next_input_ &&
                touch_scheduler_.next_deadline().value_or(next_input_) > now &&
                button_scheduler_.next_deadline().value_or(next_input_) > now;
            // stdin is a polled descriptor. Keep its original cadence even
            // when the SDL event pump can sleep through this iteration.
            if (control_only && now < next_control_)
                return {};
            next_control_ = control_ && !control_->closed()
                ? now + control_interval : std::chrono::steady_clock::time_point::max();
            if (!control_only)
                next_input_ = now + (busy ? busy_input_interval : control_interval);
        }
        const Arm64Timer poll { Arm64Phase::Poll };
        const Arm64PollSample sample { &Arm64PerfStats::input_poll };
        if (control_only)
            return control_->poll();
        if (display_presenter_ && !display_presenter_->poll_events()) {
            control_quit_ = true;
            return {};
        }
        if (display_presenter_) {
            for (const auto& touch : display_presenter_->take_touch_events())
                deliver_input(touch);
            for (const auto& button : display_presenter_->take_button_events())
                deliver_input(button);
        }
        for (const auto& touch : touch_scheduler_.poll())
            deliver_input(touch);
        for (const auto& button : button_scheduler_.poll())
            deliver_input(button);
        return control_ ? control_->poll() : std::vector<LiveControlCommand> {};
    }

    bool Arm64Session::wait_for_host_input(
        std::optional<std::uint64_t> guest_deadline)
    {
        // The main-thread event pump moves one queued frame per poll. Keep
        // draining the mailbox before blocking for a new event or deadline.
        if (display_presenter_ && display_presenter_->has_pending_presentation())
            return true;

        const bool control_open = control_ && !control_->closed();
        const auto graphics_epoch = gles_completion_generation();
        const bool graphics_wait = scheduler_.host_await_count() != 0;
        const auto file_epoch = file_sync_.generation();
        const auto now = std::chrono::steady_clock::now();
        const bool socket_wait = !options_.ticks && !control_open && !display_presenter_ &&
            uses_host_sockets(options_.network);
        // Sample the generation before probing so arrivals on either side
        // of the readiness scan cannot be lost before the headless wait.
        const bool probe = graphics_wait || file_sync_.pending() || socket_wait;
        if (probe) {
            if (socket_wait && next_wait_poll_)
                *next_wait_poll_ = now;
            wake_threads(now);
            if (scheduler_.runnable_count() || has_pending_task_wakes())
                return true;
        }
        const auto wait_start = probe ? std::chrono::steady_clock::now() : now;
        const bool file_wait = file_sync_.pending();
        if (!guest_deadline && !control_open && !display_presenter_ &&
            touch_scheduler_.empty() && button_scheduler_.empty() &&
            !graphics_wait && !file_wait &&
            !std::ranges::any_of(processes_, [](const auto& entry) {
                return entry.second->kernel->has_pending_host_socket_io();
            }))
            return false;
        auto deadline = std::min(graphics_deadline_, now + std::chrono::milliseconds { 16 });
        if (realtime_pacer_) {
            if (graphics_wait)
                deadline = std::min({ deadline, next_input_, next_control_ });
            deadline = std::min(deadline, next_wait_refresh_);
            if (waits_.host_count)
                deadline = std::min(deadline, *next_wait_poll_);
        }
        if (const auto touch = touch_scheduler_.next_deadline())
            deadline = std::min(deadline, *touch);
        if (const auto button = button_scheduler_.next_deadline())
            deadline = std::min(deadline, *button);
        auto duration =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::max(
                deadline - wait_start, std::chrono::steady_clock::duration::zero()));
        if (realtime_pacer_ && guest_deadline) {
            const auto device_deadline = VirtualClock::scale_ticks(
                *guest_deadline, execution_frequency_, nanoseconds_per_second,
                true);
            duration = std::min(duration,
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::max(
                    realtime_pacer_->host_deadline_for(device_deadline) - wait_start,
                    std::chrono::steady_clock::duration::zero())));
        }
        if (arm64_perf) {
            arm64_perf->graphics_waits += graphics_wait;
            arm64_perf->file_waits += file_wait;
        }
        {
            const Arm64Timer idle { Arm64Phase::Idle };
            if (control_open || display_presenter_) {
                // Active slices observe the completion generation directly. Arm
                // the frontend wake only while its host wait can block the core.
                if (control_open) {
                    set_gles_completion_wake([control = control_.get()] {
                        control->wake_event_wait();
                    });
                } else {
                    set_gles_completion_wake([display = display_presenter_] {
                        display->wake_event_wait();
                    });
                }
                // Registration shares the publisher's mutex. A completion before
                // registration changes the generation, and a later one wakes the
                // selected frontend through its event queue or pipe.
                if (gles_completion_generation() == graphics_epoch &&
                    (!file_wait || file_sync_.generation() == file_epoch)) {
                    if (control_open)
                        control_->wait_for(duration);
                    else if (!display_presenter_->wait_for_event(duration))
                        control_quit_ = true;
                }
                set_gles_completion_wake({ });
            } else if (file_wait || socket_wait) {
                if (graphics_wait) {
                    set_gles_completion_wake([files = &file_sync_] {
                        files->notify_host_activity();
                    });
                }
                if (!graphics_wait || gles_completion_generation() == graphics_epoch)
                    file_sync_.wait(file_epoch, duration);
                if (graphics_wait)
                    set_gles_completion_wake({ });
            } else if (graphics_wait) {
                wait_gles_host_activity(graphics_epoch, duration);
            } else {
                file_sync_.wait(file_epoch, duration);
            }
        }
        const auto now_after_wait = std::chrono::steady_clock::now();
        if (socket_wait && next_wait_poll_ && file_sync_.generation() != file_epoch)
            *next_wait_poll_ = now_after_wait;
        if (!realtime_pacer_) {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now_after_wait - wait_start)
                    .count();
            const auto numerator = static_cast<__uint128_t>(elapsed) *
                execution_frequency_ + host_idle_fraction_;
            host_idle_fraction_ =
                static_cast<std::uint64_t>(numerator % nanoseconds_per_second);
            const auto ticks = numerator / nanoseconds_per_second;
            advance_device_time(execution_clock_ + static_cast<std::uint64_t>(
                std::min<__uint128_t>(ticks, UINT64_MAX - execution_clock_)));
        }
        wake_threads(now_after_wait);
        return true;
    }

    std::uint64_t Arm64Session::counter_ticks() const
    {
        if (realtime_pacer_) {
            return VirtualClock::scale_ticks(shared_->clock.now(),
                nanoseconds_per_second, counter_frequency);
        }
        return VirtualClock::scale_ticks(
            execution_clock_, execution_frequency_, counter_frequency);
    }

    std::uint64_t Arm64Session::scheduler_ticks() const
    {
        if (realtime_pacer_) {
            return VirtualClock::scale_ticks(shared_->clock.now(),
                nanoseconds_per_second, execution_frequency_);
        }
        return execution_clock_;
    }

    void Arm64Session::advance_device_time(std::uint64_t execution_deadline)
    {
        execution_clock_ = execution_deadline;
        scheduler_.synchronize_time(execution_clock_);
        shared_->clock.advance_to(counter_nanoseconds(counter_ticks()));
    }

    void Arm64Session::synchronize_realtime_scheduler(std::uint64_t now)
    {
        scheduler_.synchronize_time(now);
        scheduler_.set_realtime_clock_ticks(now);
    }

    bool Arm64Session::service_next_idle_deadline()
    {
        // Input and other producers can make a waiter ready between slices.
        // Deliver that work at the current time before considering a jump.
        wake_threads();
        // Finishing a blocked send can select a receive for a process the
        // sweep already visited. Service it on the next loop before sleeping.
        if (scheduler_.runnable_count() != 0 || has_pending_task_wakes())
            return true;

        std::optional<std::uint64_t> earliest_counter;
        const auto consider_counter = [&](std::uint64_t deadline) {
            if (!earliest_counter || deadline < *earliest_counter)
                earliest_counter = deadline;
        };
        {
            std::lock_guard lock { shared_->mach_mutex };
            const auto consider = [&](std::optional<std::uint64_t> time) {
                if (time)
                    consider_counter(VirtualClock::scale_ticks(*time,
                        nanoseconds_per_second, counter_frequency, true));
            };
            consider(shared_->mach_timer_deadlines.next_deadline());
            consider(next_clock_alarm_deadline_locked(*shared_));
            consider(kernel_iokit::display::next_vsync_receiver_deadline_locked(
                *shared_));
            consider(kernel_iokit::display::next_arm64_swap_wait_deadline_locked(
                *shared_));
            consider(shared_->ambient_light_input.next_deadline());
        }
        if (const auto scan = kernel_network::next_arm64_wifi_scan_deadline(*shared_))
            consider_counter(VirtualClock::scale_ticks(
                *scan, nanoseconds_per_second, counter_frequency, true));
        if (realtime_pacer_) {
            if (const auto deadline = waits_.deadlines.next_deadline())
                consider_counter(*deadline);
        } else {
            for (const auto& [pid, process] : processes_) {
                if (const auto deadline = process->kernel->next_thread_deadline())
                    consider_counter(*deadline);
            }
        }
        std::optional<std::uint64_t> earliest;
        if (earliest_counter)
            earliest = VirtualClock::scale_ticks(*earliest_counter,
                counter_frequency, execution_frequency_, true);
        for (const auto& [thread, ledger] : cpu_limits_) {
            if (ledger.held && ledger.allowance != 0 &&
                (!earliest || ledger.refill_at < *earliest))
                earliest = ledger.refill_at;
        }
        if (!earliest)
            return false;
        if (realtime_pacer_)
            return wait_for_host_input(earliest);
        if (*earliest <= execution_clock_)
            return false;
        // The deadline sets a new absolute epoch for host idle fractions.
        host_idle_fraction_ = 0;
        advance_device_time(*earliest);
        wake_threads();
        return true;
    }

    std::uint32_t Arm64Session::spawn(Arm64Process& parent,
        const Arm64ProcessRequest& request,
        std::unique_ptr<AddressSpace64> memory, Arm64ProcessStart& mapped)
    {
        if (next_pid_ <= initial_pid)
            return darwin::error::would_block;
        const auto pid = next_pid_++;
        const auto discard = [&](std::uint32_t error) {
            scheduler_.remove_process(pid);
            erase_process(pid);
            return error;
        };

        try {
            const auto entry = processes_.try_emplace(pid).first;
            entry->second = std::make_unique<Arm64Process>(
                scheduler_, pid, std::move(memory), initial_state(mapped),
                execution_frequency_, code_cache_);
            if (pid < small_pids_.size())
                small_pids_[pid] = entry->second.get();
            if (request.start_suspended)
                scheduler_.suspend_process(pid);
            auto& child = *entry->second;
            auto inherited =
                parent.kernel->spawn_process(*child.memory, pid, request);
            if (inherited.error != 0)
                return discard(inherited.error);
            child.kernel = std::move(inherited.kernel);
            child.dyld_image_info = mapped.dyld_image_info;
            publish_executable_metadata(*shared_, pid, mapped);
            configure_kernel(child);
        } catch (const std::bad_alloc&) {
            return discard(darwin::error::no_memory);
        }
        if (request.pid_address != 0)
            static_cast<void>(parent.memory->write32(request.pid_address, pid));
        output_.marker("[process] arm64 spawn pid=" + std::to_string(pid) +
                       " parent=" + std::to_string(parent.kernel->pid()) +
                       " binary=" + request.image.path);
        return 0;
    }

    void Arm64Session::fork(
        Arm64Process& parent, XnuThreadId caller, Arm64ForkKind kind)
    {
        const auto vfork = kind == Arm64ForkKind::Vfork;
        const auto fail = [&](std::uint32_t error) {
            parent.kernel->complete_fork(parent.cpu, 0, error);
            if (vfork)
                scheduler_.wake_thread(caller);
        };
        if (vfork && parent.vfork_caller) {
            fail(darwin::error::invalid_argument);
            return;
        }
        if (next_pid_ <= initial_pid) {
            fail(darwin::error::would_block);
            return;
        }
        const auto pid = next_pid_++;
        const auto discard = [&](std::uint32_t error) {
            scheduler_.remove_process(pid);
            erase_process(pid);
            fail(error);
        };
        auto state = parent.cpu.state();
        // Darwin's libsystem wrapper uses x1 to distinguish the child and
        // rewrites its raw PID result to the POSIX fork() return value zero.
        state.x[0] = pid;
        state.x[1] = 1;
        state.pstate &= ~carry_flag;
        try {
            auto memory = vfork ? parent.memory->borrow_for_vfork()
                                : parent.memory->clone();
            const auto entry = processes_.try_emplace(pid).first;
            entry->second = std::make_unique<Arm64Process>(
                scheduler_, pid, std::move(memory), state, execution_frequency_, code_cache_);
            if (pid < small_pids_.size())
                small_pids_[pid] = entry->second.get();
            auto& child = *entry->second;
            auto inherited = parent.kernel->fork_process(*child.memory, pid, kind);
            if (inherited.error != 0) {
                discard(inherited.error);
                return;
            }
            child.kernel = std::move(inherited.kernel);
            child.dyld_image_info = parent.dyld_image_info;
            child.gles = parent.gles;
            child.gles.inherit_call(caller.thread, &child.cpu, vfork ? nullptr : child.memory.get());
            if (parent.public_api) {
                child.public_api = std::make_unique<UserlandHleRegistry64>(
                    *child.memory, child.cpu, pid);
                child.public_api->inherit_mappings(*parent.public_api, caller.thread);
            }
            configure_kernel(child);
            if (vfork)
                child.vfork_caller = caller;
        } catch (const std::bad_alloc&) {
            discard(darwin::error::no_memory);
            return;
        }
        parent.kernel->complete_fork(parent.cpu, pid, 0);
        output_.marker(std::string(vfork ? "[process] arm64 vfork pid="
                                         : "[process] arm64 fork pid=") +
                       std::to_string(pid) + " parent=" +
                       std::to_string(caller.process));
    }

    void Arm64Session::release_vfork_caller(Arm64Process& child)
    {
        if (const auto caller = std::exchange(child.vfork_caller, std::nullopt))
            scheduler_.wake_thread(*caller);
    }

    void Arm64Session::retire_exited_process(
        std::uint32_t pid, Arm64Process& process)
    {
        file_sync_.abandon(pid);
        waits_.update(pid, {}, std::nullopt);
        process.observed_wait_revision = process.kernel->wait_summary_revision();
        std::erase(gles_waiting_tasks_, pid);
        auto& kernel = *process.kernel;
        process.gles.flush_shared_publications();
        shared_->arm64_display->retire_process(pid);
        kernel_iokit::hid::retire_arm64_input(*shared_, pid);
        kernel.finalize_exit(scheduler_.task_statistics(pid, true)
                                 .value_or(XnuTaskStatistics { }));
        release_vfork_caller(process);
        scheduler_.remove_process(pid);
        clear_cpu_limits(pid);
        if (pid == initial_pid)
            return;

        std::string line = "[process] arm64 exit pid=" + std::to_string(pid);
        if (const auto signal = kernel.termination_signal())
            line += " signal=" + std::to_string(signal);
        else
            line += " status=" + std::to_string(kernel.exit_status());
        output_.marker(line);
        erase_process(pid);
    }

    std::uint32_t Arm64Session::launch_image(Arm64Process& parent,
        XnuThreadId caller, const Arm64ProcessRequest& request)
    {
        std::unique_ptr<AddressSpace64> memory;
        Arm64ProcessStart mapped;
        try {
            const auto host_path =
                RootfsPathResolver { options_.rootfs }.resolve(
                    request.image.path, request.image.working_directory);
            std::error_code status_error;
            const auto status =
                std::filesystem::status(host_path, status_error);
            if (status.type() == std::filesystem::file_type::not_found)
                return darwin::error::no_entry;
            if (status_error || !std::filesystem::is_regular_file(status))
                return darwin::error::permission_denied;
            const auto abi = select_process_image_abi(host_path,
                arm_architecture_for_model(device_.processor.model),
                request.attributes.binary_preferences);
            if (abi != ProcessImageAbi::Arm64)
                return bad_architecture;

            memory = std::make_unique<AddressSpace64>();
            mapped = load_arm64_process(*memory, options_.rootfs, request.image,
                std::addressof(*shared_->platform_trust_cache));
            initialize_arm64_commpage(*memory, device_);
        } catch (const std::bad_alloc&) {
            return darwin::error::no_memory;
        } catch (const std::runtime_error& error) {
            output_.line("[process] arm64 image load " + request.image.path +
                         " failed: " + error.what());
            return bad_executable;
        }
        if (!request.replace)
            return spawn(parent, request, std::move(memory), mapped);

        if (!scheduler_.contains(caller))
            return darwin::error::no_such_process;
        const auto error = parent.kernel->prepare_exec(request);
        if (error != 0)
            return error;
        file_sync_.abandon(caller.process);
        waits_.update(caller.process, {}, std::nullopt);
        parent.observed_wait_revision = parent.kernel->wait_summary_revision();
        parent.public_api.reset();
        parent.public_read_sources.clear();
        parent.gles.flush_shared_publications();
        parent.gles.reset(parent.cpu);
        parent.memory->replace_contents(*memory);
        std::erase(gles_waiting_tasks_, caller.process);
        shared_->arm64_display->retire_process(caller.process);
        kernel_iokit::hid::retire_arm64_input(*shared_, caller.process);
        parent.kernel->finish_exec(request);
        parent.dyld_image_info = mapped.dyld_image_info;
        publish_executable_metadata(*shared_, caller.process, mapped);
        scheduler_.replace_process_threads(
            caller, parent.kernel->task_base_priority());
        scheduler_.set_task_background(caller.process, parent.kernel->task_backgrounded());
        clear_cpu_limits(caller.process);
        parent.threads.reset_after_exec(
            caller.thread, parent.cpu, initial_state(mapped));
        parent.last_svc.reset();
        if (request.start_suspended)
            scheduler_.suspend_process(caller.process);
        output_.marker(
            "[process] arm64 exec pid=" + std::to_string(caller.process) +
            " binary=" + request.image.path);
        release_vfork_caller(parent);
        return 0;
    }

    std::chrono::steady_clock::time_point Arm64Session::execute_slice(const XnuScheduledSlice& slice,
        std::uint64_t origin, Arm64RunProgress& progress, std::chrono::steady_clock::time_point round_start)
    {
        const auto [pid, slot] = slice.thread;
        auto& process = *lookup_process(pid);
        if (progress.active && progress.active != &process)
            progress.active->threads.deactivate(progress.active->cpu);
        else if (progress.processor != slice.processor)
            process.cpu.clear_exclusive_state();
        progress.active = &process;
        progress.processor = slice.processor;
        auto& cpu = process.cpu;
        auto& kernel = *process.kernel;
        auto& state = cpu.state();
        if (process.threads.active_slot() != slot)
            process.threads.activate(slot, cpu);
        kernel.select_thread(slot);
        const auto slice_started_at = execution_clock_;
        // Each logical processor begins at the round origin. The serialized
        // host publishes each lane's progress monotonically, so the wall
        // clock reaches the longest lane and CPU usage still charges them all.
        cpu.advance_execution_clock_to(slice_started_at);

        auto slice_limit = std::min(arm64_run_quantum(realtime_pacer_.has_value()), slice.tick_budget);
        // A sysctl may insert or replace a ledger during dispatch. Map
        // iterators survive both operations, but a previous miss needs a
        // fresh lookup if the syscall installed this thread's first limit.
        const auto limit_count = cpu_limits_.size();
        auto ledger = cpu_limits_.find(slice.thread);
        if (ledger != cpu_limits_.end()) {
            const auto& limit = ledger->second;
            slice_limit = std::min(slice_limit, limit.allowance - limit.charged);
            if (!realtime_pacer_) {
                // In deterministic time the slice cannot cross the refill.
                slice_limit = std::min(slice_limit, limit.refill_at - execution_clock_);
            }
        }
        const auto quantum =
            options_.ticks ? std::min(slice_limit, *options_.ticks - progress.ticks)
                           : slice_limit;
        // Deterministic execution keeps every original scheduling boundary.
        const bool allow_local = realtime_pacer_ && !progress.preferred;
        // The session owns these queues. Nothing publishes new deadlines
        // before the first continuation guard, so skip this work for slices
        // that leave through an ordinary trap, fault or exhausted quantum.
        std::optional<std::chrono::steady_clock::time_point> local_deadline;
        const auto continuation_deadline = [&] {
            if (local_deadline)
                return *local_deadline;
            auto limit = std::min({ graphics_deadline_, *next_wait_poll_, next_input_, next_control_, next_device_,
                round_start + slice_local_window });
            if (const auto touch = touch_scheduler_.next_deadline())
                limit = std::min(limit, *touch);
            if (const auto button = button_scheduler_.next_deadline())
                limit = std::min(limit, *button);
            if (const auto deadline = waits_.deadlines.next_deadline())
                limit = std::min(limit,
                    realtime_pacer_->host_deadline_for(counter_nanoseconds(*deadline)));
            local_deadline = limit;
            return limit;
        };
        unsigned local_calls = 0;
        unsigned local_gl = 0;
        bool check_time_next = false;
        bool gles_dispatched = false;
        bool tried_leaf = false;
        bool first_run = true;
        auto guard_epoch = observed_gles_completion_;
        const auto graphics_changed = [&] {
            const auto before = guard_epoch;
            const bool progress = arm64_graphics_may_progress(guard_epoch,
                gles_completion_generation(), gles_waiting_tasks_, [&](std::uint32_t task) {
                    auto* owner = lookup_process(task);
                    return !owner || owner->gles.host_call_may_progress();
                });
            if (arm64_perf_detail && guard_epoch != before)
                ++arm64_perf_detail->guard_graphics_filtered;
            return progress;
        };
        bool equal_peer = false;
        const auto guard = [&](bool check_time) {
            const bool waiter = !gles_waiting_tasks_.empty() && scheduler_.host_await_count() != 0;
            const auto reason = arm64_slice_guard(has_pending_task_wakes(), host_.stop_requested(),
                waiter, graphics_changed,
                [&] { return scheduler_.preemption_for(slice.thread, slice.processor,
                    progress.continued_lanes, &equal_peer) != XnuPreemption::None; },
                [&] {
                    // round_start is already a lower bound for this sample.
                    const auto deadline = continuation_deadline();
                    return round_start >= deadline ||
                        (check_time && std::chrono::steady_clock::now() >= deadline);
                });
            if (reason == Arm64GuardExit::None)
                return true;
            if (auto* detail = arm64_perf_detail) {
                ++detail->guard_exits;
                switch (reason) {
                case Arm64GuardExit::Wake: ++detail->guard_wake; break;
                case Arm64GuardExit::Stop: ++detail->guard_stop; break;
                case Arm64GuardExit::Graphics: ++detail->guard_graphics; break;
                case Arm64GuardExit::Preemption: ++detail->guard_preemption; break;
                case Arm64GuardExit::Deadline: ++detail->guard_deadline; break;
                case Arm64GuardExit::None: break;
                }
            }
            return false;
        };
        std::uint64_t prior_slice_ticks = 0;
        const auto run = [&](std::uint64_t remaining, std::uint64_t lane_origin) {
            kernel.prepare_signal_delivery(cpu);
            // Cpu64 consumes the one-shot fetch bypass on entry. Public HLE
            // must leave this slice before it can install another one.
            if (first_run && process.public_api)
                process.public_api->prepare_thread(slot);
            first_run = false;
            const Arm64Timer cpu_timer { Arm64Phase::Cpu };
            if (kernel.exited())
                return Cpu64RunResult {};
            auto stop = cpu.run_at(remaining, lane_origin, prior_slice_ticks);
            prior_slice_ticks += stop.ticks_consumed;
            return stop;
        };
        const auto [result, consumed] = run_arm64_slice(quantum, origin, run,
            [&](std::uint32_t svc) {
                if (!allow_local || local_calls >= maximum_slice_local_calls) {
                    if (arm64_perf_detail && local_calls >= maximum_slice_local_calls)
                        ++arm64_perf_detail->limit_exits;
                    return false;
                }
                // Reject ineligible traps before querying the scheduler or
                // sampling the clock. Every continuation still passes both.
                const bool eligible = svc == Arm64HostGles::gateway_svc ||
                    (svc == UserlandHleRegistry64::call_svc && process.public_api) ||
                    (svc == 0x80U && arm64_slice_local_syscall(state));
                if (!eligible)
                    return false;
                if (!guard(std::exchange(check_time_next, false) ||
                        (local_calls == 0 && (prior_slice_ticks >= 16384 ||
                            continuation_deadline() - round_start < std::chrono::microseconds { 150 })) ||
                        (local_calls & 7U) == 7U))
                    return false;
                if (svc == 0x80U) {
                    const auto number = static_cast<std::int32_t>(state.x[16]);
                    const Arm64Timer timer { Arm64Phase::Svc };
                    if (arm64_perf_detail)
                        arm64_perf_detail->syscall(number, state.x[0], state.x[3], true);
                    process.last_svc = SupervisorCall { number, svc, state.pc - 4U, slot };
                    kernel.dispatch(cpu, svc);
                    ++local_calls;
                    return true;
                }
                if (svc == UserlandHleRegistry64::call_svc && process.public_api) {
                    const Arm64Timer timer { Arm64Phase::Svc };
                    const auto pc = state.pc - 4U;
                    if (!process.public_api->try_dispatch_leaf(svc)) {
                        if (arm64_perf_detail)
                            ++arm64_perf_detail->hle_declines;
                        tried_leaf = true;
                        return false;
                    }
                    if (arm64_perf_detail)
                        arm64_perf_detail->hle_call(pc, true);
                    ++local_calls;
                    return true;
                }
                if (svc != Arm64HostGles::gateway_svc)
                    return false;
                const auto local = process.gles.dispatch_slice_local(*process.memory, state,
                    svc, slot, *shared_->arm64_display, kernel.gpu_denied(), &check_time_next);
                if (local != Arm64HostGles::SliceLocalResult::Completed) {
                    gles_dispatched = local == Arm64HostGles::SliceLocalResult::Blocked;
                    return false;
                }
                ++local_calls;
                ++local_gl;
                return true;
            }, [&] {
                if (!allow_local)
                    return false;
                if (!guard(true)) {
                    if (arm64_perf_detail)
                        ++arm64_perf_detail->budget_guard_exits;
                    return false;
                }
                // This is a native poll inside the XNU quantum. Preserve
                // equal-priority rotation and leave explicit guest yields
                // on should_yield(), which considers even lower priorities.
                if (equal_peer) {
                    if (arm64_perf_detail)
                        ++arm64_perf_detail->budget_yields;
                    return false;
                }
                if (arm64_perf_detail)
                    ++arm64_perf_detail->budget_continuations;
                return true;
            });
        if (arm64_perf) {
            ++arm64_perf->slices;
            arm64_perf->local_gl += local_gl;
            arm64_perf->faults += result.fault.has_value();
            if (!result.svc)
                ++arm64_perf_detail->no_svc;
            else if (*result.svc == Arm64HostGles::gateway_svc)
                ++arm64_perf_detail->gl_exits;
            else if (*result.svc == UserlandHleRegistry64::call_svc)
                arm64_perf_detail->hle_call(state.pc - 4U, false);
            else
                arm64_perf_detail->syscall(static_cast<std::int32_t>(state.x[16]),
                    state.x[0], state.x[3], false);
        }
        progress.ticks += consumed;
        execution_clock_ = cpu.execution_clock_ticks();
        if (!realtime_pacer_)
            shared_->clock.advance_to(counter_nanoseconds(cpu.counter_ticks()));
        else if (result.svc)
            synchronize_realtime_scheduler(scheduler_ticks());
        if ((result.fault || result.exception || (!result.svc && result.ticks_consumed == 0)) &&
            !kernel.exited()) {
            const auto error = describe_cpu_error(
                slice.thread, state, result, process.last_svc);
            output_.marker("[cpu] fatal " + error);
            if (pid == initial_pid)
                throw std::runtime_error { error };
            constexpr std::uint32_t sigill = 4U;
            constexpr std::uint32_t sigtrap = 5U;
            constexpr std::uint32_t sigsegv = 11U;
            const auto signal =
                result.fault ? sigsegv
                : result.exception && result.exception->kind ==
                                          Cpu64Exception::Kind::Breakpoint
                    ? sigtrap
                    : sigill;
            kernel.terminate_process(0, signal);
        }

        bool thread_exited = false;
        bool thread_blocked = false;
        std::optional<Arm64ForkKind> fork_request;
        std::optional<Arm64ProcessRequest> request;
        std::optional<Arm64ThreadSchedule> schedule_request;
        if (result.svc && !gles_dispatched && !kernel.exited()) {
            const Arm64Timer svc { Arm64Phase::Svc };
            // Darwin SVCs cannot match either userland gateway. Avoid the
            // graphics policy query and both dispatchers on the common path.
            const auto immediate = *result.svc;
            const bool handled = immediate != 0x80U &&
                ((immediate == UserlandHleRegistry64::call_svc && process.public_api &&
                     process.public_api->dispatch(immediate, slot, tried_leaf)) ||
                    process.gles.dispatch(*process.memory, state, immediate, pid,
                        slot, *shared_->arm64_display, kernel.gpu_denied(), shared_.get()));
            if (!handled) {
                // Stock dyld invokes these calls through BSD __syscall.
                const auto number = static_cast<std::int32_t>(state.x[16]);
                const auto bsd_selector = number == 0
                    ? static_cast<std::int32_t>(state.x[0]) : number;
                process.last_svc = SupervisorCall {
                    .number = number,
                    .immediate = *result.svc,
                    .pc = state.pc - 4U,
                    .thread = slot,
                };
                kernel.dispatch(cpu, *result.svc,
                    &file_sync_);
                if ((bsd_selector == shared_region_map_and_slide ||
                        bsd_selector == shared_region_check) &&
                    (state.pstate & carry_flag) == 0) {
                    if (const auto slide = kernel.shared_cache_slide()) {
                        install_public_api(process, *slide);
                        install_gles(process, *slide);
                    }
                }
                if (realtime_pacer_ && (number == -31 || number == -32 || number == -93))
                    next_device_ = {};
                progress.shutdown = kernel.take_shutdown_request();
                if (pending_frame_)
                    present_frame();
                if (const auto started = kernel.take_started_thread())
                    process.threads.add(*started);
                thread_exited = kernel.take_thread_termination();
                thread_blocked = kernel.take_thread_block();
                fork_request = kernel.take_fork_request();
                thread_blocked |= fork_request == Arm64ForkKind::Vfork;
                request = kernel.take_process_request();
                schedule_request = kernel.take_scheduler_request();
                // Blocking calls install a new wait. Nonblocking Mach traps
                // publish completions through the target list or IPC journal.
                // BSD calls can also change another thread's descriptors.
                if (realtime_pacer_ && !kernel.exited() &&
                    (thread_blocked || thread_exited ||
                        process.observed_wait_revision != kernel.wait_summary_revision() ||
                        kernel.has_pending_workitems())) {
                    waits_.update(pid, kernel.wait_sources(), kernel.next_thread_deadline());
                    process.observed_wait_revision = kernel.wait_summary_revision();
                }
            }
        }
        const auto terminate = thread_exited || kernel.exited();
        if (schedule_request && !terminate && !thread_blocked) {
            if (const auto duration = schedule_request->depression_ticks) {
                // Deterministic scheduler time advances at slice completion.
                const auto pending = *duration == 0 || realtime_pacer_
                    ? 0
                    : execution_clock_ - slice_started_at;
                scheduler_.depress(slice.thread, *duration + pending);
            }
            if (!progress.preferred && schedule_request->handoff)
                progress.preferred = schedule_request->handoff;
        }
        const auto completion = terminate ? XnuSliceCompletion::Terminate
                                : process.gles.waiting_for_host(slot) ? XnuSliceCompletion::HostAwait
                                : thread_blocked ? XnuSliceCompletion::Block
                                : schedule_request
                                    ? XnuSliceCompletion::Yield
                                    : XnuSliceCompletion::Continue;
        const bool multicore = scheduler_.processor_count() > 1;
        const bool defer_time = multicore || realtime_pacer_;
        scheduler_.complete_slice(slice.thread, consumed, completion,
            defer_time ? XnuTimeAccounting::Deferred : XnuTimeAccounting::Advance);
        if (multicore && realtime_pacer_ && completion == XnuSliceCompletion::Continue &&
            consumed < slice.tick_budget)
            progress.continued_lanes.push_back(slice);
        // The first poll of a GL continuation submits its worker ticket.
        // Start it as soon as the guest thread is parked.
        if (realtime_pacer_ && (completion == XnuSliceCompletion::HostAwait ||
                ((result.svc == Arm64HostGles::gateway_svc || local_gl != 0) && process.gles.has_pipelined_work()))) {
            // Keep the same task order as a full scan when several calls finish.
            const auto pending = std::ranges::lower_bound(gles_waiting_tasks_, pid);
            const bool tracked = pending != gles_waiting_tasks_.end() && *pending == pid;
            // An already tracked FIFO submission needs neither a poll nor
            // a phase transition. Parked calls still poll immediately.
            if (!tracked || completion == XnuSliceCompletion::HostAwait) {
                const Arm64Timer poll { Arm64Phase::Poll };
                if (completion != XnuSliceCompletion::HostAwait || poll_host_graphics(pid, process)) {
                    if (!tracked)
                        gles_waiting_tasks_.insert(pending, pid);
                } else if (tracked) {
                    gles_waiting_tasks_.erase(pending);
                }
            }
        }
        if (multicore && !realtime_pacer_)
            scheduler_.synchronize_time(execution_clock_);
        if (ledger == cpu_limits_.end() && cpu_limits_.size() != limit_count)
            ledger = cpu_limits_.find(slice.thread);
        if (thread_exited) {
            if (file_sync_.pending())
                file_sync_.abandon_thread(pid, slot);
            if (ledger != cpu_limits_.end())
                cpu_limits_.erase(ledger);
            process.gles.forget_thread(slot);
            if (process.public_api)
                process.public_api->forget_thread(slot);
            process.threads.retire(slot, cpu);
        } else if (ledger != cpu_limits_.end() && slice_started_at >= ledger->second.installed_at) {
            // A sysctl that installed the ledger ended this slice, after its work.
            ledger->second.charged += consumed;
        }
        if (progress.shutdown)
            return round_start;
        if (const auto signal = kernel.take_process_signal()) {
            for (const auto target : signal->targets) {
                auto* recipient = lookup_process(target);
                if (!recipient)
                    continue;
                auto& task = *recipient;
                task.kernel->post_process_signal(
                    signal->number, pid, signal->target_thread);
                if (realtime_pacer_ && !task.kernel->exited()) {
                    const std::lock_guard lock { shared_->mach_mutex };
                    pending_task_wakes_->note(target);
                }
                if (target != pid && task.kernel->exited())
                    retire_exited_process(target, task);
            }
        }
        if (fork_request)
            fork(process, slice.thread, *fork_request);
        if (request) {
            const auto error =
                launch_image(process, slice.thread, *request);
            if (error != 0) {
                output_.line("[process] arm64 image request failed pid=" +
                             std::to_string(pid) +
                             " binary=" + request->image.path +
                             " errno=" + std::to_string(error));
            }
            if (!request->replace || error != 0)
                kernel.complete_process_request(cpu, error);
        }
        if (kernel.exited()) {
            retire_exited_process(pid, process);
            if (pid != initial_pid)
                progress.active = nullptr;
        }
        if (!realtime_pacer_) {
            wake_threads({}, true, progress.preferred);
            return {};
        }
        const auto now = std::chrono::steady_clock::now();
        const bool swept = wake_threads(now, true, progress.preferred);
        return swept ? std::chrono::steady_clock::now() : now;
    }

    void Arm64Session::run()
    {
        struct CompletionWake {
            bool host_sockets;
            Arm64FileSync& file_sync;
            ~CompletionWake()
            {
                file_sync.set_wake({ });
                if (host_sockets)
                    HostSocketEvents::instance().set_wake({ });
                set_gles_completion_wake({ });
            }
        } completion_wake { uses_host_sockets(options_.network), file_sync_ };
        register_host_io_wake();
        auto& root = *processes_.at(initial_pid);
        Arm64RunProgress progress { .active = &root };
        Arm64ExecutionRound round { scheduler_ };
        const bool multicore = scheduler_.processor_count() > 1;
        if (realtime_pacer_)
            synchronize_realtime_scheduler(scheduler_ticks());
        bool threads_exhausted = false;
        const auto should_run = [&] {
            return (!options_.ticks || progress.ticks < *options_.ticks) &&
                   !progress.shutdown && !host_.stop_requested() &&
                   !root.kernel->exited();
        };
        const auto sample_round = [&] {
            return realtime_pacer_ ? std::chrono::steady_clock::now()
                                   : std::chrono::steady_clock::time_point {};
        };
        auto next_round = sample_round();
        while (should_run()) {
            // A command can start or destroy the window. Keep all timing
            // scopes outside the control handler's lifetime.
            for (const auto& command : poll_input(next_round)) {
                control_command(command);
                next_round = sample_round();
                if (control_quit_)
                    break;
            }
            if (control_quit_)
                break;
            const auto remaining = options_.ticks
                                       ? *options_.ticks - progress.ticks
                                       : std::numeric_limits<std::uint64_t>::max();
            const auto slices = round.select(
                std::exchange(progress.preferred, std::nullopt), remaining,
                arm64_run_quantum(realtime_pacer_.has_value()));
            if (slices.empty()) {
                if ((!realtime_pacer_ && scheduler_.host_await_count() && wait_for_host_input()) ||
                    service_next_idle_deadline() || wait_for_host_input()) {
                    next_round = sample_round();
                    continue;
                }
                threads_exhausted = true;
                break;
            }

            const auto round_start = next_round;
            const auto origin = execution_clock_;
            progress.continued_lanes.clear();
            for (const auto& slice : slices) {
                // An earlier slice can suspend, replace or exit a task.
                // Discard its unused reservation without charging any ticks.
                if (multicore) {
                    const auto info = scheduler_.dispatch_info(slice.thread);
                    if (!should_run() || !info || info->state != XnuThreadState::Running ||
                        (info->bound_processor && *info->bound_processor != slice.processor)) {
                        scheduler_.complete_slice(slice.thread, 0,
                            XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred);
                        continue;
                    }
                }
                next_round = execute_slice(slice, origin, progress, round_start);
            }
        }

        if (display_presenter_)
            display_presenter_->flush_presentation();
        std::string_view stop_reason = "host-request";
        if (progress.shutdown)
            stop_reason = (progress.shutdown->flags & Arm64ShutdownRequest::halt) != 0
                              ? "guest-halt"
                              : "guest-reboot";
        else if (root.kernel->exited())
            stop_reason = "exit";
        else if (threads_exhausted)
            stop_reason = "no-runnable-threads";
        else if (options_.ticks && progress.ticks >= *options_.ticks)
            stop_reason = "tick-limit";
        std::ostringstream stopped;
        stopped << "[process] arm64 stop=" << stop_reason << " ticks=" << progress.ticks
                << " pc=0x" << std::hex << root.cpu.state().pc << std::dec;
        if (root.kernel->exited()) {
            if (const auto signal = root.kernel->termination_signal())
                stopped << " signal=" << signal;
            else
                stopped << " status=" << root.kernel->exit_status();
        }
        if (progress.shutdown)
            stopped << " requester=" << progress.shutdown->requester << " flags=0x"
                    << std::hex << progress.shutdown->flags;
        output_.marker(stopped.str());
    }

} // namespace

void run_arm64_session(const BootOptions& options,
    const DarwinConfiguration& configuration, SessionHost& host, Output& output)
{
    auto device = arm64_session_device(options.device, options.cores);
    if (options.display_geometry) {
        const auto previous = device.screen.panel;
        device.screen.panel = *options.display_geometry;
        if (device.screen.user_interface.width == previous.width &&
            device.screen.user_interface.height == previous.height)
            device.screen.user_interface = device.screen.panel;
    }
    const auto device_state = configure_session_device_state(options.rootfs,
        options.activation, arm_architecture_for_model(device.processor.model),
        configuration.activation, device.identity, output);
    host.initialize_graphics();
    configure_gles_backend(options.gles_backend);
    std::unique_ptr<DisplayPresenter> display;
    if (options.windowed) {
        display = host.create_display(device);
        if (!display)
            throw std::runtime_error { "host did not provide a display presenter" };
    }
    struct RendererLifetime {
        DisplayPresenter* display;
        ~RendererLifetime()
        {
            // Release the swapchain and its window callbacks while SDL is alive.
            if (display)
                display->set_host_graphics({ });
            shutdown_gles_renderer();
            configure_gles_vulkan_presenter({ });
        }
    } renderer_lifetime { display.get() };
    const auto presenter = display ? display->vulkan_presenter_configuration() : std::nullopt;
    configure_gles_vulkan_presenter(presenter.value_or(VulkanPresenterConfiguration { }));
    if (display) {
        auto renderer = shared_gles_renderer();
        display->set_host_graphics(renderer);
        output.marker("[gles] ARM64 display renderer=" + std::string { renderer->name() } +
            " direct-present=" + (renderer->native_presentation_available() ? "yes" : "no"));
    }
    const auto public_model =
        device_state.activation_override
            ? std::make_shared<const LockdownPublicModel>(
                  LockdownPublicModel { device_state.activation_override,
                      device_state.lockdown_capabilities })
            : nullptr;
    Arm64Session { options, configuration, std::move(device), public_model,
        display.get(), host, output }
        .run();
    persist_session_device_state(options.rootfs, device_state, output);
}

} // namespace ilemu::runtime_detail
