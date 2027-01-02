// SPDX-License-Identifier: GPL-3.0-or-later

#include "arm64_session.hpp"

#include "arm64_async_lanes.hpp"
#include "arm64_execution_round.hpp"
#include "arm64_wait_index.hpp"
#include "arm64_gles_bridge.hpp"
#include "arm64_metal_bridge.hpp"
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
#include "kernel/kernel_iokit_battery.hpp"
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
#include "telephony/core_telephony_hle64.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace ilemu::runtime_detail {
namespace {

    // Live frame output is a latest-image sink. Keep GPU readback on the
    // presentation thread, but never make guest input wait for compression
    // or disk I/O. A slow encoder can hold at most one pending scanout.
    class LiveFrameWriter {
    public:
        explicit LiveFrameWriter(const std::filesystem::path& path)
            : presenter_ { path }, worker_ { [this] { run(); } }
        {
        }

        ~LiveFrameWriter() { stop(); }

        void submit(const DisplayFrame& frame)
        {
            const auto pixels = frame.pixel_span();
            const auto count = static_cast<std::size_t>(frame.width) * frame.height;
            DisplayFrame owned { frame.width, frame.height, frame.sequence, {} };
            if (pixels.size() == count)
                owned.pixels.assign(pixels.begin(), pixels.end());
            else if (frame.read_pixels)
                owned.pixels = frame.read_pixels();
            if (owned.pixels.size() != count)
                return;
            owned.orientation = frame.orientation;
            owned.backlight_level = frame.backlight_level;
            {
                const std::lock_guard lock { mutex_ };
                if (error_)
                    std::rethrow_exception(error_);
                pending_ = std::move(owned);
            }
            ready_.notify_one();
        }

        void finish()
        {
            stop();
            if (error_)
                std::rethrow_exception(error_);
        }

    private:
        void stop()
        {
            if (!worker_.joinable())
                return;
            {
                const std::lock_guard lock { mutex_ };
                stopping_ = true;
            }
            ready_.notify_one();
            worker_.join();
        }

        void run()
        {
            try {
                for (;;) {
                    std::unique_lock lock { mutex_ };
                    ready_.wait(lock, [&] { return stopping_ || pending_; });
                    if (!pending_)
                        return;
                    auto frame = std::move(*pending_);
                    pending_.reset();
                    lock.unlock();
                    presenter_.present(frame);
                }
            } catch (...) {
                const std::lock_guard lock { mutex_ };
                error_ = std::current_exception();
            }
        }

        FrameFilePresenter presenter_;
        std::mutex mutex_;
        std::condition_variable ready_;
        std::optional<DisplayFrame> pending_;
        std::exception_ptr error_;
        bool stopping_ {};
        std::thread worker_;
    };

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

    constexpr auto slice_local_window = std::chrono::microseconds { 400 };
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
        if (auto& signature = image.trusted_signature) {
            // XNU retains this subset of CodeDirectory policy bits at exec.
            constexpr auto executable_policy_flags = 0x00701300U;
            // CS_PLATFORM_BINARY is a result of platform trust evaluation,
            // never a status bit supplied by the executable itself.
            constexpr auto platform_binary = 0x0400'0000U;
            record.code_signing_flags = 1U | (signature->flags & executable_policy_flags);
            if (state.darwin_version >= DarwinGeneration::Ios9)
                record.code_signing_flags |= platform_binary;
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
            Arm64AsyncLanes::Placement placement)
            : memory { std::move(address_space) }
            , cpu { *memory, counter_frequency, execution_frequency, std::move(placement.cache) }
            , threads { scheduler, pid, state }
            , fork_family { pid }
            , ui_image { placement.ui }
        {
        }

