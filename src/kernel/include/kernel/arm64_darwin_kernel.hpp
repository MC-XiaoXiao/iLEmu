// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "filesystem/bsd_file_lock.hpp"
#include "filesystem/hfs_volume_layout.hpp"
#include "foundation/device_model.hpp"
#include "kernel/arm64_process_request.hpp"
#include "kernel/arm64_shared_region.hpp"
#include "kernel/arm64_signals.hpp"
#include "kernel/arm64_wait_sources.hpp"
#include "kernel/credential_groups.hpp"
#include "kernel/darwin_file_guard.hpp"
#include "kernel/arm64_threads.hpp"
#include "kernel/darwin_pthread_runtime.hpp"
#include "kernel/open_file_status.hpp"
#include "mach/mach_namespace.hpp"
#include "network/host_network.hpp"

#include "kernel/flat_slot_map.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ilemu {

class AddressSpace64;
class Arm64FileSync;
class Cpu64;
class Output;
class XnuScheduler;
struct KernelSharedState;
struct Arm64SocketDescription;
struct ProcessContext;
struct XnuTaskStatistics;
struct Arm64SpawnResult;
namespace task_mig { class SpawnWatchports; }
namespace bsd { enum class FseventType : std::uint32_t; }
namespace bsd::sandbox { class SeatbeltProfile; }

struct Arm64ShutdownRequest {
    static constexpr std::uint32_t halt = 0x08U; // RB_HALT
    std::uint32_t requester;
    std::uint32_t flags;
};

struct Arm64ProcessSignal {
    std::uint32_t number;
    std::vector<std::uint32_t> targets;
    std::optional<std::uint32_t> target_thread;
};

enum class Arm64ForkKind { Fork, Vfork };

struct Arm64ThreadWake {
    std::uint32_t slot;
    std::uint64_t x0;
    std::optional<bool> carry;
};

class Arm64DarwinKernel {
public:
    Arm64DarwinKernel(
        AddressSpace64& memory, Output& output, std::filesystem::path rootfs);
    Arm64DarwinKernel(AddressSpace64& memory, Output& output,
        std::filesystem::path rootfs, const DeviceModel& device);
    Arm64DarwinKernel(AddressSpace64& memory, Output& output,
        std::filesystem::path rootfs,
        std::shared_ptr<KernelSharedState> shared_state, ProcessContext process,
        const DeviceModel& device, const hfs::VolumeLayout* volumes = nullptr,
        HostNetworkPolicy network_policy = HostNetworkPolicy::Isolated);
    ~Arm64DarwinKernel();
    Arm64DarwinKernel(const Arm64DarwinKernel&) = delete;
    Arm64DarwinKernel& operator=(const Arm64DarwinKernel&) = delete;

