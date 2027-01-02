// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"
#include "bsd/filesystem/catalog_reader.hpp"
#include "bsd/filesystem/mounted_volume.hpp"
#include "kernel/arm64_verified_code_cache.hpp"
#include "bsd/filesystem/fsevents.hpp"
#include "arm64_network_socket.hpp"
#include "arm64_signal_context.hpp"
#include "bsd/debug/tracing.hpp"
#include "bsd/filesystem/guest_file_security.hpp"
#include "bsd/posix_shared_memory.hpp"
#include "bsd/vm/protection.hpp"

#include "bsd/hfs_disk_device.hpp"
#include "bsd/audit_session.hpp"
#include "bsd/platform.hpp"
#include "bsd/network/policy_interfaces.hpp"
#include "bsd/process/io_policy.hpp"
#include "bsd/process/policy.hpp"
#include "bsd/process/resource_monitor.hpp"
#include "bsd/process/uuid_policy.hpp"
#include "bsd/security/sandbox.hpp"
#include "crypto/host_entropy.hpp"
#include "device_state/darwin_configuration.hpp"
#include "filesystem/hfs_path_configuration.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/platform_code.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/vm_purgable.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_memorystatus_abi.hpp"
#include "kernel/darwin_process_policy_abi.hpp"
#include "kernel/darwin_proc_info_abi.hpp"
#include "kernel/darwin_sysctl.hpp"
#include "kernel/kernel_display_configuration.hpp"
#include "kernel/kernel_clock.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "kernel/mach_timer.hpp"
#include "iokit/device_tree.hpp"
#include "mach/port/guarded.hpp"
#include "mach/port/lifecycle.hpp"
#include "mach/support.hpp"
#include "mach/task/suspension.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/transport/kernel_reply.hpp"
#include "mach/transport/port_copyin.hpp"
#include "mach/vm/arm64_purgable.hpp"
#include "mach/xnu_scheduler.hpp"
#include "network/darwin_route_socket.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace ilemu {
namespace {
    namespace error = darwin::error;
    namespace mach = darwin::mach;
    namespace ipc = xnu::ipc;
    namespace open_flag = darwin::open_flag;
    namespace fcntl_command = darwin::fcntl_command;
    using error::no_syscall;

    // The N51 task_for_pid POSIX check includes both real and saved group
    // IDs on each side, in addition to the effective and supplementary list.
    bool task_owner_matches(const KernelSharedState::ProcessRecord& target,
        std::uint32_t uid, const CredentialGroups& groups, std::uint32_t real_gid,
        std::uint32_t effective_gid, std::uint32_t saved_gid)
    {
        if (target.credentials_changed || target.uid != uid || target.effective_uid != uid ||
            target.saved_uid.value_or(target.effective_uid) != uid)
            return false;
        const auto member = [&](std::uint32_t gid) {
            if (gid == real_gid || gid == saved_gid)
                return true;
            for (std::uint32_t i = 0; i < groups.count(); ++i)
                if (gid == groups.at(i, effective_gid))
                    return true;
            return false;
        };
        if (!member(target.gid) || !member(target.saved_gid.value_or(target.effective_gid)))
            return false;
        for (std::uint32_t i = 0; i < target.groups.count(); ++i)
            if (!member(target.groups.at(i, target.effective_gid)))
                return false;
        return true;
    }

    constexpr std::uint32_t carry_flag = 1U << 29U;
    constexpr std::uint32_t platform_trap = 0x80000000U;
    constexpr std::uint32_t no_mac_policy = 103;
    constexpr std::uint32_t kernel_user_stack64 = 59;
    constexpr std::uint32_t kernel_thread_name = 71;
    // Stable local number for the native IOPMrootDomain OID_AUTO leaf.
    constexpr std::uint32_t kernel_wake_time = 1007;
    constexpr std::uint32_t kernel_minimal_boot = 1008;
    // Stable local number for XNU's named OID_AUTO quad-sized L2 cache leaf.
    constexpr std::uint32_t hardware_l2_cache_size64 = 1007;
    constexpr std::uint32_t hardware_cpu64bit_capable = 1008;
    // Local OID_AUTO selector for the named L3 quad.
    constexpr std::uint32_t hardware_l3_cache_size64 = 116;
    // Stable local OID for XNU's dynamically registered VFS policy leaf.
    constexpr std::array vfs_no_remote_hang_oid { darwin::sysctl::control_vfs,
        darwin::sysctl::vfs_generic, 1000U };
    // Darwin 15 registers these leaves dynamically. Keep NAME2OID and
    // numeric queries on the same per-ABI identifiers.
    constexpr std::array monotonic_rate_oid { darwin::sysctl::control_kernel, 1009U };
    constexpr std::array pressure_level_oid { darwin::sysctl::control_kernel, 1010U };
    constexpr std::array early_boot_level_oid { darwin::sysctl::control_kernel, 1011U };
    constexpr std::array wake_abstime_oid { 7U, 1000U }; // CTL_MACHDEP
    constexpr std::array jetsam_diagnostic_oid { 5U, 1000U }; // CTL_DEBUG
    constexpr std::array necp_drop_all_oid { darwin::sysctl::control_network, 104U, 1U };
    // Local OID_AUTO selector for net.statistics.
    constexpr std::uint32_t network_statistics_oid = 103;
    // Keep dynamic network OIDs consistent between lookup and access.
    constexpr std::array send_cga_parameters_oid { 4U, 30U, 102U, 103U };
    constexpr std::array ipc_io_policy_throttled_oid { 1U, 32U, 116U, 101U };
    constexpr std::uint64_t maximum_cga_parameters_size = 4132U;
    struct NetworkProtocolSysctl {
        std::string_view name;
        std::array<std::uint32_t, 4> oid;
        bool send_mode { };
    };
    // XNU assigns the named leaves and the SEND family node at registration.
    constexpr std::array network_protocol_sysctls {
        NetworkProtocolSysctl { "net.inet.ip.scopedroute", { 4, 2, 0, 1000 } },
        NetworkProtocolSysctl { "net.inet6.ip6.scopedroute", { 4, 30, 41, 1000 } },
        NetworkProtocolSysctl { "net.inet6.send.opmode", { 4, 30, 1000, 1000 }, true },
        NetworkProtocolSysctl { "net.inet6.send.cga_parameters", send_cga_parameters_oid },
    };
    constexpr std::uint32_t proc_set_control = 5;
    constexpr std::uint32_t proc_set_thread_name = 2;
    constexpr std::size_t thread_name_size = 64;
    constexpr std::size_t maximum_io_size = 16U * 1024U * 1024U;
    constexpr std::size_t pathname_size = 1024;
    constexpr std::uint32_t vm_protection_failure = 2;
    constexpr std::uint32_t readonly_filesystem = 30;
    constexpr std::uint32_t symlink_loop = 62;
    constexpr std::uint32_t error_bad_executable = 85;
    constexpr std::uint32_t map_shared = 0x0001;
    constexpr std::uint32_t map_private = 0x0002;
    constexpr std::uint32_t map_fixed = 0x0010;
    constexpr std::uint32_t map_anonymous = 0x1000;
    constexpr std::uint32_t all_protections = 7;
    constexpr std::uint32_t vm_protection_copy = 0x10U;
    constexpr auto guest_page_size = AddressSpace64::user_page_size;
    constexpr std::uint64_t page_mask = guest_page_size - 1U;
    using darwin::mach::clock::nanoseconds_per_second;

    std::shared_ptr<KernelSharedState> make_kernel_state(
        const std::filesystem::path& rootfs)
    {
        auto config = resolve_darwin_configuration(rootfs);
        if (config.identity.build_version == "11A470a") {
            config.identity.version =
                "Darwin Kernel Version 14.0.0: "
                "Mon Sep  9 20:56:02 PDT 2013; "
                "root:xnu-2423.1.74~2/RELEASE_ARM64_S5L8960X";
        }
        auto state = std::make_shared<KernelSharedState>(config.version,
            config.identity.operating_system_release, config.version_name);
        state->darwin_kernel_identity = std::move(config.identity);
        return state;
    }

    const DeviceModel& default_arm64_device()
    {
        const auto models = DeviceModel::available_models();
        const auto device = std::ranges::find_if(models, [](const auto& model) {
            return arm_architecture_for_model(model.processor.model) == ArmArchitectureVersion::Armv8;
        });
        if (device == models.end())
            throw std::logic_error("missing ARM64 device profile");
        return *device;
    }

    std::uint32_t guest_error(int value)
    {
        switch (value) {
        case EPERM:
            return error::operation_not_permitted;
        case ENOENT:
            return error::no_entry;
        case EINTR:
            return error::interrupted;
        case EBADF:
            return error::bad_file_descriptor;
        case EAGAIN:
            return error::would_block;
        case ENOMEM:
            return error::no_memory;
        case EACCES:
            return error::permission_denied;
        case EEXIST:
            return error::file_exists;
        case ENOTDIR:
            return error::not_directory;
        case EISDIR:
            return error::is_directory;
        case EINVAL:
            return error::invalid_argument;
        case EMFILE:
            return error::too_many_open_files;
        case ENOTTY:
            return error::inappropriate_ioctl;
        case ESPIPE:
            return error::illegal_seek;
        case EROFS:
            return readonly_filesystem;
        case ENAMETOOLONG:
            return error::name_too_long;
        case ELOOP:
            return symlink_loop;
        case EOVERFLOW:
            return error::value_too_large;
        default:
            return error::io;
        }
    }

    std::uint64_t round_page(std::uint64_t size)
    {
        return (size + page_mask) & ~page_mask;
    }

    std::int32_t word(std::uint64_t value)
    {
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value));
    }

    template <class Value>
    void encode(std::span<std::byte> bytes, std::size_t offset, Value value)
    {
        static_assert(std::is_integral_v<Value>);
        const auto bits = static_cast<std::make_unsigned_t<Value>>(value);
        for (std::size_t index = 0; index < sizeof(Value); ++index)
            bytes[offset + index] =
                static_cast<std::byte>(bits >> (8U * index));
    }

    bool page_range_valid(std::uint64_t address, std::uint64_t length)
    {
        return address <=
                   std::numeric_limits<std::uint64_t>::max() - page_mask &&
               length <= std::numeric_limits<std::uint64_t>::max() - page_mask -
                             address;
    }

    bool path_within(
        const std::filesystem::path& root, const std::filesystem::path& path)
    {
        return std::mismatch(root.begin(), root.end(), path.begin(), path.end())
                   .first == root.end();
    }

    void encode_stat64(std::span<std::byte> data, const struct stat& status)
    {
        // user64_stat64 from the Darwin 13 stat ABI.
        encode(data, 0, static_cast<std::uint32_t>(status.st_dev));
        encode(data, 4, static_cast<std::uint16_t>(status.st_mode));
        encode(data, 6, static_cast<std::uint16_t>(status.st_nlink));
        encode(data, 8, static_cast<std::uint64_t>(status.st_ino));
        encode(data, 16, static_cast<std::uint32_t>(status.st_uid));
        encode(data, 20, static_cast<std::uint32_t>(status.st_gid));
        encode(data, 24, static_cast<std::uint32_t>(status.st_rdev));
#ifdef __APPLE__
        const auto accessed = status.st_atimespec;
        const auto modified = status.st_mtimespec;
        const auto changed = status.st_ctimespec;
        const auto created = status.st_birthtimespec;
#else
        const auto accessed = status.st_atim;
        const auto modified = status.st_mtim;
        const auto changed = status.st_ctim;
        const auto created = changed;
#endif
        const std::array times { accessed, modified, changed, created };
        for (std::size_t index = 0; index < times.size(); ++index) {
            encode(data, 32 + index * 16,
                static_cast<std::int64_t>(times[index].tv_sec));
            encode(data, 40 + index * 16,
                static_cast<std::int64_t>(times[index].tv_nsec));
        }
        encode(data, 96, static_cast<std::int64_t>(status.st_size));
        encode(data, 104, static_cast<std::int64_t>(status.st_blocks));
        encode(data, 112, static_cast<std::int32_t>(status.st_blksize));
    }
}

Arm64DarwinKernel::Arm64DarwinKernel(
    AddressSpace64& memory, Output& output, std::filesystem::path rootfs)
    : Arm64DarwinKernel(
          memory, output, std::move(rootfs), default_arm64_device())
{
}

Arm64DarwinKernel::Arm64DarwinKernel(AddressSpace64& memory, Output& output,
    std::filesystem::path rootfs, const DeviceModel& device)
    : Arm64DarwinKernel(memory, output, rootfs, make_kernel_state(rootfs),
          ProcessContext { }, device)
{
}

Arm64DarwinKernel::Arm64DarwinKernel(AddressSpace64& memory, Output& output,
    std::filesystem::path rootfs,
    std::shared_ptr<KernelSharedState> shared_state, ProcessContext process,
    const DeviceModel& device, const hfs::VolumeLayout* volumes,
    HostNetworkPolicy network_policy)
    : memory_ { memory }
    , output_ { output }
    , rootfs_ { std::filesystem::canonical(std::move(rootfs)) }
    , device_ { device }
    , hfs_volumes_ { volumes ? volumes->snapshot()
                             : hfs::VolumeLayout { rootfs_, device_.memory.storage_bytes } }
    , hfs_metadata_ { rootfs_ }
    , shared_region_ { memory, shared_state->darwin_version }
    , shared_state_ { std::move(shared_state) }
    , process_ { std::make_unique<ProcessContext>(std::move(process)) }
    , namespace_ { shared_state_->mach_namespaces }
    , signals_ { shared_state_->darwin_version }
    , network_policy_ { network_policy }
{
    std::lock_guard lock { shared_state_->mach_mutex };
    if (shared_state_->device_product_type.empty()) {
        configure_kernel_display(*shared_state_, rootfs_, device_);
        shared_state_->baseband_device_state.configure(device_.baseband);
        bsd::sandbox::configure_arm64_enforcement_locked(*shared_state_);
        shared_state_->device_product_type = device_.identity.product_type;
        shared_state_->device_board_config = device_.identity.board_config;
        shared_state_->device_hardware_model =
            device_.identity.hardware_model();
        shared_state_->device_model_number = device_.identity.model_number;
        shared_state_->device_ram_bytes = device_.memory.ram_bytes;
        shared_state_->apple_key_store_available =
            device_.keybag.apple_key_store_available;
        shared_state_->device_cpu_type = arm64_mach_cpu_type;
        shared_state_->device_cpu_subtype =
            mach_cpu_subtype_for_model(device_.processor.model);
        kernel_iokit::publish_firmware_device_tree_locked(*shared_state_, rootfs_);
        shared_state_->arm64_wifi_state =
            kernel_network::create_arm64_wifi_radio(network_policy_);
        shared_state_->wifi_service_available = shared_state_->arm64_wifi_state != nullptr;
        if (network_policy_ == HostNetworkPolicy::Disabled)
            shared_state_->network_interfaces.erase("en0");
    }
    // XNU initializes the parentless task's itk_bootstrap with IP_NULL.
    // launchd publishes the bootstrap send right its children inherit.
    if (!namespace_.contains_task(process_->pid) &&
        (process_->pid != 1U ||
            !mach_task_identity::initialize_root(*shared_state_, *process_,
                mach_task_identity::InitialBootstrapPort::Null))) {
        throw std::runtime_error(
            "could not initialize the ARM64 task's Mach namespace");
    }
    if (!process_->saved_uid)
        process_->saved_uid = process_->effective_uid;
    if (!process_->saved_gid)
        process_->saved_gid = process_->effective_gid;
    const auto [entry, inserted] =
        shared_state_->processes.try_emplace(process_->pid);
    if (inserted) {
        auto& record = entry->second;
        record.parent_pid = process_->parent_pid;
        record.membership = process_->membership;
        record.execution_policy = process_->execution_policy;
        publish_credentials_locked();
        record.nice_value = process_->nice_value;
        record.memory_status =
            darwin::memorystatus::initial_state(shared_state_->darwin_version);
        record.incarnation = shared_state_->next_process_incarnation++;
        if (const auto parent =
                shared_state_->processes.find(process_->parent_pid);
            parent != shared_state_->processes.end()) {
            record.parent_incarnation = parent->second.incarnation;
        }
        record.audit_identity_version =
            shared_state_->next_audit_identity_version++;
        record.start_wall_nanoseconds = shared_state_->clock.wall_time();
        record.arm64_pid_rusage.start_nanoseconds = shared_state_->clock.now();
        if (process_->pid == 1U) {
            if (shared_state_->darwin_version >= DarwinGeneration::Ios8 &&
                shared_state_->coalitions.join(1, shared_state_->clock.now()))
                record.resource_coalition = 1;
            process_->resource_limits[darwin::resource::process_count] = {
                default_processes_per_user, maximum_process_count
            };
        }
    }
    shared_state_->arm64_task_address_spaces.insert_or_assign(process_->pid, &memory_);
}

Arm64DarwinKernel::~Arm64DarwinKernel()
{
    clear_semaphore_waits();
    clear_mach_waits();
    clear_psynch_waits();
    const std::lock_guard lock { shared_state_->mach_mutex };
    clear_thread_vouchers_locked();
    const auto registered = shared_state_->arm64_task_address_spaces.find(process_->pid);
    if (registered != shared_state_->arm64_task_address_spaces.end() &&
        registered->second == &memory_)
        shared_state_->arm64_task_address_spaces.erase(registered);
    const auto workqueue = shared_state_->arm64_workqueues.find(process_->pid);
    if (workqueue != shared_state_->arm64_workqueues.end() &&
        workqueue->second == &pthread_runtime_)
        shared_state_->arm64_workqueues.erase(workqueue);
}

bool Arm64DarwinKernel::exited() const { return process_->exited; }

int Arm64DarwinKernel::exit_status() const
{
    return static_cast<int>(process_->exit_status);
}

std::uint32_t Arm64DarwinKernel::termination_signal() const
{
    return process_->termination_signal;
}

std::uint32_t Arm64DarwinKernel::pid() const { return process_->pid; }

std::optional<Arm64ProcessRequest> Arm64DarwinKernel::take_process_request()
{
    return std::exchange(pending_process_request_, std::nullopt);
}

std::optional<Arm64ShutdownRequest> Arm64DarwinKernel::take_shutdown_request()
{
    return std::exchange(pending_shutdown_, std::nullopt);
}

void Arm64DarwinKernel::complete_process_request(
    Cpu64& cpu, std::uint32_t error)
{
    return_bsd(cpu, ReturnValue::failure(error));
}

std::optional<Arm64ForkKind> Arm64DarwinKernel::take_fork_request() noexcept
{
    return std::exchange(pending_fork_request_, std::nullopt);
}

void Arm64DarwinKernel::complete_fork(
    Cpu64& cpu, std::uint32_t child, std::uint32_t error)
{
    return_bsd(cpu, error ? ReturnValue::failure(error) : ReturnValue { child });
}

void Arm64DarwinKernel::terminate_process(
    std::uint32_t status, std::uint32_t signal)
{
    if (process_->exited)
        return;
    process_->exited = true;
    process_->exit_status = status & 0xffU;
    process_->termination_signal = signal;
}

void Arm64DarwinKernel::dispatch(Cpu64& cpu, std::uint32_t immediate)
{
    dispatch(cpu, immediate, nullptr);
}

void Arm64DarwinKernel::dispatch(Cpu64& cpu, std::uint32_t, Arm64FileSync* file_sync)
{
    const TaskVmEvents::Scope user_access { &memory_.task_vm_events() };
    // Darwin uses x16 for ARM64 SVC dispatch. The exception handler does not
    // inspect the SVC immediate, although system libraries encode 0x80.
    auto& state = cpu.state();
    if (user_stack_top_ == 0U && state.sp != 0U) {
        const auto stack = memory_.region_at_or_after(state.sp - 1U);
        if (stack && stack->address < state.sp &&
            has_permission(stack->permissions, MemoryPermission::Write)) {
            user_stack_top_ = stack->end;
        }
    }
    const auto number = word(state.x[16]);
    // mach_absolute_time reads only the CPU counter, with no IPC state.
    if (number == -3) {
        state.x[0] = cpu.counter_ticks();
        return;
    }
    if (static_cast<std::uint32_t>(number) == platform_trap) {
        dispatch_platform(cpu);
        return;
    }

    Arguments args { };
    if (number < 0) {
        std::copy_n(state.x.begin(), args.size(), args.begin());
        std::lock_guard lock { shared_state_->mach_mutex };
        state.x[0] =
            dispatch_mach(cpu, static_cast<std::uint32_t>(-number), args);
        if (number == -31 || number == -32 || number == -93) {
            const auto& shared = *shared_state_;
            mach_device_deadline_ = shared.mach_timer_deadlines.next_deadline();
            const auto consider = [&](std::optional<std::uint64_t> time) {
                if (time && (!mach_device_deadline_ || *time < *mach_device_deadline_))
                    mach_device_deadline_ = time;
            };
            consider(next_clock_alarm_deadline_locked(shared));
            if (!shared.iokit_display_vsync_deadlines.empty())
                consider(shared.iokit_display_vsync_deadlines.begin()->first);
            consider(kernel_iokit::display::next_arm64_swap_wait_deadline_locked(shared));
        }
        return;
    }

    // The indirect entry in libsyscall already moved stack arguments into
    // x1 through x8. XNU treats its selector as BSD even if x0 is negative.
    const auto selector = number == 0 ? word(state.x[0]) : number;
    std::copy_n(state.x.begin() + (number == 0), args.size(), args.begin());
    if (selector == darwin::arm64_signal_context::sigreturn_syscall) {
        if (const auto error = restore_signal_context(cpu, args[0]))
            return_bsd(cpu, ReturnValue::failure(error));
        return;
    }
    return_bsd(
        cpu, dispatch_bsd(cpu, static_cast<std::uint32_t>(selector), args, file_sync));
}