        std::unique_ptr<AddressSpace64> memory;
        Cpu64 cpu;
        Arm64ThreadContexts threads;
        // Keep vfork facades and fork COW siblings in separate batches
        // until exec has installed an independent image.
        std::uint32_t fork_family;
        bool ui_image;
        bool interactive_ui {};
        bool boosted {};
        std::int32_t base_priority { xnu::scheduler::default_base_priority };
        std::int32_t applied_priority { xnu::scheduler::default_base_priority };
        std::optional<std::size_t> last_processor;
        Arm64GlesBridge gles;
        Arm64MetalBridge metal;
        std::optional<std::uint32_t> last_gles_thread;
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
        std::span<const XnuScheduledSlice> pending_commits {};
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
        std::uint64_t prepare_slice(const XnuScheduledSlice& slice, const Arm64RunProgress& progress);
        Arm64SliceRun execute_slice(const XnuScheduledSlice& slice, std::uint64_t quantum,
            std::uint64_t origin, const Arm64RunProgress& progress,
            std::chrono::steady_clock::time_point round_start, Cpu64::Execution execution,
            std::optional<std::chrono::steady_clock::time_point> local_deadline = std::nullopt);
        void execute_parallel(std::span<const XnuScheduledSlice> slices, std::uint64_t origin,
            Arm64RunProgress& progress, std::chrono::steady_clock::time_point round_start);
        void commit_slice(const XnuScheduledSlice& slice, std::uint64_t slice_started_at,
            Arm64RunProgress& progress, const Arm64SliceRun& run);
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
        void install_task_policy(Arm64Process& process, std::uint32_t slot);
        void sync_task_policy(Arm64Process& process);
        void sync_dirty_policies();
        void apply_legacy_background(Arm64Process& process, std::uint32_t slot);
        std::chrono::steady_clock::time_point continuation_limit(
            std::chrono::steady_clock::time_point round_start) const;
        void install_gles(Arm64Process& process, std::uint32_t slide);
        void install_metal(Arm64Process&, UserlandHleRegistry64&, std::uint32_t slide);
        void install_public_api(Arm64Process& process, std::uint32_t slide);
        void register_host_io_wake();
        void present_frame();
        void deliver_input(const kernel_iokit::hid::Arm64Input& input);
        void enqueue_input(const kernel_iokit::hid::Arm64Input& input);
        void flush_pending_move(std::chrono::steady_clock::time_point now);
        std::optional<std::chrono::steady_clock::time_point>
        next_touch_deadline() const;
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
        std::shared_ptr<const CoreTelephonyFunctions64> telephony_functions_;
        bool public_functions_probed_ { };
        std::optional<Arm64MetalBridge::Functions> metal_functions_;
        std::optional<Arm64GlesBridge::Functions> gles_functions_;
        bool gles_profile_probed_ { };
        bool use_host_gles_ { };
        const std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
        std::optional<Arm64PerfWindow> perf_;
        SharedA64CodeCache::Stats perf_shared_start_ {};
        std::chrono::steady_clock::duration perf_join_start_ {};
        std::uint64_t perf_ui_slices_ {}, perf_boosted_slices_ {};
        std::optional<DisplayFrame> pending_frame_;
        DisplayPresenter* display_presenter_;
        std::unique_ptr<LiveFrameWriter> frame_writer_;
        std::unique_ptr<ControlChannel> control_;
        LiveTouchScheduler touch_scheduler_;
        std::optional<TouchInput> pending_move_;
        std::chrono::steady_clock::time_point next_move_report_ { };
        LiveButtonScheduler button_scheduler_;
        bool control_quit_ { };
        const std::uint32_t execution_frequency_;
        XnuScheduler scheduler_ { execution_frequency_ /
                                       xnu::scheduler::default_preemption_rate,
            execution_frequency_ / xnu::scheduler::scheduler_ticks_per_second,
            device_.processor.topology.logical_cpu_count, execution_frequency_,
            arm64_minimum_user_base_priority };
        Arm64AsyncLanes lanes_ { options_.ticks ? 1 : scheduler_.processor_count() };
        std::vector<std::uint32_t> processor_owners_ =
            std::vector<std::uint32_t>(scheduler_.processor_count());
        std::map<std::uint32_t, std::unique_ptr<Arm64Process>> processes_;
        std::array<Arm64Process*, 256> small_pids_ {};
        std::shared_ptr<std::atomic_bool> policy_dirty_ { std::make_shared<std::atomic_bool>(false) };
        std::shared_ptr<std::atomic_bool> boost_dirty_ { std::make_shared<std::atomic_bool>(false) };
        std::vector<Arm64Process*> importance_receivers_;
        Arm64Process* lookup_process(std::uint32_t pid) const
        {
            if (pid < small_pids_.size())
                return small_pids_[pid];
            const auto it = processes_.find(pid);
            return it == processes_.end() ? nullptr : it->second.get();
        }
        void erase_process(std::uint32_t pid)
        {
            std::erase(importance_receivers_, lookup_process(pid));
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
        std::uint64_t next_guest_refresh_ {};
        std::uint64_t next_guest_probe_ {};
        std::uint64_t next_guest_device_ {};
        std::uint64_t ambient_schedule_ {};
        std::chrono::steady_clock::time_point next_broad_probe_ {};
        std::chrono::steady_clock::time_point next_input_ {};
        std::chrono::steady_clock::time_point next_control_ {};
        std::chrono::steady_clock::time_point next_device_ {};
        std::chrono::steady_clock::time_point next_fair_check_ {};
        std::chrono::steady_clock::time_point frame_active_until_ {};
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
        if (device_.keybag.apple_key_store_available)
            shared_->key_store = open_session_key_store(options.rootfs);
        shared_->sensors = host.sensors();
        shared_->battery = host.battery();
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
        }
        pending_task_wakes_ = std::make_shared<PendingTaskWakes>();
        {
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
        initialize_arm64_commpage(*memory, device_, shared_->darwin_version);
        auto process = std::make_unique<Arm64Process>(
            scheduler_, initial_pid, std::move(memory), initial_state(mapped),
            execution_frequency_, lanes_.placement(options.binary));
        process->kernel = std::make_unique<Arm64DarwinKernel>(*process->memory,
            output, options.rootfs, shared_, ProcessContext { }, device_, nullptr, options_.network);
        // The initial image has no posix_spawn attributes. It must be
        // able to donate to the bootstrap services it launches.
        process->kernel->execution_policy().set_spawn_policy(
            process->ui_image ? DarwinProcessType::App : DarwinProcessType::StandardDaemon,
            XnuQosTier::Unspecified, shared_->darwin_version);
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
        const auto execution = lanes_.size() == 1 ? std::string { " execution=serial" }
            : " execution=parallel-cross-process lanes=" + std::to_string(lanes_.size());
        if (options.cores) {
            output_.line("[cpu] mode=stress/dev cores=" + cores +
                " profile-cores=" +
                std::to_string(options.device.processor.topology.logical_cpu_count) +
                execution + " warning=\"--cores overrides the device topology\"");
        } else {
            output_.line("[cpu] mode=faithful guest-cores=" + cores +
                " physical-cores=" +
                std::to_string(device_.processor.topology.physical_core_count) +
                execution);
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
                // Earlier clients negotiate GLI through the stock driver.
                if (shared_->darwin_version < DarwinGeneration::Ios9)
                    gles_functions_->host->get_version = 0;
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

    void Arm64Session::install_metal(Arm64Process& process,
        UserlandHleRegistry64& registry, std::uint32_t slide)
    {
        if (metal_functions_)
            process.metal.install(registry, *process.memory, *metal_functions_,
                slide, { }, &output_);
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
                metal_functions_ = Arm64MetalBridge::resolve(*cache);
                memory_functions_ = resolve_memory_routines64(*cache);
                bluetooth_transport_ =
                    resolve_core_bluetooth64(*cache, shared_->darwin_version);
                if (device_.baseband.device_available &&
                    device_.baseband.transport == BasebandTransport::Offline)
                    telephony_functions_ = resolve_core_telephony64(*cache);
                // Preserve mode leaves all Lockdown queries in firmware.
                if (public_model_)
                    public_functions_ = resolve_lockdown_public_functions64(*cache);
            }
        }
        auto registry = std::make_unique<UserlandHleRegistry64>(
            *process.memory, process.cpu, process.kernel->pid());
        install_metal(process, *registry, slide);
        register_memory_routines64(*registry, *process.memory, memory_functions_, slide);
        if (bluetooth_transport_)
            register_bluetooth_manager_hle64(
                *registry, *bluetooth_transport_, slide);
        if (telephony_functions_)
            register_core_telephony_hle64(*registry, *telephony_functions_, slide);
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
        return pending_task_wakes_->pending.load(std::memory_order_acquire);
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
        const auto timestamp = realtime_pacer_
            ? VirtualClock::scale_ticks(device_now, nanoseconds_per_second, counter_frequency)
            : counter_ticks();
        const bool periodic = next_wait_poll_ ? now >= *next_wait_poll_
            : !coalesce || ((waits_.host_count || !gles_waiting_tasks_.empty()) && timestamp >= next_guest_probe_);
        if (periodic && !realtime_pacer_)
            next_guest_probe_ = timestamp + counter_frequency / 1000;
        const auto earliest = waits_.deadlines.next_deadline();
        const bool due = earliest && timestamp >= *earliest;
        const bool deliver = !coalesce ||
            (realtime_pacer_ ? now >= next_device_ : device_now >= next_guest_device_);
        bool scan_all = realtime_pacer_ ? now >= next_wait_refresh_ : timestamp >= next_guest_refresh_;
        if (gles_waiting_tasks_.empty())
            graphics_deadline_ = std::chrono::steady_clock::time_point::max();
        else if (next_wait_poll_)
            *next_wait_poll_ = std::min(*next_wait_poll_, now + host_poll_interval);
        const auto epoch = gles_waiting_tasks_.empty() ? observed_gles_completion_ : gles_completion_generation();
        const bool graphics = !gles_waiting_tasks_.empty() &&
            (periodic || epoch != observed_gles_completion_ || now >= graphics_deadline_);
        // Preserve scheduler time and ledger charging even when no event
        // source needs service. All samples outside mach_mutex are atomic.
        // A burst of global file/IO mutations (e.g. dyld closes) would
        // otherwise rescan every descriptor subscriber after every trap.
        // Leave deferred stamps unacknowledged. Direct IPC, registrations,
        // deadlines, and the final probe before idle always run immediately.
        const bool broad = !coalesce || !realtime_pacer_ || now >= next_broad_probe_ ||
            !scheduler_.runnable_count() || due || periodic || scan_all;
        const bool changed = waits_.changed(*shared_, broad);
        if (!deliver && !scan_all && !periodic && !graphics && !due && !preferred &&
            !changed && waits_.registered.empty() && !has_pending_task_wakes() && !pending_frame_)
            return false;
        if (graphics) {
            graphics_deadline_ = std::chrono::steady_clock::time_point::max();
            observed_gles_completion_ = epoch;
            std::erase_if(gles_waiting_tasks_, [&](std::uint32_t pid) {
                auto* process = lookup_process(pid);
                return !process || !poll_host_graphics(pid, *process);
            });
        }
        // Publish socket events before the readiness snapshot, outside the IPC lock.
        if (deliver) {
            kernel_network::deliver_due_arm64_wifi_scan(*shared_, device_now);
            if (!realtime_pacer_)
                next_guest_device_ = kernel_network::next_arm64_wifi_scan_deadline(*shared_).value_or(UINT64_MAX);
        }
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
            if (realtime_pacer_)
                next_device_ = now + fallback_poll_interval;
            const auto consider = [&](std::optional<std::uint64_t> deadline) {
                if (!deadline)
                    return;
                if (realtime_pacer_)
                    next_device_ = std::min(next_device_, realtime_pacer_->host_deadline_for(*deadline));
                else
                    next_guest_device_ = std::min(next_guest_device_, *deadline);
            };
            consider(shared_->mach_timer_deadlines.next_deadline());
            consider(next_clock_alarm_deadline_locked(*shared_));
            if (!shared_->iokit_display_vsync_deadlines.empty())
                consider(shared_->iokit_display_vsync_deadlines.begin()->first);
            consider(kernel_iokit::display::next_arm64_swap_wait_deadline_locked(*shared_));
            ambient_schedule_ = shared_->ambient_light_input.schedule_generation();
            consider(shared_->ambient_light_input.next_deadline());
            if (!realtime_pacer_) {
                const auto pressure = VirtualClock::scale_ticks(vm_pressure_sample_at_,
                    execution_frequency_, nanoseconds_per_second, true);
                next_guest_device_ = std::min(next_guest_device_, pressure);
            }
        }
        ready_tasks_.clear();
        const bool targeted = has_pending_task_wakes();
        const bool snapshot_due = scan_all || periodic || deliver || graphics || changed;
        if (targeted || (snapshot_due && !waits_.notes_pids_.empty())) {
            if (!lock.owns_lock())
                lock.lock();
        }
        if (targeted) {
            targeted_tasks_.clear();
            scan_all |= pending_task_wakes_->take(targeted_tasks_);
        }
        const auto notes = lock.owns_lock() && shared_->kevent_notifications
            ? shared_->kevent_notifications->generation() : waits_.observed.notes;
        if (lock.owns_lock())
            lock.unlock();
        if (targeted && !scan_all) {
            for (const auto pid : targeted_tasks_)
                waits_.add(ready_tasks_, pid, Arm64WakeMask::All);
        }
        if (targeted || snapshot_due) {
            const Arm64WaitIndex::Snapshot snapshot {
                broad || scan_all ? shared_->guest_io_event_generation_snapshot() : waits_.observed.io,
                shared_->mach_queue_generation_snapshot(), notes,
                broad || scan_all ? shared_->guest_file_generation_registry->mutation_generation()
                                  : waits_.observed.files
            };
            if (scan_all) {
                waits_.observed = snapshot;
                waits_.registered.clear();
            } else {
                if (realtime_pacer_ &&
                    ((snapshot.io != waits_.observed.io && waits_.io_pids_.size() > 1) ||
                        (snapshot.files != waits_.observed.files && waits_.vnode_pids_.size() > 1))) {
                    // During presentation, coalesce bursts of global stamps
                    // for up to 200 us. Direct wakes, new waits, deadlines
                    // and the last probe before idle still bypass this gate.
                    next_broad_probe_ = now + std::chrono::microseconds { now < frame_active_until_ ? 200 : 100 };
                }
                waits_.collect(snapshot, shared_->mach_queue_generation, periodic, ready_tasks_);
            }
        } else if (!waits_.registered.empty()) {
            waits_.collect_registered(ready_tasks_);
        }
        present_frame();
        if (scan_all) {
            // Recover direct-only waits as well. Deterministic sessions
            // pace recovery by guest ticks, independent of host throughput.
            next_wait_refresh_ = now + std::chrono::milliseconds { 64 };
            next_guest_refresh_ = timestamp + counter_frequency * 64ULL / 1000;
            for (auto& [pid, process] : processes_)
                wake_process(pid, *process, timestamp, Arm64WakeMask::All);
        } else if (due || preferred || !ready_tasks_.empty()) {
            if (due) {
                waits_.deadlines.for_each_due(timestamp, [&](auto pid) {
                    waits_.add(ready_tasks_, pid, Arm64WakeMask::Deadline);
                });
            }
            if (preferred)
                waits_.add(ready_tasks_, preferred->process, Arm64WakeMask::All);
            // Most direct handoffs have exactly one recipient.
            if (ready_tasks_.size() == 2) {
                if (ready_tasks_[1].pid < ready_tasks_[0].pid)
                    std::swap(ready_tasks_[0], ready_tasks_[1]);
            } else if (ready_tasks_.size() > 2 &&
                !std::ranges::is_sorted(ready_tasks_, {}, &Arm64WaitIndex::Wake::pid)) {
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
        return scan_all || !ready_tasks_.empty() || deliver || graphics;
    }

    bool Arm64Session::poll_host_graphics(std::uint32_t pid, Arm64Process& process)
    {
        for (const auto slot : process.gles.complete_host_calls())
            static_cast<void>(scheduler_.make_runnable({ pid, slot }));
        // Completion can publish the last frame before the guest sleeps.
        // complete_host_calls has released all kernel and graphics locks.
        present_frame();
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
        process.kernel->collect_ready_threads(timestamp, mask, wake_buffer_);
        for (const auto& wake : wake_buffer_) {
            const XnuThreadId thread { pid, wake.slot };
            if (!scheduler_.contains(thread))
                continue;
            process.threads.complete_wait(
                wake.slot, process.cpu, wake.x0, wake.carry);
            static_cast<void>(scheduler_.wake_thread(thread));
        }
        while (const auto start = process.kernel->take_workqueue_start(
                   scheduler_, timestamp)) {
            if (start->reuse) {
                process.threads.restart(*start, process.cpu);
                if (start->workqueue_importance &&
                    process.kernel->execution_policy().type() == DarwinProcessType::LegacyAppleDaemon) {
                    const XnuThreadId thread { pid, start->slot };
                    scheduler_.save_legacy_daemon_importance(thread, *start->workqueue_importance);
                    scheduler_.set_precedence(thread, process.applied_priority, INT32_MIN);
                }
            } else {
                process.threads.add(*start);
                apply_legacy_background(process, start->slot);
            }
        }
        if (process.observed_wait_revision != process.kernel->wait_summary_revision()) {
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
        if (realtime_pacer_) {
            // Both the JIT counter read and the worker time trap use only
            // the virtual clock's atomic monotonic floor.
            process.cpu.set_counter_source([clock = &shared_->clock] {
                return VirtualClock::scale_ticks(clock->now(), nanoseconds_per_second, counter_frequency);
            });
        }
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
                task.threads.active_slot() == slot ? &task.cpu.state() : task.threads.saved_state(slot),
                task.dyld_image_info };
        });
        kernel.set_thread_cpu_limit_handler(
            [this, &process](std::uint32_t slot, std::uint32_t percent,
                std::uint64_t interval_ns) {
                const XnuThreadId thread { process.kernel->pid(), slot };
                if (!scheduler_.contains(thread))
                    return false;
                if (percent == 0) {
                    cpu_limits_.erase(thread);
                    return true;
                }
                const auto period = VirtualClock::scale_ticks(interval_ns,
                    nanoseconds_per_second, execution_frequency_, true);
                const auto allowance_ns = interval_ns * percent / 100U;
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
                if (auto* target = lookup_process(pid)) {
                    target->base_priority = priority;
                    sync_task_policy(*target);
                }
            });
        kernel.set_task_policy_lookup([this](std::uint32_t pid) {
            auto* target = lookup_process(pid);
            return target ? target->kernel.get() : nullptr;
        }, policy_dirty_);
        install_task_policy(process, 0);
    }

    void Arm64Session::apply_legacy_background(Arm64Process& process, std::uint32_t slot)
    {
        if (process.kernel->execution_policy().type() == DarwinProcessType::LegacyAppleDaemon)
            scheduler_.set_legacy_daemon_background({ process.kernel->pid(), slot },
                process.applied_priority, true);
    }

    void Arm64Session::install_task_policy(Arm64Process& process, std::uint32_t slot)
    {
        auto& kernel = *process.kernel;
        const auto& importance = kernel.execution_policy().importance();
        // Exec can change both receiver eligibility and the boost dirty flag.
        std::erase(importance_receivers_, &process);
        if (importance->accepts()) {
            importance_receivers_.push_back(&process);
            importance->set_boost_dirty_flag(boost_dirty_);
        }
        process.base_priority = kernel.task_base_priority();
        process.applied_priority = process.base_priority;
        process.threads.set_task_priority(process.base_priority);
        sync_task_policy(process);
        apply_legacy_background(process, slot);
    }

    void Arm64Session::sync_task_policy(Arm64Process& process)
    {
        const auto& kernel = *process.kernel;
        const auto& policy = kernel.execution_policy();
        const auto& task = kernel.task_policy();
        const auto role = policy.role();
        auto qos = policy.qos_policy();
        process.boosted = policy.importance()->boosted();
        // Use the same assertion sample for both priority and the ceiling.
        if (policy.type() == DarwinProcessType::AdaptiveDaemon)
            qos.background = !process.boosted;
        qos.background |= policy.darwin_backgrounded() ||
            (task.low_priority && !process.boosted) ||
            (policy.type() == DarwinProcessType::TalApp && role == DarwinProcessRole::NonUi);
        // iOS 7 images can run without an explicit role. Respect subsequent
        // demotion, background policy and the guest's separate QoS clamp.
        process.interactive_ui = !qos.background && !task.suppressed &&
            (role == DarwinProcessRole::FocalUi || role == DarwinProcessRole::Ui ||
                (role == DarwinProcessRole::Default && process.ui_image));
        if (realtime_pacer_ && process.interactive_ui)
            qos.ceiling = XnuQosTier::UserInteractive;
        scheduler_.set_task_qos_policy(kernel.pid(), qos);

        // N51 runs legacy threads with unspecified pthread QoS. A ceiling
        // alone cannot raise their priority. Preserve nice and per-thread
        // precedence, including workqueue importance and realtime policy.
        auto priority = process.base_priority;
        if (task.suppressed && !process.boosted) {
            priority = 28; // MAXPRI_SUPPRESSED
        } else if (role == DarwinProcessRole::FocalUi) {
            priority += 16; // BASEPRI_FOREGROUND
        } else if (role == DarwinProcessRole::ThrottledLaunch) {
            priority = std::min(priority, XnuThreadQosPolicy { XnuQosTier::Utility }.priority());
        } else if (realtime_pacer_ && process.interactive_ui) {
            priority += XnuThreadQosPolicy { XnuQosTier::UserInteractive }.priority() -
                xnu::scheduler::default_base_priority;
        } else if (process.boosted || kernel.pid() == initial_pid ||
            policy.visible().value_or(process.ui_image)) {
            // Keep launchd and asserted IPC receivers ahead of ordinary
            // daemons, below the interactive tier.
            priority += XnuThreadQosPolicy { XnuQosTier::UserInitiated }.priority() -
                xnu::scheduler::default_base_priority;
        }
        if (priority != process.applied_priority) {
            process.threads.set_task_priority(priority);
            process.applied_priority = priority;
        }
    }

    void Arm64Session::sync_dirty_policies()
    {
        // The coordinator owns the task table. Importance transitions can
        // arrive from IPC producers even while the recipient is runnable.
        if (policy_dirty_->load(std::memory_order_acquire)) {
            policy_dirty_->exchange(false, std::memory_order_acq_rel);
            // The full pass samples importance too. Consume only boosts
            // published before it begins, leaving later changes pending.
            boost_dirty_->exchange(false, std::memory_order_acq_rel);
            for (auto& [pid, process] : processes_)
                sync_task_policy(*process);
        }
        if (boost_dirty_->load(std::memory_order_acquire)) {
            boost_dirty_->exchange(false, std::memory_order_acq_rel);
            for (auto* process : importance_receivers_) {
                const auto& policy = process->kernel->execution_policy();
                // The kernel's receive path also sets adaptive background
                // state. A grant and drop within one round can cancel out
                // in the cached sample while still changing the scheduler.
                if (policy.type() == DarwinProcessType::AdaptiveDaemon ||
                    process->boosted != policy.importance()->boosted())
                    sync_task_policy(*process);
            }
        }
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
            if (!frame_writer_)
                frame_writer_ = std::make_unique<LiveFrameWriter>(*options_.frame_output);
            frame_writer_->submit(*pending_frame_);
        }
        if (display_presenter_)
            display_presenter_->present(std::move(*pending_frame_));
        pending_frame_.reset();
        if (perf_ && !refresh)
            perf_->frame();
    }

    void Arm64Session::deliver_input(const kernel_iokit::hid::Arm64Input& input)
    {
        // Host motion can outpace the panel and fill the client's event
        // queue before it reads the release. Keep the newest position in
        // each interval, without coalescing across contacts or transitions.
        if (const auto* touch = std::get_if<TouchInput>(&input);
            realtime_pacer_ && touch && touch->phase == TouchPhase::Move) {
            const auto now = std::chrono::steady_clock::now();
            if (pending_move_ && pending_move_->contact_id != touch->contact_id)
                flush_pending_move(now);
            pending_move_ = *touch;
            if (!pending_move_->host_sample_time)
                pending_move_->host_sample_time = now;
            if (now >= next_move_report_)
                flush_pending_move(now);
            return;
        }
        if (pending_move_)
            flush_pending_move(std::chrono::steady_clock::now());
        next_move_report_ = { };
        enqueue_input(input);
    }

    void Arm64Session::flush_pending_move(
        std::chrono::steady_clock::time_point now)
    {
        const auto move = *pending_move_;
        pending_move_.reset();
        const auto sample = realtime_pacer_->device_time_at(now);
        std::uint64_t next;
        {
            std::lock_guard lock { shared_->mach_mutex };
            next = shared_->next_panel_pulse(sample);
            // An edge report may go to both the app and a system recognizer.
            // While their reader is behind, combine one extra panel interval.
            // Keep reporting motion even if the wake remains unread.
            if (kernel_iokit::hid::arm64_touch_backlogged_locked(
                    *shared_, move.contact_id))
                next += shared_->display_period_ns;
        }
        next_move_report_ = realtime_pacer_->host_deadline_for(next);
        enqueue_input(move);
    }

    std::optional<std::chrono::steady_clock::time_point>
    Arm64Session::next_touch_deadline() const
    {
        const auto scheduled = touch_scheduler_.next_deadline();
        if (pending_move_ && (!scheduled || next_move_report_ < *scheduled))
            return next_move_report_;
        return scheduled;
    }

    void Arm64Session::enqueue_input(const kernel_iokit::hid::Arm64Input& input)
    {
        auto timestamp = counter_ticks();
        if (const auto* touch = std::get_if<TouchInput>(&input);
            realtime_pacer_ && touch && touch->host_sample_time) {
            // Keep the original velocity when a sample waited for a pulse.
            timestamp = VirtualClock::scale_ticks(
                realtime_pacer_->device_time_at(*touch->host_sample_time),
                nanoseconds_per_second, counter_frequency);
        }
        const bool queued =
            kernel_iokit::hid::enqueue_arm64_input(*shared_, input, timestamp);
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
        case LiveControlCommandKind::Processes: {
            const auto& filter = command.message;
            const bool numeric = !filter.empty() && filter.find_first_not_of("0123456789") == std::string::npos;
            std::uint32_t requested {};
            if (numeric && std::from_chars(filter.data(), filter.data() + filter.size(), requested).ec != std::errc {})
                requested = 0;
            std::ostringstream reply;
            reply << "[control] processes filter=" << std::quoted(filter);
            std::size_t matches = 0;
            {
                const std::lock_guard lock { shared_->mach_mutex };
                for (const auto& [pid, record] : shared_->processes) {
                    if (numeric ? pid != requested : record.command.find(filter) == std::string::npos &&
                            record.executable_path.find(filter) == std::string::npos)
                        continue;
                    const auto runnable = scheduler_.process_runnable_count(pid);
                    const auto state = record.exited ? "exited" : record.signal_stopped ? "signal-stopped"
                        : record.pid_suspended ? "suspended" : runnable ? "runnable" : "waiting";
                    reply << "\n[control] process pid=" << pid << " ppid=" << record.parent_pid
                          << " state=" << state << " runnable=" << runnable
                          << " pid-suspended=" << record.pid_suspended << " signal-stopped=" << record.signal_stopped
                          << " exit=" << record.exit_status << " signal=" << record.termination_signal
                          << " name=" << std::quoted(record.command) << " path=" << std::quoted(record.executable_path);
                    const auto& policy = *record.execution_policy;
                    reply << " type=" << static_cast<unsigned>(policy.type())
                          << " role=" << static_cast<int>(policy.role())
                          << " boosted=" << policy.importance()->boosted();
                    if (const auto thread = scheduler_.highest_priority_runnable_thread(pid)) {
                        if (const auto* info = scheduler_.find_info(*thread))
                            reply << " effective_base=" << info->effective_base_priority
                                  << " scheduled=" << info->scheduled_priority;
                    }
                    ++matches;
                }
            }
            reply << "\n[control] processes matches=" << matches;
            output_.marker(reply.str());
            break;
        }
        case LiveControlCommandKind::Status: {
            const auto frames = shared_->arm64_display->display().presented_frames();
            const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - started_;
            const auto shared = lanes_.stats();
            std::ostringstream status;
            status << "[control] arm64 processes=" << processes_.size() << " frames=" << frames
                   << " parallel_batches=" << lanes_.parallel_batches()
                   << " parallel_slices=" << lanes_.parallel_slices()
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
                perf_shared_start_ = lanes_.stats();
                perf_join_start_ = lanes_.profiled_join_time();
                perf_ui_slices_ = perf_boosted_slices_ = 0;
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
                const auto shared = lanes_.stats();
                arm64_perf_detail->shared_clears = shared.clears - perf_shared_start_.clears;
                const auto join = lanes_.profiled_join_time() - perf_join_start_;
                // Join is a subset of cpu_exec, including worker accounting.
                std::ostringstream report;
                report << perf_->finish()
                       << "\n[perf] worker_join_us=" << std::chrono::duration_cast<std::chrono::microseconds>(join).count()
                       << " ui_slices=" << perf_ui_slices_ << " boosted_slices=" << perf_boosted_slices_
                       << " shared_hits=" << shared.hits - perf_shared_start_.hits
                       << " shared_misses=" << shared.misses - perf_shared_start_.misses;
                perf_.reset();
                output_.marker(report.str());
            }
            break;
        case LiveControlCommandKind::Sensor:
            sensor_control(*shared_->sensors, command.message, output_);
            break;
        case LiveControlCommandKind::BatterySync: {
            const std::lock_guard lock { shared_->mach_mutex };
            kernel_iokit::battery::sync_locked(*shared_);
            break;
        }
        case LiveControlCommandKind::Help:
            output_.marker(
                "[control] touch, tap, drag/swipe x1 y1 x2 y2 [duration-ms] [steps], button, home, lock, "
                "click BUTTON COUNT, volume-up, volume-down, unlock, sensor ambient LUX, "
                "snapshot, status, ps [pid|name], perf-begin [label], perf-end, quit");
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
        if (pending_move_ && now >= next_move_report_)
            flush_pending_move(now);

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
        present_frame();
        // The main-thread event pump moves one queued frame per poll. Keep
        // draining the mailbox before blocking for a new event or deadline.
        if (display_presenter_ && display_presenter_->has_pending_presentation())
            return true;

        const bool control_open = control_ && !control_->closed();
        const auto graphics_epoch = gles_completion_generation();
        const bool graphics_wait = !gles_waiting_tasks_.empty() || scheduler_.host_await_count() != 0;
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
            if (scheduler_.runnable_count() || has_pending_task_wakes() || !waits_.registered.empty() ||
                waits_.changed(*shared_) ||
                (display_presenter_ && display_presenter_->has_pending_presentation()))
                return true;
        }
        const auto wait_start = probe ? std::chrono::steady_clock::now() : now;
        const bool file_wait = file_sync_.pending();
        if (!guest_deadline && !control_open && !display_presenter_ &&
            !next_touch_deadline() && button_scheduler_.empty() &&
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
        if (const auto touch = next_touch_deadline())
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
        if (scheduler_.runnable_count() != 0 || has_pending_task_wakes() ||
            !waits_.registered.empty() || waits_.changed(*shared_))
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
        if (const auto deadline = waits_.deadlines.next_deadline())
            consider_counter(*deadline);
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
                execution_frequency_, lanes_.placement(request.image.path));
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
                scheduler_, pid, std::move(memory), state, execution_frequency_,
                Arm64AsyncLanes::Placement { parent.cpu.code_cache(), parent.ui_image });
            if (pid < small_pids_.size())
                small_pids_[pid] = entry->second.get();
            auto& child = *entry->second;
            child.fork_family = parent.fork_family;
            auto inherited = parent.kernel->fork_process(*child.memory, pid, kind);
            if (inherited.error != 0) {
                discard(inherited.error);
                return;
            }
            child.kernel = std::move(inherited.kernel);
            child.dyld_image_info = parent.dyld_image_info;
            child.metal.inherit(parent.metal, *child.memory);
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
        Arm64AsyncLanes::Placement placement {};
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
            initialize_arm64_commpage(
                *memory, device_, shared_->darwin_version);
            // Allocate a cold slab while the original image is still intact.
            if (request.replace)
                placement = lanes_.placement(request.image.path);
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
        parent.metal.reset();
        parent.public_read_sources.clear();
        parent.gles.flush_shared_publications();
        parent.gles.reset(parent.cpu);
        parent.last_gles_thread.reset();
        parent.memory->replace_contents(*memory);
        parent.cpu.select_code_cache_for_exec(placement.cache);
        parent.ui_image = placement.ui;
        parent.fork_family = caller.process;
        std::erase(gles_waiting_tasks_, caller.process);
        shared_->arm64_display->retire_process(caller.process);
        kernel_iokit::hid::retire_arm64_input(*shared_, caller.process);
        parent.kernel->finish_exec(request);
        parent.dyld_image_info = mapped.dyld_image_info;
        publish_executable_metadata(*shared_, caller.process, mapped);
        scheduler_.replace_process_threads(
            caller, parent.kernel->task_base_priority());
        clear_cpu_limits(caller.process);
        parent.threads.reset_after_exec(
            caller.thread, parent.cpu, initial_state(mapped));
        install_task_policy(parent, caller.thread);
        parent.last_svc.reset();
        if (request.start_suspended)
            scheduler_.suspend_process(caller.process);
        output_.marker(
            "[process] arm64 exec pid=" + std::to_string(caller.process) +
            " binary=" + request.image.path);
        release_vfork_caller(parent);
        return 0;
    }

    std::uint64_t Arm64Session::prepare_slice(const XnuScheduledSlice& slice, const Arm64RunProgress& progress)
    {
        const auto [pid, slot] = slice.thread;
        auto& process = *lookup_process(pid);
        auto& cpu = process.cpu;
        // Keep each VM's current register file resident. A CPU migration
        // or intervening owner still loses the local exclusive reservation.
        auto& owner = processor_owners_[slice.processor];
        if (process.threads.active_slot() != slot)
            process.threads.activate(slot, cpu);
        else if (owner != pid || process.last_processor != slice.processor)
            cpu.clear_exclusive_state();
        owner = pid;
        process.last_processor = slice.processor;
        process.kernel->select_thread(slot);
        cpu.advance_execution_clock_to(execution_clock_);

        auto slice_limit = std::min(arm64_run_quantum(realtime_pacer_.has_value()), slice.tick_budget);
        const auto ledger = cpu_limits_.find(slice.thread);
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
        process.kernel->prepare_signal_delivery(cpu);
        if (process.public_api)
            process.public_api->prepare_thread(slot);
        return quantum;
    }

    std::chrono::steady_clock::time_point Arm64Session::continuation_limit(
        std::chrono::steady_clock::time_point round_start) const
    {
        auto limit = std::min({ graphics_deadline_, *next_wait_poll_, next_wait_refresh_,
            next_input_, next_control_, next_device_, round_start + slice_local_window });
        // The selected lanes are already off the run queues. Preserve the
        // age-grant check when other runnable threads are still waiting.
        if (scheduler_.runnable_count())
            limit = std::min(limit, next_fair_check_);
        if (next_broad_probe_ > round_start && waits_.changed(*shared_))
            limit = std::min(limit, next_broad_probe_);
        if (const auto touch = next_touch_deadline())
            limit = std::min(limit, *touch);
        if (const auto button = button_scheduler_.next_deadline())
            limit = std::min(limit, *button);
        if (const auto deadline = waits_.deadlines.next_deadline())
            limit = std::min(limit,
                realtime_pacer_->host_deadline_for(counter_nanoseconds(*deadline)));
        return limit;
    }

    Arm64SliceRun Arm64Session::execute_slice(const XnuScheduledSlice& slice, std::uint64_t quantum,
        std::uint64_t origin, const Arm64RunProgress& progress,
        std::chrono::steady_clock::time_point round_start, Cpu64::Execution execution,
        std::optional<std::chrono::steady_clock::time_point> local_deadline)
    {
        const auto [pid, slot] = slice.thread;
        auto& process = *lookup_process(pid);
        auto& cpu = process.cpu;
        auto& kernel = *process.kernel;
        // Deterministic execution keeps every original scheduling boundary.
        const bool allow_local = realtime_pacer_ && !progress.preferred;
        // Reuse the parallel batch's snapshot. Serial slices need no
        // deadline lookup until they actually attempt a continuation.
        const auto continuation_deadline = [&] {
            if (!local_deadline)
                local_deadline = continuation_limit(round_start);
            return *local_deadline;
        };
        unsigned local_calls = 0;
        unsigned local_gl = 0;
        bool check_time_next = false;
        bool gles_dispatched = false;
        bool tried_leaf = false;
        auto guard_epoch = observed_gles_completion_;
        const auto graphics_changed = [&] {
            const auto before = guard_epoch;
            const bool may_progress = arm64_graphics_may_progress(guard_epoch,
                gles_completion_generation(), gles_waiting_tasks_, [&](std::uint32_t task) {
                    auto* owner = lookup_process(task);
                    return !owner || owner->gles.host_call_may_progress();
                });
            if (arm64_perf_detail && guard_epoch != before)
                ++arm64_perf_detail->guard_graphics_filtered;
            return may_progress;
        };
        bool checked_preemption = false;
        bool equal_peer = false;
        const auto preempt = [&] {
            // Only the coordinator mutates the run queues. Local traps and
            // leaves cannot change them. Reuse the first successful check
            // until commit, but still poll asynchronous sources every time.
            if (checked_preemption)
                return false;
            checked_preemption = true;
            return scheduler_.preemption_for(slice.thread, slice.processor,
                progress.continued_lanes, &equal_peer) != XnuPreemption::None;
        };
        const auto guard = [&](bool check_time) {
            const bool waiter = !gles_waiting_tasks_.empty() && scheduler_.host_await_count() != 0;
            const auto reason = arm64_slice_guard(has_pending_task_wakes(), host_.stop_requested(),
                waiter, graphics_changed, preempt,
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
            // The one-shot HLE fetch bypass is installed only on entry.
            if (prior_slice_ticks)
                kernel.prepare_signal_delivery(cpu);
            // Parallel execution is already inside the batch's CPU timer.
            std::optional<Arm64Timer> cpu_timer;
            if (execution == Cpu64::Execution::Serial && arm64_perf)
                cpu_timer.emplace(Arm64Phase::Cpu);
            if (kernel.exited())
                return Cpu64RunResult {};
            auto stop = cpu.run_scheduled(remaining, lane_origin, prior_slice_ticks, execution);
            prior_slice_ticks += stop.ticks_consumed;
            return stop;
        };
        auto outcome = run_arm64_slice(quantum, origin, run,
            [&](std::uint32_t svc) {
                if (!allow_local || local_calls >= maximum_slice_local_calls) {
                    if (arm64_perf_detail && local_calls >= maximum_slice_local_calls)
                        ++arm64_perf_detail->limit_exits;
                    return false;
                }
                // Reject ineligible traps before querying the scheduler or
                // sampling the clock. Every continuation still passes both.
                auto& state = cpu.state();
                const bool eligible = svc == Arm64HostGles::gateway_svc ||
                    (svc == UserlandHleRegistry64::call_svc && process.public_api) ||
                    (svc == 0x80U && arm64_slice_local_syscall(state));
                if (!eligible)
                    return false;
                if (!guard(std::exchange(check_time_next, false) ||
                        (local_calls == 0 && (prior_slice_ticks >= arm64_poll_quantum ||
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
        outcome.local_gl = local_gl;
        outcome.gles_dispatched = gles_dispatched;
        outcome.tried_leaf = tried_leaf;
        return outcome;
    }

    void Arm64Session::execute_parallel(std::span<const XnuScheduledSlice> slices,
        std::uint64_t origin, Arm64RunProgress& progress, std::chrono::steady_clock::time_point round_start)
    {
        const auto started = execution_clock_;
        std::array<Arm64AsyncLanes::Job, Arm64AsyncLanes::maximum> jobs;
        std::size_t coordinator = 0;
        int priority = -1;
        for (std::size_t i = 0; i < slices.size(); ++i) {
            const auto& slice = slices[i];
            auto& process = *lookup_process(slice.thread.process);
            jobs[i].budget = prepare_slice(slice, progress);
            jobs[i].origin = origin;
            if (process.kernel->exited())
                continue;
            jobs[i].cpu = &process.cpu;
            jobs[i].leaves = process.public_api.get();
            // A renderer often has no outstanding ticket between draws.
            // Prefer its actual issuing thread over another thread in the task.
            const int score = process.gles.has_pending_host_call() ? 0
                : process.last_gles_thread == slice.thread.thread ? 4
                : process.gles.has_pipelined_work() ? 3
                : process.last_gles_thread ? 2 : process.interactive_ui ? 1 : 0;
            if (score > priority) {
                coordinator = i;
                priority = score;
            }
        }
        // Snapshot scheduling decisions before publishing any job. No
        // worker accesses live scheduler, signal, host or graphics queues.
        std::optional<std::chrono::steady_clock::time_point> local_deadline;
        if (realtime_pacer_) {
            if (!progress.preferred && !has_pending_task_wakes() &&
                (!scheduler_.host_await_count() || gles_completion_generation() == observed_gles_completion_))
                local_deadline = continuation_limit(round_start);
            const auto* leader = priority > 0 ? scheduler_.find_info(slices[coordinator].thread) : nullptr;
            for (std::size_t i = 0; i < slices.size(); ++i) {
                if (i == coordinator || !jobs[i].cpu)
                    continue;
                jobs[i].realtime = true;
                const auto& peer = *lookup_process(slices[i].thread.process);
                // Keep the existing background cap independent of the
                // cooperative checks inside each worker's native poll.
                bool background = false;
                if (leader && !peer.interactive_ui && !peer.boosted) {
                    const auto* info = scheduler_.find_info(slices[i].thread);
                    background = info && info->scheduled_priority < leader->scheduled_priority;
                    if (background)
                        jobs[i].budget = std::min(jobs[i].budget, arm64_poll_quantum / 2);
                }
                if (!local_deadline || peer.kernel->pending_signal_delivery())
                    continue;
                bool equal_peer = false;
                if (scheduler_.preemption_for(slices[i].thread, slices[i].processor,
                        progress.continued_lanes, &equal_peer) == XnuPreemption::None) {
                    jobs[i].deadline = *local_deadline;
                    jobs[i].continue_budget = !background && !equal_peer;
                }
            }
        }
        // Only move the jobs. Keep prepare and commit in reservation order.
        // General HLE, kernel calls and GL dispatch remain on the coordinator.
        if (coordinator)
            std::swap(jobs[0], jobs[coordinator]);
        lanes_.run(std::span { jobs }.first(slices.size()), [&](std::uint64_t quantum) {
            return execute_slice(slices[coordinator], quantum, origin, progress, round_start,
                Cpu64::Execution::Concurrent, local_deadline);
        });
        if (coordinator)
            std::swap(jobs[0].result, jobs[coordinator].result);
        for (std::size_t i = 0; i < slices.size(); ++i) {
            progress.pending_commits = slices.subspan(i + 1);
            commit_slice(slices[i], started, progress, jobs[i].result);
        }
    }

    void Arm64Session::commit_slice(const XnuScheduledSlice& slice, std::uint64_t slice_started_at,
        Arm64RunProgress& progress, const Arm64SliceRun& run)
    {
        const auto [pid, slot] = slice.thread;
        auto& process = *lookup_process(pid);
        auto& cpu = process.cpu;
        auto& kernel = *process.kernel;
        const auto& [result, consumed, local_gl, gles_dispatched, tried_leaf] = run;
        if (local_gl || result.svc == Arm64HostGles::gateway_svc)
            process.last_gles_thread = slot;
        if (arm64_perf) {
            ++arm64_perf->slices;
            perf_ui_slices_ += process.interactive_ui;
            perf_boosted_slices_ += process.boosted;
            arm64_perf->local_gl += local_gl;
            arm64_perf->faults += result.fault.has_value();
            if (!result.svc)
                ++arm64_perf_detail->no_svc;
            else if (*result.svc == Arm64HostGles::gateway_svc)
                ++arm64_perf_detail->gl_exits;
            else {
                const auto& state = std::as_const(cpu).state();
                if (*result.svc == UserlandHleRegistry64::call_svc)
                    arm64_perf_detail->hle_call(state.pc - 4U, false);
                else
                    arm64_perf_detail->syscall(static_cast<std::int32_t>(state.x[16]),
                        state.x[0], state.x[3], false);
            }
        }
        progress.ticks += consumed;
        cpu.advance_execution_clock_to(execution_clock_);
        execution_clock_ = cpu.execution_clock_ticks();
        if (progress.shutdown) {
            scheduler_.complete_slice(slice.thread, consumed,
                XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred);
            return;
        }
        if (!realtime_pacer_)
            shared_->clock.advance_to(counter_nanoseconds(cpu.counter_ticks()));
        else if (result.svc)
            synchronize_realtime_scheduler(scheduler_ticks());
        if ((result.fault || result.exception || (!result.svc && result.ticks_consumed == 0)) &&
            !kernel.exited()) {
            const auto error = describe_cpu_error(
                slice.thread, std::as_const(cpu).state(), result, process.last_svc);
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
            auto& state = cpu.state();
            const Arm64Timer svc { Arm64Phase::Svc };
            // Darwin SVCs cannot match either userland gateway. Avoid the
            // graphics policy query and both dispatchers on the common path.
            const auto immediate = *result.svc;
            const bool handled = immediate != 0x80U &&
                ((immediate == UserlandHleRegistry64::call_svc && process.public_api &&
                     process.public_api->dispatch(immediate, slot, tried_leaf)) ||
                    (immediate == Arm64MetalBridge::gateway_svc &&
                        process.metal.dispatch(state, slot, pid,
                            *shared_->arm64_display, kernel.gpu_denied())) ||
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
                if (!realtime_pacer_)
                    next_guest_device_ = 0; // Traps can install new device deadlines.
                else if (number == -31 || number == -32 || number == -93) {
                    if (const auto deadline = kernel.mach_device_deadline())
                        next_device_ = std::min(next_device_, realtime_pacer_->host_deadline_for(*deadline));
                    if (shared_->ambient_light_input.schedule_generation() != ambient_schedule_)
                        next_device_ = {};
                }
                progress.shutdown = kernel.take_shutdown_request();
                if (const auto started = kernel.take_started_thread()) {
                    process.threads.add(*started);
                    apply_legacy_background(process, started->slot);
                }
                thread_exited = kernel.take_thread_termination();
                thread_blocked = kernel.take_thread_block();
                fork_request = kernel.take_fork_request();
                thread_blocked |= fork_request == Arm64ForkKind::Vfork;
                request = kernel.take_process_request();
                schedule_request = kernel.take_scheduler_request();
                // Blocking calls install a new wait. Nonblocking Mach traps
                // publish completions through the target list or IPC journal.
                // BSD calls can also change another thread's descriptors.
                if (!kernel.exited() &&
                    (thread_blocked || thread_exited ||
                        process.observed_wait_revision != kernel.wait_summary_revision() ||
                        kernel.has_pending_workitems())) {
                    waits_.update(pid, kernel.wait_sources(), kernel.next_thread_deadline());
                    process.observed_wait_revision = kernel.wait_summary_revision();
                }
            }
        }
        present_frame();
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
        if (completion == XnuSliceCompletion::HostAwait ||
            ((result.svc == Arm64HostGles::gateway_svc || local_gl != 0) && process.gles.has_pipelined_work())) {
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
        // Dispatch may have installed or replaced this thread's ledger.
        const auto ledger = cpu_limits_.find(slice.thread);
        if (thread_exited) {
            if (file_sync_.pending())
                file_sync_.abandon_thread(pid, slot);
            if (ledger != cpu_limits_.end())
                cpu_limits_.erase(ledger);
            process.metal.forget_thread(slot);
            process.gles.forget_thread(slot);
            if (process.last_gles_thread == slot)
                process.last_gles_thread.reset();
            if (process.public_api)
                process.public_api->forget_thread(slot);
            process.threads.retire(slot, cpu);
        } else if (ledger != cpu_limits_.end() && slice_started_at >= ledger->second.installed_at) {
            // The call installing the ledger ended this slice, after its work.
            ledger->second.charged += consumed;
        }
        if (progress.shutdown)
            return;
        if (const auto signal = kernel.take_process_signal()) {
            for (const auto target : signal->targets) {
                auto* recipient = lookup_process(target);
                if (!recipient)
                    continue;
                auto& task = *recipient;
                task.kernel->post_process_signal(
                    signal->number, pid, signal->target_thread);
                if (!task.kernel->exited()) {
                    const std::lock_guard lock { shared_->mach_mutex };
                    pending_task_wakes_->note(target);
                }
                // A peer killed after the barrier has already run. Charge
                // its ticks and suppress its trap before retiring its VM.
                if (target != pid && task.kernel->exited() &&
                    !std::ranges::any_of(progress.pending_commits, [target](const auto& pending) {
                        return pending.thread.process == target;
                    }))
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
        if (kernel.exited())
            retire_exited_process(pid, process);
    }

    void Arm64Session::run()
    {
        if (shared_->battery) {
            const std::lock_guard lock { shared_->mach_mutex };
            kernel_iokit::battery::sync_locked(*shared_);
        }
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
        Arm64RunProgress progress {};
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
        constexpr auto fair_interval = std::chrono::milliseconds { 1 };
        constexpr auto ui_fair_interval = std::chrono::milliseconds { 4 };
        constexpr auto frame_activity = std::chrono::milliseconds { 50 };
        next_fair_check_ = next_round + fair_interval;
        auto last_fair_turn = next_round;
        frame_active_until_ = next_round;
        std::uint64_t observed_frames = 0;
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
            sync_dirty_policies();
            auto preferred = std::exchange(progress.preferred, std::nullopt);
            // Sample display progress even in headless control sessions.
            // Defer age grants only while a recent presenter has runnable
            // UI work. Recheck every millisecond so a blocked client can
            // promptly get service from a port without importance donation.
            if (realtime_pacer_ && !preferred && next_round >= next_fair_check_) {
                next_fair_check_ = next_round + fair_interval;
                const auto frames = shared_->arm64_display->display().presented_frames();
                if (frames != observed_frames) {
                    observed_frames = frames;
                    frame_active_until_ = next_round + frame_activity;
                }
                if (scheduler_.runnable_count() > scheduler_.processor_count() &&
                    scheduler_.highest_runnable_priority() < xnu::scheduler::realtime_base_priority) {
                    const bool defer = next_round < frame_active_until_ &&
                        next_round - last_fair_turn < ui_fair_interval &&
                        std::ranges::any_of(processes_, [&](const auto& entry) {
                            return entry.second->interactive_ui &&
                                scheduler_.highest_priority_runnable_thread(entry.first).has_value();
                        });
                    if (!defer) {
                        preferred = scheduler_.oldest_runnable_thread_except();
                        last_fair_turn = next_round;
                    }
                }
            }
            const auto slices = round.select(
                preferred, remaining,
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
            const auto valid = [&](const XnuScheduledSlice& slice) {
                const auto info = scheduler_.dispatch_info(slice.thread);
                return info && info->state == XnuThreadState::Running &&
                    (!info->bound_processor || *info->bound_processor == slice.processor);
            };
            for (auto pending = slices; !pending.empty();) {
                const auto& first = pending.front();
                // An earlier commit can suspend, replace or exit a task.
                if (multicore && (!should_run() || !valid(first))) {
                    scheduler_.complete_slice(first.thread, 0,
                        XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred);
                    pending = pending.subspan(1);
                    continue;
                }

                // Only admit a contiguous prefix. Commits preserve scheduler
                // order, and every remaining reservation is checked afresh.
                std::size_t count = 1;
                while (count < std::min(lanes_.size(), pending.size())) {
                    const auto& next = pending[count];
                    if (!valid(next))
                        break;
                    const auto& candidate = *lookup_process(next.thread.process);
                    if (std::ranges::any_of(pending.first(count), [&](const auto& peer) {
                            const auto& other = *lookup_process(peer.thread.process);
                            return candidate.fork_family == other.fork_family ||
                                candidate.cpu.code_cache() == other.cpu.code_cache();
                        }))
                        break;
                    ++count;
                }
                if (count > 1) {
                    execute_parallel(pending.first(count), origin, progress, round_start);
                } else {
                    const auto started = execution_clock_;
                    const auto quantum = prepare_slice(first, progress);
                    const auto run = execute_slice(first, quantum, origin, progress, round_start,
                        Cpu64::Execution::Serial);
                    commit_slice(first, started, progress, run);
                }
                pending = pending.subspan(count);
                if (!progress.shutdown) {
                    next_round = sample_round();
                    if (wake_threads(next_round, true, progress.preferred))
                        next_round = sample_round();
                }
            }
        }

        present_frame();
        if (frame_writer_)
            frame_writer_->finish();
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
    device.input.system_gestures.unlock_interaction =
        configuration.unlock_interaction;
    if (options.baseband_input)
        device.baseband.transport = BasebandTransport::Virtual;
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
    {
        Arm64Session session { options, configuration, std::move(device),
            public_model, display.get(), host, output };
        host.run_guest_control(true, [&](bool) { session.run(); });
    }
    persist_session_device_state(options.rootfs, device_state, output);
}

} // namespace ilemu::runtime_detail