    void dispatch(Cpu64& cpu, std::uint32_t svc_immediate);
    void dispatch(Cpu64& cpu, std::uint32_t svc_immediate, Arm64FileSync* file_sync);
    void select_thread(std::uint32_t slot) noexcept;
    [[nodiscard]] std::optional<Arm64ThreadStart>
    take_started_thread() noexcept;
    [[nodiscard]] bool take_thread_termination() noexcept;
    [[nodiscard]] bool take_thread_block() noexcept;
    void attach_scheduler(XnuScheduler& scheduler) noexcept;
    using ThreadStateQuery = std::function<const Arm64State*(std::uint32_t)>;
    void set_thread_state_query(ThreadStateQuery query)
    {
        thread_state_query_ = std::move(query);
    }
    struct DiagnosticTask {
        // Borrowed from the serial guest scheduler for the syscall only.
        const Arm64State* thread_state;
        std::uint64_t dyld_image_info;
    };
    using DiagnosticTaskQuery = std::function<std::optional<DiagnosticTask>(
        std::uint32_t, std::uint32_t)>;
    void set_diagnostic_task_query(DiagnosticTaskQuery query)
    {
        diagnostic_task_query_ = std::move(query);
    }
    using ThreadCpuLimitHandler =
        std::function<bool(std::uint32_t, std::uint32_t, std::uint64_t)>;
    void set_thread_cpu_limit_handler(ThreadCpuLimitHandler handler);
    void set_resident_guest_pages_query(std::function<std::size_t()> query);
    void set_scheduler_runnable_query(std::function<bool()> query);
    void set_task_priority_handler(
        std::function<void(std::uint32_t, std::int32_t)> handler);
    [[nodiscard]] std::int32_t task_base_priority() const;
    [[nodiscard]] bool task_backgrounded() const noexcept;
    [[nodiscard]] ProcessExecutionPolicy& execution_policy() const noexcept;
    // Darwin 13 suppression and latency/throughput tiers are independent
    // of the pthread QoS classes used by later Darwin releases.
    struct TaskPolicy {
        bool low_priority {}, suppressed {};
        std::uint32_t latency_override {}, throughput_override {};
    };
    [[nodiscard]] const TaskPolicy& task_policy() const noexcept { return task_policy_; }
    void set_task_policy_lookup(std::function<Arm64DarwinKernel*(std::uint32_t)> lookup,
        std::shared_ptr<std::atomic_bool> dirty)
    {
        task_policy_lookup_ = std::move(lookup);
        policy_dirty_ = std::move(dirty);
        execution_policy().set_policy_dirty_flag(policy_dirty_);
    }
    [[nodiscard]] bool gpu_denied() const noexcept;
    // Earliest device deadline sampled under the last message/timer trap's
    // existing Mach lock. A stale earlier deadline only prompts a recheck.
    [[nodiscard]] std::optional<std::uint64_t> mach_device_deadline() const noexcept
    {
        return mach_device_deadline_;
    }
    [[nodiscard]] bool pending_signal_delivery() const
    {
        return signals_.pending(current_thread_slot_);
    }
    [[nodiscard]] std::optional<Arm64ThreadSchedule>
    take_scheduler_request() noexcept;
    // Mach receives publish a targeted completion and clock waits have
    // indexed deadlines. Other sources still require periodic readiness tests.
    [[nodiscard]] Arm64WaitSources wait_sources() const;
    [[nodiscard]] std::uint64_t wait_summary_revision() const { return wait_summary_revision_; }
    [[nodiscard]] bool has_pending_workitems() const { return pthread_runtime_.has_pending_workitems(); }
    void collect_ready_threads(std::uint64_t now, Arm64WakeMask mask,
        std::vector<Arm64ThreadWake>& ready);
    [[nodiscard]] std::optional<std::uint64_t> next_thread_deadline() const;
    [[nodiscard]] std::vector<Arm64ThreadWake> collect_ready_threads(
        std::uint64_t now, Arm64WakeMask mask = Arm64WakeMask::All);
    [[nodiscard]] std::vector<Arm64ThreadWake> collect_ready_threads(
        std::uint64_t now, bool sources_only)
    {
        return collect_ready_threads(now, sources_only ? Arm64WakeMask::Sources : Arm64WakeMask::All);
    }
    [[nodiscard]] bool has_pending_host_socket_io() const;
    void inherit_signals_for_image(const Arm64DarwinKernel& caller,
        bool replace, const Arm64SpawnAttributes& attributes);
    [[nodiscard]] bool exited() const;
    [[nodiscard]] int exit_status() const;
    [[nodiscard]] std::uint32_t termination_signal() const;
    [[nodiscard]] std::uint32_t pid() const;
    [[nodiscard]] std::optional<std::uint32_t> shared_cache_slide() const
    {
        return shared_region_.mapped_slide();
    }
    [[nodiscard]] std::optional<Arm64ProcessRequest> take_process_request();
    [[nodiscard]] std::optional<Arm64ShutdownRequest> take_shutdown_request();
    [[nodiscard]] std::optional<Arm64ProcessSignal> take_process_signal();
    void post_process_signal(std::uint32_t number, std::uint32_t sender,
        std::optional<std::uint32_t> target_thread);
    [[nodiscard]] bool accepts_thread_signal(std::uint32_t slot) const;
    void set_thread_signal_query(std::function<bool(XnuThreadId)> query);
    void prepare_signal_delivery(Cpu64& cpu);
    void complete_process_request(Cpu64& cpu, std::uint32_t error);
    [[nodiscard]] std::uint32_t prepare_exec(
        const Arm64ProcessRequest& request);
    void finish_exec(const Arm64ProcessRequest& request);
    [[nodiscard]] Arm64SpawnResult spawn_process(AddressSpace64& child_memory,
        std::uint32_t child_pid, const Arm64ProcessRequest& request);
    [[nodiscard]] std::optional<Arm64ForkKind> take_fork_request() noexcept;
    [[nodiscard]] Arm64SpawnResult fork_process(AddressSpace64& child_memory,
        std::uint32_t child_pid, Arm64ForkKind kind);
    void complete_fork(Cpu64& cpu, std::uint32_t child_pid, std::uint32_t error);
    void terminate_process(std::uint32_t status, std::uint32_t signal = 0);
    void finalize_exit(const XnuTaskStatistics& statistics);
    [[nodiscard]] std::optional<Arm64ThreadStart> take_workqueue_start(
        const XnuScheduler& scheduler, std::uint64_t now);

private:
    using Arguments = std::array<std::uint64_t, 8>;

    // RELEASE_ARM64_S5L8960X (11A470a) process limits.
    static constexpr std::uint32_t maximum_process_count = 200U;
    static constexpr std::uint32_t default_processes_per_user = 100U;

    struct ReturnValue {
        std::uint64_t first { };
        std::uint64_t second { };
        std::uint32_t error { };

        static ReturnValue failure(std::uint32_t error)
        {
            return { 0, 0, error };
        }
    };

    struct OpenFile {
        std::shared_ptr<bsd::RegularFileOpenDescription> description;
        std::filesystem::path path;
        std::string guest_path;
        OpenFileStatusFlags status_flags;
        bool close_on_exec;
        // Confinement can only be set on an unshared description. Subsequent
        // dup operations copy it, and no descriptor transfer may export it.
        bool confined { };

        [[nodiscard]] int descriptor() const
        {
            return description->host_descriptor();
        }
    };