void Arm64DarwinKernel::return_bsd(Cpu64& cpu, ReturnValue result)
{
    auto& state = cpu.state();
    state.x[0] = result.error == 0 ? result.first : result.error;
    state.x[1] = result.error == 0 ? result.second : 0;
    state.pstate &= ~carry_flag;
    if (result.error != 0)
        state.pstate |= carry_flag;
}

void Arm64DarwinKernel::dispatch_platform(Cpu64& cpu)
{
    auto& state = cpu.state();
    const auto operation = static_cast<std::uint32_t>(state.x[3]);
    switch (operation) {
    case 0:
        if (memory_.accessible(state.x[0], state.x[1], MemoryPermission::None))
            cpu.invalidate_cache_range(state.x[0], state.x[1]);
        return;
    case 1:
        // Checked guest writes update the shared data view immediately.
        return;
    case 2:
        // Darwin stores CPU identity in the low TLS bits. This path has one
        // CPU.
        state.tpidrro_el0 = state.x[0] & ~std::uint64_t { 7 };
        return;
    case 3:
        state.x[0] = state.tpidrro_el0 & ~std::uint64_t { 7 };
        return;
    default:
        if (output_.verbose())
            output_.line(
                "[arm64] Unknown platform trap " + std::to_string(operation));
        return;
    }
}

const std::filesystem::path& Arm64DarwinKernel::working_directory() const
{
    const auto it = thread_working_directories_.find(current_thread_slot_);
    return it == thread_working_directories_.end() ? working_directory_
                                                   : it->second;
}

void Arm64DarwinKernel::set_working_directory(
    std::filesystem::path directory, bool per_thread)
{
    if (per_thread)
        thread_working_directories_.insert_or_assign(
            current_thread_slot_, std::move(directory));
    else
        working_directory_ = std::move(directory);
}

std::filesystem::path Arm64DarwinKernel::resolve_guest_path(
    std::string_view path, bool follow_final_symlink) const
{
    const auto resolved = RootfsPathResolver { rootfs_ }.resolve(
        path, working_directory(), follow_final_symlink);
    if (resolved.lexically_normal() == rootfs_)
        return rootfs_;
    std::error_code error;
    const auto checked = std::filesystem::weakly_canonical(
        follow_final_symlink ? resolved : resolved.parent_path(), error);
    if (error || !path_within(rootfs_, checked))
        return { };
    return follow_final_symlink ? checked : checked / resolved.filename();
}

std::uint32_t Arm64DarwinKernel::check_assumed_guest_search_locked(
    std::string_view path, bool follow) const
{
    if (!assumed_thread_ids_.contains(current_thread_slot_))
        return 0;
    return check_guest_path_search_locked(path, follow);
}

std::uint32_t Arm64DarwinKernel::check_guest_path_search_locked(
    std::string_view path, bool follow) const
{
    if (current_posix_identity().effective_uid == 0)
        return 0;

    // Include paths inspected before each symbolic link redirects lookup.
    const auto check = [&](std::string_view pathname, bool follow_final) {
        std::vector<std::filesystem::path> inspected;
        static_cast<void>(RootfsPathResolver { rootfs_ }.resolve(
            pathname, working_directory(), follow_final, &inspected));
        std::filesystem::path previous;
        for (const auto& entry : inspected) {
            const auto directory = entry.parent_path();
            if (directory == previous)
                continue;
            const auto metadata = guest_vnode_metadata_locked(directory, true);
            if (!metadata)
                return error::no_entry;
            if (!S_ISDIR(metadata->mode))
                return error::not_directory;
            if (!guest_vnode_allows(*metadata, X_OK))
                return error::permission_denied;
            previous = directory;
        }
        return 0U;
    };

    // The ordinary resolver normalizes away a component preceding '..'.
    // Check directory search on that component before using the normalized path.
    std::filesystem::path prefix;
    for (const auto& component : std::filesystem::path(path)) {
        if (component == "..") {
            if (const auto status = check(prefix.string(), true))
                return status;
            const auto directory = resolve_guest_path(prefix.string());
            const auto metadata = guest_vnode_metadata_locked(directory, true);
            if (!metadata)
                return error::no_entry;
            if (!S_ISDIR(metadata->mode))
                return error::not_directory;
            if (!guest_vnode_allows(*metadata, X_OK))
                return error::permission_denied;
        }
        prefix /= component;
    }
    return check(path, follow);
}

