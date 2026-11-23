// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_session.hpp"

#include "arm64_execution_round.hpp"
#include "arm64_gles_bridge.hpp"
#include "arm64_process_image.hpp"
#include "arm64_thread_contexts.hpp"
#include "debug/control_channel.hpp"
#include "device_state/darwin_configuration.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/dyld_shared_cache.hpp"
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
#include "runtime/boot_options.hpp"
#include "runtime/live_button_scheduler.hpp"
#include "runtime/live_touch_scheduler.hpp"
#include "runtime/realtime_pacer.hpp"
#include "runtime/session_host.hpp"
#include "sensor_control.hpp"
#include "session_device_state.hpp"
#include "storage/lockdown_hle64.hpp"

#include <algorithm>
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
#include <thread>
#include <utility>
#include <variant>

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

    constexpr std::uint64_t run_quantum = 16'384;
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
            const Arm64State& state, std::uint32_t execution_frequency)
            : memory { std::move(address_space) }
            , cpu { *memory, counter_frequency, execution_frequency }
            , threads { scheduler, pid, state }
        {
        }

        std::unique_ptr<AddressSpace64> memory;
        Cpu64 cpu;
        Arm64ThreadContexts threads;
        Arm64GlesBridge gles;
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
    };

    class Arm64Session {
    public:
        Arm64Session(const BootOptions& options,
            const DarwinConfiguration& configuration, DeviceModel device,
            std::shared_ptr<const LockdownPublicModel> public_model,
            SessionHost& host, Output& output);
        void run();

    private:
        void execute_slice(const XnuScheduledSlice& slice,
            std::uint64_t origin, Arm64RunProgress& progress);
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
        void advance_device_time(std::uint64_t execution_deadline);
        void synchronize_touch_time();
        bool service_next_idle_deadline(bool pace_idle);
        void wake_threads(bool coalesce = false);
        void clear_cpu_limits(std::uint32_t pid);
        std::size_t resident_guest_pages() const;
        void update_vm_pressure_locked();
        void configure_kernel(Arm64Process& process);
        void install_gles(Arm64Process& process, std::uint32_t slide);
        void install_public_api(Arm64Process& process, std::uint32_t slide);
        void register_host_io_wake();
        void present_frame();
        void deliver_input(const kernel_iokit::hid::Arm64Input& input);
        void press(SystemButton button);
        void poll_input();
        void control_command(const LiveControlCommand& command);
        bool wait_for_host_input(bool pace_idle,
            std::optional<std::uint64_t> guest_deadline = std::nullopt);

        const BootOptions& options_;
        DeviceModel device_;
        SessionHost& host_;
        Output& output_;
        std::shared_ptr<KernelSharedState> shared_;
        std::shared_ptr<const LockdownPublicModel> public_model_;
        std::optional<LockdownPublicFunctions64> public_functions_;
        bool public_functions_probed_ { };
        std::optional<Arm64GlesBridge::Functions> gles_functions_;
        bool gles_profile_probed_ { };
        std::optional<DisplayFrame> pending_frame_;
        std::unique_ptr<DisplayPresenter> display_presenter_;
        std::unique_ptr<FrameFilePresenter> frame_file_presenter_;
        std::unique_ptr<ControlChannel> control_;
        LiveTouchScheduler touch_scheduler_;
        LiveButtonScheduler button_scheduler_;
        bool control_quit_ { };
        const std::uint32_t execution_frequency_;
        XnuScheduler scheduler_ { execution_frequency_ /
                                       xnu::scheduler::default_preemption_rate,
            execution_frequency_ / xnu::scheduler::scheduler_ticks_per_second,
            device_.processor.topology.logical_cpu_count, execution_frequency_ };
        std::map<std::uint32_t, std::unique_ptr<Arm64Process>> processes_;
        std::map<XnuThreadId, ThreadCpuLedger> cpu_limits_;
        std::uint64_t vm_pressure_sample_at_ { };
        std::uint32_t next_pid_ { initial_pid + 1U };
        // Absolute CPU-rate time, including idle time. Transferring this
        // clock between CPU contexts preserves sub-counter-tick time.
        std::uint64_t execution_clock_ { VirtualClock::scale_ticks(
            VirtualClock::default_initial_time, nanoseconds_per_second,
            execution_frequency_, true) };
        std::uint64_t host_idle_fraction_ { };
        std::optional<std::chrono::steady_clock::time_point> next_wait_poll_;
        std::optional<RealtimePacer> touch_clock_;
    };

    Arm64Session::Arm64Session(const BootOptions& options,
        const DarwinConfiguration& configuration, DeviceModel device,
        std::shared_ptr<const LockdownPublicModel> public_model,
        SessionHost& host, Output& output)
        : options_ { options }
        , device_ { std::move(device) }
        , host_ { host }
        , output_ { output }
        , shared_ { std::make_shared<KernelSharedState>(configuration.version,
              configuration.identity.operating_system_release,
              configuration.version_name) }
        , public_model_ { std::move(public_model) }
        , execution_frequency_ { device_.processor.frequency_hz() }
    {
        scheduler_.synchronize_time(execution_clock_);
        shared_->darwin_kernel_identity = configuration.identity;
        // Install the radio with this session's network policy before the
        // first process is allowed to discover its hardware.
        if (device_.identity.board_config == "N51AP")
            shared_->arm64_wifi_state =
                kernel_network::create_arm64_wifi_radio(options_.network);
        shared_->sensors = host.sensors();
        if (!shared_->sensors)
            shared_->sensors = std::make_shared<SensorInput>();
        if (options.display_geometry) {
            const auto previous = device_.screen.panel;
            device_.screen.panel = *options.display_geometry;
            if (device_.screen.user_interface.width == previous.width &&
                device_.screen.user_interface.height == previous.height)
                device_.screen.user_interface = device_.screen.panel;
        }
        shared_->arm64_display =
            std::make_shared<Arm64DisplayResources>(device_.screen.panel);
        if (options.windowed || options.frame_output) {
            shared_->arm64_display->display().set_presenter(
                [this](
                    DisplayFrame frame) { pending_frame_ = std::move(frame); });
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
            execution_frequency_);
        process->kernel = std::make_unique<Arm64DarwinKernel>(*process->memory,
            output, options.rootfs, shared_, ProcessContext { }, device_);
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
        processes_.emplace(initial_pid, std::move(process));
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
        const bool use_host_contexts = options_.gles_backend != GlesBackend::Auto;
        if (!gles_profile_probed_) {
            gles_profile_probed_ = true;
            const auto cache = DyldSharedCache::parse(
                options_.rootfs /
                "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64");
            if (cache)
                gles_functions_ = Arm64GlesBridge::resolve(*cache, use_host_contexts);
            if (use_host_contexts &&
                (!gles_functions_ || !gles_functions_->host))
                output_.marker("[gles] ARM64 host context ABI unavailable");
        }
        if (gles_functions_)
            process.gles.install(*process.memory, *gles_functions_, slide,
                use_host_contexts, &output_);
    }

    void Arm64Session::install_public_api(
        Arm64Process& process, std::uint32_t slide)
    {
        // Preserve does not resolve exports, allocate a registry or install
        // fetch gates. Every public query continues through the firmware.
        if (!public_model_ || process.public_api)
            return;
        if (!public_functions_probed_) {
            public_functions_probed_ = true;
            const auto cache = DyldSharedCache::parse(
                options_.rootfs /
                "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64");
            if (cache)
                public_functions_ = resolve_lockdown_public_functions64(*cache);
        }
        if (!public_functions_)
            return;
        auto registry = std::make_unique<UserlandHleRegistry64>(
            *process.memory, process.cpu, process.kernel->pid());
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

    void Arm64Session::wake_threads(bool coalesce)
    {
        synchronize_touch_time();
        for (auto& [thread, ledger] : cpu_limits_) {
            ledger.refill(execution_clock_);
            const bool exhausted = ledger.charged >= ledger.allowance;
            if (exhausted && !ledger.held)
                ledger.held = scheduler_.suspend_thread(thread, XnuThreadSuspension::CpuLimit);
            else if (!exhausted && ledger.held) {
                scheduler_.resume_thread(thread, XnuThreadSuspension::CpuLimit);
                ledger.held = false;
            }
        }
        // Interactive execution can enter the kernel several times within a
        // single host polling interval. Coalesce scans while another thread
        // can run. Input, idle waits and explicit handoffs poll immediately.
        if (next_wait_poll_) {
            const auto now = std::chrono::steady_clock::now();
            if (coalesce && scheduler_.runnable_count() != 0 && now < *next_wait_poll_)
                return;
            *next_wait_poll_ = now + std::chrono::microseconds { 250 };
        }
        const auto timestamp = counter_ticks();
        {
            std::lock_guard lock { shared_->mach_mutex };
            mach_timer::deliver_due_locked(
                *shared_, shared_->clock.now(), output_);
            deliver_due_clock_alarms_locked(*shared_, shared_->clock.now());
            kernel_iokit::display::deliver_due_vsync_locked(
                *shared_, shared_->clock.now());
            kernel_iokit::display::deliver_due_arm64_swap_waits_locked(
                *shared_, shared_->clock.now());
            kernel_iokit::hid::deliver_arm64_ambient_light_locked(
                *shared_, timestamp,
                [&](std::uint32_t pid) -> AddressSpace64* {
                    const auto process = processes_.find(pid);
                    return process == processes_.end()
                               ? nullptr
                               : process->second->memory.get();
                });
            update_vm_pressure_locked();
        }
        kernel_network::deliver_due_arm64_wifi_scan(*shared_, shared_->clock.now());
        for (auto& [pid, process] : processes_) {
            for (const auto slot : process->gles.complete_host_calls())
                static_cast<void>(scheduler_.make_runnable({ pid, slot }));
            for (const auto& wake :
                process->kernel->collect_ready_threads(timestamp)) {
                const XnuThreadId thread { pid, wake.slot };
                if (!scheduler_.contains(thread))
                    continue;
                process->threads.complete_wait(
                    wake.slot, process->cpu, wake.x0, wake.carry);
                static_cast<void>(scheduler_.wake_thread(thread));
            }
            while (const auto start = process->kernel->take_workqueue_start(scheduler_)) {
                if (start->reuse)
                    process->threads.restart(*start, process->cpu);
                else
                    process->threads.add(*start);
            }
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

    void Arm64Session::update_vm_pressure_locked()
    {
        if (execution_clock_ < vm_pressure_sample_at_)
            return;
        vm_pressure_sample_at_ = execution_clock_ + execution_frequency_;
        const auto& notes = shared_->kevent_notifications;
        if (!notes || !notes->has_vm_pressure_watches())
            return;
        notes->update_vm_pressure(
            shared_->device_ram_bytes / AddressSpace64::page_size,
            resident_guest_pages(), [this](std::uint32_t pid) -> std::size_t {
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
        auto& kernel = *process.kernel;
        kernel.set_host_network_policy(options_.network);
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
                const auto now = execution_clock_;
                const auto period = VirtualClock::scale_ticks(interval_ns,
                    nanoseconds_per_second, execution_frequency_, true);
                const auto allowance_ns = static_cast<std::uint64_t>(interval_ns) *
                    percent / 100U;
                const auto allowance = VirtualClock::scale_ticks(
                    allowance_ns, nanoseconds_per_second, execution_frequency_);
                try {
                    cpu_limits_.insert_or_assign(thread, ThreadCpuLedger {
                        now, now + period, period, allowance });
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
        const auto notify =
            [display = display_presenter_.get(), control = control_.get()] {
                if (display)
                    display->wake_event_wait();
                if (control)
                    control->wake_event_wait();
            };
        set_gles_completion_wake(notify);
        if (options_.network != HostNetworkPolicy::Isolated)
            HostSocketEvents::instance().set_wake(notify);
    }

    void Arm64Session::present_frame()
    {
        if (!pending_frame_)
            return;
        if (options_.frame_output) {
            if (!frame_file_presenter_)
                frame_file_presenter_ = std::make_unique<FrameFilePresenter>(
                    *options_.frame_output);
            frame_file_presenter_->present(*pending_frame_);
        }
        if (options_.windowed) {
            if (!display_presenter_) {
                auto device = device_;
                device.screen.panel =
                    shared_->arm64_display->display().geometry();
                device.screen.user_interface = shared_->user_interface_geometry;
                display_presenter_ = host_.create_display(device);
                if (!display_presenter_)
                    throw std::runtime_error {
                        "host did not provide a display presenter"
                    };
                register_host_io_wake();
            }
            display_presenter_->present(std::move(*pending_frame_));
        }
        pending_frame_.reset();
    }

    void Arm64Session::synchronize_touch_time()
    {
        if (!touch_clock_)
            return;
        const auto now = VirtualClock::scale_ticks(
            touch_clock_->allowed_device_monotonic_time(),
            nanoseconds_per_second, execution_frequency_);
        if (now > execution_clock_)
            advance_device_time(now);
    }

    void Arm64Session::deliver_input(const kernel_iokit::hid::Arm64Input& input)
    {
        bool queued = false;
        synchronize_touch_time();
        const auto timestamp = counter_ticks();
        for (auto& [pid, process] : processes_) {
            queued = kernel_iokit::hid::enqueue_arm64_input(
                         *process->memory, *shared_, pid, input, timestamp) ||
                     queued;
        }
        output_.marker(queued
                           ? "[input] queued to ARM64 HID"
                           : "[input] no ARM64 HID queue accepted the event");
        if (const auto* touch = std::get_if<TouchInput>(&input);
            touch && next_wait_poll_) {
            // HID reports and the guest's gesture timers share the hardware
            // clock. Preserve the duration of a physical contact while guest
            // CPU work would otherwise compress it into a few ticks.
            if (touch->phase == TouchPhase::Down && queued)
                touch_clock_.emplace(
                    counter_nanoseconds(timestamp), options_.time_dilation);
            else if (touch->phase == TouchPhase::Up || touch->phase == TouchPhase::Cancel)
                touch_clock_.reset();
        }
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
        case LiveControlCommandKind::Status:
            output_.marker(
                "[control] arm64 processes=" +
                std::to_string(processes_.size()) + " frames=" +
                std::to_string(
                    shared_->arm64_display->display().presented_frames()));
            break;
        case LiveControlCommandKind::Sensor:
            sensor_control(*shared_->sensors, command.message, output_);
            break;
        case LiveControlCommandKind::Help:
            output_.marker(
                "[control] touch, tap, swipe, button, home, lock, "
                "volume-up, volume-down, unlock, sensor ambient LUX, "
                "snapshot, status, quit");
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

    void Arm64Session::poll_input()
    {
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
        if (control_) {
            for (const auto& command : control_->poll()) {
                control_command(command);
                if (control_quit_)
                    break;
            }
        }
    }

    bool Arm64Session::wait_for_host_input(bool pace_idle,
        std::optional<std::uint64_t> guest_deadline)
    {
        const bool control_open = control_ && !control_->closed();
        const auto graphics_epoch = gles_completion_generation();
        const bool graphics_wait = scheduler_.host_await_count() != 0;
        if (graphics_wait) {
            wake_threads();
            if (scheduler_.runnable_count())
                return true;
        }
        const bool host_socket_wait = std::ranges::any_of(processes_,
            [](const auto& entry) {
                return entry.second->kernel->has_pending_host_socket_io();
            });
        if (!guest_deadline && !control_open && !display_presenter_ &&
            touch_scheduler_.empty() && button_scheduler_.empty() &&
            !host_socket_wait && !graphics_wait)
            return false;
        const auto now = std::chrono::steady_clock::now();
        auto deadline = now + std::chrono::milliseconds { 16 };
        if (const auto touch = touch_scheduler_.next_deadline())
            deadline = std::min(deadline, *touch);
        if (const auto button = button_scheduler_.next_deadline())
            deadline = std::min(deadline, *button);
        auto duration =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::max(
                deadline - now, std::chrono::steady_clock::duration::zero()));
        // Only idle host time uses the interactive scale. Instruction and
        // scheduler CPU accounting keep the configured virtual CPU rate.
        const auto rate = nanoseconds_per_second *
            (pace_idle ? std::max(options_.time_dilation, 1U) : 1U);
        if (guest_deadline) {
            const auto remaining = static_cast<__uint128_t>(
                *guest_deadline - execution_clock_) * rate - host_idle_fraction_;
            const auto host_delay =
                (remaining + execution_frequency_ - 1U) / execution_frequency_;
            duration = std::chrono::nanoseconds {
                static_cast<std::chrono::nanoseconds::rep>(
                    std::min<__uint128_t>(duration.count(), host_delay)) };
        }
        if (control_open)
            control_->wait_for(duration);
        else if (display_presenter_) {
            if (!display_presenter_->wait_for_event(duration))
                control_quit_ = true;
        } else if (graphics_wait) {
            wait_gles_host_activity(graphics_epoch, duration);
        } else {
            std::this_thread::sleep_for(duration);
        }
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - now)
                .count();
        const auto numerator = static_cast<__uint128_t>(elapsed) *
            execution_frequency_ + host_idle_fraction_;
        host_idle_fraction_ = static_cast<std::uint64_t>(numerator % rate);
        const auto ticks = numerator / rate;
        advance_device_time(execution_clock_ + static_cast<std::uint64_t>(
            std::min<__uint128_t>(ticks, UINT64_MAX - execution_clock_)));
        wake_threads();
        return true;
    }

    std::uint64_t Arm64Session::counter_ticks() const
    {
        return VirtualClock::scale_ticks(
            execution_clock_, execution_frequency_, counter_frequency);
    }

    void Arm64Session::advance_device_time(std::uint64_t execution_deadline)
    {
        execution_clock_ = execution_deadline;
        scheduler_.synchronize_time(execution_clock_);
        shared_->clock.advance_to(counter_nanoseconds(counter_ticks()));
    }

    bool Arm64Session::service_next_idle_deadline(bool pace_idle)
    {
        // Input and other producers can make a waiter ready between slices.
        // Deliver that work at the current time before considering a jump.
        wake_threads();
        if (scheduler_.runnable_count() != 0)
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
        for (const auto& [pid, process] : processes_) {
            if (const auto deadline = process->kernel->next_thread_deadline())
                consider_counter(*deadline);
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
        if (!earliest || *earliest <= execution_clock_)
            return false;
        if (pace_idle)
            return wait_for_host_input(true, earliest);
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
            processes_.erase(pid);
            return error;
        };

        try {
            const auto entry = processes_.try_emplace(pid).first;
            entry->second = std::make_unique<Arm64Process>(
                scheduler_, pid, std::move(memory), initial_state(mapped),
                execution_frequency_);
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
            processes_.erase(pid);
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
                scheduler_, pid, std::move(memory), state, execution_frequency_);
            auto& child = *entry->second;
            auto inherited = parent.kernel->fork_process(*child.memory, pid, kind);
            if (inherited.error != 0) {
                discard(inherited.error);
                return;
            }
            child.kernel = std::move(inherited.kernel);
            child.dyld_image_info = parent.dyld_image_info;
            child.gles = parent.gles;
            child.gles.inherit_call(caller.thread);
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
        auto& kernel = *process.kernel;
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
        processes_.erase(pid);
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
        parent.public_api.reset();
        parent.public_read_sources.clear();
        parent.memory->replace_contents(*memory);
        parent.gles = { };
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
        parent.last_svc.reset();
        if (request.start_suspended)
            scheduler_.suspend_process(caller.process);
        output_.marker(
            "[process] arm64 exec pid=" + std::to_string(caller.process) +
            " binary=" + request.image.path);
        release_vfork_caller(parent);
        return 0;
    }

    void Arm64Session::execute_slice(const XnuScheduledSlice& slice,
        std::uint64_t origin, Arm64RunProgress& progress)
    {
        const auto [pid, slot] = slice.thread;
        auto& process = *processes_.at(pid);
        if (progress.active && progress.active != &process)
            progress.active->threads.deactivate(progress.active->cpu);
        else if (progress.processor != slice.processor)
            process.cpu.clear_exclusive_state();
        progress.active = &process;
        progress.processor = slice.processor;
        auto& cpu = process.cpu;
        auto& kernel = *process.kernel;
        auto& state = cpu.state();
        process.threads.activate(slot, cpu);
        kernel.select_thread(slot);
        const auto slice_started_at = execution_clock_;
        // Each logical processor begins at the round origin. The serialized
        // host publishes each lane's progress monotonically, so the wall
        // clock reaches the longest lane and CPU usage still charges them all.
        cpu.advance_execution_clock_to(slice_started_at);

        auto slice_limit = std::min(run_quantum, slice.tick_budget);
        if (const auto ledger = cpu_limits_.find(slice.thread);
            ledger != cpu_limits_.end()) {
            const auto& limit = ledger->second;
            // Credit execution completed before the next refill to this period.
            slice_limit = std::min({ slice_limit, limit.allowance - limit.charged,
                limit.refill_at - execution_clock_ });
        }
        const auto quantum =
            options_.ticks ? std::min(slice_limit, *options_.ticks - progress.ticks)
                           : slice_limit;
        kernel.prepare_signal_delivery(cpu);
        if (process.public_api)
            process.public_api->prepare_thread(slot);
        const auto result = kernel.exited() ? Cpu64RunResult { }
                                             : cpu.run_at(quantum, origin);
        progress.ticks += result.ticks_consumed;
        execution_clock_ = cpu.execution_clock_ticks();
        shared_->clock.advance_to(counter_nanoseconds(cpu.counter_ticks()));
        if (!kernel.exited() && (result.fault || result.exception ||
                (!result.svc && result.ticks_consumed == 0))) {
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
        if (result.svc && !kernel.exited() &&
            !(process.public_api && process.public_api->dispatch(*result.svc, slot)) &&
            !process.gles.dispatch(*process.memory, state, *result.svc, pid,
                slot, *shared_->arm64_display, kernel.gpu_denied(), shared_.get())) {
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
            kernel.dispatch(cpu, *result.svc);
            if ((bsd_selector == shared_region_map_and_slide ||
                    bsd_selector == shared_region_check) &&
                (state.pstate & carry_flag) == 0) {
                if (const auto slide = kernel.shared_cache_slide()) {
                    install_public_api(process, *slide);
                    install_gles(process, *slide);
                }
            }
            progress.shutdown = kernel.take_shutdown_request();
            present_frame();
            if (const auto started = kernel.take_started_thread())
                process.threads.add(*started);
            thread_exited = kernel.take_thread_termination();
            thread_blocked = kernel.take_thread_block();
            fork_request = kernel.take_fork_request();
            thread_blocked |= fork_request == Arm64ForkKind::Vfork;
            request = kernel.take_process_request();
            schedule_request = kernel.take_scheduler_request();
        }
        const auto terminate = thread_exited || kernel.exited();
        if (schedule_request && !terminate && !thread_blocked) {
            if (const auto duration = schedule_request->depression_ticks) {
                // The scheduler charges the in-flight slice at completion.
                const auto pending =
                    *duration == 0 ? 0 : execution_clock_ - slice_started_at;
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
        scheduler_.complete_slice(slice.thread, result.ticks_consumed, completion,
            multicore ? XnuTimeAccounting::Deferred : XnuTimeAccounting::Advance);
        if (multicore)
            scheduler_.synchronize_time(execution_clock_);
        if (thread_exited) {
            cpu_limits_.erase(slice.thread);
            process.gles.forget_thread(slot);
            if (process.public_api)
                process.public_api->forget_thread(slot);
            process.threads.retire(slot, cpu);
        }
        if (const auto ledger = cpu_limits_.find(slice.thread);
            ledger != cpu_limits_.end() &&
                slice_started_at >= ledger->second.installed_at) {
            // A sysctl that installed the ledger ended this slice, after its work.
            ledger->second.charged += result.ticks_consumed;
        }
        if (progress.shutdown)
            return;
        if (const auto signal = kernel.take_process_signal()) {
            for (const auto target : signal->targets) {
                const auto recipient = processes_.find(target);
                if (recipient == processes_.end())
                    continue;
                auto& task = *recipient->second;
                task.kernel->post_process_signal(
                    signal->number, pid, signal->target_thread);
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
        wake_threads(!progress.preferred);
    }

    void Arm64Session::run()
    {
        struct CompletionWake {
            bool host_sockets;
            ~CompletionWake()
            {
                if (host_sockets)
                    HostSocketEvents::instance().set_wake({ });
                set_gles_completion_wake({ });
            }
        } completion_wake { options_.network != HostNetworkPolicy::Isolated };
        register_host_io_wake();
        auto& root = *processes_.at(initial_pid);
        Arm64RunProgress progress { .active = &root };
        Arm64ExecutionRound round { scheduler_ };
        const bool multicore = scheduler_.processor_count() > 1;
        const bool pace_idle = !options_.ticks && (options_.windowed || control_);
        if (pace_idle)
            next_wait_poll_.emplace();
        bool threads_exhausted = false;
        const auto should_run = [&] {
            return (!options_.ticks || progress.ticks < *options_.ticks) &&
                   !progress.shutdown && !host_.stop_requested() &&
                   !root.kernel->exited();
        };
        while (should_run()) {
            if (display_presenter_ && !display_presenter_->poll_events())
                break;
            poll_input();
            if (control_quit_)
                break;
            const auto remaining = options_.ticks
                                       ? *options_.ticks - progress.ticks
                                       : std::numeric_limits<std::uint64_t>::max();
            const auto slices = round.select(
                std::exchange(progress.preferred, std::nullopt), remaining, run_quantum);
            if (slices.empty()) {
                if (!pace_idle && scheduler_.host_await_count() &&
                    wait_for_host_input(false))
                    continue;
                if (service_next_idle_deadline(pace_idle))
                    continue;
                if (wait_for_host_input(pace_idle))
                    continue;
                threads_exhausted = true;
                break;
            }

            const auto origin = execution_clock_;
            for (const auto& slice : slices) {
                // An earlier slice can suspend, replace or exit a task.
                // Discard its unused reservation without charging any ticks.
                if (multicore) {
                    const auto info = scheduler_.info(slice.thread);
                    if (!should_run() || !info || info->state != XnuThreadState::Running ||
                        (info->bound_processor && *info->bound_processor != slice.processor)) {
                        scheduler_.complete_slice(slice.thread, 0,
                            XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred);
                        continue;
                    }
                }
                execute_slice(slice, origin, progress);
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
    const auto device_state = configure_session_device_state(options.rootfs,
        options.activation, arm_architecture_for_model(device.processor.model),
        configuration.activation, device.identity, output);
    const bool use_host_contexts = options.gles_backend != GlesBackend::Auto;
    if (use_host_contexts) {
        host.initialize_graphics();
        configure_gles_backend(options.gles_backend);
    }
    struct RendererLifetime {
        bool active;
        ~RendererLifetime()
        {
            // Session-owned contexts and their asynchronous work release the
            // renderer before the host graphics adapters are torn down.
            if (active)
                shutdown_gles_renderer();
        }
    } renderer_lifetime { use_host_contexts };
    const auto public_model =
        device_state.activation_override
            ? std::make_shared<const LockdownPublicModel>(
                  LockdownPublicModel { device_state.activation_override,
                      device_state.lockdown_capabilities })
            : nullptr;
    Arm64Session { options, configuration, std::move(device), public_model,
        host, output }
        .run();
    persist_session_device_state(options.rootfs, device_state, output);
}

} // namespace ilemu::runtime_detail