    struct FileLockWait {
        std::shared_ptr<bsd::RegularFileOpenDescription> description;
        bsd::AdvisoryLockKind kind;
        std::optional<OpenFile> opening;
        bool truncate { };
    };
    // Wait maps and summaries share the task's serialized kernel context.
    struct EmptyKevents {
        std::optional<std::uint64_t> deadline;
        std::optional<std::uint64_t> mach, io, notifications, files;
    };
    mutable std::optional<EmptyKevents> empty_kevents_;
    [[nodiscard]] bool kevents_clean(std::uint64_t now) const;
    mutable std::optional<Arm64WaitSources> cached_sources_;
    mutable std::optional<std::uint64_t> cached_deadline_;
    static std::uint64_t relative_deadline(const Cpu64& cpu,
        std::uint64_t seconds, std::uint32_t nanoseconds);
    [[nodiscard]] std::optional<std::uint64_t> compute_wait_deadline() const;
    mutable bool deadline_dirty_ = true;
    mutable std::uint64_t wait_summary_revision_ = 1;
    void invalidate_wait_sources() const
    {
        ++wait_summary_revision_;
        cached_sources_.reset();
        empty_kevents_.reset();
    }
    void invalidate_wait_deadline() const
    {
        ++wait_summary_revision_;
        deadline_dirty_ = true;
    }
    void invalidate_wait_summary() const
    {
        invalidate_wait_sources();
        deadline_dirty_ = true;
    }

    std::map<std::uint32_t, FileLockWait> file_lock_waits_;
    ReturnValue flock(int fd, std::uint32_t operation);
    ReturnValue record_lock(const Cpu64& cpu, int fd, std::uint32_t operation,
        std::uint64_t address);
    void release_record_locks(std::uint32_t file);
    ReturnValue install_open_file(int fd, OpenFile file, bool truncate,
        bool retire_kevents = true);
    void collect_ready_file_locks(std::vector<Arm64ThreadWake>& ready);

    using NetworkSocket = Arm64SocketDescription;
    struct Kqueue;
    struct WorkqueueKqueue;
    struct DescriptorTransfer;
    struct OpenSocket {
        std::shared_ptr<NetworkSocket> socket;
        bool close_on_exec { };
    };

    struct PreparedFiles {
        std::map<int, OpenFile> files;
        std::map<int, int> console;
        std::map<int, OpenSocket> sockets;
        std::map<int, std::shared_ptr<Kqueue>> kqueues;
        std::map<int, DarwinFileGuard> guards;
        std::map<int, std::uint32_t> extra_descriptor_flags;
        std::vector<std::uint32_t> record_lock_releases;
        std::shared_ptr<task_mig::SpawnWatchports> watchports;

        void exchange_with(Arm64DarwinKernel& kernel) noexcept;
    };

    struct ProcessPreparation {
        std::unique_ptr<PreparedFiles> descriptors;
        std::uint32_t error;
    };

    ProcessPreparation prepare_process_files(
        const Arm64SpawnAttributes& attributes, bool replacing);
    [[nodiscard]] std::unique_ptr<PreparedFiles>
    duplicate_process_files(bool replacing) const;
    [[nodiscard]] Arm64SpawnResult create_child(AddressSpace64& child_memory,
        std::uint32_t child_pid, PreparedFiles& files,
        const Arm64SpawnAttributes* attributes);
    struct ChildWait {
        std::int32_t target;
        std::uint32_t options;
        std::uint64_t status;
        std::uint64_t resource_usage;
        std::optional<std::uint64_t> generation;
    };
    ReturnValue wait4(const Arguments& args);
    ReturnValue getrusage(const Cpu64& cpu, const Arguments& args);
    [[nodiscard]] XnuTaskStatistics process_task_statistics(
        const Cpu64& cpu, std::uint32_t target) const;
    ReturnValue stack_snapshot(const Cpu64& cpu, const Arguments& args);
    ReturnValue signal_processes(
        const Arguments& args, bool terminate_with_payload = false);
    ReturnValue signal_thread(const Arguments& args);
    ReturnValue suspend_for_signal(const Arguments& args);
    [[nodiscard]] std::uint32_t restore_signal_context(
        Cpu64& cpu, std::uint64_t user_address);
    void collect_ready_signal_suspends(std::vector<Arm64ThreadWake>& ready);
    void retire_thread_signals(std::uint32_t slot);
    void apply_default_signal_actions();
    void transition_signal_stop(
        bool stopped, std::uint32_t signal, std::uint32_t sender);
    [[nodiscard]] std::optional<ReturnValue> try_wait4_locked(ChildWait& wait);
    void collect_ready_child_waits_locked(std::vector<Arm64ThreadWake>& ready);
    std::uint32_t apply_spawn_file_action(
        const Arm64SpawnFileAction& action, bool release_record_locks = true);
    void update_process_image(const Arm64ProcessRequest& request);
    ReturnValue create_session();
    ReturnValue credential_call(std::uint32_t number, const Arguments& args);
    ReturnValue ptrace(const Arguments& args);
    ReturnValue code_signing_operations(const Arguments& args,
        bool require_audit_token);
    ReturnValue process_priority(std::uint32_t number, const Arguments& args);
    ReturnValue set_resource_priority(std::uint32_t selector,
        std::uint32_t target_pid, std::int32_t requested);
    ReturnValue memorystatus_control(const Arguments& args);
    void publish_credentials_locked();
    ReturnValue get_login(std::uint64_t address, std::uint32_t length);
    ReturnValue set_login(std::uint64_t address);
    ReturnValue set_container_path(std::uint64_t argument);
    ReturnValue sandbox_extension(std::uint32_t operation, std::uint64_t argument);