int Arm64DarwinKernel::available_descriptor(int minimum) const
{
    const auto ceiling = std::min<std::uint64_t>(maximum_file_descriptors,
        process_->resource_limits[darwin::resource::open_files].current);
    for (int fd = std::max(0, minimum);
        static_cast<std::uint64_t>(fd) < ceiling; ++fd) {
        if (!valid_descriptor(fd)) {
            // A parked select can still name a closed descriptor. Its summary
            // may have been queried between close and reuse of this number.
            if (!select_waits_.empty()) {
                invalidate_wait_summary();
            }
            return fd;
        }
    }
    return -1;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::close(int fd, bool release_locks)
{
    if (release_locks)
        forget_kevent_descriptor(fd);
    descriptor_guards_.erase(fd);
    extra_descriptor_flags_.erase(fd);
    if (sockets_.erase(fd) != 0U) {
        shared_state_->note_io_event_transition();
        return { };
    }
    if (kqueues_.erase(fd) != 0U) {
        if (release_locks && !kevent_waits_.empty()) {
            const std::lock_guard lock { shared_state_->mach_mutex };
            shared_state_->note_task_wait_locked(pid());
        }
        shared_state_->note_io_event_transition();
        return { };
    }
    if (console_fds_.erase(fd) != 0U) {
        shared_state_->note_io_event_transition();
        return { };
    }
    if (const auto file = files_.find(fd); file != files_.end()) {
        if (release_locks)
            release_record_locks(file->second.description->permanent_file_id());
        files_.erase(file);
        shared_state_->note_io_event_transition();
        return { };
    }
    return ReturnValue::failure(error::bad_file_descriptor);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::read(int fd,
    std::uint64_t address, std::uint64_t length, std::uint64_t offset,
    bool positioned)
{
    if (sockets_.contains(fd)) {
        return positioned ? ReturnValue::failure(error::illegal_seek)
                          : read_socket(fd, address, length);
    }
    const auto label = seatbelt_label();
    const auto found = files_.find(fd);
    if (found == files_.end()) {
        if (const auto stream = console_fds_.find(fd);
            stream != console_fds_.end() && stream->second == 0) {
            if (const auto status = check_seatbelt_vnode(label, "file-read-data",
                    rootfs_ / "dev/console", 0666U))
                return ReturnValue::failure(status);
            return positioned ? ReturnValue::failure(error::illegal_seek)
                              : ReturnValue { };
        }
        return ReturnValue::failure(error::bad_file_descriptor);
    }
    if (found->second.guest_path == bsd::fsevents_device_path)
        return read_fsevents(found->second, address, length, positioned);
    if (length > maximum_io_size || offset > std::numeric_limits<off_t>::max())
        return ReturnValue::failure(error::invalid_argument);
    if (!memory_.accessible(address, length, MemoryPermission::Write))
        return ReturnValue::failure(error::bad_address);

    if (found->second.description->posix_shared_memory ||
        found->second.description->posix_semaphore)
        return ReturnValue::failure(error::not_supported);
    if (label) {
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (const auto status = check_seatbelt_fd_locked(
                label, "file-read-data", found->second))
            return ReturnValue::failure(status);
    }
    if (auto& cursor = found->second.description->hfs_device_offset; cursor) {
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        const auto disk = bsd::hfs_disk::partition(found->second.guest_path);
        const auto& volume = hfs_volumes_.for_mounted_device(disk->block_name());
        const auto bytes = hfs::VolumeLayout::read_device(volume,
            positioned ? offset : *cursor, static_cast<std::size_t>(length));
        if (!bytes)
            return ReturnValue::failure(error::not_supported);
        if (!memory_.copy_to_user(address, *bytes))
            return ReturnValue::failure(error::bad_address);
        if (!positioned)
            *cursor += bytes->size();
        return { bytes->size() };
    }
    // Retain at most 128 KiB per host executor. Large requests still use a
    // single host read so short reads and shared descriptor offsets are intact.
    constexpr std::size_t scratch_limit = 128U * 1024U;
    thread_local std::unique_ptr<std::byte[]> scratch;
    std::unique_ptr<std::byte[]> large;
    const auto size = static_cast<std::size_t>(length);
    if (size > scratch_limit)
        large = std::make_unique_for_overwrite<std::byte[]>(size);
    else if (!scratch)
        scratch = std::make_unique_for_overwrite<std::byte[]>(scratch_limit);
    const std::span data { large ? large.get() : scratch.get(), size };
    const auto host_fd = found->second.descriptor();
    if (writable_guest_path(found->second.path) && !memory_.flush_shared_file_descriptor(host_fd))
        return ReturnValue::failure(error::io);
    const auto count = positioned ? ::pread(host_fd, data.data(), data.size(),
                                        static_cast<off_t>(offset))
                                  : ::read(host_fd, data.data(), data.size());
    if (count < 0)
        return ReturnValue::failure(guest_error(errno));
    if (!memory_.copy_to_user(
            address, data.first(static_cast<std::size_t>(count))))
        return ReturnValue::failure(error::bad_address);
    return { static_cast<std::uint64_t>(count) };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::directory_attributes(const Arguments& args, bool bulk)
{
    // Darwin 13 vfs_syscalls.c uses uint32_t for count, loff and newstate
    // even for UIO_USERSPACE64. X7 supplies the low 32 bits of options.
    std::array<std::uint32_t, 6> list;
    if (!memory_.copy_out(args[1], std::as_writable_bytes(std::span { list })))
        return ReturnValue::failure(error::bad_address);
    const auto requested = bulk ? std::optional { INT32_MAX * 1U } : memory_.read32(args[4]);
    if (!requested)
        return ReturnValue::failure(error::bad_address);
    const auto file = files_.find(word(args[0]));
    if (file == files_.end() ||
        (file->second.status_flags & open_flag::access_mode) == open_flag::write_only)
        return ReturnValue::failure(error::bad_file_descriptor);
    const auto fd = file->second.descriptor();
    struct stat status {};
    if (::fstat(fd, &status) < 0)
        return ReturnValue::failure(guest_error(errno));
    if (!S_ISDIR(status.st_mode))
        return ReturnValue::failure(bulk ? error::not_directory : error::invalid_argument);
    const hfs::AttributeRequest request { list[1], list[2], list[3], list[4], list[5],
        hfs::AttributeTimeLayout::Time64 };
    const bool valid = bulk ? hfs::MetadataProvider::valid_bulk_request(request)
                            : hfs::MetadataProvider::valid_directory_request(request);
    if ((list[0] & 0xffffU) != 5 || !valid ||
        (!bulk && ((static_cast<std::uint32_t>(args[7]) & ~3U) || !args[3] ||
            !*requested || *requested > INT32_MAX)))
        return ReturnValue::failure(error::invalid_argument);
    if (bulk && args[3] <= 32U)
        return ReturnValue::failure(error::result_too_large);
    const auto label = seatbelt_label();
    const auto path = linked_descriptor_path(fd);
    const auto& parent = path.empty() ? file->second.path : path;
    {
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (const auto denied = check_seatbelt_fd_locked(label, "file-read-data", file->second))
            return ReturnValue::failure(denied);
        const auto metadata = guest_vnode_metadata_locked(parent, true, fd);
        const bool search = (request.common & ~hfs::attribute::common_name) ||
            request.directory || request.file;
        if (!metadata || !guest_vnode_allows(*metadata, search ? R_OK | X_OK : R_OK))
            return ReturnValue::failure(error::permission_denied);
    }

    // Share the getdirentries64/lseek cookie, but keep readdir's lookahead
    // on a separate description so a short batch never consumes the next name.
    const auto initial = ::lseek(fd, 0, SEEK_CUR);
    if (initial < 0)
        return ReturnValue::failure(guest_error(errno));
    if (static_cast<std::uint64_t>(initial) > std::numeric_limits<long>::max())
        return ReturnValue::failure(error::value_too_large);
    const auto reader = ::openat(fd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (reader < 0)
        return ReturnValue::failure(guest_error(errno));
    struct CloseDirectory {
        void operator()(DIR* dir) const { ::closedir(dir); }
    };
    std::unique_ptr<DIR, CloseDirectory> directory { ::fdopendir(reader) };
    if (!directory) {
        const auto failure = guest_error(errno);
        ::close(reader);
        return ReturnValue::failure(failure);
    }
    bsd::CatalogReader catalog(directory.get(), static_cast<long>(initial),
        !writable_guest_path(parent));
    const auto budget = bulk ? 0U : hfs::MetadataProvider::directory_entry_budget(request);
    const auto limit = bulk ? *requested : std::min<std::uint64_t>(*requested, args[3] / budget);
    auto position = initial;
    std::uint32_t count = 0;
    std::uint64_t copied = 0;
    bool eof = false;
    for (;;) {
        errno = 0;
        const auto* entry = catalog.next();
        if (!entry) {
            if (errno)
                return ReturnValue::failure(guest_error(errno));
            eof = true;
            break;
        }
        const auto next = catalog.position();
        if (next < 0)
            return ReturnValue::failure(guest_error(errno));
        const std::string_view name { entry->name };
        const auto child = parent / name;
        if (name == "." || name == ".." || hfs::MetadataProvider::is_resource_sidecar(child) ||
            (parent == rootfs_ && (name == "[HFS+ Private Data]" ||
                name == ".HFS+ Private Directory Data\r"))) {
            position = next;
            continue;
        }
        if (!limit)
            return ReturnValue::failure(error::invalid_argument);
        if (count == limit || args[3] - copied < budget)
            break;
        auto metadata = hfs_metadata_.query(child, false,
            (request.directory & hfs::attribute::directory_entry_count) != 0,
            -1, hfs::MetadataQueryFields::All, &request);
        if (!metadata) {
            position = next;
            continue;
        }
        {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            const auto& overrides = shared_state_->hfs_metadata_overrides;
            if (const auto update = overrides.find(metadata->host_identity); update != overrides.end())
                hfs::MetadataProvider::apply_override(*metadata, update->second);
        }
        std::vector<std::byte> record;
        if (bulk) {
            const auto guest_path = ("/" / child.lexically_relative(rootfs_)).generic_string();
            record = hfs::MetadataProvider::pack_returned_attributes(
                *metadata, request, guest_path, (args[4] & 8U) != 0);
            const auto aligned = (record.size() + 7U) & ~std::size_t { 7 };
            if (aligned <= args[3] - copied)
                record.resize(aligned);
            encode(record, 0, static_cast<std::uint32_t>(record.size()));
        } else {
            record = hfs::MetadataProvider::pack_directory_entry(*metadata, request);
        }
        if (record.size() > args[3] - copied)
            break;
        if (copied > UINT64_MAX - args[2] || !memory_.copy_to_user(args[2] + copied, record))
            return ReturnValue::failure(error::bad_address);
        copied += record.size();
        ++count;
        position = next;
    }
    if (::lseek(fd, position, SEEK_SET) < 0)
        return ReturnValue::failure(guest_error(errno));
    if (bulk)
        return count || eof ? ReturnValue { count }
                            : ReturnValue::failure(error::result_too_large);
#ifdef __APPLE__
    const auto modified = status.st_mtimespec;
#else
    const auto modified = status.st_mtim;
#endif
    const auto change = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(modified.tv_sec) * 1'000'000'000U +
        static_cast<std::uint64_t>(modified.tv_nsec));
    if (!memory_.write32(args[4], count) || !memory_.write32(args[6], change) ||
        !memory_.write32(args[5], static_cast<std::uint32_t>(initial)))
        return ReturnValue::failure(error::bad_address);
    return { eof || !count ? 1U : 0U };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::stat(
    Cpu64& cpu, std::uint32_t number, const Arguments& args)
{
    const auto label = seatbelt_label();
    struct stat status { };
    std::filesystem::path resolved;
    std::optional<bsd::hfs_disk::Partition> disk;
    std::optional<UnixSocketNode> socket_node;
    const bool relative = number == 470;
    constexpr std::uint32_t at_symlink_nofollow = 0x20;
    const auto options = static_cast<std::uint32_t>(args[3]);
    if (relative && (options & ~at_symlink_nofollow))
        return ReturnValue::failure(error::invalid_argument);
    const bool follow = relative ? !(options & at_symlink_nofollow)
                                 : number != 340U && number != 342U;
    const bool extended = !relative && number >= 341U && args[2] != 0;
    std::optional<std::vector<std::byte>> security;
    const auto finish = [&](const std::array<std::byte, 144>& data) {
        if (!memory_.copy_to_user(args[relative ? 2 : 1], data))
            return ReturnValue::failure(error::bad_address);
        return extended ? ReturnValue::failure(bsd::file_security::GuestFileSecurity::copy_out64(
                              memory_, args[2], args[3], security)) : ReturnValue { };
    };
    int descriptor = -1;
    const OpenFile* opened = nullptr;
    const bool by_fd = number == 339U || number == 343U;
    if (by_fd) {
        const auto fd = word(args[0]);
        if (const auto queue = kqueue_stat(
                fd, cpu.counter_ticks(), cpu.counter_frequency())) {
            status.st_mode = S_IFIFO;
            status.st_size = queue->count;
            status.st_blksize = static_cast<decltype(status.st_blksize)>(queue->event_size);
            std::array<std::byte, 144> data { };
            encode_stat64(data, status);
            return finish(data);
        }
        const auto found = files_.find(fd);
        if (found == files_.end()) {
            if (const auto socket = sockets_.find(fd); socket != sockets_.end()) {
                const auto& description = *socket->second.socket;
                status.st_mode = (description.pipe ? S_IFIFO : S_IFSOCK) | 0600;
                if (description.pipe && description.local_endpoint) {
                    const auto& endpoint = *description.local_endpoint;
                    const std::lock_guard lock { shared_state_->socket_mutex };
                    status.st_ino = endpoint.pair;
                    status.st_size = static_cast<off_t>(endpoint.receive_queue().bytes.size());
                }
            } else if (console_fds_.contains(fd)) {
                status.st_mode = S_IFCHR | 0666;
            } else {
                return ReturnValue::failure(error::bad_file_descriptor);
            }
            status.st_nlink = 1;
        } else {
            if (const auto& object = found->second.description->posix_shared_memory) {
                if (const auto denied = bsd::sandbox::evaluate(label,
                        { .operation = "ipc-posix-shm-read-metadata",
                            .posix_ipc_name = object->name }))
                    return ReturnValue::failure(denied);
                const std::shared_lock lock { shared_state_->filesystem_mutex };
                status.st_mode = object->mode;
                status.st_uid = object->owner;
                status.st_gid = object->group;
                status.st_size = static_cast<off_t>(object->extent.value_or(0));
                std::array<std::byte, 144> data { };
                encode_stat64(data, status);
                return finish(data);
            }
            opened = &found->second;
            descriptor = found->second.descriptor();
            if (label) {
                const std::shared_lock lock { shared_state_->filesystem_mutex };
                if (const auto denied = check_seatbelt_fd_locked(
                        label, "file-read-metadata", found->second))
                    return ReturnValue::failure(denied);
            }
            if (const auto device =
                    bsd::hfs_disk::partition(found->second.guest_path);
                device && opened->path == device->backing(rootfs_))
                disk = device;
            if (!disk && ::fstat(descriptor, &status) < 0)
                return ReturnValue::failure(guest_error(errno));
        }
    } else {
        auto path =
            memory_.read_c_string(args[relative ? 1 : 0], pathname_size);
        if (!path)
            return ReturnValue::failure(error::bad_address);
        if (path->empty())
            return ReturnValue::failure(error::no_entry);
        if (relative) {
            if (const auto status_code = resolve_at_path(word(args[0]), *path))
                return ReturnValue::failure(status_code);
        }
        resolved = resolve_guest_path(*path, follow);
        const auto& host_path = resolved;
        if (host_path.empty())
            return ReturnValue::failure(error::permission_denied);
        if (assumed_thread_ids_.contains(current_thread_slot_)) {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            if (const auto search_error = check_assumed_guest_search_locked(*path, follow))
                return ReturnValue::failure(search_error);
        }
        const auto guest = "/" / host_path.lexically_relative(rootfs_);
        if (const auto device =
                bsd::hfs_disk::partition(guest.native())) {
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            const auto& volume =
                hfs_volumes_.for_mounted_device(device->block_name());
            if (volume.mounted_device == device->block_name())
                disk = device;
        }
        {
            const std::scoped_lock lock { shared_state_->socket_mutex };
            const auto& nodes = shared_state_->unix_socket_nodes;
            if (!nodes.empty()) {
                if (const auto found = nodes.find(host_path.generic_string()); found != nodes.end())
                    socket_node.emplace(found->second);
            }
        }
        if (socket_node) {
            status.st_mode = S_IFSOCK | socket_node->mode();
            status.st_nlink = 1;
            status.st_uid = socket_node->owner();
            status.st_gid = socket_node->group();
            status.st_dev = mounted_device_for_path(host_path);
            // Virtual socket nodes do not use HFS catalog IDs.
            status.st_ino = (std::uint64_t { 1 } << 63U) |
                std::hash<std::string> { }(guest.generic_string());
        } else if (!disk && (follow ? ::stat(host_path.c_str(), &status)
                                   : ::lstat(host_path.c_str(), &status)) < 0) {
            return ReturnValue::failure(guest_error(errno));
        }
    }
    const auto& host_path = opened ? opened->path : resolved;
    const bool vnode = !disk && !socket_node && path_within(rootfs_, host_path);
    std::optional<hfs::Metadata> metadata;
    if (vnode || (!by_fd && label)) {
        // Use one HFS snapshot for the permission check and stat fields.
        // Extended security attributes are read separately by name.
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (vnode)
            metadata = guest_vnode_metadata_locked(
                host_path, follow, descriptor, hfs::MetadataQueryFields::Stat);
        if (!by_fd && label) {
            const auto mode = disk ? bsd::hfs_disk::node_mode
                : metadata ? metadata->mode : status.st_mode;
            if (const auto denied = check_seatbelt_vnode(label, "file-read-metadata", host_path, mode))
                return ReturnValue::failure(denied);
        }
        if (extended && metadata) {
            const auto denied = opened
                ? check_seatbelt_fd_locked(label, "file-read-xattr", *opened)
                : check_seatbelt_vnode(label, "file-read-xattr", host_path, metadata->mode);
            if (denied != 0)
                return ReturnValue::failure(denied);
            security = named_attribute_locked(*metadata, bsd::file_security::attribute_name, follow);
        }
    }
    std::array<std::byte, 144> data { };
    if (disk) {
        // Darwin devfs bdev/cdev nodes share the media identifier in st_rdev.
        // fsck compares the mounted filesystem's st_dev with this value.
        encode(data, 0, std::uint32_t { 1U });
        encode(data, 4, static_cast<std::uint16_t>(
                            (disk->character ? S_IFCHR : S_IFBLK) |
                            bsd::hfs_disk::node_mode));
        encode(data, 6, std::uint16_t { 1U });
        const auto inode = 0x100U + 2U * disk->minor + disk->character;
        encode(data, 8, static_cast<std::uint64_t>(inode));
        encode(data, 24, disk->device());
        encode(data, 112, bsd::hfs_disk::sector_size);
    } else {
        encode_stat64(data, status);
    }
    if (metadata) {
        encode(data, 0, mounted_device_for_path(host_path));
        encode(data, 4, static_cast<std::uint16_t>(metadata->mode));
        encode(data, 8, static_cast<std::uint64_t>(metadata->catalog_id));
        encode(data, 16, metadata->owner);
        encode(data, 20, metadata->group);
        encode(data, 64,
            static_cast<std::int64_t>(metadata->change_time.seconds));
        encode(data, 72,
            static_cast<std::int64_t>(metadata->change_time.nanoseconds));
        encode(data, 80,
            static_cast<std::int64_t>(metadata->creation_time.seconds));
        encode(data, 88,
            static_cast<std::int64_t>(metadata->creation_time.nanoseconds));
        encode(data, 116, metadata->flags);
    }
    return finish(data);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::fcntl(
    const Cpu64& cpu, const Arguments& args, Arm64FileSync* file_sync)
{
    const auto fd = word(args[0]);
    const auto operation = static_cast<std::uint32_t>(args[1]);
    const bool duplicating = operation == fcntl_command::duplicate_descriptor ||
                             operation == fcntl_command::duplicate_descriptor_close_on_exec;
    const bool clearing_exec = operation == fcntl_command::set_descriptor_flags &&
        (args[2] & DarwinFileGuard::descriptor_close_on_exec) == 0;
    if ((duplicating || clearing_exec) &&
        reject_guarded_descriptor(fd, DarwinFileGuard::duplicate))
        return ReturnValue::failure(error::operation_not_permitted);
    if (operation == fcntl_command::get_descriptor_flags ||
        operation == fcntl_command::set_descriptor_flags) {
        if (!valid_descriptor(fd))
            return ReturnValue::failure(error::bad_file_descriptor);
        const auto flags = descriptor_flags(fd);
        if (operation == fcntl_command::get_descriptor_flags)
            return { flags & DarwinFileGuard::descriptor_close_on_exec };
        set_descriptor_flags(fd,
            (flags & DarwinFileGuard::descriptor_close_on_fork) |
            (static_cast<std::uint32_t>(args[2]) &
                DarwinFileGuard::descriptor_close_on_exec));
        return { };
    }
    if (operation == fcntl_command::get_protection_class ||
        operation == fcntl_command::set_protection_class)
        return file_protection(operation, args);
    // F_RDADVISE is advisory. The host manages the backing file's cache.
    if (operation == fcntl_command::read_advise)
        return valid_descriptor(fd) ? ReturnValue { }
                                    : ReturnValue::failure(error::bad_file_descriptor);
    if (operation == fcntl_command::preallocate)
        return preallocate_file(args);
    if (operation == 51U || operation == 85U) // F_FULLFSYNC / F_BARRIERFSYNC
        return sync_file(fd, file_sync);
    if (operation == fcntl_command::get_record_lock ||
        operation == fcntl_command::set_record_lock ||
        operation == fcntl_command::set_record_lock_wait ||
        operation == fcntl_command::set_record_lock_timeout ||
        (shared_state_->darwin_version >= DarwinGeneration::Ios9 &&
            operation >= fcntl_command::set_ofd_lock &&
            operation <= fcntl_command::set_ofd_lock_timeout))
        return record_lock(cpu, fd, operation, args[2]);
    if (operation == fcntl_command::static_content)
        return static_content_hint(fd);
    if (operation == fcntl_command::single_writer) {
        const auto file = files_.find(fd);
        if (file == files_.end() || file->second.descriptor() < 0)
            return ReturnValue::failure(error::bad_file_descriptor);
        // FSINGLE_WRITER is a fileglob hint, also visible through F_GETFL.
        // The backing filesystem handles its own write scheduling.
        constexpr auto hint = fcntl_command::single_writer_status;
        file->second.status_flags.replace(hint, args[2] != 0 ? hint : 0U);
        return { };
    }
    if (sockets_.contains(fd))
        return socket_fcntl(args);
    if (duplicating && kqueues_.contains(fd)) {
        const auto minimum = word(args[2]);
        if (minimum < 0 || minimum >= maximum_file_descriptors ||
            static_cast<std::uint64_t>(minimum) >=
                process_->resource_limits[darwin::resource::open_files].current)
            return ReturnValue::failure(error::invalid_argument);
        const auto target = available_descriptor(minimum);
        if (target < 0)
            return ReturnValue::failure(error::too_many_open_files);
        const auto status = apply_spawn_file_action({
            Arm64SpawnFileAction::Kind::Duplicate, fd,
            static_cast<std::uint32_t>(target), 0, { } });
        if (status != 0)
            return ReturnValue::failure(status);
        if (operation == fcntl_command::duplicate_descriptor_close_on_exec)
            set_descriptor_flags(target, DarwinFileGuard::descriptor_close_on_exec);
        return { static_cast<std::uint64_t>(target) };
    }
    const auto found = files_.find(fd);
    if (found == files_.end())
        return ReturnValue::failure(error::bad_file_descriptor);
    auto& file = found->second;

    switch (static_cast<std::uint32_t>(args[1])) {
    case fcntl_command::get_status_flags:
        return { file.status_flags };
    case fcntl_command::set_status_flags: {
        constexpr auto preserved = open_flag::access_mode |
                                   fcntl_command::single_writer_status;
        file.status_flags.replace(~preserved,
            static_cast<std::uint32_t>(args[2]) & open_flag::non_block);
        return { };
    }
    case fcntl_command::set_read_ahead:
    case fcntl_command::set_no_cache:
        return { };
    case fcntl_command::get_path: {
        const auto label = seatbelt_label();
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (const auto status = check_seatbelt_fd_locked(label, "file-read-metadata", file))
            return ReturnValue::failure(status);
        return memory_.copy_to_user(
                   args[2], std::as_bytes(std::span { file.guest_path.c_str(),
                                file.guest_path.size() + 1U }))
                   ? ReturnValue { }
                   : ReturnValue::failure(error::bad_address);
    }
    case fcntl_command::duplicate_descriptor:
    case fcntl_command::duplicate_descriptor_close_on_exec: {
        const auto minimum = word(args[2]);
        if (minimum < 0 || minimum >= maximum_file_descriptors)
            return ReturnValue::failure(error::invalid_argument);
        const auto target = available_descriptor(minimum);
        if (target < 0)
            return ReturnValue::failure(error::too_many_open_files);
        auto copy = file;
        copy.close_on_exec =
            args[1] == fcntl_command::duplicate_descriptor_close_on_exec;
        files_.emplace(target, std::move(copy));
        return { static_cast<std::uint64_t>(target) };
    }
    case 95: // F_SETCONFINED
    case 96: // F_GETCONFINED
        if (shared_state_->darwin_version < DarwinGeneration::Ios9)
            return ReturnValue::failure(error::invalid_argument);
        if (operation == 96)
            return { file.confined ? 1U : 0U };
        if (word(args[2]) == 0) {
            if (file.confined)
                return ReturnValue::failure(error::operation_not_permitted);
            return {};
        }
        if (!file.confined) {
            if (file.description.use_count() != 1)
                return ReturnValue::failure(error::would_block);
            if (!(descriptor_flags(fd) & DarwinFileGuard::descriptor_close_on_fork))
                return ReturnValue::failure(error::bad_file_descriptor);
            file.confined = true;
        }
        return {};
    case fcntl_command::add_file_signatures_return:
        if (shared_state_->darwin_version < DarwinGeneration::Ios9)
            return ReturnValue::failure(error::invalid_argument);
        [[fallthrough]];
    case fcntl_command::add_file_signatures: {
        const auto label = seatbelt_label();
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        if (const auto status = check_seatbelt_fd_locked(label, "file-read-data", file))
            return ReturnValue::failure(status);
        std::array<std::uint64_t, 3> signature_args;
        if (!memory_.copy_out(args[2], std::as_writable_bytes(std::span { signature_args })))
            return ReturnValue::failure(error::bad_address);
        const auto [start, signature_offset, signature_size] = signature_args;
        const auto finish_signature = [&](std::uint64_t covered) {
            // F_ADDFILESIGS_RETURN replaces fs_file_start with the signed
            // length rounded to a 4 KiB boundary. Keep the actual verified
            // execution range byte-exact, including on a cache hit.
            constexpr std::uint64_t mask = 4096U - 1U;
            if (operation == fcntl_command::add_file_signatures_return &&
                !memory_.write64(args[2], (covered + mask) & ~mask))
                return ReturnValue::failure(error::bad_address);
            return ReturnValue {};
        };
        // Darwin 15 raised CS_MAX_BLOB_SIZE for larger signed caches.
        const auto max_signature_size = shared_state_->darwin_version >= DarwinGeneration::Ios9
            ? 40U * 1024U * 1024U : 2560U * 1024U;
        if (signature_size > max_signature_size)
            return ReturnValue::failure(error::argument_list_too_long);

        struct stat status { };
        if (::fstat(file.descriptor(), &status) < 0)
            return ReturnValue::failure(guest_error(errno));
        if (!S_ISREG(status.st_mode) || status.st_size < 0)
            return ReturnValue::failure(error::invalid_argument);
        const auto size = static_cast<std::uint64_t>(status.st_size);
        if (start > size || signature_offset >= size - start || size == 0 ||
            size > std::numeric_limits<std::size_t>::max())
            return ReturnValue::failure(error::invalid_argument);
        const auto available = size - start - signature_offset;
        // dyld rounds this mapping to a guest VM page, which may span
        // several CodeDirectory hash slots. Inspect only actual file bytes.
        constexpr auto file_page_mask = AddressSpace64::user_page_size - 1U;
        const auto eof_padding = (0U - size) & file_page_mask;
        if (signature_size > available + eof_padding)
            return ReturnValue::failure(error::invalid_argument);

        // A signed execution source must be a firmware vnode on the guest
        // system volume. The compatibility fcntl still checks other files'
        // signatures, but those requests grant no executable provenance.
        const auto generation = path_within(rootfs_, file.path) &&
                hfs_volumes_.for_host_path(file.path).mount_point == "/" &&
                !writable_guest_path(file.path) && shared_state_->platform_trust_cache
            ? file_descriptor_generation(file.descriptor()) : std::nullopt;
        auto& retained = file.description->verified_code;
        if (retained && generation != retained->view->generation())
            retained.reset();
        std::optional<KernelSharedState::VerifiedCodeKey> key;
        if (generation && generation->file_size == size) {
            key.emplace(*generation, signature_args);
            const auto& records = shared_state_->verified_code_files;
            if (const auto existing = records.find(*key); existing != records.end()) {
                retained = existing->second;
                return finish_signature(retained->end - start);
            }
        }

        const auto mapping = ::mmap(nullptr, static_cast<std::size_t>(size),
            PROT_READ, MAP_PRIVATE, file.descriptor(), 0);
        if (mapping == MAP_FAILED)
            return ReturnValue::failure(guest_error(errno));
        const std::span file_data { static_cast<const std::byte*>(mapping),
            static_cast<std::size_t>(size) };
        const auto image = file_data.subspan(static_cast<std::size_t>(start));
        const auto signature =
            image.subspan(static_cast<std::size_t>(signature_offset),
                static_cast<std::size_t>(std::min(signature_size, available)));
        const auto verified = CodeSignature::inspect(
            image, signature, /*allow_contiguous_scatter=*/true);
        if (verified && key &&
            trusted_platform_code(*shared_state_->platform_trust_cache, *verified, rootfs_, file.path)) {
            const auto identity = sha256(file_data);
            if (file_descriptor_generation(file.descriptor()) == generation) {
                auto view = ImmutableFileView::open(file.path, *generation, identity, size);
                // A persistent immutable-cache entry must match the bytes
                // just inspected as well as the inspected vnode generation.
                if (view && sha256(view->bytes()) == identity) {
                    auto record = std::make_shared<const GuestVerifiedCodeFile>(
                        GuestVerifiedCodeFile { std::move(view), start,
                            start + verified->covered_bytes });
                    retained = record;
                    retain_verified_code(*shared_state_, *key, std::move(record));
                }
            }
        }
        ::munmap(mapping, static_cast<std::size_t>(size));
        return verified ? finish_signature(verified->covered_bytes)
                        : ReturnValue::failure(error_bad_executable);
    }
    default:
        if (output_.enabled("[arm64]"))
            output_.line(
                "[arm64] Unsupported fcntl command " + std::to_string(args[1]));
        return ReturnValue::failure(error::invalid_argument);
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::mmap(const Arguments& args)
{
    auto address = args[0];
    auto length = args[1];
    auto offset = args[5];
    const auto protection = static_cast<std::uint32_t>(args[2]);
    const auto flags = static_cast<std::uint32_t>(args[3]);
    const bool fixed = (flags & map_fixed) != 0;
    const bool anonymous = (flags & map_anonymous) != 0;
    const auto found = anonymous ? files_.end() : files_.find(word(args[4]));
    const auto shared_object = found == files_.end() ? nullptr
        : found->second.description->posix_shared_memory;
    if (length == 0 && shared_object)
        return { };
    if (length == 0 || offset > std::numeric_limits<off_t>::max() ||
        (protection & ~all_protections) != 0)
        return ReturnValue::failure(error::invalid_argument);
    const auto permissions = static_cast<MemoryPermission>(protection);
    const bool verified_execution = memory_.requires_verified_execution() &&
        has_permission(permissions, MemoryPermission::Execute);
    if (anonymous && offset != 0)
        return ReturnValue::failure(error::invalid_argument);
    const auto page_offset = offset & page_mask;
    offset -= page_offset;
    if (fixed) {
        if (address < page_offset)
            return ReturnValue::failure(error::invalid_argument);
        address -= page_offset;
    }
    if (fixed && (address & page_mask) != 0)
        return ReturnValue::failure(error::invalid_argument);
    if (length > std::numeric_limits<std::uint64_t>::max() - page_offset ||
        !page_range_valid(address, length + page_offset))
        return ReturnValue::failure(error::invalid_argument);
    const auto requested = length + page_offset;
    length = round_page(requested);
    const auto sharing = flags & (map_shared | map_private);
    if (sharing != map_shared && sharing != map_private)
        return ReturnValue::failure(error::invalid_argument);
    VmMappingAttributes attributes {
        .inheritance = sharing == map_shared ? VmInheritance::Share
                                             : VmInheritance::Copy,
    };

    if (shared_object) {
        const auto label = seatbelt_label();
        if (const auto denied = bsd::sandbox::evaluate(label,
                { .operation = "ipc-posix-shm-read-data",
                    .posix_ipc_name = shared_object->name }))
            return ReturnValue::failure(denied);
        auto access = bsd_vm::Protection { shared_state_->darwin_version }
            .file_mapping(permissions, found->second.status_flags,
                sharing == map_shared,
                bsd_vm::Protection::Object::PosixSharedMemory);
        if (access.error)
            return ReturnValue::failure(access.error);
        if (const auto denied = bsd::sandbox::evaluate(label,
                { .operation = "ipc-posix-shm-write-data",
                    .posix_ipc_name = shared_object->name })) {
            if (has_permission(permissions, MemoryPermission::Write))
                return ReturnValue::failure(denied);
            access.attributes.maximum_permissions = MemoryPermission::Read;
        }
        auto backing = bsd::posix_shm::mapping(
            *shared_state_, *shared_object, offset, requested, length);
        if (!backing)
            return ReturnValue::failure(error::invalid_argument);
        const auto mapped = memory_.map_shared_object(address, length,
            permissions, std::move(backing), fixed, access.attributes);
        return mapped ? ReturnValue { *mapped + page_offset }
                      : ReturnValue::failure(error::no_memory);
    }

    std::optional<std::uint64_t> mapped;
    if (anonymous) {
        if (verified_execution)
            return ReturnValue::failure(error::permission_denied);
        if (!fixed)
            mapped = memory_.allocate(
                length, permissions, address, guest_page_size, attributes);
        else if (memory_.map(address, length, permissions,
                     AddressSpace64::MappingMode::Replace, attributes))
            mapped = address;
    } else {
        if (found == files_.end())
            return ReturnValue::failure(error::bad_file_descriptor);
        const auto& file = found->second;
        const auto label = seatbelt_label();
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        if (const auto status = check_seatbelt_fd_locked(label, "file-read-data", file))
            return ReturnValue::failure(status);
        if (file.description->hfs_device_offset.has_value()) {
            // Directory-backed devices have no file to map.
            const auto disk = bsd::hfs_disk::partition(file.guest_path);
            constexpr std::uint32_t no_such_device = 19U;
            return ReturnValue::failure(
                disk->character ? no_such_device : error::invalid_argument);
        }
        std::shared_ptr<GuestFileGenerationRegistry> live_file_registry;
        if (sharing == map_shared) {
            if ((file.status_flags & open_flag::access_mode) == open_flag::write_only)
                return ReturnValue::failure(error::permission_denied);
            const auto access = bsd_vm::Protection { shared_state_->darwin_version }
                .file_mapping(permissions, file.status_flags, true,
                    bsd_vm::Protection::Object::File);
            if (access.error)
                return ReturnValue::failure(access.error);
            attributes = access.attributes;
            const bool live = file.description->is_regular_file() && writable_guest_path(file.path);
            const auto write_denied = live ? check_seatbelt_fd_locked(label, "file-write-data", file)
                                           : error::permission_denied;
            if (write_denied != 0) {
                if (has_permission(permissions, MemoryPermission::Write))
                    return ReturnValue::failure(write_denied);
                attributes.maximum_permissions = static_cast<MemoryPermission>(
                    static_cast<std::uint32_t>(attributes.maximum_permissions) &
                    ~static_cast<std::uint32_t>(MemoryPermission::Write));
            }
            if (live)
                live_file_registry = shared_state_->guest_file_generation_registry;
        }
        const auto code = live_file_registry ? nullptr : file.description->verified_code;
        if (verified_execution && (!code || !code->contains(offset, length) ||
                !code->view ||
                file_descriptor_generation(file.descriptor()) != code->view->generation()))
            return ReturnValue::failure(error::permission_denied);
        if (!fixed) {
            mapped = memory_.allocate_file(length, permissions, file.path,
                offset, address, file.descriptor(), guest_page_size, attributes, code,
                live_file_registry);
        } else if (memory_.map_file(address, length, permissions, file.path,
                       offset, AddressSpace64::MappingMode::Replace,
                       file.descriptor(), attributes, code, live_file_registry)) {
            mapped = address;
        }
    }
    return mapped ? ReturnValue { *mapped + page_offset }
                  : ReturnValue::failure(error::no_memory);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::posix_shared_memory(
    std::uint32_t number, const Arguments& args)
{
    const auto name = memory_.read_c_string(args[0], 256);
    if (!name)
        return ReturnValue::failure(error::bad_address);
    const auto label = seatbelt_label();
    if (number == 267)
        return ReturnValue::failure(
            bsd::posix_shm::unlink(*shared_state_, *process_, *name, label));

    const auto fd = available_descriptor();
    if (fd < 0)
        return ReturnValue::failure(error::too_many_open_files);
    const auto options = static_cast<std::uint32_t>(args[1]);
    auto description = shared_state_->advisory_file_locks->open(0, -1);
    const auto handle = bsd::posix_shm::open(*shared_state_, *process_,
        *name, options, static_cast<std::uint32_t>(args[2]), label);
    if (handle.error)
        return ReturnValue::failure(handle.error);
    description->posix_shared_memory = handle.object;
    files_.emplace(fd, OpenFile { std::move(description), { },
        *name, OpenFileStatusFlags { options & darwin::open_flag::access_mode }, true });
    if (output_.verbose())
        output_.write("[vfs] arm64 shm_open " + *name + " pid=" +
            std::to_string(process_->pid) + " fd=" + std::to_string(fd) + "\n");
    return { .first = static_cast<std::uint64_t>(fd) };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl(Arguments args, bool by_name)
{
    namespace sysctl = darwin::sysctl;
    const bool darwin15 = shared_state_->darwin_version >= DarwinGeneration::Ios9;
    // NAME2OID and sysctlbyname share the same LP64 leaf overrides.
    const auto resolve = [&](std::string_view name,
                             std::span<std::uint32_t> result) -> std::size_t {
        auto oid = sysctl::resolve_name(name);
        if (name.ends_with('.'))
            name.remove_suffix(1);
        // These optional IOPMRootDomain nodes are absent from the N51
        // kernelcache. The stock HFS checker explicitly accepts ENOENT.
        if (device_.processor.model == ArmCpuModelKind::AppleCyclone &&
            (name == "kern.progressmeter" || name == "kern.progressmeterenable"))
            return 0;
        // These frequency and CPU brand leaves are absent on N51.
        if (device_.processor.model == ArmCpuModelKind::AppleCyclone &&
            (name == "hw.cpufrequency_max" || name == "hw.busfrequency_max" ||
                name == "machdep.cpu.brand_string"))
            return 0;
        if (name == "kern.minimalboot" && shared_state_->darwin_version >= DarwinGeneration::Ios9)
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_kernel, kernel_minimal_boot }, 2 };
        else if (name == "kern.monotonicclock")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_kernel, sysctl::kernel_monotonic_clock }, 2 };
        else if (name == "kern.memorystatus_level")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_kernel, sysctl::kernel_memory_status_level }, 2 };
        else if (name == "kern.setthread_cpupercent")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_kernel, sysctl::kernel_thread_cpu_percentage }, 2 };
        else if (name == "kern.waketime")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_kernel, kernel_wake_time }, 2 };
        else if (name == "vm.loadavg")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_vm, sysctl::vm_load_average }, 2 };
        else if (name == "net.statistics")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_network, network_statistics_oid }, 2
            };
        else if (name == "hw.cputype")
            oid = sysctl::ObjectIdentifier { { sysctl::control_hardware, 1005 },
                2 };
        else if (name == "hw.cpusubtype")
            oid = sysctl::ObjectIdentifier { { sysctl::control_hardware, 1006 },
                2 };
        else if (name == "hw.cpu64bit_capable")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_hardware, hardware_cpu64bit_capable }, 2 };
        else if (name == "hw.l2cachesize")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_hardware, hardware_l2_cache_size64 }, 2
            };
        else if (name == "hw.l2cachesize_compat")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_hardware, sysctl::hardware_l2_cache_size }, 2
            };
        else if (name == "hw.l3cachesize")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_hardware, hardware_l3_cache_size64 }, 2
            };
        else if (name == "hw.l3cachesize_compat")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_hardware, sysctl::hardware_l3_cache_size }, 2
            };
        else if (name == "kern.usrstack64")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_kernel, kernel_user_stack64 }, 2
            };
        else if (name == "kern.threadname")
            oid = sysctl::ObjectIdentifier {
                { sysctl::control_kernel, kernel_thread_name }, 2
            };
        std::span<const std::uint32_t> components;
        if (darwin15 && name == "kern.monotonicclock_rate_usecs")
            components = monotonic_rate_oid;
        else if (darwin15 && name == "kern.memorystatus_vm_pressure_level")
            components = pressure_level_oid;
        else if (darwin15 && name == "kern.memorystatus_early_boot_level")
            components = early_boot_level_oid;
        else if (darwin15 && name == "machdep.wake_abstime")
            components = wake_abstime_oid;
        else if (darwin15 && name == "debug.jetsam_diagnostic_mode")
            components = jetsam_diagnostic_oid;
        else if (darwin15 && name == "net.necp.drop_all_level")
            components = necp_drop_all_oid;
        else if (name == "vfs.generic.noremotehang")
            components = vfs_no_remote_hang_oid;
        else if (name == "kern.ipc.io_policy.throttled")
            components = ipc_io_policy_throttled_oid;
        else if (oid)
            components = std::span { oid->components }.first(oid->size);
        else {
            const auto entry = std::ranges::find(network_protocol_sysctls, name,
                &NetworkProtocolSysctl::name);
            if (entry != network_protocol_sysctls.end())
                components = entry->oid;
        }
        if (components.empty()) {
            if (output_.enabled("[arm64]"))
                output_.line("[arm64] Unknown sysctl name " + std::string { name });
            return 0;
        }
        std::ranges::copy(components, result.begin());
        return components.size();
    };
    std::array<std::uint32_t, sysctl::maximum_name_components> mib {};
    if (by_name) {
        if (!args[1])
            return ReturnValue::failure(error::no_entry);
        if (args[1] >= pathname_size)
            return ReturnValue::failure(error::name_too_long);
        std::array<char, pathname_size> buffer;
        const auto input = std::span { buffer }.first(args[1]);
        if (!memory_.copy_out(args[0], std::as_writable_bytes(input)))
            return ReturnValue::failure(error::bad_address);
        const std::string_view name { input.data(), input.size() };
        args[1] = resolve(name.substr(0, name.find('\0')), mib);
        if (!args[1])
            return ReturnValue::failure(error::no_entry);
    } else {
        if (args[1] < 2 || args[1] > mib.size())
            return ReturnValue::failure(error::invalid_argument);
        if (!memory_.copy_out(args[0], std::as_writable_bytes(std::span { mib }.first(args[1]))))
            return ReturnValue::failure(error::bad_address);
    }
    const auto control = mib[0], selector = mib[1];
    const bool l3_cache =
        control == sysctl::control_hardware &&
        (selector == sysctl::hardware_l3_cache_size ||
            selector == hardware_l3_cache_size64);
    const bool wake_time = control == sysctl::control_kernel &&
        selector == kernel_wake_time;
    const bool send_cga_parameters = args[1] >= send_cga_parameters_oid.size() &&
        control == send_cga_parameters_oid[0] && selector == send_cga_parameters_oid[1] &&
        mib[2] == send_cga_parameters_oid[2] &&
        mib[3] == send_cga_parameters_oid[3];
    const bool ipc_io_policy_throttled =
        args[1] >= ipc_io_policy_throttled_oid.size() &&
        control == ipc_io_policy_throttled_oid[0] &&
        selector == ipc_io_policy_throttled_oid[1] &&
        mib[2] == ipc_io_policy_throttled_oid[2] &&
        mib[3] == ipc_io_policy_throttled_oid[3];
    // CTL_UNSPEC/NAME2OID passes the queried name in newp without writing state.
    const bool name_lookup = control == sysctl::control_unspecified &&
        selector == sysctl::operation_name_to_oid;
    const bool no_remote_hang = args[1] == vfs_no_remote_hang_oid.size() &&
        control == vfs_no_remote_hang_oid[0] &&
        selector == vfs_no_remote_hang_oid[1] &&
        mib[2] == vfs_no_remote_hang_oid[2];
    const bool kernel_limit = args[1] == 2 && control == sysctl::control_kernel &&
        (selector == sysctl::kernel_argmax || selector == sysctl::kernel_clock_rate);
    const bool process_arguments = control == sysctl::control_kernel &&
        selector == sysctl::kernel_process_arguments2;
    // This VFS selector uses newp as the PID argument for both operations.
    const bool writing = args[4] != 0 && !name_lookup &&
        !(no_remote_hang && args[2] != 0) &&
        (!(kernel_limit || process_arguments || wake_time || l3_cache ||
              send_cga_parameters || ipc_io_policy_throttled) || args[5] != 0);
    const auto operation = writing ? "sysctl-write" : "sysctl-read";
    if (const auto denied = bsd::sandbox::enforce(
            *shared_state_, process_->pid, { .operation = operation }))
        return ReturnValue::failure(denied);
    const auto copy_fixed_value = [&](std::span<const std::byte> bytes) {
        const auto capacity = args[3] != 0 ? memory_.read64(args[3])
                                          : std::optional<std::uint64_t> { 0 };
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        const bool short_buffer = args[2] != 0 && *capacity < bytes.size();
        if (args[2] != 0 && !short_buffer && !memory_.copy_to_user(args[2], bytes))
            return ReturnValue::failure(error::bad_address);
        // XNU's fixed-size transfer leaves a short buffer untouched. The
        // syscall replaces ENOMEM with the status from copying out oldlenp.
        if (args[3] != 0)
            return memory_.write64(args[3], short_buffer ? 0 : bytes.size())
                ? ReturnValue { } : ReturnValue::failure(error::bad_address);
        return short_buffer ? ReturnValue::failure(error::no_memory) : ReturnValue { };
    };
    if (darwin15) {
        const auto oid = std::span { mib }.first(args[1]);
        if (std::ranges::equal(oid, early_boot_level_oid)) {
            // A privileged boot client snapshots kern.memorystatus_level
            // here. Keep that sample separate from the live percentage.
            auto& sample = shared_state_->memorystatus_early_boot_level;
            const auto previous = sample.load();
            std::optional<std::uint32_t> next;
            if (writing) {
                if (process_->effective_uid != 0)
                    return ReturnValue::failure(error::operation_not_permitted);
                if (args[5] != sizeof(previous))
                    return ReturnValue::failure(error::invalid_argument);
                next = memory_.read32(args[4]);
                if (!next)
                    return ReturnValue::failure(error::bad_address);
                if (*next > 100)
                    return ReturnValue::failure(error::invalid_argument);
            }
            const auto result = copy_fixed_value(std::as_bytes(std::span { &previous, 1 }));
            if (!result.error && next)
                sample.store(*next);
            return result;
        }
        const bool jetsam = std::ranges::equal(oid, jetsam_diagnostic_oid);
        const bool necp = std::ranges::equal(oid, necp_drop_all_oid);
        const bool rate = std::ranges::equal(oid, monotonic_rate_oid);
        const bool wake = std::ranges::equal(oid, wake_abstime_oid);
        const bool pressure = std::ranges::equal(oid, pressure_level_oid);
        if (jetsam || necp || rate || wake || pressure) {
            // The platform has not slept, and the monotonic clock runs at
            // one million microseconds per second. Pressure is the dispatch
            // NOTE_MEMORYSTATUS_PRESSURE_NORMAL bit, not a free percentage.
            std::array<std::byte, 8> bytes {};
            if (rate)
                encode(bytes, 0, std::uint64_t { 1'000'000 });
            if (pressure)
                encode(bytes, 0, std::uint32_t { 1 });
            if (writing) {
                if ((!jetsam && !necp) || process_->effective_uid != 0)
                    return ReturnValue::failure(error::operation_not_permitted);
                if (args[5] != sizeof(std::uint32_t))
                    return ReturnValue::failure(error::invalid_argument);
                const auto mode = memory_.read32(args[4]);
                if (!mode)
                    return ReturnValue::failure(error::bad_address);
                if (jetsam && *mode > 2)
                    return ReturnValue::failure(error::invalid_argument);
                // No diagnostic jetsam or NECP drop policy is active. Never
                // acknowledge a request to enable a policy we cannot enforce.
                if (*mode != 0)
                    return ReturnValue::failure(error::not_supported);
            }
            return copy_fixed_value(std::span { bytes }.first(rate || wake ? 8U : 4U));
        }
    }
    if (ipc_io_policy_throttled) {
        if (args[1] != ipc_io_policy_throttled_oid.size())
            return ReturnValue::failure(error::is_directory);
        // sysctl_root uses proc_suser, which checks the process credential.
        if (writing && process_->effective_uid != 0)
            return ReturnValue::failure(error::operation_not_permitted);

        // The guest network backends have no Darwin TCP background
        // congestion controller. Report disabled and reject enabling it.
        constexpr std::array<std::byte, sizeof(std::int32_t)> disabled { };
        if (!writing)
            return copy_fixed_value(disabled);
        const auto capacity = args[3] != 0 ? memory_.read64(args[3])
                                          : std::optional<std::uint64_t> { 0 };
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        if (args[2] != 0) {
            if (*capacity < disabled.size())
                return copy_fixed_value(disabled);
            if (!memory_.copy_to_user(args[2], disabled))
                return ReturnValue::failure(error::bad_address);
        }
        if (args[5] < disabled.size())
            return ReturnValue::failure(error::invalid_argument);
        std::uint32_t mode;
        if (args[5] == sizeof(std::int64_t)) {
            const auto input = memory_.read64(args[4]);
            if (!input)
                return ReturnValue::failure(error::bad_address);
            mode = static_cast<std::uint32_t>(*input);
            if (std::bit_cast<std::int64_t>(*input) != std::bit_cast<std::int32_t>(mode))
                return ReturnValue::failure(error::result_too_large);
        } else {
            const auto input = memory_.read32(args[4]);
            if (!input)
                return ReturnValue::failure(error::bad_address);
            mode = *input;
        }
        if (mode != 0)
            return ReturnValue::failure(error::not_supported);
        return args[3] == 0 || memory_.write64(args[3], disabled.size())
            ? ReturnValue { } : ReturnValue::failure(error::bad_address);
    }
    if (kernel_limit) {
        if (writing)
            return ReturnValue::failure(error::operation_not_permitted);
        if (selector == sysctl::kernel_argmax) {
            std::array<std::byte, sizeof(std::uint32_t)> bytes { };
            encode(bytes, 0, sysctl::maximum_exec_argument_bytes);
            return copy_fixed_value(bytes);
        }
        constexpr auto words = sysctl::clock_rate_words;
        std::array<std::byte, words.size() * sizeof(words[0])> bytes { };
        for (std::size_t index = 0; index < words.size(); ++index)
            encode(bytes, index * sizeof(words[0]), words[index]);
        return copy_fixed_value(bytes);
    }
    if (control == sysctl::control_network &&
        selector == darwin::route::protocol_family)
        return sysctl_route_interfaces(args);
    if (control == sysctl::control_network &&
        selector == darwin::network::address_family_link)
        return sysctl_link_interface(args);
    if (wake_time) {
        if (args[1] != 2)
            return ReturnValue::failure(error::is_directory);
        if (writing)
            return ReturnValue::failure(error::operation_not_permitted);
        // The emulated system has not undergone a platform sleep and wake.
        // Display power transitions and timer wakeups do not change this value.
        constexpr std::array<std::byte, 16> initial_wake_time { };
        return copy_fixed_value(initial_wake_time);
    }
    if (send_cga_parameters) {
        if (args[1] != send_cga_parameters_oid.size())
            return ReturnValue::failure(error::is_directory);
        if (writing && process_->effective_uid != 0)
            return ReturnValue::failure(error::operation_not_permitted);
        if (args[5] > maximum_cga_parameters_size)
            return ReturnValue::failure(error::invalid_argument);
        if (writing) {
            if (!memory_.accessible(args[4], args[5], MemoryPermission::Read))
                return ReturnValue::failure(error::bad_address);
            return ReturnValue::failure(error::not_supported);
        }
        // The isolated guest network has no CGA configuration to copy out.
        return copy_fixed_value({ });
    }
    if (control == sysctl::control_network &&
        selector == network_statistics_oid && args[1] == 2)
        return sysctl_network_statistics(args);
    if (control == sysctl::control_kernel) {
        if (selector == sysctl::kernel_process)
            return sysctl_process_table(args);
        if (process_arguments)
            return sysctl_process_arguments(args);
        if (selector == sysctl::kernel_hostname && args[1] == 2U)
            return sysctl_hostname(args);
    }
    if (control == sysctl::control_kernel && selector == kernel_thread_name &&
        args[1] == 2)
        return sysctl_thread_name(args);
    if (no_remote_hang)
        return sysctl_vfs_no_remote_hang(args);

    if (l3_cache) {
        if (args[1] != 2)
            return ReturnValue::failure(error::is_directory);
        if (writing)
            return ReturnValue::failure(error::operation_not_permitted);
        // N51 registers both the legacy int and the named quad. Its
        // hardware handler returns EINVAL before either value can be copied.
        return ReturnValue::failure(error::invalid_argument);
    }

    if (control == sysctl::control_hardware && args[1] == 2 &&
        (selector == sysctl::hardware_l2_cache_size ||
            selector == hardware_l2_cache_size64)) {
        if (args[4] != 0)
            return ReturnValue::failure(error::operation_not_permitted);
        const auto cache = device_.processor.topology.l2_cache_bytes;
        if (cache == 0)
            return ReturnValue::failure(error::invalid_argument);
        std::array<std::byte, sizeof(std::uint64_t)> bytes { };
        encode(bytes, 0, cache);
        const auto size = selector == sysctl::hardware_l2_cache_size
            ? sizeof(cache) : bytes.size();
        return copy_fixed_value(std::span(bytes).first(size));
    }

    std::array<std::byte, 40> numeric { };
    std::span<const std::byte> value;
    auto set_number = [&]<class Number>(Number number) {
        encode(numeric, 0, number);
        value = std::span { numeric }.first(sizeof(number));
    };
    auto set_string = [&](const char* string) {
        value = std::as_bytes(std::span { string, std::strlen(string) + 1U });
    };
    if (name_lookup) {
        if (args[4] == 0 || args[5] == 0 || args[5] > pathname_size)
            return ReturnValue::failure(error::invalid_argument);
        std::array<char, pathname_size> buffer;
        auto input = std::span { buffer }.first(static_cast<std::size_t>(args[5]));
        if (!memory_.copy_out(args[4], std::as_writable_bytes(input)))
            return ReturnValue::failure(error::bad_address);
        std::string_view name { input.data(), input.size() };
        name = name.substr(0, name.find('\0'));
        std::array<std::uint32_t, 4> resolved;
        const auto count = resolve(name, resolved);
        if (!count)
            return ReturnValue::failure(error::no_entry);
        const auto components = std::span { resolved }.first(count);
        for (std::size_t index = 0; index < components.size(); ++index)
            encode(numeric, 4 * index, components[index]);
        value = std::span { numeric }.first(4 * components.size());
    } else if (control == sysctl::control_kernel &&
        selector == sysctl::kernel_thread_cpu_percentage && args[1] == 2) {
        if (args[4] == 0) {
            return args[3] == 0 || memory_.write64(args[3], 0)
                       ? ReturnValue { }
                       : ReturnValue::failure(error::bad_address);
        }
        if (args[2] != 0) {
            const auto capacity = memory_.read64(args[3]);
            if (!capacity)
                return ReturnValue::failure(error::bad_address);
            constexpr std::array<std::byte, sizeof(std::uint32_t)> old_value { };
            const auto copied = std::min<std::uint64_t>(*capacity, old_value.size());
            if (copied != 0 && !memory_.copy_to_user(
                    args[2], std::span(old_value).first(copied)))
                return ReturnValue::failure(error::bad_address);
            if (copied != old_value.size())
                return ReturnValue::failure(memory_.write64(args[3], copied)
                        ? error::no_memory : error::bad_address);
        }
        if (args[5] < sizeof(std::uint32_t))
            return ReturnValue::failure(error::invalid_argument);
        const auto limit = memory_.read32(args[4]);
        if (!limit)
            return ReturnValue::failure(error::bad_address);
        if (args[5] == sizeof(std::uint64_t)) {
            const auto wide = memory_.read64(args[4]);
            if (!wide)
                return ReturnValue::failure(error::bad_address);
            if (std::bit_cast<std::int64_t>(*wide) != std::bit_cast<std::int32_t>(*limit))
                return ReturnValue::failure(error::result_too_large);
        }
        const auto percent = *limit & 0xffU;
        if (percent > 100U)
            return ReturnValue::failure(error::invalid_argument);
        // Darwin 13 ARM64 computes the nanoseconds argument with a 32-bit mul.
        constexpr std::uint32_t nanoseconds_per_millisecond = 1'000'000;
        const auto interval = (*limit >> 8U) * nanoseconds_per_millisecond;
        if (interval < nanoseconds_per_millisecond || !thread_cpu_limit_handler_ ||
            !thread_cpu_limit_handler_(current_thread_slot_, percent, interval))
            return ReturnValue::failure(error::io);
        return args[3] == 0 || memory_.write64(args[3], sizeof(std::uint32_t))
            ? ReturnValue { } : ReturnValue::failure(error::bad_address);
    } else if (control == sysctl::control_network &&
        args[1] == 4 && (selector == darwin::network::address_family_inet ||
            selector == darwin::network::address_family_inet6)) {
        const auto entry = std::ranges::find(network_protocol_sysctls,
            std::array { control, selector, mib[2], mib[3] }, &NetworkProtocolSysctl::oid);
        if (entry == network_protocol_sysctls.end())
            return ReturnValue::failure(error::no_entry);
        return sysctl_network_protocol(args, entry->send_mode);
    } else if (args[4] != 0) {
        return ReturnValue::failure(error::operation_not_permitted);
    } else if (control == sysctl::control_vm && selector == sysctl::vm_load_average &&
        args[1] == 2) {
        if (!scheduler_)
            return ReturnValue::failure(error::not_supported);
        const auto& average = scheduler_->load_average();
        for (std::size_t index = 0; index < average.size(); ++index)
            encode(numeric, sizeof(std::uint32_t) * index, average[index]);
        encode(numeric, 16, XnuScheduler::load_average_scale);
        value = std::span { numeric }.first(24);
    } else if (control == sysctl::control_vfs && selector == sysctl::vfs_generic) {
        if (args[1] == 2)
            return ReturnValue::failure(error::is_directory);
        const auto leaf = mib[2];
        if (leaf == sysctl::vfs_max_type_number) {
            set_number(sysctl::vfs_max_type_number_value);
        } else if (leaf == sysctl::vfs_conf) {
            if (args[1] < 4)
                return ReturnValue::failure(error::not_directory);
            const auto type = mib[3];
            constexpr auto hfs_type = 17U;
            constexpr auto devfs_type = 19U;
            if (type != hfs_type && type != devfs_type)
                return ReturnValue::failure(error::not_supported);
            const std::string_view name = type == hfs_type ? "hfs" : "devfs";
            std::memcpy(numeric.data() + 4, name.data(), name.size());
            encode(numeric, 20, type);
            const std::shared_lock lock { shared_state_->filesystem_mutex };
            const auto count = std::ranges::count(
                shared_state_->mounts, name, &KernelSharedState::MountEntry::type);
            encode(numeric, 24, static_cast<std::uint32_t>(count));
            // Darwin 13 vfsconf reports permanent filesystem flags.
            encode(numeric, 28, type == hfs_type ? 0x00009000U : 0x04100000U);
            value = numeric;
        } else {
            return ReturnValue::failure(error::no_entry);
        }
    } else if (control == sysctl::control_hardware && args[1] == 2) {
        switch (selector) {
        case sysctl::hardware_machine:
            set_string(shared_state_->device_product_type.c_str());
            break;
        case sysctl::hardware_model:
            set_string(shared_state_->device_hardware_model.c_str());
            break;
        case sysctl::hardware_target_type:
            set_string("n51");
            break;
        case sysctl::hardware_page_size:
            set_number(std::uint32_t { guest_page_size });
            break;
        case sysctl::hardware_memory_size:
            set_number(shared_state_->device_ram_bytes);
            break;
        case sysctl::hardware_physical_memory:
        case sysctl::hardware_user_memory:
            set_number(
                static_cast<std::uint32_t>(shared_state_->device_ram_bytes));
            break;
        case sysctl::hardware_byte_order:
            set_number(std::uint32_t { 1234 });
            break;
        case sysctl::hardware_cache_line:
            set_number(std::uint32_t { 64 });
            break;
        case hardware_cpu64bit_capable:
            set_number(static_cast<std::uint32_t>(
                arm_architecture_for_model(device_.processor.model) == ArmArchitectureVersion::Armv8));
            break;
        case 1005:
            set_number(shared_state_->device_cpu_type);
            break;
        case 1006:
            set_number(shared_state_->device_cpu_subtype);
            break;
        default:
            if (sysctl::is_hardware_cpu_count_selector(selector))
                set_number(device_.processor.topology.logical_cpu_count);
            break;
        }
    } else if (control == sysctl::control_kernel && args[1] == 2) {
        switch (selector) {
        case sysctl::kernel_operating_system_type:
            set_string(shared_state_->darwin_kernel_identity
                    .operating_system_type.c_str());
            break;
        case sysctl::kernel_operating_system_release:
            set_string(shared_state_->darwin_kernel_identity
                    .operating_system_release.c_str());
            break;
        case sysctl::kernel_operating_system_revision:
            set_number(
                shared_state_->darwin_kernel_identity.operating_system_revision);
            break;
        case sysctl::kernel_version:
            set_string(shared_state_->darwin_kernel_identity.version.c_str());
            break;
        case sysctl::kernel_maximum_processes:
            set_number(maximum_process_count);
            break;
        case sysctl::kernel_boot_arguments:
            // The userspace boot session has no platform boot arguments.
            set_string("");
            break;
        case kernel_minimal_boot:
            if (shared_state_->darwin_version < DarwinGeneration::Ios9)
                return ReturnValue::failure(error::no_entry);
            [[fallthrough]];
        case sysctl::kernel_netboot:
        case sysctl::kernel_safeboot:
            set_number(std::uint32_t { 0 });
            break;
        case sysctl::kernel_boot_session_uuid:
            set_string(shared_state_->boot_session_uuid.c_str());
            break;
        case sysctl::kernel_monotonic_clock_usecs:
            set_number(shared_state_->clock.now() / 1000U);
            break;
        case sysctl::kernel_monotonic_clock:
            set_number(static_cast<std::uint32_t>(
                    shared_state_->clock.now() / nanoseconds_per_second));
            break;
        case sysctl::kernel_memory_status_level: {
            const auto pages = shared_state_->device_ram_bytes / AddressSpace64::page_size;
            const auto used = resident_guest_pages_query_
                ? resident_guest_pages_query_() : memory_.resident_page_count();
            const auto free = pages - std::min<std::uint64_t>(used, pages);
            set_number(static_cast<std::uint32_t>(pages ? (100U * free / pages) : 0U));
            break;
        }
        case sysctl::kernel_boot_time: {
            const auto boot = shared_state_->clock.boot_time();
            encode(numeric, 0, boot / nanoseconds_per_second);
            encode(numeric, 8, static_cast<std::uint32_t>(
                                   boot % nanoseconds_per_second / 1000U));
            value = std::span { numeric }.first(16);
            break;
        }
        case kernel_user_stack64:
            set_number(user_stack_top_);
            break;
        case sysctl::kernel_build_version:
            set_string(
                shared_state_->darwin_kernel_identity.build_version.c_str());
            break;
        case sysctl::kernel_maximum_files_per_process:
            set_number(std::uint32_t { maximum_file_descriptors });
            break;
        default:
            break;
        }
    }
    if (value.empty()) {
        if (output_.enabled("[arm64]"))
            output_.line("[arm64] Unknown sysctl " + std::to_string(control) +
                         "." + std::to_string(selector));
        return ReturnValue::failure(error::no_entry);
    }
    if (args[3] == 0)
        return args[2] == 0 ? ReturnValue { }
                            : ReturnValue::failure(error::bad_address);
    std::uint64_t capacity = value.size();
    if (args[2] != 0) {
        const auto old_length = memory_.read64(args[3]);
        if (!old_length)
            return ReturnValue::failure(error::bad_address);
        capacity = *old_length;
        const auto copied = static_cast<std::size_t>(
            std::min<std::uint64_t>(capacity, value.size()));
        if (!memory_.copy_to_user(args[2], value.first(copied)))
            return ReturnValue::failure(error::bad_address);
    }
    if (!memory_.write64(args[3], value.size()))
        return ReturnValue::failure(error::bad_address);
    return capacity >= value.size() ? ReturnValue { }
                                    : ReturnValue::failure(error::no_memory);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_network_statistics(
    const Arguments& args)
{
    const bool writing = args[4] != 0;
    if (writing && process_->effective_uid != 0)
        return ReturnValue::failure(error::operation_not_permitted);

    const std::lock_guard lock { shared_state_->network_mutex };
    auto& collect = shared_state_->network_statistics_collection;
    constexpr auto value_size = sizeof(collect);
    if (args[2] != 0) {
        const auto capacity = memory_.read64(args[3]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        std::array<std::byte, value_size> value { };
        encode(value, 0, collect);
        const auto copied = std::min<std::uint64_t>(*capacity, value_size);
        if (!memory_.copy_to_user(args[2], std::span(value).first(copied)))
            return ReturnValue::failure(error::bad_address);
        if (*capacity < value_size) {
            if (!memory_.write64(args[3], copied))
                return ReturnValue::failure(error::bad_address);
            return ReturnValue::failure(error::no_memory);
        }
    }
    if (args[3] != 0 && !memory_.write64(args[3], value_size))
        return ReturnValue::failure(error::bad_address);
    if (writing) {
        if (args[5] < value_size)
            return ReturnValue::failure(error::invalid_argument);
        const auto replacement = memory_.read32(args[4]);
        if (!replacement)
            return ReturnValue::failure(error::bad_address);
        collect = *replacement;
    }
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_network_protocol(
    const Arguments& args, bool send_mode)
{
    const bool writing = args[4] != 0;
    if (writing && (!send_mode || process_->effective_uid != 0))
        return ReturnValue::failure(error::operation_not_permitted);
    const std::lock_guard lock { shared_state_->network_mutex };
    auto& configured_mode = shared_state_->ipv6_send_configured_mode;
    const auto value = send_mode ? configured_mode : std::uint32_t { 1 };
    constexpr auto size = sizeof(value);
    if (args[2] != 0) {
        const auto capacity = memory_.read64(args[3]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        const auto count = std::min<std::uint64_t>(*capacity, size);
        std::array<std::byte, size> bytes { };
        encode(bytes, 0, value);
        if (!memory_.copy_to_user(args[2], std::span(bytes).first(count)))
            return ReturnValue::failure(error::bad_address);
        if (count < size) {
            return ReturnValue::failure(memory_.write64(args[3], count)
                    ? error::no_memory : error::bad_address);
        }
    }
    if (writing) {
        if (args[5] < size)
            return ReturnValue::failure(error::invalid_argument);
        const auto mode = memory_.read32(args[4]);
        if (!mode)
            return ReturnValue::failure(error::bad_address);
        if (args[5] == sizeof(std::uint64_t)) {
            const auto wide = memory_.read64(args[4]);
            if (!wide)
                return ReturnValue::failure(error::bad_address);
            if (std::bit_cast<std::int64_t>(*wide) != std::bit_cast<std::int32_t>(*mode))
                return ReturnValue::failure(error::result_too_large);
        }
        configured_mode = *mode;
    }
    return args[3] == 0 || memory_.write64(args[3], size)
        ? ReturnValue { } : ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_vfs_no_remote_hang(
    const Arguments& args)
{
    if (args[4] == 0U || args[5] < sizeof(std::uint32_t))
        return ReturnValue::failure(error::invalid_argument);
    const auto raw = memory_.read32(args[4]);
    if (!raw)
        return ReturnValue::failure(error::bad_address);
    const auto signed_pid = static_cast<std::int64_t>(word(*raw));
    const auto pid = static_cast<std::uint32_t>(
        signed_pid < 0 ? -signed_pid : signed_pid);
    const auto reading = args[2] != 0U;
    bool enabled;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(pid);
        if (target == shared_state_->processes.end() || target->second.exited)
            return ReturnValue::failure(error::no_such_process);
        auto& record = target->second;
        if (!reading) {
            if (pid != process_->pid && process_->effective_uid != 0U)
                return ReturnValue::failure(error::operation_not_permitted);
            record.vfs_no_remote_hang = signed_pid >= 0;
        }
        enabled = record.vfs_no_remote_hang;
    }

    if (reading) {
        const auto capacity = memory_.read64(args[3]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        if (*capacity < sizeof(std::uint32_t))
            return ReturnValue::failure(error::no_memory);
        if (!memory_.write32(args[2], enabled ? 1U : 0U))
            return ReturnValue::failure(error::bad_address);
    }
    if (args[3] != 0U &&
        !memory_.write64(args[3], reading ? sizeof(std::uint32_t) : 0U))
        return ReturnValue::failure(error::bad_address);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_hostname(
    const Arguments& args)
{
    constexpr std::size_t hostname_capacity = 256;
    const auto writing = args[4] != 0U && args[5] != 0U;
    if (writing && process_->effective_uid != 0U)
        return ReturnValue::failure(error::operation_not_permitted);

    const std::lock_guard lock { shared_state_->mach_mutex };
    auto& hostname = shared_state_->hostname;
    auto length = hostname.size() + 1U;
    if (args[2] != 0U) {
        const auto capacity = memory_.read64(args[3]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        length = std::min<std::uint64_t>(length, *capacity);
        if (length == 0U)
            return ReturnValue::failure(error::no_memory);
        std::array<char, hostname_capacity> bytes { };
        std::copy_n(hostname.begin(), length - 1U, bytes.begin());
        if (!memory_.copy_to_user(
                args[2], std::as_bytes(std::span { bytes }).first(length)))
            return ReturnValue::failure(error::bad_address);
    }
    if (writing) {
        if (args[5] >= hostname_capacity)
            return ReturnValue::failure(error::invalid_argument);
        std::array<char, hostname_capacity> bytes { };
        if (!memory_.copy_out(args[4], std::as_writable_bytes(std::span { bytes })
                                          .first(static_cast<std::size_t>(args[5]))))
            return ReturnValue::failure(error::bad_address);
        hostname.assign(bytes.data());
    }
    if (args[3] != 0U && !memory_.write64(args[3], length))
        return ReturnValue::failure(error::bad_address);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::set_thread_name(
    std::uint64_t address, std::uint64_t length)
{
    if (length >= thread_name_size)
        return ReturnValue::failure(error::name_too_long);
    std::array<char, thread_name_size> name { };
    const auto bytes = std::as_writable_bytes(std::span { name })
                           .first(static_cast<std::size_t>(length));
    if (!bytes.empty() && !memory_.copy_out(address, bytes))
        return ReturnValue::failure(error::bad_address);
    thread_names_.insert_or_assign(current_thread_slot_, name.data());
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_thread_name(
    const Arguments& args)
{
    const auto found = thread_names_.find(current_thread_slot_);
    const auto length = found == thread_names_.end() ? thread_name_size - 1U
                                                     : found->second.size();
    if (args[2] != 0U) {
        const auto capacity = memory_.read64(args[3]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        if (*capacity < length)
            return ReturnValue::failure(error::no_memory);
        if (found != thread_names_.end() &&
            !memory_.copy_to_user(
                args[2], std::as_bytes(std::span { found->second }))) {
            return ReturnValue::failure(error::bad_address);
        }
    }
    if (args[3] != 0U && !memory_.write64(args[3], length))
        return ReturnValue::failure(error::bad_address);
    return args[4] != 0U ? set_thread_name(args[4], args[5]) : ReturnValue { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::iopolicysys(
    const Arguments& args)
{
    namespace policy = bsd::disk_io_policy;
    const auto request = policy::copy_in(memory_, args[1]);
    if (!request)
        return ReturnValue::failure(error::bad_address);

    std::optional<std::uint32_t> thread_object;
    if (request->scope == policy::thread_scope) {
        std::lock_guard lock { shared_state_->mach_mutex };
        if (const auto object = current_thread_object(); object != ipc::null_name)
            thread_object = object;
    }
    const auto command = static_cast<std::uint32_t>(args[0]);
    const auto value = policy::apply(*process_, command, *request, thread_object,
        policy::Abi::Darwin13);
    if (!value)
        return ReturnValue::failure(error::invalid_argument);
    if (command == policy::get &&
        !memory_.write32(args[1] + policy::policy_offset, *value))
        return ReturnValue::failure(error::bad_address);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::memorystatus_control(
    const Arguments& args)
{
    namespace status = darwin::memorystatus;
    const auto command = static_cast<std::uint32_t>(args[0]);
    const auto buffer = args[3];
    const auto size = args[4];
    if (process_->effective_uid != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    if (size > status::maximum_buffer_size)
        return ReturnValue::failure(error::invalid_argument);
    if (shared_state_->darwin_version >= DarwinGeneration::Ios8 &&
        (command == 5 || command == 6)) { // Jetsam high-water mark / task limit in MB
        const auto target_pid = static_cast<std::uint32_t>(args[1]);
        if (!target_pid || buffer || size)
            return ReturnValue::failure(error::invalid_argument);
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(target_pid);
        if (target == shared_state_->processes.end() || target->second.exited)
            return ReturnValue::failure(error::no_such_process);
        const auto limit = word(args[2]);
        target->second.memory_limit_mb = limit > 0 ? limit : -1;
        return {};
    }
    if (command == status::set_priority_properties) {
        const auto target_pid = static_cast<std::uint32_t>(args[1]);
        const auto count = size / status::arm64_properties_size;
        if (target_pid == 0 || buffer == 0 || count == 0 ||
            size % status::arm64_properties_size != 0 ||
            count > status::maximum_property_count)
            return ReturnValue::failure(error::invalid_argument);
        std::array<std::byte,
            status::arm64_properties_size * status::maximum_property_count> bytes;
        if (!memory_.copy_out(buffer, std::span { bytes }.first(size)))
            return ReturnValue::failure(error::bad_address);

        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(target_pid);
        if (target == shared_state_->processes.end() || target->second.exited)
            return ReturnValue::failure(error::no_such_process);
        for (std::size_t offset = 0; offset < size; offset += status::arm64_properties_size) {
            auto priority = std::bit_cast<std::int32_t>(
                mach_support::read_little_word(bytes, offset));
            if (priority == -1)
                priority = status::default_band;
            else if (priority == -2 || priority == status::deferred_idle_priority)
                priority = status::idle_priority;
            else if (priority < status::idle_priority || priority > status::maximum_priority)
                return ReturnValue::failure(error::invalid_argument);
            const auto user_data_offset = offset + status::arm64_properties_user_data;
            const auto user_data = std::uint64_t { mach_support::read_little_word(
                bytes, user_data_offset + sizeof(std::uint32_t)) } << 32U |
                mach_support::read_little_word(bytes, user_data_offset);
            target->second.memory_status = { priority, user_data };
        }
        return { };
    }
    if (command != status::get_priority_list)
        return ReturnValue::failure(error::invalid_argument);

    struct PriorityEntry {
        std::uint32_t pid;
        status::ProcessState priority;
        std::int32_t limit;
        std::uint32_t flags;
    };
    std::vector<PriorityEntry> entries;
    std::size_t required;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto& processes = shared_state_->processes;
        const auto count = std::ranges::count_if(processes, [](const auto& entry) {
            return !entry.second.exited;
        });
        required = static_cast<std::size_t>(count) * status::priority_entry_size;
        if (buffer == 0)
            return { required };
        if (size < required)
            return ReturnValue::failure(error::invalid_argument);
        entries.reserve(required / status::priority_entry_size);
        for (const auto& [pid, record] : processes) {
            if (record.exited)
                continue;
            auto flags = record.pid_suspended ? status::state_suspended : 0U;
            if (record.dirty_tracking_flags & darwin::proc_info::dirty_track)
                flags |= status::state_tracked;
            if (record.dirty_tracking_flags & darwin::proc_info::dirty_allow_idle_exit)
                flags |= status::state_supports_idle_exit;
            if (record.dirty_self || record.dirty_shutdown)
                flags |= status::state_dirty;
            entries.push_back({ pid, record.memory_status, record.memory_limit_mb, flags });
        }
    }

    std::ranges::stable_sort(entries, {}, [](const auto& entry) {
        return entry.priority.priority;
    });
    std::vector<std::byte> bytes(required);
    std::size_t offset = 0;
    for (const auto& entry : entries) {
        encode(bytes, offset, entry.pid);
        encode(bytes, offset + 4U, entry.priority.priority);
        encode(bytes, offset + 8U, entry.priority.user_data);
        encode(bytes, offset + 16U, entry.limit);
        encode(bytes, offset + 20U, entry.flags);
        offset += status::priority_entry_size;
    }
    return memory_.copy_to_user(buffer, bytes) ? ReturnValue { required }
                                              : ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::dispatch_bsd(
    Cpu64& cpu, std::uint32_t number, const Arguments& args,
    Arm64FileSync* file_sync)
{
    if ((number == 4 || number == 397 || number == darwin::syscall::write_vector ||
            number == 412 || number == 154 || number == 415) &&
        reject_guarded_descriptor(word(args[0]), DarwinFileGuard::write))
        return ReturnValue::failure(error::operation_not_permitted);
    switch (number) {
    case 1:
        terminate_process(static_cast<std::uint32_t>(args[0]));
        return { };
    case 2: // fork
    case 66: // vfork
        if (const auto error = bsd::sandbox::enforce(
                *shared_state_, pid(), { .operation = "process-fork" }))
            return ReturnValue::failure(error);
        pending_fork_request_ = number == 2 ? Arm64ForkKind::Fork
                                             : Arm64ForkKind::Vfork;
        return { };
    case 3:
    case 396:
        return read(word(args[0]), args[1], args[2], 0, false);
    case 4:
    case 397:
        return write(word(args[0]), args[1], args[2]);
    case darwin::syscall::write_vector:
    case 412: // writev_nocancel
        return write_vectors(args);
    case 5:
    case 398:
        return open(args);
    case 6:
    case 399:
        if (reject_guarded_descriptor(word(args[0]), DarwinFileGuard::close))
            return ReturnValue::failure(error::operation_not_permitted);
        return close(word(args[0]));
    case 7:
    case 400:
        return wait4(args);
    case 42: // pipe returns both descriptors in x0/x1
        return pipe();
    case 187: // fdatasync
        return sync_file(word(args[0]), file_sync, true);
    case 408: // fsync_nocancel
    case 95: // fsync
        return sync_file(word(args[0]), file_sync);
    case 463: // openat
    case 464: // openat_nocancel
    case 467: // fchmodat
    case 468: // fchownat
    case 475: // mkdirat
        if (shared_state_->darwin_version < DarwinGeneration::Ios8)
            return ReturnValue::failure(no_syscall);
        return mutate_file(number, args);
    case 9: // link
    case 10: // unlink
    case 15: // chmod
    case 16: // chown
    case 57: // symlink
    case 123: // fchown
    case 124: // fchmod
    case 128: // rename
    case 136: // mkdir
    case 137: // rmdir
    case darwin::syscall::update_file_times:
    case 200: // truncate
    case 201: // ftruncate
    case darwin::syscall::change_owner_no_follow:
        return mutate_file(number, args);
    case 266: // shm_open
    case 267: // shm_unlink
        return posix_shared_memory(number, args);
    case darwin::syscall::posix_semaphore_open:
    case darwin::syscall::posix_semaphore_close:
    case darwin::syscall::posix_semaphore_unlink:
    case darwin::syscall::posix_semaphore_wait:
    case darwin::syscall::posix_semaphore_try_wait:
    case darwin::syscall::posix_semaphore_post:
    case 420: // sem_wait_nocancel
        return bsd_named_semaphore(number, args);
    case 12: // chdir
    case 348: { // __pthread_chdir
        const auto path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(error::bad_address);
        if (path->empty())
            return ReturnValue::failure(error::no_entry);
        const auto label = seatbelt_label();
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        const auto resolved = resolve_guest_path(*path);
        if (resolved.empty())
            return ReturnValue::failure(error::permission_denied);
        struct stat status { };
        if (::stat(resolved.c_str(), &status) < 0)
            return ReturnValue::failure(guest_error(errno));
        if (!S_ISDIR(status.st_mode))
            return ReturnValue::failure(error::not_directory);
        if (assumed_thread_ids_.contains(current_thread_slot_)) {
            if (const auto error = check_assumed_guest_search_locked(*path))
                return ReturnValue::failure(error);
            const auto metadata = guest_vnode_metadata_locked(resolved, true);
            if (metadata && !guest_vnode_allows(*metadata, X_OK))
                return ReturnValue::failure(error::permission_denied);
        }
        if (label) {
            const auto metadata = guest_vnode_metadata_locked(resolved, true);
            if (const auto denied = check_seatbelt_vnode(label, "file-read-metadata",
                    resolved, metadata ? metadata->mode : status.st_mode))
                return ReturnValue::failure(denied);
        }
        set_working_directory(
            ("/" / resolved.lexically_relative(rootfs_)).lexically_normal(),
            number == 348);
        return { };
    }
    case 13: // fchdir
    case 349: // __pthread_fchdir
        return fchdir(word(args[0]), number == 349);
    case 20:
        return { process_->pid };
    case 24:
        return { current_posix_identity().uid };
    case 25:
        return { current_posix_identity().effective_uid };
    case darwin::syscall::ptrace:
        return ptrace(args);
    case darwin::syscall::kdebug_trace:
        return ReturnValue::failure(bsd::debug::trace_status);
    case 33: { // access
        const auto mode = static_cast<std::uint32_t>(args[1]);
        if ((mode & ~7U) != 0)
            return ReturnValue::failure(error::invalid_argument);
        const auto path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(error::bad_address);
        if (path->empty())
            return ReturnValue::failure(error::no_entry);
        const auto label = seatbelt_label();
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        const auto host = resolve_guest_path(*path);
        if (host.empty())
            return ReturnValue::failure(error::permission_denied);
        struct stat status { };
        if (::stat(host.c_str(), &status) < 0)
            return ReturnValue::failure(guest_error(errno));
        if ((mode & W_OK) != 0 && !writable_guest_path(host))
            return ReturnValue::failure(readonly_filesystem);
        auto allowed = static_cast<std::uint32_t>(status.st_mode);
        auto owner = static_cast<std::uint32_t>(status.st_uid);
        auto group = static_cast<std::uint32_t>(status.st_gid);
        if (const auto metadata = guest_vnode_metadata_locked(
                host, true, -1, hfs::MetadataQueryFields::Stat)) {
            allowed = metadata->mode;
            owner = metadata->owner;
            group = metadata->group;
        }
        if (const auto denied = check_seatbelt_vnode(label, "file-read-metadata", host, allowed))
            return ReturnValue::failure(denied);
        if ((mode & R_OK) != 0) {
            if (const auto denied = check_seatbelt_vnode(label, "file-read-data", host, allowed))
                return ReturnValue::failure(denied);
        }
        if ((mode & W_OK) != 0) {
            if (const auto denied = check_seatbelt_vnode(label, "file-write-data", host, allowed))
                return ReturnValue::failure(denied);
        }
        const auto credentials = current_posix_identity();
        if (assumed_thread_ids_.contains(current_thread_slot_)) {
            if (const auto search_error = check_assumed_guest_search_locked(*path))
                return ReturnValue::failure(search_error);
        }
        if (credentials.uid == 0U) {
            return (mode & X_OK) == 0U || (allowed & 0111U) != 0U
                       ? ReturnValue { }
                       : ReturnValue::failure(error::permission_denied);
        }
        if (credentials.uid == owner) {
            allowed >>= 6U;
        } else if (credentials.gid == group) {
            allowed >>= 3U;
        } else {
            for (std::uint32_t index = 1U; index < credentials.groups.count();
                ++index) {
                if (credentials.groups.at(index, credentials.effective_gid) == group) {
                    allowed >>= 3U;
                    break;
                }
            }
        }
        return (allowed & mode) == mode
                   ? ReturnValue { }
                   : ReturnValue::failure(error::permission_denied);
    }
    case 36: // sync
        // Guest HFS data and metadata changes go directly to the extracted
        // backing tree, with no deferred guest volume writes to drain.
        return { };
    case darwin::syscall::kill:
        return signal_processes(args);
    case darwin::syscall::terminate_with_payload:
        if (shared_state_->darwin_version < DarwinGeneration::Ios10)
            return ReturnValue::failure(no_syscall);
        return signal_processes(args, true);
    case 39:
        return { process_->parent_pid };
    case 41: // dup
    case 90: { // dup2
        const auto descriptor = word(args[0]);
        if (reject_guarded_descriptor(descriptor, DarwinFileGuard::duplicate))
            return ReturnValue::failure(error::operation_not_permitted);
        if (!valid_descriptor(descriptor))
            return ReturnValue::failure(error::bad_file_descriptor);
        const auto target =
            number == 41 ? available_descriptor() : word(args[1]);
        if (target < 0)
            return ReturnValue::failure(number == 41
                                            ? error::too_many_open_files
                                            : error::bad_file_descriptor);
        if (target == descriptor)
            return { static_cast<std::uint64_t>(target) };
        if (reject_guarded_descriptor(target, DarwinFileGuard::close))
            return ReturnValue::failure(error::operation_not_permitted);
        const auto result =
            apply_spawn_file_action({ Arm64SpawnFileAction::Kind::Duplicate,
                descriptor, static_cast<std::uint32_t>(target), 0, { } });
        return result == 0 ? ReturnValue { static_cast<std::uint64_t>(target) }
                           : ReturnValue::failure(result);
    }
    case 43:
        return { current_posix_identity().effective_gid };
    case 46: {
        const auto signum = static_cast<std::uint32_t>(args[0]);
        const auto status = signals_.sigaction(memory_, signum, args[1], args[2]);
        if (status == 0 && signum == darwin::signal::child && args[1] != 0) {
            const std::lock_guard lock { shared_state_->mach_mutex };
            shared_state_->processes.at(process_->pid).suppress_child_exit_signal =
                signals_.suppress_child_exit_signal();
        }
        if (status == 0)
            apply_default_signal_actions();
        return ReturnValue::failure(status);
    }
    case 47:
        return { current_posix_identity().gid };
    case 48:
    case darwin::syscall::pthread_sigmask: {
        const auto status = signals_.sigmask(memory_,
            current_thread_slot_, number == darwin::syscall::pthread_sigmask,
            args[0], args[1], args[2]);
        if (status == 0)
            apply_default_signal_actions();
        return ReturnValue::failure(status);
    }
    case 49: // getlogin
        return get_login(args[0], static_cast<std::uint32_t>(args[1]));
    case 50: // setlogin
        return set_login(args[0]);
    case 52: // sigpending
        if (args[0] != 0)
            static_cast<void>(
                memory_.write32(args[0], signals_.pending(current_thread_slot_)));
        return { };
    case 55: // reboot
        if (process_->effective_uid != 0U)
            return ReturnValue::failure(error::operation_not_permitted);
        if (const auto denied = bsd::sandbox::enforce(
                *shared_state_, pid(), { .operation = "system-reboot" }))
            return ReturnValue::failure(denied);
        pending_shutdown_ =
            Arm64ShutdownRequest { process_->pid, static_cast<std::uint32_t>(args[0]) };
        return { };
    case 147: // setsid
        return create_session();
    case 322:
        return iopolicysys(args);
    case darwin::process_policy::syscall_number:
        return ReturnValue::failure(kernel_bsd::process_policy::control(
            memory_, *shared_state_, *process_, output_, static_cast<std::uint32_t>(args[0]),
            static_cast<std::uint32_t>(args[1]), static_cast<std::uint32_t>(args[2]),
            static_cast<std::uint32_t>(args[3]), args[4], word(args[5])));
    case kernel_bsd::resource_monitor::syscall_number: {
        auto target = static_cast<std::uint32_t>(args[0]);
        const auto flavor = static_cast<std::uint32_t>(args[1]);
        if (target == UINT32_MAX &&
            shared_state_->darwin_version >= DarwinGeneration::Ios8) {
            // RLIMIT_THREAD_CPULIMITS is only valid for the implicit caller.
            // The high 24 bits of the packed argument are milliseconds.
            constexpr std::uint32_t thread_cpu_limits = 3;
            if (flavor == thread_cpu_limits) {
                const auto packed = static_cast<std::uint32_t>(args[2]);
                const auto percent = packed & 0xffU;
                const auto interval =
                    std::uint64_t { packed >> 8U } * 1'000'000U;
                if (percent >= 100U || interval == 0)
                    return ReturnValue::failure(error::invalid_argument);
                if (!thread_cpu_limit_handler_ ||
                    !thread_cpu_limit_handler_(
                        current_thread_slot_, percent, interval))
                    return ReturnValue::failure(error::io);
                return { };
            }
            target = pid();
        }
        return ReturnValue::failure(kernel_bsd::resource_monitor::control(
            memory_, *shared_state_, *process_, target, flavor, args[2]));
    }
    case 327: // issetugid
        return { process_->credentials_changed ? 1U : 0U };
    case darwin::syscall::pthread_kill:
        return signal_thread(args);
    case darwin::arm64_signal_context::sigsuspend_nocancel:
        return suspend_for_signal(args);
    case darwin::syscall::disable_thread_signal:
        // Darwin ignores the argument and opts the exiting thread out of
        // normal process signal selection.
        signals_.disable_thread_signals(current_thread_slot_);
        return { };
    case darwin::syscall::set_user_id:
    case darwin::syscall::set_real_effective_user_id:
    case darwin::syscall::set_real_effective_group_id:
    case CredentialGroups::get_syscall:
    case darwin::syscall::set_groups:
    case darwin::syscall::set_group_id:
    case darwin::syscall::set_effective_group_id:
    case darwin::syscall::set_effective_user_id:
    case darwin::syscall::init_groups:
    case darwin::syscall::set_thread_identity:
    case darwin::syscall::get_thread_identity:
        return credential_call(number, args);
    case 96: { // setpriority
        const auto result = process_priority(number, args);
        // PRIO_DARWIN_PROCESS changes the explicit background mask,
        // independently of spawn policy and Mach importance.
        if (!result.error && static_cast<std::uint32_t>(args[0]) == 4U && policy_dirty_)
            policy_dirty_->store(true, std::memory_order_release);
        return result;
    }
    case darwin::syscall::get_priority:
        return process_priority(number, args);
    case 334:
    case 423:
        return bsd_semwait_signal(cpu, args);
    case darwin::syscall::ioctl:
        return descriptor_ioctl(args);
    case 58: {
        const auto path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(error::bad_address);
        if (path->empty())
            return ReturnValue::failure(error::no_entry);
        const auto label = seatbelt_label();
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        const auto resolved = resolve_guest_path(*path, false);
        if (resolved.empty())
            return ReturnValue::failure(error::permission_denied);
        if (const auto status = check_assumed_guest_search_locked(*path, false))
            return ReturnValue::failure(status);
        const auto count = word(args[2]);
        if (count <= 0)
            return ReturnValue::failure(error::invalid_argument);
        if (label) {
            const auto metadata = guest_vnode_metadata_locked(resolved, false);
            if (!metadata)
                return ReturnValue::failure(error::no_entry);
            if (const auto denied = check_seatbelt_vnode(
                    label, "file-read-data", resolved, metadata->mode))
                return ReturnValue::failure(denied);
        }
        std::array<char, pathname_size> data { };
        const auto length = ::readlink(resolved.c_str(), data.data(),
            std::min(data.size(), static_cast<std::size_t>(count)));
        if (length < 0)
            return ReturnValue::failure(guest_error(errno));
        if (!memory_.copy_to_user(
                args[1], std::as_bytes(std::span { data }.first(
                             static_cast<std::size_t>(length)))))
            return ReturnValue::failure(error::bad_address);
        return { static_cast<std::uint64_t>(length) };
    }
    case 59:
    case 244: {
        auto result = decode_arm64_process_request(memory_,
            number == 59 ? Arm64ProcessOperation::Exec
                         : Arm64ProcessOperation::Spawn,
            args, working_directory(), shared_state_->darwin_version);
        if (result.request) {
            if (const auto error = bsd::sandbox::enforce(
                    *shared_state_, pid(), { .operation = "process-exec" }))
                return ReturnValue::failure(error);
            if (!result.request->replace) {
                if (const auto error = bsd::sandbox::enforce(
                        *shared_state_, pid(), { .operation = "process-fork" }))
                    return ReturnValue::failure(error);
            }
        }
        pending_process_request_ = std::move(result.request);
        return ReturnValue::failure(result.error);
    }
    case 60: {
        const auto previous = process_->file_creation_mask;
        process_->file_creation_mask =
            static_cast<std::uint32_t>(args[0]) & 0777U;
        return { previous };
    }
    case darwin::syscall::memory_synchronize:
    case 405: { // msync_nocancel
        using namespace darwin::memory_sync_flag;
        const auto flags = args[2];
        if ((args[0] & page_mask) != 0 || args[1] == 0 ||
            (flags & (asynchronous | synchronous)) == (asynchronous | synchronous))
            return ReturnValue::failure(error::invalid_argument);
        if ((flags & (invalidate | kill_pages | deactivate)) != 0)
            return ReturnValue::failure(error::operation_not_supported);
        const auto result = memory_.synchronize_file_mappings(
            args[0], args[1], (flags & asynchronous) == 0);
        if (result == AddressSpace64::FileSyncResult::Unmapped)
            return ReturnValue::failure(error::no_memory);
        return ReturnValue::failure(result == AddressSpace64::FileSyncResult::Success ? 0 : error::io);
    }
    case 73:
        if ((args[0] & page_mask) != 0 || args[1] == 0 ||
            !page_range_valid(args[0], args[1]))
            return ReturnValue::failure(error::invalid_argument);
        return memory_.unmap(args[0], round_page(args[1]))
                   ? ReturnValue { }
                   : ReturnValue::failure(error::invalid_argument);
    case 74:
        if ((args[0] & page_mask) != 0 || !page_range_valid(args[0], args[1]) ||
            (args[2] & ~std::uint64_t { all_protections }) != 0)
            return ReturnValue::failure(error::invalid_argument);
        return memory_.protect(args[0], round_page(args[1]),
                   static_cast<MemoryPermission>(args[2]))
                   ? ReturnValue { }
                   : ReturnValue::failure(error::permission_denied);
    case 75:
        if (!page_range_valid(args[0], args[1]) || args[2] > 9)
            return ReturnValue::failure(error::invalid_argument);
        return memory_.accessible(args[0], args[1], MemoryPermission::None)
                   ? ReturnValue { }
                   : ReturnValue::failure(error::no_memory);
    case darwin::syscall::memory_inherit: {
        if (args[2] > static_cast<std::uint64_t>(VmInheritance::None))
            return ReturnValue::failure(error::invalid_argument);
        if (args[1] == 0)
            return { };
        if (!page_range_valid(args[0], args[1]))
            return ReturnValue::failure(error::invalid_argument);
        const auto offset = args[0] & page_mask;
        return memory_.inherit(args[0] - offset, round_page(args[1] + offset),
                   static_cast<VmInheritance>(args[2]))
                   ? ReturnValue { }
                   : ReturnValue::failure(error::invalid_argument);
    }
    case darwin::syscall::filesystem_path_from_id: {
        std::array<std::uint32_t, 2> fsid;
        if (!memory_.copy_out(args[2], std::as_writable_bytes(std::span { fsid })))
            return ReturnValue::failure(error::bad_address);
        if (args[1] > 4096)
            return ReturnValue::failure(error::invalid_argument);
        const auto label = seatbelt_label();
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        const auto& mounts = shared_state_->mounts;
        if (!kernel_bsd::mounted_volume_for_filesystem_id(hfs_volumes_, mounts, fsid[0], fsid[1]))
            return ReturnValue::failure(error::not_supported);
        const auto host = hfs_metadata_.path_for_catalog_id(args[3]);
        if (!host || !path_within(rootfs_, *host) ||
            !kernel_bsd::matches_filesystem_id(kernel_bsd::mounted_volume_for_host_path(
                hfs_volumes_, rootfs_, mounts, *host), fsid[0], fsid[1]))
            return ReturnValue::failure(error::no_entry);
        if (const auto denied = check_guest_search_locked(*host))
            return ReturnValue::failure(denied);
        const auto metadata = guest_vnode_metadata_locked(*host, false);
        if (!metadata || (metadata->catalog_id != args[3] && metadata->permanent_id != args[3]))
            return ReturnValue::failure(error::no_entry);
        if (const auto denied = check_seatbelt_vnode(label, "file-read-metadata", *host, metadata->mode))
            return ReturnValue::failure(denied);
        const auto path = *host == rootfs_ ? std::string { "/" }
            : ("/" / host->lexically_relative(rootfs_)).generic_string();
        const auto size = path.size() + 1;
        if (size > args[1])
            return ReturnValue::failure(error::no_space_on_device);
        return memory_.copy_to_user(args[0], std::as_bytes(std::span { path.c_str(), size }))
            ? ReturnValue { size } : ReturnValue::failure(error::bad_address);
    }
    case 92:
    case 406:
        return fcntl(cpu, args, file_sync);
    case 93: // select
    case 407: // select_nocancel
        return select(cpu, args);
    case darwin::syscall::flock:
        return flock(word(args[0]), static_cast<std::uint32_t>(args[1]));
    case 27: // recvmsg
    case 28: // sendmsg
    case 401: // recvmsg_nocancel
    case 402: // sendmsg_nocancel
        return socket_message(number, args);
    case darwin::syscall::receive_from:
    case 403: // recvfrom_nocancel
    case darwin::syscall::accept:
    case 404: // accept_nocancel
    case 31: // getpeername
    case 32: // getsockname
    case 97: // socket
    case 98: // connect
    case 104: // bind
    case 105: // setsockopt
    case darwin::syscall::listen:
    case 118: // getsockopt
    case 133: // sendto
    case 134: // shutdown
    case darwin::syscall::socket_pair:
    case 409: // connect_nocancel
    case 413: // sendto_nocancel
        return socket_call(number, args);
    case 116: {
        const std::array<std::byte, 8> timezone { };
        if (shared_state_->darwin_version >= DarwinGeneration::Ios10) {
            const auto now = shared_state_->clock.wall_time();
            std::array<std::byte, 16> data { };
            encode(data, 0, now / nanoseconds_per_second);
            encode(data, 8, static_cast<std::uint32_t>(
                                now % nanoseconds_per_second / 1000U));
            if ((args[0] != 0 && !memory_.copy_to_user(args[0], data)) ||
                (args[1] != 0 && !memory_.copy_to_user(args[1], timezone)))
                return ReturnValue::failure(error::bad_address);
            return { };
        }
        if (args[1] != 0 && !memory_.copy_to_user(args[1], timezone))
            return ReturnValue::failure(error::bad_address);
        if (args[0] == 0)
            return { };
        // Darwin 13's libSystem stores the return registers in the timeval.
        const auto now = shared_state_->clock.wall_time();
        return { now / nanoseconds_per_second,
            now % nanoseconds_per_second / 1000U };
    }
    case darwin::syscall::get_resource_usage:
        return getrusage(cpu, args);
    case darwin::syscall::get_host_uuid: {
        std::array<std::byte, 16> timeout { };
        if (args[1] == 0 || !memory_.copy_out(args[1], timeout))
            return ReturnValue::failure(error::bad_address);
        const auto uuid = kernel_bsd::platform::uuid(device_);
        return memory_.copy_to_user(args[0], uuid)
                   ? ReturnValue { }
                   : ReturnValue::failure(error::bad_address);
    }
    case 153:
    case 414:
        return read(word(args[0]), args[1], args[2], args[3], true);
    case 154:
    case 415:
        return write(word(args[0]), args[1], args[2], args[3]);
    case darwin::syscall::path_configuration: {
        const auto path = memory_.read_c_string(args[0], pathname_size);
        if (!path)
            return ReturnValue::failure(error::bad_address);
        if (path->empty())
            return ReturnValue::failure(error::no_entry);
        const auto host = resolve_guest_path(*path, true);
        if (host.empty())
            return ReturnValue::failure(error::permission_denied);
        const auto label = seatbelt_label();
        const std::shared_lock lock { shared_state_->filesystem_mutex };
        if (const auto denied = check_assumed_guest_search_locked(*path))
            return ReturnValue::failure(denied);
        struct stat status {};
        if (::stat(host.c_str(), &status) < 0)
            return ReturnValue::failure(guest_error(errno));
        if (const auto denied = check_seatbelt_vnode(
                label, "file-read-metadata", host, status.st_mode))
            return ReturnValue::failure(denied);
        const auto value = hfs::PathConfiguration::value(static_cast<std::uint32_t>(args[1]));
        return value ? ReturnValue { *value } : ReturnValue::failure(error::invalid_argument);
    }
    case 194: // getrlimit
    case 195: { // setrlimit
        namespace resource = darwin::resource;
        const auto raw_resource = static_cast<std::uint32_t>(args[0]);
        const auto selector = resource::selector(raw_resource);
        if (selector >= process_->resource_limits.size())
            return ReturnValue::failure(error::invalid_argument);
        auto& limit = process_->resource_limits[selector];
        if (number == 194) {
            std::array<std::byte, 16> data { };
            encode(data, 0, limit.current);
            encode(data, 8, limit.maximum);
            return memory_.copy_to_user(args[1], data)
                       ? ReturnValue { }
                       : ReturnValue::failure(error::bad_address);
        }
        if (!memory_.accessible(args[1], 16U, MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        const auto current = memory_.read64(args[1]);
        const auto maximum = memory_.read64(args[1] + 8U);
        if (!current || !maximum)
            return ReturnValue::failure(error::bad_address);
        if (*current > *maximum)
            return ReturnValue::failure(error::invalid_argument);
        if (*maximum > limit.maximum && process_->effective_uid != 0)
            return ReturnValue::failure(error::operation_not_permitted);
        if (selector == resource::open_files) {
            if (*current != limit.current &&
                *current > maximum_file_descriptors &&
                resource::requests_posix_behavior(raw_resource))
                return ReturnValue::failure(error::invalid_argument);
            limit.maximum =
                std::min<std::uint64_t>(*maximum, maximum_file_descriptors);
            limit.current = std::min(*current, limit.maximum);
        } else {
            limit = { *current, *maximum };
        }
        return { };
    }
    case 197:
        return mmap(args);
    case 199: {
        const auto found = files_.find(word(args[0]));
        if (found == files_.end())
            return ReturnValue::failure(error::bad_file_descriptor);
        if (args[2] > 2U)
            return ReturnValue::failure(error::invalid_argument);
        if (auto& cursor = found->second.description->hfs_device_offset; cursor) {
            const std::scoped_lock lock { shared_state_->filesystem_mutex };
            std::uint64_t base = 0;
            if (args[2] == SEEK_CUR)
                base = *cursor;
            else if (args[2] == SEEK_END) {
                const auto disk = bsd::hfs_disk::partition(found->second.guest_path);
                base = hfs::VolumeLayout::device_size(
                    hfs_volumes_.for_mounted_device(disk->block_name()));
            }
            const auto position = static_cast<__int128_t>(base) +
                std::bit_cast<std::int64_t>(args[1]);
            if (position < 0 || position > INT64_MAX)
                return ReturnValue::failure(error::invalid_argument);
            *cursor = static_cast<std::uint64_t>(position);
            return { *cursor };
        }
        const auto position = ::lseek(found->second.descriptor(),
            std::bit_cast<std::int64_t>(args[1]), static_cast<int>(args[2]));
        return position < 0
                   ? ReturnValue::failure(guest_error(errno))
                   : ReturnValue { static_cast<std::uint64_t>(position) };
    }
    case darwin::syscall::posix_semaphore_get_value:
        if (shared_state_->darwin_version >= DarwinGeneration::Ios8)
            return sysctl(args, true);
        return bsd_named_semaphore(number, args);
    case 202:
        return sysctl(args);
    case 220:
        return getattrlist(args);
    case 221:
        return setattrlist(args);
    case 222:
        return directory_attributes(args, false);
    case 461: // getattrlistbulk
        if (shared_state_->darwin_version < DarwinGeneration::Ios8)
            return ReturnValue::failure(no_syscall);
        return directory_attributes(args, true);
    case 460: { // necp_match_policy
        if (shared_state_->darwin_version < DarwinGeneration::Ios8)
            return ReturnValue::failure(no_syscall);
        if (!args[0] || !args[1] || args[1] > 1024U || !args[2])
            return ReturnValue::failure(error::invalid_argument);
        std::vector<std::byte> parameters(args[1]);
        if (!memory_.copy_out(args[0], parameters))
            return ReturnValue::failure(error::bad_address);
        const auto result = darwin::necp::match_policy(shared_state_->darwin_version,
            parameters, kernel_network::policy_interfaces(*shared_state_), shared_state_->route_table);
        return memory_.copy_to_user(args[2], result) ? ReturnValue {}
                                                   : ReturnValue::failure(error::bad_address);
    }
    case 216: // open_dprotected_np
        return open_data_protected(args);
    case darwin::syscall::get_extended_attribute:
    case darwin::syscall::get_extended_attribute_fd:
    case darwin::syscall::set_extended_attribute:
    case darwin::syscall::set_extended_attribute_fd:
    case darwin::syscall::remove_extended_attribute:
    case darwin::syscall::remove_extended_attribute_fd:
    case darwin::syscall::list_extended_attributes:
    case darwin::syscall::list_extended_attributes_fd:
        return extended_attribute(number, args);
    case 242: // fsctl
        return filesystem_control(args);
    case 294:
        return ReturnValue::failure(static_cast<std::uint32_t>(shared_region_.check(args[0])));
    case 301: // psynch_mutexwait
    case 302: // psynch_mutexdrop
    case 303: // psynch_cvbroad
    case 304: // psynch_cvsignal
    case 305: // psynch_cvwait
    case 306: // psynch_rw_rdlock
    case 307: // psynch_rw_wrlock
    case 308: // psynch_rw_unlock
    case 312: // psynch_cvclrprepost
        return psynch_call(cpu, number, args);
    case 500: { // getentropy
        if (shared_state_->darwin_version < DarwinGeneration::Ios10)
            return ReturnValue::failure(no_syscall);
        std::array<std::byte, 256> bytes;
        if (args[1] > bytes.size())
            return ReturnValue::failure(error::invalid_argument);
        const auto result = std::span { bytes }.first(args[1]);
        if (!fill_host_entropy(result))
            return ReturnValue::failure(error::io);
        return result.empty() || memory_.copy_to_user(args[0], result)
                   ? ReturnValue { }
                   : ReturnValue::failure(error::bad_address);
    }
    case 515: // ulock_wait
    case 516: // ulock_wake
        if (shared_state_->darwin_version < DarwinGeneration::Ios10)
            return ReturnValue::failure(no_syscall);
        return ulock_call(cpu, number == 515, args);
    case darwin::proc_info::syscall_number: {
        const auto call = static_cast<std::uint32_t>(args[0]);
        if (call == darwin::proc_info::call_pid_rusage)
            return process_resource_information(cpu, args);
        if (call == darwin::proc_info::call_list_pids ||
            call == darwin::proc_info::call_pid_info ||
            call == darwin::proc_info::call_terminate ||
            call == darwin::proc_info::call_dirty_control)
            return process_information(args);
        if (call != proc_set_control ||
            static_cast<std::uint32_t>(args[2]) != proc_set_thread_name) {
            if (output_.verbose())
                output_.line("[arm64] Unsupported proc_info call=" +
                             std::to_string(args[0]) +
                             " flavor=" + std::to_string(args[2]));
            return ReturnValue::failure(error::invalid_argument);
        }
        if (static_cast<std::uint32_t>(args[1]) != process_->pid)
            return ReturnValue::failure(error::invalid_argument);
        return set_thread_name(args[4], static_cast<std::uint32_t>(args[5]));
    }
    case darwin::syscall::mac_syscall: {
        constexpr std::size_t max_policy_name = 32;
        const auto policy = memory_.read_c_string(args[0], max_policy_name);
        if (!policy) {
            return ReturnValue::failure(
                memory_.accessible(
                    args[0], max_policy_name, MemoryPermission::Read)
                    ? error::name_too_long
                    : error::bad_address);
        }
        const auto operation = static_cast<std::uint32_t>(args[1]);
        if (*policy == "Sandbox") {
            if (operation == bsd::sandbox::container_path_operation)
                return ReturnValue::failure(bsd::sandbox::container_path_arm64(
                    memory_, *shared_state_, pid(), args[2]));
            if (operation == bsd::sandbox::issue_extension_operation ||
                operation == bsd::sandbox::consume_extension_operation ||
                operation == bsd::sandbox::release_extension_operation)
                return sandbox_extension(operation, args[2]);
            if (operation == bsd::sandbox::register_container_operation)
                return set_container_path(args[2]);
            if (operation == bsd::sandbox::compiled_profile_operation) {
                const auto result = bsd::sandbox::install_compiled_arm64(
                    memory_, *shared_state_, pid(), args[2], rootfs_);
                if (result == 0 && output_.verbose())
                    output_.line("[security] accepted compiled ARM64 sandbox declaration pid=" +
                        std::to_string(pid()));
                return ReturnValue::failure(result);
            }
            if (operation == bsd::sandbox::named_profile_operation) {
                std::string_view profile;
                const auto result = bsd::sandbox::install_named_arm64(
                    memory_, *shared_state_, pid(), args[2], rootfs_, &profile);
                if (result == 0 && output_.verbose())
                    output_.line((profile.empty()
                        ? "[security] accepted ARM64 sandbox name (compatibility) pid="
                        : "[security] applied stock ARM64 Seatbelt profile " +
                            std::string(profile) + " pid=") + std::to_string(pid()));
                return ReturnValue::failure(result);
            }
            if (operation == bsd::sandbox::check_operation) {
                const auto* sender = audit_senders(current_thread_slot_, false);
                const auto authenticated_senders = !sender
                    ? std::span<const bsd::sandbox::AuditToken> { }
                    : std::span<const bsd::sandbox::AuditToken> { *sender };
                return ReturnValue::failure(bsd::sandbox::check_arm64(
                    memory_, *shared_state_, pid(), args[2], authenticated_senders,
                    [this](const SeatbeltLabel& label, std::string_view file_operation,
                        std::string_view path) {
                        return check_seatbelt_file_path_query(label, file_operation, path);
                    }, rootfs_));
            }
        }
        if (output_.verbose())
            output_.line("[security] unsupported arm64 mac_syscall policy=" +
                         *policy + " call=" + std::to_string(operation));
        return ReturnValue::failure(
            *policy == "Sandbox" ? no_syscall : no_mac_policy);
    }
    case 470: // fstatat64
        if (shared_state_->darwin_version < DarwinGeneration::Ios8)
            return ReturnValue::failure(no_syscall);
        [[fallthrough]];
    case 338:
    case 339:
    case 340:
    case 341: // stat64_extended
    case 342: // lstat64_extended
    case 343: // fstat64_extended
        return stat(cpu, number, args);
    case darwin::syscall::change_flags:
    case darwin::syscall::change_flags_fd:
        return change_file_flags(number, args);
    case darwin::syscall::update_file_times_fd:
    case darwin::syscall::change_mode_extended:
    case darwin::syscall::change_mode_extended_fd:
        return change_extended_file_attributes(number, args);
    case 344:
        return getdirentries64(args);
    case 345:
    case 346:
    case 347:
        return statfs(number, args);
    case 159:
        return unmount_filesystem(args);
    case 167:
        return mount_filesystem(args);
    case darwin::syscall::code_signing_operations:
    case darwin::syscall::code_signing_audit_operations:
        return code_signing_operations(
            args, number == darwin::syscall::code_signing_audit_operations);
    case darwin::syscall::get_audit_address: {
        // Darwin auditinfo_addr_t uses the same fixed-width fields in LP64:
        // audit user, two masks, terminal identity, session ID, and flags.
        std::array<std::byte, 48> info { };
        if (process_->effective_uid != 0U) {
            encode(info, 4, UINT32_MAX);
            encode(info, 8, UINT32_MAX);
        }
        encode(info, 36, process_->audit_session_id);
        const auto count = std::min<std::size_t>(
            static_cast<std::uint32_t>(args[1]), info.size());
        if (count != 0U &&
            !memory_.copy_to_user(args[0], std::span { info }.first(count)))
            return ReturnValue::failure(error::bad_address);
        return { };
    }
    case 360:
        return bsdthread_create(args);
    case 361:
        return bsdthread_terminate(args);
    case 362:
        return kqueue();
    case 374: // kevent_qos
        if (shared_state_->darwin_version < DarwinGeneration::Ios9)
            return ReturnValue::failure(no_syscall);
        [[fallthrough]];
    case 363:
    case 369:
        return kevent(cpu, args, number);
    case darwin::syscall::stack_snapshot:
        return stack_snapshot(cpu, args);
    case 458: { // coalition
        if (shared_state_->darwin_version < DarwinGeneration::Ios8)
            return ReturnValue::failure(no_syscall);
        auto& runtime = shared_state_->coalitions;
        const auto operation = static_cast<std::uint32_t>(args[0]);
        const auto flags = static_cast<std::uint32_t>(args[2]);
        if (operation == 1) {
            if (!memory_.accessible(args[1], sizeof(std::uint64_t), MemoryPermission::Write))
                return ReturnValue::failure(error::bad_address);
            const auto created = runtime.create(flags);
            if (created.error)
                return ReturnValue::failure(created.error);
            return memory_.write64(args[1], created.identifier) ? ReturnValue {}
                : ReturnValue::failure(error::bad_address);
        }
        const auto id = memory_.read64(args[1]);
        if (!id)
            return ReturnValue::failure(error::bad_address);
        return ReturnValue::failure(operation == 2 ? runtime.request_terminate(*id, flags)
            : operation == 3 ? runtime.reap(*id, flags) : no_syscall);
    }
    case 459: { // coalition_info_resource_usage
        if (shared_state_->darwin_version < DarwinGeneration::Ios8)
            return ReturnValue::failure(no_syscall);
        const auto id = memory_.read64(args[1]);
        if (!id)
            return ReturnValue::failure(error::bad_address);
        const auto usage = shared_state_->coalitions.usage(*id, shared_state_->clock.now());
        if (!usage)
            return ReturnValue::failure(error::no_such_process);
        const auto capacity = memory_.read64(args[3]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        // Darwin 14 requires an exact structure size. Darwin 15 added
        // billing and logical writes and accepts a truncated record.
        const bool exact = shared_state_->darwin_version == DarwinGeneration::Ios8;
        if (args[0] != 1 || (exact && *capacity != 9 * sizeof(std::uint64_t)))
            return ReturnValue::failure(error::invalid_argument);
        const std::array<std::uint64_t, 15> fields {
            usage->started, usage->exited, usage->time_nonempty };
        const auto bytes = std::as_bytes(std::span { fields });
        return memory_.copy_to_user(args[2], bytes.first(std::min(*capacity, bytes.size())))
            ? ReturnValue {} : ReturnValue::failure(error::bad_address);
    }
    case 478:
        return bsdthread_control(args);
    case 366:
        return bsdthread_register(args);
    case 367:
        return workqueue_open();
    case 368:
        return workqueue_return(cpu, args);
    case 372:
        return { current_thread_id() };
    case kernel_bsd::resource_monitor::ledger_route.identifier:
        if (!darwin_version_route_supported(kernel_bsd::resource_monitor::ledger_route,
                shared_state_->darwin_version))
            return ReturnValue::failure(no_syscall);
        return ReturnValue::failure(kernel_bsd::resource_monitor::query_ledger(
            memory_, *shared_state_, process_->pid, static_cast<std::uint32_t>(args[0]),
            args[1], args[2], args[3]));
    case darwin::syscall::audit_session_self: {
        if (process_->audit_session_id == 0U)
            return ReturnValue::failure(error::invalid_argument);
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto port = audit_session::copyout_port_locked(
            *shared_state_, process_->pid, process_->audit_session_id);
        return port ? ReturnValue { *port }
                    : ReturnValue::failure(error::no_memory);
    }
    case darwin::syscall::audit_session_port: {
        const auto requested = static_cast<std::uint32_t>(args[0]);
        const auto own = process_->audit_session_id;
        const auto session = requested == UINT32_MAX ? own : requested;
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (session != own && process_->effective_uid != 0U)
            return ReturnValue::failure(error::operation_not_permitted);
        if (session == 0U || (session != own &&
                !shared_state_->audit_session_port_objects.contains(session) &&
                !std::ranges::any_of(shared_state_->processes, [session](const auto& entry) {
                    return !entry.second.exited && entry.second.audit_session_id == session;
                })))
            return ReturnValue::failure(error::invalid_argument);
        if (!memory_.accessible(args[1], sizeof(std::uint32_t), MemoryPermission::Write))
            return ReturnValue::failure(error::bad_address);
        const auto port = audit_session::copyout_port_locked(
            *shared_state_, process_->pid, session);
        if (!port)
            return ReturnValue::failure(error::no_memory);
        if (!memory_.write32(args[1], *port)) {
            static_cast<void>(mach_support::modify_port_references_locked(
                *shared_state_, process_->pid, *port, ipc::Right::Send, -1));
            return ReturnValue::failure(error::bad_address);
        }
        return { };
    }
    case darwin::syscall::pid_suspend:
    case darwin::syscall::pid_resume: {
        const auto target = word(args[0]);
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (bsd::sandbox::enforce_locked(*shared_state_, pid(),
                { .operation = "system-suspend-resume" }) != 0 || target == 0)
            return ReturnValue::failure(error::operation_not_permitted);
        const auto found = shared_state_->processes.find(static_cast<std::uint32_t>(target));
        if (target < 0 || found == shared_state_->processes.end() || found->second.exited)
            return ReturnValue::failure(error::no_such_process);
        const auto credentials = current_posix_identity();
        if (found->first != pid() && credentials.effective_uid != 0) {
            const auto saved_gid = assumed_thread_ids_.contains(current_thread_slot_)
                ? credentials.gid : process_->saved_gid.value_or(credentials.effective_gid);
            if (!task_owner_matches(found->second, credentials.effective_uid, credentials.groups,
                    credentials.gid, credentials.effective_gid, saved_gid))
                return ReturnValue::failure(error::operation_not_permitted);
        }
        const auto result = task_mig::Suspension::change_locked(*shared_state_, pid(),
            found->first, number == darwin::syscall::pid_resume, task_mig::Suspension::Hold::Pid);
        if (result == mach::invalid_argument)
            return ReturnValue::failure(error::invalid_argument);
        return ReturnValue::failure(result == mach::success ? 0 : error::operation_not_permitted);
    }
    case darwin::syscall::pid_hibernate: {
        if (shared_state_->darwin_version < DarwinGeneration::Ios7)
            return ReturnValue::failure(no_syscall);
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (bsd::sandbox::enforce_locked(*shared_state_, pid(),
                { .operation = "system-suspend-resume" }) != 0)
            return ReturnValue::failure(error::operation_not_permitted);
        const auto target = word(args[0]);
        if (target == -1) {
            // The native call wakes a freezer waiter without waiting for its
            // decision. There is no freezer waiter in the guest VM model.
            return { };
        }
        if (target > 0) {
            const auto process = shared_state_->processes.find(static_cast<std::uint32_t>(target));
            if (process == shared_state_->processes.end() || process->second.exited)
                return ReturnValue::failure(error::no_such_process);
        }
        return ReturnValue::failure(error::operation_not_permitted);
    }
    case 438: {
        const auto found = files_.find(word(args[0]));
        if (found == files_.end())
            return ReturnValue::failure(error::bad_file_descriptor);
        const auto label = seatbelt_label();
        const std::scoped_lock lock { shared_state_->filesystem_mutex };
        if (const auto status = check_seatbelt_fd_locked(
                label, "file-read-data", found->second))
            return ReturnValue::failure(status);
        const int error_code = shared_region_.map(found->second.path,
            static_cast<std::uint32_t>(args[1]), args[2],
            static_cast<std::uint32_t>(args[3]), args[4],
            static_cast<std::uint32_t>(args[5]), found->second.descriptor(),
            found->second.description->verified_code);
        return ReturnValue::failure(static_cast<std::uint32_t>(error_code));
    }
    case darwin::syscall::fileport_makeport:
    case darwin::syscall::fileport_makefd:
        return fileport(number, args);
    case darwin::memorystatus::syscall_number:
        return memorystatus_control(args);
    case 484: // guarded_open_dprotected_np
    case 485: // guarded_write_np
    case 486: // guarded_pwrite_np
    case 487: // guarded_writev_np
        if (shared_state_->darwin_version < DarwinGeneration::Ios8)
            return ReturnValue::failure(no_syscall);
        return guarded_descriptor(number, args);
    case 441: // guarded_open_np
    case 442: // guarded_close_np
    case 443: // guarded_kqueue_np
    case 444: // change_fdguard_np
        return guarded_descriptor(number, args);
    case kernel_bsd::uuid_policy::syscall_number:
        return ReturnValue::failure(kernel_bsd::uuid_policy::control(memory_,
            current_posix_identity().effective_uid,
            static_cast<std::uint32_t>(args[0]), args[1], args[2]));
    default:
        trace_unknown(std::bit_cast<std::int32_t>(number));
        return ReturnValue::failure(no_syscall);
    }
}

std::uint32_t Arm64DarwinKernel::mach_vm_allocate(
    const Arguments& args, bool map)
{
    const auto flags = static_cast<std::uint32_t>(args[map ? 4U : 3U]);
    const auto size = args[2];
    const auto alignment_mask = map ? args[3] : 0;
    const auto protection = map ? static_cast<std::uint32_t>(args[5]) : 3U;
    if ((protection & ~all_protections) != 0 ||
        (alignment_mask & (alignment_mask + 1U)) != 0 ||
        alignment_mask == std::numeric_limits<std::uint64_t>::max())
        return mach::invalid_argument;
    if (!memory_.accessible(
            args[1], 8, MemoryPermission::Read | MemoryPermission::Write))
        return mach::invalid_address;
    const auto address = memory_.read64(args[1]);
    if (!address)
        return mach::invalid_address;
    if (size == 0)
        return memory_.write64(args[1], 0) ? mach::success
                                           : mach::invalid_address;
    // mach_vm_allocate treats the address as output-only for ANYWHERE.
    // In particular, libobjc supplies an uninitialized stack slot when
    // reserving its paired block/IMP pages. mach_vm_map accepts a hint.
    const auto start = !map && (flags & mach::vm_flags_anywhere) ? 0U : *address;
    if (!page_range_valid(start, size))
        return mach::invalid_address;

    const auto permissions = static_cast<MemoryPermission>(protection);
    std::shared_ptr<VmPurgableObject> purgable;
    if (has_permission(permissions, MemoryPermission::Execute) &&
        memory_.requires_verified_execution())
        return vm_protection_failure;
    if ((flags & mach::vm_flags_purgable) != 0) {
        if (round_page(size) > std::numeric_limits<std::uint32_t>::max())
            return mach::invalid_argument;
        try {
            purgable = std::make_shared<VmPurgableObject>();
        } catch (const std::bad_alloc&) {
            return mach::resource_shortage;
        }
    }
    std::optional<std::uint64_t> mapped;
    if ((flags & mach::vm_flags_anywhere) != 0) {
        mapped = memory_.allocate(round_page(size), permissions, start,
            std::max(alignment_mask + 1U, guest_page_size), {}, std::move(purgable));
    } else {
        const auto base = *address & ~page_mask;
        const auto length = round_page(size + (*address - base));
        const auto mode = (flags & mach::vm_flags_overwrite) != 0
                              ? AddressSpace64::MappingMode::Replace
                              : AddressSpace64::MappingMode::Exclusive;
        if ((base & alignment_mask) == 0 &&
            memory_.map(base, length, permissions, mode, {}, std::move(purgable)))
            mapped = base;
    }
    if (!mapped)
        return mach::no_space;
    if (!memory_.write64(args[1], *mapped)) {
        static_cast<void>(memory_.unmap(*mapped, round_page(size)));
        return mach::invalid_address;
    }
    return mach::success;
}

std::uint32_t Arm64DarwinKernel::mach_self_port(std::uint32_t object)
{
    if (object == ipc::null_name || object == ipc::dead_name)
        return object;
    if (!shared_state_->mach_port_objects.contains(object))
        return ipc::dead_name;
    return namespace_
        .copyout(process_->pid, object, ipc::type_mask(ipc::Right::Send))
        .value_or(ipc::null_name);
}

std::uint32_t Arm64DarwinKernel::mach_port_allocate(const Arguments& args)
{
    if (!memory_.accessible(args[2], 4, MemoryPermission::Write))
        return mach::invalid_address;
    const auto allocated = port_mig::Lifecycle::allocate_locked(
        *shared_state_, process_->pid, static_cast<std::uint32_t>(args[1]));
    if (allocated.error != mach::success)
        return allocated.error;
    if (!memory_.write32(args[2], allocated.name)) {
        static_cast<void>(mach_support::destroy_port_name_locked(
            *shared_state_, process_->pid, allocated.name));
        return mach::invalid_address;
    }
    return mach::success;
}

ProcessExecutionPolicy& Arm64DarwinKernel::execution_policy() const noexcept
{
    return *process_->execution_policy;
}

std::uint32_t Arm64DarwinKernel::apply_task_policy_locked(std::uint32_t target,
    std::uint32_t flavor, std::span<const std::byte> info)
{
    // XNU 2422 task_policy.h. Mach roles are not PRIO_DARWIN_ROLE values.
    auto* task = target == pid() ? this : task_policy_lookup_ ? task_policy_lookup_(target) : nullptr;
    if (!task || task->exited())
        return mach::invalid_argument;
    const auto field = [&](std::size_t index) {
        return mach_support::read_little_word(info, index * 4U);
    };
    const auto valid_tiers = [](std::uint32_t latency, std::uint32_t throughput) {
        return (!latency || (latency >= 0xff0001U && latency <= 0xff0006U)) &&
            (!throughput || (throughput >= 0xfe0001U && throughput <= 0xfe0006U));
    };
    auto& policy = task->task_policy_;
    switch (flavor) {
    case 1: { // TASK_CATEGORY_POLICY
        if (info.size() < 4)
            return mach::invalid_argument;
        DarwinProcessRole role;
        switch (field(0)) {
        case 1: role = DarwinProcessRole::FocalUi; break;
        case 2: role = DarwinProcessRole::NonUi; break;
        case 3: // TASK_CONTROL_APPLICATION
        case 4: // TASK_GRAPHICS_SERVER
            if (target != pid() || process_->effective_uid != 0)
                return mach::invalid_argument;
            role = DarwinProcessRole::Ui;
            break;
        case 7: role = DarwinProcessRole::Default; break;
        default: return mach::invalid_argument;
        }
        task->execution_policy().set_role(role);
        break;
    }
    case 3: // TASK_SUPPRESSION_POLICY
        if (info.size() < 64 || !valid_tiers(field(2), field(6)))
            return mach::invalid_argument;
        policy.low_priority = field(1) != 0;
        policy.suppressed = field(7) != 0;
        break;
    case 9: // TASK_OVERRIDE_QOS_POLICY: timer and throughput hints, not thread precedence.
        if (info.size() < 8 || !valid_tiers(field(0), field(1)))
            return mach::invalid_argument;
        policy.latency_override = field(0);
        policy.throughput_override = field(1);
        break;
    default:
        return mach::invalid_argument;
    }
    if (task->policy_dirty_)
        task->policy_dirty_->store(true, std::memory_order_release);
    return mach::success;
}

bool Arm64DarwinKernel::send_task_policy_locked(const Arguments& args)
{
    // Scalar MIG stub (COPY_SEND / MAKE_SEND_ONCE). Leave other message
    // forms, rights dispositions and non-task destinations to mach_message.
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    constexpr auto id = xnu::mig::task::id(xnu::mig::task::Routine::task_policy_set);
    const auto size = static_cast<std::uint32_t>(args[2]);
    if (size < 40 || size > 104 || size % 4 ||
        memory_.read32(args[0] + header_identifier_offset) != id)
        return false;
    std::array<std::byte, 104> storage;
    const auto bytes = std::span { storage }.first(size);
    if (!memory_.copy_out(args[0], bytes) || read_little_word(bytes, header_identifier_offset) != id ||
        read_little_word(bytes, header_bits_offset) !=
            (disposition_copy_send | (disposition_make_send_once << 8U)))
        return false;
    auto& state = *shared_state_;
    const mach_transport::PortCopyin copyin { state, pid() };
    const auto destination = copyin.capture(read_little_word(bytes, header_remote_port_offset),
        disposition_copy_send, header_remote_port_offset);
    if (!destination || !state.task_port_pids.contains(destination->object))
        return false;
    const auto reply = copyin.capture(read_little_word(bytes, header_local_port_offset),
        disposition_make_send_once, header_local_port_offset);
    if (!reply || !state.mach_port_objects.contains(reply->object))
        return false;
    KernelSharedState::MachMessage request;
    request.bytes.assign(bytes.begin(), bytes.end());
    request.destination = destination->object;
    request.destination_send_object = destination->object;
    request.reply_object = reply->object;
    request.reply_right = reply->right;
    mach_transport::retain_inflight_locked(state, destination->object, destination->right,
        destination->disposition);
    mach_transport::retain_inflight_locked(state, reply->object, reply->right, reply->disposition);
    const auto status = read_little_word(bytes, 36) == (size - 40U) / 4U
        ? apply_task_policy_locked(state.task_port_pids.at(destination->object),
              read_little_word(bytes, 32), bytes.subspan(40))
        : darwin::mig::bad_arguments;
    static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(state, request, id,
        std::array { 0U, 1U, status }));
    return true;
}

std::uint64_t Arm64DarwinKernel::dispatch_mach(
    Cpu64& cpu, std::uint32_t trap, const Arguments& args)
{
    if ((trap >= 10U && trap <= 25U) || trap == 41U || trap == 42U) {
        const auto port = static_cast<std::uint32_t>(args[0]);
        const auto target = mach_support::target_task_for_port(
            *shared_state_, process_->pid, port);
        const auto task = target && *target == process_->pid ? *target : 0U;
        if (trap == 24U || trap == 25U || trap == 41U || trap == 42U) {
            return dispatch_guarded_port_trap(
                *shared_state_, memory_, task, args, trap);
        }
        if (task == 0U)
            return darwin::mach_message::send_invalid_destination;
    }
    switch (trap) {
    case 10:
        return mach_vm_allocate(args, false);
    case 11: { // mach_vm_purgable_control
        auto value = memory_.read32(args[3]);
        if (!value)
            return mach::invalid_address;
        const auto result =
            vm_mig::arm64_purgable::control_locked(*shared_state_, memory_,
                args[1], static_cast<std::uint32_t>(args[2]), *value);
        if (result != mach::success)
            return result;
        return memory_.write32(args[3], *value) ? mach::success
                                                : mach::invalid_address;
    }
    case 12:
        if (args[2] == 0)
            return mach::success;
        if (!page_range_valid(args[1], args[2]))
            return mach::invalid_address;
        return memory_.unmap(args[1] & ~page_mask,
                   round_page(args[2] + (args[1] & page_mask)))
                   ? mach::success
                   : mach::invalid_address;
    case 14:
        if ((args[4] &
                ~std::uint64_t { all_protections | vm_protection_copy }) != 0)
            return mach::invalid_argument;
        if (!page_range_valid(args[1], args[2]))
            return mach::invalid_address;
        return memory_.protect(args[1] & ~page_mask,
                   round_page(args[2] + (args[1] & page_mask)),
                   static_cast<MemoryPermission>(args[4] & all_protections),
                   args[3] != 0, (args[4] & vm_protection_copy) != 0)
                   ? mach::success
                   : vm_protection_failure;
    case 15:
        return mach_vm_allocate(args, true);
    case 16:
        return mach_port_allocate(args);
    case 17: {
        const auto name = static_cast<std::uint32_t>(args[1]);
        return name == ipc::null_name || name == ipc::dead_name ||
                       mach_support::destroy_port_name_locked(
                           *shared_state_, process_->pid, name)
                   ? mach::success
                   : mach::invalid_name;
    }
    case 18:
        return port_mig::Lifecycle::deallocate_locked(
            *shared_state_, process_->pid, static_cast<std::uint32_t>(args[1]));
    case 19: {
        const auto port = static_cast<std::uint32_t>(args[1]);
        const auto right =
            static_cast<ipc::Right>(static_cast<std::uint32_t>(args[2]));
        if (right > ipc::Right::DeadName)
            return mach::invalid_value;
        return mach_support::modify_port_references_locked(
            *shared_state_, process_->pid, port, right, word(args[3]));
    }
    case 20:
    case 22:
    case 23: {
        using Operation = mach_support::PortMembershipOperation;
        const auto operation = trap == 20U   ? Operation::Move
            : trap == 22U                    ? Operation::Insert
                                             : Operation::Extract;
        return mach_support::modify_port_membership_locked(*shared_state_,
            process_->pid, static_cast<std::uint32_t>(args[1]),
            static_cast<std::uint32_t>(args[2]), operation)
            .result;
    }
    case 21:
        return mach_support::insert_port_right_locked(*shared_state_,
            process_->pid, process_->pid, static_cast<std::uint32_t>(args[1]),
            static_cast<std::uint32_t>(args[2]),
            static_cast<std::uint32_t>(args[3]));
    case 26: {
        const auto allocated =
            port_mig::Lifecycle::allocate_locked(*shared_state_, process_->pid,
                static_cast<std::uint32_t>(ipc::Right::Receive));
        return allocated.error == mach::success ? allocated.name
                                                : ipc::null_name;
    }
    case 27:
        return mach_self_port(current_thread_object());
    case 28:
    case 29: {
        const auto task =
            mach_task_identity::control_port_locked(*shared_state_, *process_);
        return mach_self_port(mach_task_identity::special_port_locked(
            *shared_state_, task, trap == 28 ? 1U : 2U));
    }
    case 31:
    case 32:
        if ((args[1] & darwin::mach_message::option_send) && send_task_policy_locked(args)) {
            auto receive = args;
            receive[1] &= ~std::uint64_t { darwin::mach_message::option_send };
            return mach_message(cpu, trap, receive);
        }
        return mach_message(cpu, trap, args);
    case 33:
    case 34:
    case 35:
    case 36:
    case 37:
    case 38:
    case 39:
        return mach_semaphore_trap(cpu, trap, args);
    case mach::scheduler::swtch_pri_trap:
    case mach::scheduler::swtch_trap:
    case mach::scheduler::thread_switch_trap:
        return mach_scheduler_trap(cpu, trap, args);
    case 43: // mach_generate_activity_id
    case 70: // host_create_mach_voucher
    case 72: // mach_voucher_extract_attr_recipe
        return shared_state_->darwin_version >= DarwinGeneration::Ios10
            ? mach_voucher_trap(trap, args) : mach::not_supported;
    case 44: { // task_name_for_pid
        const auto requested = word(args[1]);
        const auto control = mach_support::target_task_for_port(*shared_state_,
            process_->pid, static_cast<std::uint32_t>(args[0]));
        const auto target = shared_state_->processes.find(
            static_cast<std::uint32_t>(requested));
        std::uint32_t name = ipc::null_name;
        if (control && requested > 0 && target != shared_state_->processes.end() &&
            !target->second.exited &&
            (target->first == process_->pid || process_->effective_uid == 0 ||
                (target->second.uid == process_->uid &&
                    target->second.effective_uid == process_->effective_uid)) &&
            bsd::sandbox::enforce_locked(*shared_state_, process_->pid,
                { .operation = "mach-task-name" }) == 0) {
            const auto object = mach_task_identity::name_port_locked(
                *shared_state_, target->first);
            name = mach_self_port(object);
        }
        // Darwin writes MACH_PORT_NULL on lookup failure. A copyout fault
        // does not change the status of the task-name lookup.
        static_cast<void>(memory_.write32(args[2], name));
        const auto result = name == ipc::null_name ? mach::failure : mach::success;
        if (output_.verbose())
            output_.line("[mach-task-name] caller=" + std::to_string(process_->pid) +
                " target=" + std::to_string(requested) +
                " result=" + std::to_string(result));
        return result;
    }
    case 45: { // task_for_pid
        // A task-name right or a matching UID alone cannot confer task
        // control. Only duplicate the caller's own existing control right.
        const auto caller = mach_support::target_task_for_port(*shared_state_,
            pid(), static_cast<std::uint32_t>(args[0]));
        auto name = ipc::null_name;
        if (caller == pid() && word(args[1]) == static_cast<std::int32_t>(pid()) &&
            !bsd::sandbox::enforce_locked(*shared_state_, pid(), { .operation = "mach-priv-task-port" }))
            name = mach_self_port(mach_task_identity::control_port_locked(*shared_state_, *process_));
        static_cast<void>(memory_.write32(args[2], name));
        return name == ipc::null_name ? mach::failure : mach::success;
    }
    case 46: { // pid_for_task accepts a task-name right
        const auto target = mach_support::target_task_name_for_port(*shared_state_,
            process_->pid, static_cast<std::uint32_t>(args[0]));
        static_cast<void>(memory_.write32(args[1], target.value_or(UINT32_MAX)));
        return target ? mach::success : mach::failure;
    }
    case 62:
    case 90:
        return mach_clock_wait(cpu, trap, args);
    case 89: {
        std::array<std::byte, 8> data { };
        const auto divisor =
            std::gcd(nanoseconds_per_second, cpu.counter_frequency());
        encode(data, 0,
            static_cast<std::uint32_t>(nanoseconds_per_second / divisor));
        encode(data, 4,
            static_cast<std::uint32_t>(cpu.counter_frequency() / divisor));
        return memory_.copy_to_user(args[0], data) ? mach::success
                                                   : mach::invalid_address;
    }
    case 91: // mk_timer_create
        return mach_timer::create_locked(*shared_state_, process_->pid, output_);
    case 92: // mk_timer_destroy
        return mach_timer::destroy_locked(
            *shared_state_, process_->pid, static_cast<std::uint32_t>(args[0]));
    case 93: // mk_timer_arm
        return mach_timer::arm_locked(*shared_state_, process_->pid,
            static_cast<std::uint32_t>(args[0]), args[1],
            VirtualClock::counter_nanoseconds(args[1], cpu.counter_frequency()),
            output_);
    case 94: { // mk_timer_cancel
        const auto [status, time] = mach_timer::cancel_locked(
            *shared_state_, process_->pid, static_cast<std::uint32_t>(args[0]));
        if (status == mach::success && args[1] != 0 &&
            !memory_.write64(args[1], time))
            return mach::failure;
        return status;
    }
    default:
        trace_unknown(-static_cast<std::int32_t>(trap));
        return mach::not_supported;
    }
}

void Arm64DarwinKernel::trace_unknown(std::int32_t number)
{
    if (unknown_calls_.insert(number).second)
        output_.line("[arm64] Unimplemented syscall " + std::to_string(number));
}

} // namespace ilemu