    ReturnValue dispatch_bsd(
        Cpu64& cpu, std::uint32_t number, const Arguments& args,
        Arm64FileSync* file_sync);
    ReturnValue process_information(const Arguments& args);
    ReturnValue process_workqueue_information(const Arguments& args) const;
    ReturnValue process_resource_information(const Cpu64& cpu, const Arguments& args);
    static void return_bsd(Cpu64& cpu, ReturnValue result);
    std::uint64_t dispatch_mach(
        Cpu64& cpu, std::uint32_t trap, const Arguments& args);
    bool send_task_policy_locked(const Arguments& args);
    std::uint32_t apply_task_policy_locked(std::uint32_t target,
        std::uint32_t flavor, std::span<const std::byte> info);
    std::uint32_t mach_message(
        Cpu64& cpu, std::uint32_t trap, const Arguments& args);
    [[nodiscard]] std::optional<std::uint32_t> begin_mach_receive_locked(
        std::uint32_t slot, std::uint32_t trap, const Arguments& args,
        std::uint64_t now, std::uint32_t frequency);
    [[nodiscard]] std::optional<std::uint64_t> next_mach_deadline() const;
    void collect_ready_mach_messages_locked(
        std::uint64_t now, std::vector<Arm64ThreadWake>& ready);
    void clear_mach_waits();
    void dispatch_platform(Cpu64& cpu);

    [[nodiscard]] const std::filesystem::path& working_directory() const;
    void set_working_directory(
        std::filesystem::path directory, bool per_thread);
    [[nodiscard]] std::filesystem::path resolve_guest_path(
        std::string_view path, bool follow_final_symlink = true) const;
    [[nodiscard]] std::uint32_t resolve_at_path(
        int directory, std::string& path) const;
    [[nodiscard]] int available_descriptor(int minimum = 0) const;
    ReturnValue open(const Arguments& args);
    ReturnValue open_data_protected(const Arguments& args);
    ReturnValue open_path(std::string_view path, std::uint32_t flags,
        std::uint32_t mode, int target_fd = -1,
        std::optional<std::uint32_t> protection = std::nullopt,
        bool raw_encrypted = false);
    ReturnValue close(int fd, bool release_record_locks = true);
    ReturnValue guarded_descriptor(std::uint32_t number, const Arguments& args);
    ReturnValue change_descriptor_guard(const Arguments& args);
    [[nodiscard]] bool valid_descriptor(int fd) const;
    [[nodiscard]] std::uint32_t descriptor_flags(int fd) const;
    void set_descriptor_flags(int fd, std::uint32_t flags);
    [[nodiscard]] bool descriptor_has_guard(
        int fd, std::uint32_t requested_flags) const;
    bool reject_guarded_descriptor(int fd, std::uint32_t requested_flags);
    ReturnValue read(int fd, std::uint64_t address, std::uint64_t length,
        std::uint64_t offset, bool positioned);
    struct WriteVector {
        std::uint64_t address;
        std::uint64_t length;
    };
    ReturnValue write(int fd, std::uint64_t address, std::uint64_t length,
        std::optional<std::uint64_t> offset = std::nullopt);
    ReturnValue write_vectors(const Arguments& args);
    ReturnValue write(int fd, std::span<const WriteVector> vectors,
        std::uint64_t length, std::optional<std::uint64_t> offset = std::nullopt);
    ReturnValue stat(Cpu64& cpu, std::uint32_t number, const Arguments& args);
    ReturnValue disk_ioctl(const Arguments& args);
    ReturnValue getattrlist(const Arguments& args);
    ReturnValue directory_attributes(const Arguments& args, bool bulk);
    ReturnValue getdirentries64(const Arguments& args);
    ReturnValue fchdir(int fd, bool per_thread);
    ReturnValue statfs(std::uint32_t number, const Arguments& args);
    ReturnValue mount_filesystem(const Arguments& args);
    ReturnValue unmount_filesystem(const Arguments& args);
    ReturnValue change_file_flags(std::uint32_t number, const Arguments& args);
    ReturnValue change_extended_file_attributes(std::uint32_t number, const Arguments& args);
    ReturnValue set_vnode_times_locked(const hfs::Metadata& metadata,
        std::array<timespec, 2> times, bool use_current_time,
        const std::filesystem::path& linked_path);
    [[nodiscard]] std::uint32_t mounted_device_for_path(
        const std::filesystem::path& host) const;
    [[nodiscard]] std::uint32_t check_socket_endpoint(const NetworkSocket& socket,
        std::string_view operation, bool peer) const;
    [[nodiscard]] std::uint32_t check_socket_endpoint_locked(const NetworkSocket& socket,
        std::string_view operation, bool peer) const;
    ReturnValue socket_call(std::uint32_t number, const Arguments& args);
    ReturnValue descriptor_ioctl(const Arguments& args);
    ReturnValue apple80211_ioctl(std::uint32_t command, std::uint64_t address);
    ReturnValue apple80211_link_ioctl(std::uint32_t selector, bool setting,
        std::uint64_t request, std::uint32_t length, std::uint64_t data);
    ReturnValue system_event_ioctl(NetworkSocket& socket, const Arguments& args);
    ReturnValue control_socket_ioctl(
        NetworkSocket& socket, const Arguments& args);
    ReturnValue socket_message(std::uint32_t number, const Arguments& args);
    struct SocketMessage;
    ReturnValue send_socket_message(NetworkSocket& socket, const SocketMessage& message);
    [[nodiscard]] std::optional<ReturnValue> receive_socket_message_locked(
        NetworkSocket& socket, const SocketMessage& message);
    void collect_ready_socket_messages(std::vector<Arm64ThreadWake>& ready);
    ReturnValue sysctl_route_interfaces(const Arguments& args);
    ReturnValue sysctl_link_interface(const Arguments& args);
    ReturnValue sysctl_network_protocol(const Arguments& args, bool send_mode);
    ReturnValue socket_fcntl(const Arguments& args);
    ReturnValue pipe();
    struct SocketReady {
        std::int64_t data { };
        bool eof { };
        std::uint64_t generation { };
    };
    [[nodiscard]] std::optional<SocketReady> socket_kevent_ready(
        const NetworkSocket& socket, bool read) const;
    ReturnValue socket_pair(const Arguments& args);
    ReturnValue local_bind_or_connect(NetworkSocket& socket, int fd,
        bool binding, std::vector<std::byte> address);
    ReturnValue listen_local_socket(NetworkSocket& socket, int backlog);
    ReturnValue accept_local_socket(int fd, const Arguments& args);
    struct SocketAcceptWait {
        std::weak_ptr<NetworkSocket> socket;
        int fd;
        std::uint64_t address;
        std::uint64_t length;
        std::uint32_t capacity;
    };
    [[nodiscard]] std::optional<ReturnValue> complete_local_accept_locked(
        const SocketAcceptWait& wait);
    void collect_ready_socket_accepts(std::vector<Arm64ThreadWake>& ready);
    ReturnValue read_socket(int fd, std::uint64_t address, std::uint64_t length);
    ReturnValue read_socket(int fd, const Arguments& args, bool from);
    ReturnValue write_socket(int fd, std::vector<std::byte> bytes);
    struct SocketReadWait;
    [[nodiscard]] std::optional<ReturnValue> receive_socket_locked(const SocketReadWait& wait);
    ReturnValue send_local_socket(NetworkSocket& socket, std::vector<std::byte> bytes);
    void collect_ready_socket_reads(std::vector<Arm64ThreadWake>& ready);
    void collect_ready_socket_connects(std::vector<Arm64ThreadWake>& ready);
    ReturnValue kqueue();
    ReturnValue kevent(Cpu64& cpu, const Arguments& args, std::uint32_t number);
    using SandboxAuditSenders = std::vector<std::array<std::uint32_t, 8>>;
    std::optional<std::uint32_t> receive_kevent_mach_message_locked(
        std::uint32_t receive_name, std::uint64_t address, std::uint64_t capacity,
        std::uint32_t options, std::uint64_t& message_size,
        SandboxAuditSenders* senders, bool include_trailer = false);
    struct KqueueStat {
        std::uint32_t count;
        std::uint32_t event_size;
    };
    [[nodiscard]] std::optional<KqueueStat> kqueue_stat(
        int fd, std::uint64_t now, std::uint32_t frequency);
    struct KqueueScan;
    struct KqueueProbe;
    ReturnValue collect_kevents(Kqueue& queue, std::uint64_t address,
        std::uint32_t capacity, std::uint64_t now, std::uint32_t frequency,
        bool peek = false, std::uint32_t slot = 0);
    ReturnValue scan_kevents(Kqueue& queue, std::uint64_t address,
        std::uint32_t capacity, std::uint64_t now, std::uint32_t frequency,
        bool peek, std::uint32_t slot, KqueueScan& scan, KqueueProbe probe);
    static constexpr int maximum_file_descriptors = 1024;
    enum class SelectInterest : std::size_t { Read, Write, Exception };
    struct SelectWait {
        std::array<std::uint64_t, 3> addresses { };
        std::array<std::array<std::uint32_t, maximum_file_descriptors / 32>, 3>
            requested { };
        std::uint32_t descriptors { };
        std::uint32_t frequency { };
        std::optional<std::uint64_t> deadline;
    };
    ReturnValue select(Cpu64& cpu, const Arguments& args);
    [[nodiscard]] std::optional<ReturnValue> collect_select(
        const SelectWait& wait, std::uint64_t now);
    [[nodiscard]] std::optional<bool> select_ready(int fd,
        SelectInterest interest, std::uint64_t now, std::uint32_t frequency);
    void collect_direct_waits_locked(std::uint64_t now,
        std::vector<Arm64ThreadWake>& ready);
    void collect_ready_kevents_locked(std::uint64_t now, Arm64WakeMask mask,
        std::vector<Arm64ThreadWake>& ready);
    [[nodiscard]] std::optional<std::uint64_t> next_kevent_deadline() const;
    void forget_kevent_descriptor(int fd);
    ReturnValue mutate_file(std::uint32_t number, const Arguments& args);
    ReturnValue sync_file(int fd, Arm64FileSync* file_sync, bool data_only = false);
    // The caller holds the shared filesystem mutex.
    [[nodiscard]] bool writable_guest_path(
        const std::filesystem::path& host) const;
    bool create_file_metadata(const std::filesystem::path& host, int descriptor,
        std::uint32_t type, std::uint32_t mode,
        std::optional<std::uint32_t> protection = std::nullopt);
    ReturnValue fcntl(const Cpu64& cpu, const Arguments& args, Arm64FileSync* file_sync);
    ReturnValue preallocate_file(const Arguments& args);
    ReturnValue fileport(std::uint32_t number, const Arguments& args);
    ReturnValue extended_attribute(std::uint32_t number, const Arguments& args);
    ReturnValue filesystem_control(const Arguments& args);
    ReturnValue setattrlist(const Arguments& args);
    ReturnValue file_protection(std::uint32_t operation, const Arguments& args);
    ReturnValue fsevents_ioctl(const OpenFile& file, const Arguments& args);
    ReturnValue read_fsevents(const OpenFile& file, std::uint64_t address,
        std::uint64_t length, bool positioned);
    ReturnValue copy_fsevents_locked(bsd::FseventWatch& watch,
        std::uint64_t address, std::uint64_t length);
    void collect_ready_fsevents(std::vector<Arm64ThreadWake>& ready);
    void clear_fsevent_waits();
    void publish_fsevent_locked(bsd::FseventType type, const hfs::Metadata& vnode,
        const hfs::Metadata* destination = nullptr);
    void publish_file_fsevent_locked(bsd::FseventType type,
        const std::filesystem::path& host, bool follow, int descriptor = -1);
    struct FseventReadWait {
        std::weak_ptr<bsd::FseventWatch> watch;
        std::uint64_t address;
        std::uint64_t length;
    };
    ReturnValue static_content_hint(int fd);
    [[nodiscard]] bool guest_vnode_allows(
        const hfs::Metadata& metadata, std::uint32_t mode,
        std::uint32_t acl_right = 0) const;
    [[nodiscard]] std::optional<hfs::Metadata> guest_vnode_metadata_locked(
        const std::filesystem::path& host, bool follow, int descriptor = -1,
        hfs::MetadataQueryFields fields = hfs::MetadataQueryFields::All) const;
    using SeatbeltLabel = std::shared_ptr<const bsd::sandbox::SeatbeltProfile>;
    [[nodiscard]] SeatbeltLabel seatbelt_label() const;
    [[nodiscard]] std::uint32_t check_seatbelt_vnode(const SeatbeltLabel& label,
        std::string_view operation, const std::filesystem::path& host,
        std::optional<std::uint32_t> mode, bool known_missing = false) const;
    [[nodiscard]] std::uint32_t check_seatbelt_file_path_query(
        const SeatbeltLabel& label, std::string_view operation,
        std::string_view path) const;
    [[nodiscard]] static std::filesystem::path linked_descriptor_path(int descriptor);
    [[nodiscard]] std::uint32_t check_seatbelt_fd_locked(const SeatbeltLabel& label,
        std::string_view operation, const OpenFile& file) const;
    [[nodiscard]] std::uint32_t check_guest_search_locked(
        const std::filesystem::path& host) const;
    [[nodiscard]] std::uint32_t check_assumed_guest_search_locked(
        std::string_view path, bool follow = true) const;
    [[nodiscard]] std::uint32_t check_guest_path_search_locked(
        std::string_view path, bool follow) const;
    [[nodiscard]] std::optional<std::vector<std::byte>> named_attribute_locked(
        const hfs::Metadata& metadata, std::string_view name, bool follow) const;
    ReturnValue mmap(const Arguments& args);
    ReturnValue posix_shared_memory(std::uint32_t number, const Arguments& args);
    ReturnValue sysctl(Arguments args, bool by_name = false);
    ReturnValue sysctl_network_statistics(const Arguments& args);
    ReturnValue sysctl_process_table(const Arguments& args);
    ReturnValue sysctl_process_arguments(const Arguments& args);
    ReturnValue sysctl_hostname(const Arguments& args);
    ReturnValue sysctl_vfs_no_remote_hang(const Arguments& args);
    ReturnValue sysctl_thread_name(const Arguments& args);
    ReturnValue iopolicysys(const Arguments& args);
    ReturnValue set_thread_name(std::uint64_t address, std::uint64_t length);
    ReturnValue bsdthread_create(const Arguments& args);
    ReturnValue bsdthread_terminate(const Arguments& args);
    ReturnValue bsdthread_control(const Arguments& args);
    std::uint32_t bsdthread_set_self(const Arguments& args);
    std::uint32_t set_current_thread_qos(std::uint32_t priority);
    std::uint32_t set_thread_voucher(std::uint32_t name);
    void clear_thread_vouchers_locked();
    ReturnValue bsdthread_register(const Arguments& args);
    struct PthreadStack {
        std::uint64_t base;
        std::uint64_t size;
        std::uint64_t bottom;
        std::uint64_t pthread;
    };
    [[nodiscard]] std::optional<PthreadStack> allocate_pthread_stack(
        std::uint64_t stack_size);
    [[nodiscard]] std::uint32_t create_pthread_port(std::uint32_t slot);
    ReturnValue workqueue_open();
    ReturnValue workqueue_return(Cpu64& cpu, const Arguments& args);
    void request_workqueue_kevents_locked(std::uint64_t now);
    void deliver_workqueue_kevents(Arm64ThreadStart& start,
        const DarwinWorkqueueItem& item, std::uint64_t now);
    std::optional<std::uint32_t> workqueue_kevent_bucket(
        std::uint32_t slot) const;
    void release_workqueue_kevents(std::uint32_t slot);
    void expire_workqueue_idle_locked(std::uint64_t now);
    void cancel_workqueue_idle(std::uint32_t slot);
    ReturnValue psynch_call(Cpu64& cpu, std::uint32_t number,
        const Arguments& args);
    [[nodiscard]] std::optional<std::uint64_t> next_psynch_deadline() const;
    void collect_ready_psynch_waits(std::uint64_t now,
        std::vector<Arm64ThreadWake>& ready);
    void clear_psynch_waits();
    struct UserLock {
        struct Waiter {
            std::uint32_t slot;
            bool no_errno;
            std::optional<std::uint64_t> deadline;
            bool awakened { };
        };
        std::uint32_t opcode { };
        std::vector<Waiter> waiters;
        std::optional<std::uint32_t> owner;
        XnuUserPromotionToken promotion { };
    };
    std::map<std::uint64_t, UserLock> user_locks_;
    ReturnValue ulock_call(
        const Cpu64& cpu, bool waiting, const Arguments& args);
    void drop_ulock_owner(UserLock& lock);
    void collect_ulock_waits(
        std::uint64_t now, std::vector<Arm64ThreadWake>& ready);
    [[nodiscard]] std::uint64_t current_thread_id() const;
    // The caller holds the shared Mach lock.
    [[nodiscard]] std::uint32_t current_thread_object() const;
    ReturnValue bsd_semwait_signal(Cpu64& cpu, const Arguments& args);
    std::uint32_t mach_semaphore_trap(
        Cpu64& cpu, std::uint32_t trap, const Arguments& args);
    std::uint32_t mach_scheduler_trap(
        Cpu64& cpu, std::uint32_t trap, const Arguments& args);
    std::uint32_t wait_semaphore_locked(std::uint32_t wait_name,
        std::uint32_t signal_name, std::optional<std::uint64_t> timeout,
        std::uint64_t now, bool bsd_result, bool truncated = false);
    void clear_semaphore_waits();
    std::uint32_t mach_clock_wait(
        Cpu64& cpu, std::uint32_t trap, const Arguments& args);
    void copyout_clock_wakeup(
        std::uint64_t address, std::uint64_t now, std::uint32_t frequency);
    std::uint32_t mach_voucher_trap(std::uint32_t trap, const Arguments& args);
    std::uint32_t mach_vm_allocate(const Arguments& args, bool map);
    std::uint32_t mach_port_allocate(const Arguments& args);
    std::uint32_t mach_self_port(std::uint32_t object);
    void trace_unknown(std::int32_t number);

    AddressSpace64& memory_;
    Output& output_;
    std::filesystem::path rootfs_;
    const std::filesystem::path data_root_ { rootfs_ / "private/var" };
    DeviceModel device_;
    hfs::VolumeLayout hfs_volumes_;
    hfs::MetadataProvider hfs_metadata_;
    std::filesystem::path working_directory_ = "/";
    std::map<std::uint32_t, std::filesystem::path> thread_working_directories_;
    std::map<std::uint32_t, std::uint32_t> thread_vouchers_;
    Arm64SharedRegion shared_region_;
    std::shared_ptr<KernelSharedState> shared_state_;
    std::unique_ptr<ProcessContext> process_;
    xnu::ipc::MachNamespaceTable& namespace_;
    Arm64SignalState signals_;
    std::map<int, OpenFile> files_;
    const HostNetworkPolicy network_policy_;
    std::map<int, OpenSocket> sockets_;
    std::map<int, std::shared_ptr<Kqueue>> kqueues_;
    // The process workqueue has no file descriptor and never crosses exec.
    std::shared_ptr<WorkqueueKqueue> workqueue_kqueue_;
    struct KeventWait {
        std::weak_ptr<Kqueue> queue;
        std::uint64_t address;
        std::uint32_t capacity;
        std::uint32_t frequency;
        std::optional<std::uint64_t> deadline;
    };
    // Short, frequently scanned wait lists. No references escape a probe.
    // Preserve slot order for multiple consumers of one edge or Mach queue.
    FlatSlotMap<KeventWait> kevent_waits_;
    FlatSlotMap<SelectWait> select_waits_;
    struct SocketReadWait {
        std::shared_ptr<NetworkSocket> socket;
        std::uint64_t address;
        std::size_t length;
        std::uint64_t source_address;
        std::uint64_t source_length;
        std::int32_t source_capacity;
        bool peek;
    };
    std::map<std::uint32_t, SocketReadWait> socket_read_waits_;
    struct SocketConnectWait {
        int descriptor;
        std::shared_ptr<NetworkSocket> socket;
    };
    std::map<std::uint32_t, SocketConnectWait> socket_connect_waits_;
    struct SocketMessageWait {
        std::shared_ptr<NetworkSocket> socket;
        std::shared_ptr<const SocketMessage> message;
    };
    std::map<std::uint32_t, SocketMessageWait> socket_message_waits_;
    std::map<std::uint32_t, SocketAcceptWait> socket_accept_waits_;
    std::map<int, int> console_fds_ { { 0, 0 }, { 1, 1 }, { 2, 2 } };
    std::map<std::uint32_t, std::string> thread_names_;
    struct AssumedIdentity {
        std::uint32_t uid;
        std::uint32_t gid;
        std::uint32_t effective_gid;
        CredentialGroups groups;
    };
    struct PosixIdentity {
        std::uint32_t uid;
        std::uint32_t effective_uid;
        std::uint32_t gid;
        std::uint32_t effective_gid;
        const CredentialGroups& groups;
    };
    [[nodiscard]] PosixIdentity current_posix_identity() const;
    std::uint64_t user_stack_top_ { };
    std::set<std::int32_t> unknown_calls_;
    std::optional<Arm64ProcessRequest> pending_process_request_;
    std::optional<Arm64ShutdownRequest> pending_shutdown_;
    std::optional<Arm64ForkKind> pending_fork_request_;
    std::map<std::uint32_t, ChildWait> child_waits_;
    std::unique_ptr<PreparedFiles> prepared_exec_files_;
    struct SemaphoreWait {
        std::uint32_t object;
        std::optional<std::uint64_t> deadline;
        bool bsd_result;
        bool truncated;
        std::shared_ptr<SemaphoreState> named { };
    };
    ReturnValue bsd_named_semaphore(std::uint32_t number, const Arguments& args);
    SemaphoreState* semaphore_for_wait_locked(const SemaphoreWait& wait);
    FlatSlotMap<SemaphoreWait> semaphore_waits_;
    struct MachReceiveWait {
        std::uint64_t address;
        std::uint64_t ticket;
        std::optional<std::uint64_t> deadline;
    };
    FlatSlotMap<MachReceiveWait> mach_receive_waits_;
    std::optional<std::uint64_t> empty_receive_generation_;
    std::optional<std::uint64_t> receive_deadline_;
    Arm64WaitSources::Generation::Subscription receive_subscription_;
    [[nodiscard]] bool receive_poll_required(std::uint64_t now) const;
    std::map<std::uint32_t, SandboxAuditSenders> sandbox_audit_senders_;
    // XPC launchd receives on a dispatch source and evaluates the sender
    // on another worker. Its audit identities belong to the task.
    SandboxAuditSenders xpc_audit_senders_;
    SandboxAuditSenders* audit_senders(std::uint32_t slot, bool begin_receive);
    struct ClockWait {
        std::uint64_t deadline;
        std::uint64_t wakeup_address;
        std::uint32_t frequency;
    };
    FlatSlotMap<ClockWait> clock_waits_;
    struct IdleWorkqueueThread {
        std::uint64_t deadline;
        std::uint32_t slot;
    };
    // Kernel counter deadlines in ascending order, so wake polling can
    // skip the whole set until the next worker's wait has expired.
    std::vector<IdleWorkqueueThread> workqueue_idle_threads_;
    bool thread_blocked_ { };
    XnuScheduler* scheduler_ { };
    TaskPolicy task_policy_;
    std::optional<std::uint64_t> mach_device_deadline_;
    std::function<Arm64DarwinKernel*(std::uint32_t)> task_policy_lookup_;
    std::shared_ptr<std::atomic_bool> policy_dirty_;
    std::function<std::size_t()> resident_guest_pages_query_;
    ThreadCpuLimitHandler thread_cpu_limit_handler_;
    std::function<bool()> scheduler_runnable_query_;
    std::function<void(std::uint32_t, std::int32_t)> task_priority_handler_;
    std::optional<Arm64ThreadSchedule> scheduler_request_;
    DarwinPthreadRuntime pthread_runtime_;
    // Dispatch and kevent requests share the same worker pool. Track non-idle
    // slots by class, consulting the scheduler for blocking/suspension.
    struct DispatchClass {
        // Only active slots are counted. Admission doesn't depend on their
        // order, and parking a worker retains space for the next upcall.
        std::vector<std::uint32_t> workers;
        std::uint32_t constrained_requests {};
        std::uint32_t queue {};
    };
    std::array<DispatchClass, std::tuple_size_v<decltype(DarwinPthreadRuntime::ActiveWorkers::classes)>>
        dispatch_classes_;
    std::uint32_t overcommit_requests_ {};
    std::vector<XnuThreadId> queued_threads_;
    std::optional<Arm64ThreadStart> started_thread_;
    std::uint32_t current_thread_slot_ { };
    std::uint32_t next_thread_slot_ { 1 };
    bool thread_terminated_ { };
    std::optional<Arm64ProcessSignal> pending_process_signal_;
    std::map<int, DarwinFileGuard> descriptor_guards_;
    std::map<int, std::uint32_t> extra_descriptor_flags_;
    struct PsynchWait {
        std::optional<std::uint64_t> deadline;
        bool shared;
    };
    FlatSlotMap<PsynchWait> psynch_waits_;
    bool psynch_dirty_ {};
    bool shared_psynch_waits_ {};
    std::optional<std::uint64_t> psynch_deadline_;
    [[nodiscard]] bool psynch_poll_required(std::uint64_t now) const
    {
        return psynch_dirty_ || shared_psynch_waits_ ||
            (psynch_deadline_ && now >= *psynch_deadline_);
    }
    std::function<bool(XnuThreadId)> thread_signal_query_;
    struct MachSendWait;
    FlatSlotMap<std::shared_ptr<MachSendWait>> mach_send_waits_;
    struct RecordLockWait {
        std::shared_ptr<bsd::RegularFileOpenDescription> description;
        bsd::RecordLockRange range;
        bsd::RecordLockOwner owner;
        std::optional<std::uint64_t> deadline;
    };
    std::map<std::uint32_t, RecordLockWait> record_lock_waits_;
    std::set<std::uint32_t> signal_suspends_;
    struct SignalSource {
        std::uint32_t pid, uid;
    };
    std::map<std::pair<std::uint32_t, std::uint32_t>, SignalSource> signal_sources_;
    ThreadStateQuery thread_state_query_;
    std::map<std::uint32_t, FseventReadWait> fsevent_read_waits_;
    std::map<std::uint32_t, AssumedIdentity> assumed_thread_ids_;
    DiagnosticTaskQuery diagnostic_task_query_;
};

struct Arm64SpawnResult {
    std::unique_ptr<Arm64DarwinKernel> kernel;
    std::uint32_t error;
};

} // namespace ilemu
