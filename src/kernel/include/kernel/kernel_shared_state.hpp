// SPDX-License-Identifier: GPL-3.0-or-later
//
// Own shared guest processes, descriptors, Mach objects and virtual
// device state.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/ipc_port.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/task.h

#pragma once

#include "kernel/process_execution_policy.hpp"
#include "kernel/event_poll_gate.hpp"
#include "crypto/host_uuid.hpp"
#include <mach/xnu_mig_reference.hpp>
#include <kernel/credential_groups.hpp>
#include <kernel/open_file_offset.hpp>
#include "kernel/file_io.hpp"
#include "kernel/fsevents.hpp"
#include <kernel/open_file_status.hpp>
#include <kernel/semaphore_state.hpp>
#include <kernel/socket_options.hpp>
#include <kernel/guest_read_buffer.hpp>
#include <kernel/guest_receive_message.hpp>
#include <kernel/guest_socket_address_output.hpp>
#include <network/host_socket_events.hpp>
#include <network/necp_client.hpp>

#include "kernel/unix_socket_node.hpp"
#include "kernel/ioaccel_event_abi.hpp"
#include "kernel/child_wait_status.hpp"
#include "kernel/process_resource_usage.hpp"
#include "kernel/mach_send_wait_queue.hpp"
#include "kernel/mach_receive_wait_queue.hpp"
#include "kernel/mach_voucher_state.hpp"
#include "kernel/mach_message_qos.hpp"
#include "kernel/mach_thread_objects.hpp"
#include "kernel/mach_ipc_dependencies.hpp"
#include "kernel/graphics_services_keyboard.hpp"
#include "kernel/darwin_coalition_runtime.hpp"
#include "kernel/hid_event_queue.hpp"
#include "kernel/compass_device.hpp"
#include "kernel/kevent_timer.hpp"
#include "kernel/display_console.hpp"
#include "kernel/panel_backlight.hpp"
#include "kernel/hid_ambient_light_sensor.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/bsd_dispatch_table.hpp"
#include "kernel/mach_dispatch_table.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <boost/container/flat_map.hpp>
#include <boost/container/small_vector.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <tsl/robin_map.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "device_state/darwin_kernel_identity.hpp"
#include "device_state/launchd_job_catalog.hpp"
#include "device_state/pthread_contract.hpp"
#include "filesystem/bsd_file_lock.hpp"
#include "filesystem/hfs_metadata.hpp"
#include "foundation/application_display.hpp"
#include "foundation/arm_cpu_model.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/darwin_version.hpp"
#include "foundation/deadline_queue.hpp"
#include "foundation/device_display_profile.hpp"
#include "foundation/device_identity.hpp"
#include "foundation/battery_input.hpp"
#include "foundation/device_input_profile.hpp"
#include "foundation/device_peripheral_profiles.hpp"
#include "foundation/device_security_profile.hpp"
#include "foundation/display_geometry.hpp"
#include "foundation/file_page_cache.hpp"
#include "foundation/sensor_input.hpp"
#include "foundation/touch_input.hpp"
#include "foundation/virtual_clock.hpp"
#include "graphics/core_animation_remote_abi.hpp"
#include "kernel/baseband_device.hpp"
#include "kernel/offline_serial_device.hpp"
#include "kernel/darwin_memorystatus_abi.hpp"
#include "kernel/darwin_proc_info_abi.hpp"
#include "kernel/darwin_packet_filter_device.hpp"
#include "kernel/darwin_psynch_runtime.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "kernel/persona_registry.hpp"
#include "kernel/nexus_registry.hpp"
#include "kernel/diagnostic_snapshot.hpp"
#include "kernel/vnode_watch.hpp"
#include "kernel/kevent_notifications.hpp"
#include "mach/mach_namespace.hpp"
#include "mach/mach_port_object.hpp"
#include "mach/receive_queue_generation.hpp"
#include "mach/xnu_scheduler.hpp"
#include "media/audio_output_gain.hpp"
#include "network/apple80211_event_stream.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/isolated_stream.hpp"
#include "network/local_socket_credentials.hpp"
#include "network/virtual_network.hpp"
#include "network/virtual_udp.hpp"

namespace ilemu {
namespace kernel_iokit::camera { struct IspClient; struct H3Client; }

class AddressSpace64;
class DarwinPthreadRuntime;
namespace bsd {
struct PosixSemaphoreObject;
}

class HostFileRenameRequest;
class HostFileRenamer;
class HostFileSyncRequest;
class HostFileSynchronizer;
class HostFileMappingPreparer;

class Arm64DisplayResources;
class HostSocket;
struct Arm64SocketDescription;
class KeyStore;
class SurfaceTransportLease;
class WifiState;
struct Arm64WifiScanResults;
class TaskSyscallCounters;
class TaskVmEvents;
namespace bsd::sandbox { class Extensions; class SeatbeltProfile; }
namespace bsd::kernel_control { struct Endpoint; }

// Shared with the process table so remote setpgid is visible immediately.
// Fork copies this membership; exec retains it.
class ProcessMembership {
public:
    ProcessMembership() = default;
    ProcessMembership(const ProcessMembership& source)
        : session { source.session }
        , group_ { source.group() }
        , login_name_ { source.login_name_ }
    { }
    [[nodiscard]] std::uint32_t group() const
    {
        return group_.load(std::memory_order_relaxed);
    }
    void join(std::uint32_t group)
    {
        group_.store(group, std::memory_order_relaxed);
    }
    // Fork shares the session login. setsid copies the current name into
    // the new session. Callers hold mach_mutex for these operations.
    const std::string& login_name() const { return *login_name_; }
    void set_login_name(std::string name) { *login_name_ = std::move(name); }
    void begin_session(std::uint32_t id)
    {
        login_name_ = std::make_shared<std::string>(*login_name_);
        session = id;
        join(id);
    }
    // Session changes only for the calling task, under mach_mutex. Remote
    // group changes share that lock, but getpgrp needs no new lock or scan.
    std::uint32_t session { };
private:
    std::atomic<std::uint32_t> group_ { };
    std::shared_ptr<std::string> login_name_ { std::make_shared<std::string>() };
};

struct ProcessContext {
    std::uint32_t pid { 1 };
    std::uint32_t parent_pid { };
    std::shared_ptr<ProcessMembership> membership { std::make_shared<ProcessMembership>() };
    std::shared_ptr<ProcessExecutionPolicy> execution_policy { std::make_shared<ProcessExecutionPolicy>() };
    std::uint32_t audit_session_id { 1U };
    std::uint32_t uid { };
    std::uint32_t effective_uid { };
    std::optional<std::uint32_t> saved_uid;
    std::uint32_t gid { };
    std::uint32_t effective_gid { };
    std::optional<std::uint32_t> saved_gid;
    bool credentials_changed { };
    CredentialGroups groups;
    std::shared_ptr<const PersonaInfo> persona;
    std::uint32_t file_creation_mask { 0022 };
    std::array<darwin::resource::Limit, darwin::resource::limit_count>
        resource_limits { darwin::resource::initial_limits() };
    std::string login_name;
    std::uint32_t task_port { mach_task_identity::initial_task_self_name };
    std::uint32_t thread_port { mach_task_identity::initial_thread_self_name };
    std::uint32_t host_port { mach_task_identity::initial_host_self_name };
    std::uint32_t bootstrap_port { mach_task_identity::initial_bootstrap_name };
    std::uint32_t clock_port { mach_task_identity::initial_clock_name };
    std::uint32_t calendar_clock_port {
        mach_task_identity::initial_calendar_clock_name
    };
    std::uint32_t io_master_port { mach_task_identity::initial_io_master_name };
    std::uint32_t io_registry_options_port {
        mach_task_identity::initial_io_registry_options_name
    };
    std::int32_t thread_base_priority {
        xnu::scheduler::default_base_priority
    };
    std::int32_t nice_value { };
    // iopolicysys(2) tracks the disk policy separately for the process
    // and each thread. Each guest ABI validates its supported policy values.
    std::uint32_t disk_io_policy { };
    std::map<std::uint32_t, std::uint32_t> thread_disk_io_policies;
    bool exited { };
    bool waiting_for_events { };
    std::uint32_t exit_status { };
    std::uint32_t termination_signal { };
};

struct KeventRegistration {
    std::uint64_t ident { };
    std::int16_t filter { };
    std::uint16_t flags { };
    std::uint32_t filter_flags { };
    std::int64_t data { };
    std::uint64_t user_data { };
    // Readiness walks inspect these fields for every filter. Keep them in
    // the first cache line instead of beyond the optional vnode/timer state.
    std::uint32_t qos { };
    bool user_triggered { };
    bool enabled { true };
    bool clear_delivered { };
    // XNU defers deletion of a disabled EV_DISPATCH2 knote until EV_ENABLE.
    bool deferred_delete { };
    std::uint32_t clear_available { };
    std::uint64_t clear_source_generation { };
    mutable std::uint64_t inactive_process_generation { };
    std::uint64_t process_exec_generation { };
    std::uint64_t process_exit_generation { };
    std::uint64_t necp_poll_generation { };
    // EVFILT_MACHPORT readiness is immutable while its receive-object queue
    // generation is unchanged. Cache only a negative observation; positive
    // readiness is always re-evaluated so consuming a message cannot leave a
    // stale ready result.
    mutable std::uint64_t empty_mach_queue_generation { };
    mutable std::uint32_t empty_mach_queue_object { };
    mutable std::uint32_t empty_mach_queue_pid { };
    // Non-timer source readiness changes with the retained I/O generation.
    // Positive observations still need the worker's current bucket eligibility.
    mutable std::optional<std::uint64_t> inactive_source_io_generation;
    std::optional<VnodeWatch> vnode_watch;
    std::array<std::uint64_t, 2> extension { };
    std::optional<KeventTimer> timer;
    // A disabled dispatch knote remains bound while its worker runs the
    // handler. New message overrides still apply until that worker returns.
    std::optional<std::uint32_t> workqueue_servicer;
    mutable std::uint64_t resolved_mach_space_generation { };
    mutable std::uint32_t resolved_mach_object { }, resolved_mach_type { }, resolved_mach_pid { };
};

struct PendingWait {
    std::int32_t target_pid { -1 };
    std::uint32_t status_address { };
    std::uint32_t resource_usage_address { };
    std::uint32_t options { };
    std::size_t processor { };
    std::optional<std::uint64_t> wake_generation;
    // wait4 uses signed pid/group selection; waitid preserves literal zero
    // IDs and treats unrecognized id types as P_ALL, as native XNU does.
    std::optional<std::uint32_t> information_selector;

    [[nodiscard]] bool matches(std::uint32_t pid, std::uint32_t group) const noexcept
    {
        if (information_selector) {
            if (*information_selector == 1U)
                return static_cast<std::uint32_t>(target_pid) == pid;
            if (*information_selector == 2U)
                return static_cast<std::uint32_t>(target_pid) == group;
            return true;
        }
        if (target_pid == -1)
            return true;
        if (target_pid > 0)
            return static_cast<std::uint32_t>(target_pid) == pid;
        // Unsigned negation also handles INT_MIN without signed overflow.
        return 0U - static_cast<std::uint32_t>(target_pid) == group;
    }
};

struct PendingMachReceive {
    std::uint32_t message_address { };
    std::uint32_t receive_size { };
    std::uint32_t receive_name { };
    std::uint32_t options { };
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
    // mach_msg resolves the task-local name when the receive starts, then
    // blocks on the ipc object. Cache that object after the first resolution so
    // scheduler polling does not repeatedly walk the task namespace.
    std::optional<std::uint32_t> receive_object;
    // Preserve whether the initial lookup selected a port set. A direct waiter
    // that later joins a set remains attached to its port object, whereas a
    // waiter that started on a port set continues to use that set object after
    // its name is renamed.
    bool receive_is_port_set { };
    // A firmware callback retries this trap, so only a plain receive is safe.
    bool hid_callback_allowed { };
    // The object-scoped generation observed while this receive last found no
    // message. Enqueues to the object or its set members, rights loss and
    // topology changes invalidate this snapshot; unrelated queues need not.
    std::uint64_t observed_queue_generation { };
    // XNU places a blocked receiver into a FIFO wait queue. Keep the insertion
    // order so a port linked to more than one port set wakes the same waiter
    // that ipc_mqueue_post would select, rather than whichever emulated CPU is
    // polled first.
    std::uint64_t wait_queue_sequence { };
    // Set when inserted into PendingMachReceives, alongside its object index.
    std::uint16_t queue_bucket { };
};

struct PendingKevent {
    std::uint32_t queue_fd { };
    std::uint32_t event_address { };
    std::uint32_t event_count { };
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
    darwin::kqueue::WireFormat format { darwin::kqueue::WireFormat::Legacy32 };
};

struct PendingRecvmsg {
    std::uint32_t fd { };
    GuestReceiveMessage message;
    std::size_t processor { };
};

struct PendingSocketRead {
    std::uint32_t fd { };
    std::uint32_t address { };
    std::uint32_t size { };
    GuestSocketAddressOutput source;
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
    std::vector<GuestReadVector> vectors {};
    std::shared_ptr<FseventRead> fsevent_read {};
    bool peek { };
};

struct PendingHostConnect {
    std::uint32_t fd { };
    std::size_t processor { };
};

struct PendingHostAccept {
    std::uint32_t fd { };
    GuestSocketAddressOutput output;
    std::size_t processor { };
};

struct PendingFilesystemDispatch {
    std::uint32_t number;
    std::array<std::uint32_t, 16> registers;
};

struct PendingFileRename {
    std::filesystem::path source;
    std::filesystem::path destination;
    std::optional<FseventFileInfo> source_info;
    std::optional<FseventFileInfo> destination_info;
    std::uint32_t owner {};
    bool report_fsevent {};
    std::shared_ptr<HostFileRenameRequest> request;
    std::atomic<bool> published { false };
};

struct PendingHostWrite {
    std::uint32_t fd { };
    std::shared_ptr<HostSocket> socket;
    std::vector<std::byte> bytes;
    std::vector<std::byte> destination;
    std::shared_ptr<SocketOptions> options;
};

struct PendingBasebandWrite {
    std::uint32_t fd { };
    std::vector<std::byte> bytes;
};

struct PendingUnixAccept {
    std::uint32_t fd { };
    GuestSocketAddressOutput output;
    std::size_t processor { };
};

struct PendingFlock {
    std::uint32_t fd { };
    bsd::AdvisoryLockKind kind { bsd::AdvisoryLockKind::Shared };
    std::shared_ptr<bsd::RegularFileOpenDescription> description;
    std::size_t processor { };
};

struct PendingRecordLock {
    std::uint32_t fd { };
    std::uint32_t permanent_file_id { };
    bsd::RecordLockRange range;
    std::size_t processor { };
    bsd::RecordLockOwner owner;
    std::shared_ptr<bsd::RegularFileOpenDescription> description;
    std::optional<std::uint64_t> deadline;
};

struct PendingSelect {
    std::uint32_t descriptor_count { };
    std::uint32_t read_address { };
    std::uint32_t write_address { };
    std::uint32_t exception_address { };
    std::vector<std::uint32_t> read_words;
    std::vector<std::uint32_t> write_words;
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
    bool temporary_mask { };
};

struct PendingPollEntry {
    std::int32_t fd { };
    std::uint16_t events { };
};

struct PendingPoll {
    std::uint32_t address { };
    std::vector<PendingPollEntry> entries;
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
};

struct PendingSemaphoreWait {
    std::uint32_t semaphore { };
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
    bool bsd_result { };
    std::shared_ptr<SemaphoreState> posix_semaphore;
};

struct PendingPsynchWait {
    bool process_shared { };
    std::uint32_t address { };
    DarwinPsynchWaitKind kind { DarwinPsynchWaitKind::Mutex };
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
};

struct PendingUlockWait {
    std::uint32_t address { };
    std::uint32_t opcode { };
    std::uint32_t flags { };
    std::optional<std::uint64_t> deadline;
    bool awakened { };
};

struct PendingSignalSuspend {
    bool interrupted { };
};

struct PendingSignalWait {
    std::uint32_t signals { };
    std::uint32_t output_address { };
    std::optional<std::uint32_t> selected;
    // Zero represents PCATCH's ERESTART, which sigwait converts to success.
    std::optional<std::uint32_t> interruption_result;
};

enum class PendingTimerKind {
    MachWaitUntil,
    ThreadSwitch,
    ClockSleep,
};

struct PendingTimer {
    struct BootstrapRetry {
        std::string service_name;
        std::uint64_t observed_generation { };
        std::uint32_t thread_object { };
    };

    std::uint64_t deadline { };
    PendingTimerKind kind { PendingTimerKind::MachWaitUntil };
    std::optional<std::uint32_t> wakeup_time_address;
    bool calendar_clock { };
    std::optional<BootstrapRetry> bootstrap_retry;
};

// A local stream endpoint is an open file description, not an fd.  dup(2),
// fork(2), and SCM_RIGHTS all retain the same description; the peer observes
// close/EOF only after the final reference has gone away.
struct SocketReceiveQueue;

struct SocketPairLifetime {
    explicit SocketPairLifetime(std::uint32_t type = darwin::socket::stream,
        std::shared_ptr<IoObjectGeneration> events = { },
        std::shared_ptr<std::atomic_uint64_t> generation = { })
        : socket_type { type }, io_events { std::move(events) }
        , io_generation { std::move(generation) } { }

    const std::uint32_t socket_type;
    const std::shared_ptr<IoObjectGeneration> io_events;
    const std::uint32_t io_object_id { io_events ? allocate_io_object_id() : 0U };
    const std::shared_ptr<std::atomic_uint64_t> io_generation;

    std::atomic_uint64_t readiness_generation { 1 };
    std::array<std::atomic_bool, 2> read_open { true, true };
    std::array<std::atomic_bool, 2> write_open { true, true };
    std::array<std::atomic_uint32_t, 2> last_pid { 0U, 0U };
    // Only the receiving open description owns its queue. The peer must not
    // keep unread data or SCM_RIGHTS alive after that description closes.
    std::array<std::weak_ptr<SocketReceiveQueue>, 2> receive_queues;
};

struct SocketPairOpenDescription {
    std::shared_ptr<SocketPairLifetime> lifetime;
    std::uint32_t side { };
    std::shared_ptr<SocketReceiveQueue> receive_queue;

    SocketPairOpenDescription(std::shared_ptr<SocketPairLifetime> pair_lifetime,
        std::uint32_t endpoint_side);
    SocketPairOpenDescription(const SocketPairOpenDescription&) = delete;
    SocketPairOpenDescription& operator=(
        const SocketPairOpenDescription&) = delete;

    ~SocketPairOpenDescription()
    {
        if (!lifetime || side >= lifetime->read_open.size())
            return;
        lifetime->read_open[side].store(false, std::memory_order_release);
        lifetime->write_open[side].store(false, std::memory_order_release);
        ++lifetime->readiness_generation;
        // The last reference may live in SCM_RIGHTS or a pending accept.
        if (lifetime->io_events)
            lifetime->io_events->note_enqueue(lifetime->io_object_id);
        if (lifetime->io_generation)
            lifetime->io_generation->fetch_add(1, std::memory_order_release);
    }
};

struct SocketPairEndpoint {
    std::uint32_t pair { };
    std::uint32_t side { };
    std::shared_ptr<SocketPairOpenDescription> description;
    std::optional<bsd::LocalSocketCredentials> peer_credentials { };

    // Only the task-local ARM32 descriptor table uses this observation,
    // under its task lock. It travels with the endpoint on dup/fork, never
    // with an fd number. The open description remains shared across tasks.
    struct ReadObservation {
        std::uint64_t pair_generation { };
        std::uint64_t receive_generation { };
        std::uint32_t bytes { };
        bool readable { };
    };
    mutable ReadObservation observed_read { };

    [[nodiscard]] std::uint32_t io_object_id() const noexcept
    {
        return description && description->lifetime ? description->lifetime->io_object_id : 0U;
    }

    void note_sender(std::uint32_t pid) const
    {
        if (description && description->lifetime && side < 2U)
            description->lifetime->last_pid[side].store(
                pid, std::memory_order_release);
    }
    [[nodiscard]] std::optional<std::uint32_t> peer_pid() const
    {
        if (!description || !description->lifetime || side >= 2U)
            return std::nullopt;
        const auto pid = description->lifetime->last_pid[1U - side].load(
            std::memory_order_acquire);
        return pid == 0U ? std::nullopt
                         : std::optional<std::uint32_t> { pid };
    }

    [[nodiscard]] bool local_read_open() const
    {
        return description && description->lifetime &&
               description->lifetime->read_open[side].load(
                   std::memory_order_acquire);
    }
    [[nodiscard]] bool local_write_open() const
    {
        return description && description->lifetime &&
               description->lifetime->write_open[side].load(
                   std::memory_order_acquire);
    }
    [[nodiscard]] bool peer_read_open() const
    {
        return description && description->lifetime &&
               description->lifetime->read_open[1U - side].load(
                   std::memory_order_acquire);
    }
    [[nodiscard]] bool peer_write_open() const
    {
        return description && description->lifetime &&
               description->lifetime->write_open[1U - side].load(
                   std::memory_order_acquire);
    }
    // The caller holds KernelSharedState::socket_mutex.
    void shutdown_read() const;
    [[nodiscard]] SocketReceiveQueue& receive_queue() const;
    [[nodiscard]] std::shared_ptr<SocketReceiveQueue> send_queue() const
    {
        if (!local_write_open() || !peer_read_open())
            return {};
        return description->lifetime->receive_queues[1U - side].lock();
    }
    void shutdown_write() const
    {
        if (description && description->lifetime) {
            description->lifetime->write_open[side].store(
                false, std::memory_order_release);
            ++description->lifetime->readiness_generation;
        }
    }
};

[[nodiscard]] inline std::pair<SocketPairEndpoint, SocketPairEndpoint>
make_socket_pair_endpoints(std::uint32_t pair,
    std::uint32_t type = darwin::socket::stream,
    const std::shared_ptr<IoObjectGeneration>& events = { })
{
    auto lifetime = std::make_shared<SocketPairLifetime>(type, events);
    return { SocketPairEndpoint { pair, 0,
                 std::make_shared<SocketPairOpenDescription>(lifetime, 0) },
        SocketPairEndpoint { pair, 1,
            std::make_shared<SocketPairOpenDescription>(
                std::move(lifetime), 1) } };
}

struct KernelSharedState {
    explicit KernelSharedState(DarwinVersion version = { },
        std::string_view darwin_release = { },
        std::string_view version_name = { })
        : coalitions { version }
        , microstackshots { diagnostic_snapshot::TelemetryCapturePolicy::for_version(version) }
        , darwin_version { version }
        , pthread_contract { resolve_pthread_contract(version) }
        , bsd_dispatch_table { version, darwin_release }
        , mach_dispatch_table { version, version_name }
        , mig_reference { version_name }
    {
        mach_port_objects.set_importance_task_resolver([this](std::uint32_t pid) {
            const auto task = processes.find(pid);
            return task == processes.end()
                ? std::shared_ptr<xnu::ipc::TaskImportance> { }
                : task->second.execution_policy->importance();
        });
    }

    DarwinCoalitionRuntime coalitions;
    diagnostic_snapshot::Microstackshots microstackshots;
    HidEventQueue hid_event_queue { [this](std::uint32_t pid) {
        const std::lock_guard lock { mach_mutex };
        return matches_launch_gesture_locked(pid);
    } };
    std::shared_ptr<SensorInput> sensors;
    std::shared_ptr<BatteryInput> battery;
    std::shared_ptr<class CameraInput> camera_input;
    std::shared_ptr<class AudioInput> audio_input;
    CameraHardwareProfile camera_profile { };
    CompassDevice compass;
    DarwinKernelIdentity darwin_kernel_identity;
    DarwinVersion darwin_version;
    // Shared by forked tasks and preserved across exec for this boot.
    const std::string boot_session_uuid { make_host_uuid() };
    // Resolved once at construction; fork shares it and exec preserves it.
    const PthreadContract& pthread_contract;
    const BsdDispatchTable bsd_dispatch_table;
    const MachDispatchTable mach_dispatch_table;
    const xnu::mig::reference::Catalog mig_reference;
    std::string device_product_type;
    std::string device_board_config;
    std::string device_hardware_model;
    std::string device_model_number;
    std::optional<DeviceIdentity::ProductId> device_product_id;
    std::optional<DeviceInputProfile::RingerSwitchFunction>
        ringer_switch_function;
    std::uint64_t device_ram_bytes { };
    std::vector<std::byte> graphics_services_capability_memory;
    std::uint32_t device_cpu_type { arm_mach_cpu_type };
    std::uint32_t device_cpu_subtype { mach_cpu_subtype_for_architecture(
        ArmArchitectureVersion::Armv6K) };
    GraphicsAcceleratorKind graphics_accelerator {
        GraphicsAcceleratorKind::MbxLite
    };
    std::string graphics_driver_bundle;
    IOAccelEventAbi ioaccel_event_abi;
    AudioHardwareProfile audio_hardware_profile {
        AudioHardwareProfile::CodecBaseband
    };
    std::string framebuffer_service_class;
    ExternalFramebufferProfile external_framebuffer;
    AmbientLightSensorProfile ambient_light_sensor;
    std::uint32_t ambient_light_hid_service { };
    HidAmbientLightSensor ambient_light_input;
    [[nodiscard]] std::uint64_t hid_poll_generation() const noexcept
    {
        return hid_event_queue.delivery_generation_snapshot() +
            ambient_light_input.schedule_generation();
    }
    bool apple_key_store_available { };
    bool effaceable_storage_available { true };
    bool virtual_effaceable_storage_available { };
    std::array<std::byte, 52> effaceable_storage_blob { };

    struct NetworkInterface {
        std::uint16_t flags { };
        std::uint16_t index { };
        std::uint32_t family { };
        std::uint32_t unit { };
        std::uint32_t mtu { };
        // Link framing and physical media are distinct: Wi-Fi carries Ethernet.
        std::uint8_t type { };
        std::uint32_t media_type { };
        std::array<std::byte, 6> link_address { };
        std::uint8_t link_address_length { };
        bool has_ipv4 { };
        bool has_ipv6 { };
        std::array<std::byte, 16> ipv4_address { };
        std::array<std::byte, 16> ipv4_netmask { };
        std::array<std::byte, 16> ipv4_broadcast { };
        std::array<std::byte, 16> ipv4_gateway { };
        std::array<std::byte, 28> ipv6_address { };
        std::array<std::byte, 28> ipv6_netmask { };
        std::uint64_t extended_flags { };
        // if_nsreq (xnu-3248): configd owns an opaque network identifier
        // for each address family, distinct from the interface's MAC.
        struct Signature {
            darwin::network::InterfaceSignature data { };
            std::uint8_t length { };
        };
        Signature ipv4_signature { };
        Signature ipv6_signature { };
        std::uint32_t generation { };

        [[nodiscard]] bool is_expensive() const
        {
            return (extended_flags &
                       darwin::network::interface_extended_flag_expensive) != 0;
        }
    };
    struct KernelEvent {
        std::uint32_t identifier { };
        std::uint32_t vendor { };
        std::uint32_t event_class { };
        std::uint32_t event_subclass { };
        std::uint32_t event_code { };
        std::vector<std::byte> bytes;
    };
    // As in XNU's kev_post_msg, filter on delivery. Changing a filter
    // must neither discard queued datagrams nor replay older broadcasts.
    struct SystemEventSocket {
        std::array<std::uint32_t, 3> filter { 0xffffffffU, 0, 0 };
        std::deque<std::shared_ptr<const KernelEvent>> pending;
        std::uint32_t pending_bytes { };
        std::uint64_t read_generation { };

        void enqueue(const std::shared_ptr<const KernelEvent>& event);
        [[nodiscard]] std::span<const std::byte> next() const;
        void consume();
    };
    struct RouteSocketMessage {
        std::uint32_t identifier { };
        std::vector<std::byte> bytes;
        std::uint8_t family { };
        std::optional<std::uint64_t> receiver_socket;
    };
    struct RouteSocketState {
        std::uint64_t identifier { };
        std::uint32_t next_message_identifier { };
        std::uint32_t protocol { };
    };
    struct MountEntry {
        std::string type;
        std::string path;
        std::string source;
        std::uint32_t flags { };
        std::optional<std::uint64_t> mounted_wall_nanoseconds { };
    };
    struct MachMessage {
        enum class GraphicsInputKind {
            None,
            Home,
            Lock,
            OtherSystem,
        };
        struct ReceivePointerFixup {
            std::uint32_t value_offset { };
            std::uint32_t target_offset { };
        };
        struct OolPayload {
            std::uint32_t descriptor_offset { };
            std::vector<std::byte> bytes;
        };
        struct PortTransfer {
            std::uint32_t descriptor_offset { };
            std::uint32_t sender_name { };
            std::optional<std::uint32_t> array_index;
            std::uint32_t object { };
            xnu::ipc::Right right { xnu::ipc::Right::Send };
            std::uint32_t disposition { };
        };
        struct OolPortArray {
            std::uint32_t descriptor_offset { };
            std::uint32_t count { };
            // Literal MACH_PORT_DEAD elements carry no capability. Null
            // elements are implicit; live rights use PortTransfer instead.
            std::vector<std::uint32_t> dead_elements;
        };

        std::vector<std::byte> bytes;
        std::uint32_t destination { };
        std::uint32_t sender_pid { };
        std::array<std::uint32_t, 8> sender_audit_token { };
        // Set only for Guest-originated messages while CPU diagnostics are
        // enabled. This is host monotonic time, deliberately separate from the
        // Guest mach_absolute_time domain used by the probe.
        std::uint64_t host_enqueue_nanoseconds { };
        std::uint32_t sender_uid { };
        std::uint32_t sender_gid { };
        std::uint64_t graphics_input_sequence { };
        GraphicsInputKind graphics_input_kind { GraphicsInputKind::None };
        // Kernel-originated display notifications can share one Mach receive
        // port across successive or concurrent IOUserClient registrations. Keep
        // their host-only origin separate from the guest payload so coalescing
        // and cancellation affect only the registration that produced them.
        std::optional<std::uint32_t> display_vsync_connection_object;
        std::uint64_t display_vsync_registration_generation { };
        // Host-only identity of the exact notification instance. It never
        // enters the Mach payload and exists only to join a successful receive
        // to the firmware callback that follows it.
        std::uint64_t display_vsync_sequence { };
        std::vector<OolPayload> ool_payloads;
        std::vector<OolPortArray> ool_port_arrays;
        std::optional<std::uint32_t> reply_object;
        std::optional<xnu::ipc::Right> reply_right;
        std::optional<std::uint32_t> voucher_object;
        std::optional<xnu::ipc::Right> voucher_right;
        MachMessageQos qos;
        std::shared_ptr<xnu::ipc::ImportanceAssertion> importance;
        // A MOVE_SEND used as the message's remote port has no sender ipc_entry
        // after copyin, but the queued message still keeps the destination port
        // alive until receive/discard. Record that hold explicitly.
        std::optional<std::uint32_t> destination_send_object;
        // An actual send-once destination token, distinct from synthetic wire
        // headers. Transfer to SEND_ONCE on discard; consume at receive.
        std::optional<std::uint32_t> destination_send_once_object;
        std::vector<PortTransfer> port_transfers;
        std::vector<ReceivePointerFixup> receive_pointer_fixups;
    };
    struct ClockAlarm {
        std::uint32_t alarm_type { };
        std::uint32_t reply_object { };
        xnu::ipc::Right reply_right { xnu::ipc::Right::SendOnce };
    };
    struct PendingUnixConnection {
        SocketPairEndpoint endpoint;
        std::shared_ptr<SocketOptions> options;
        std::vector<std::byte> peer_address { };
        std::optional<std::string> peer_guest_path { };
    };
    struct UnixListener {
        std::weak_ptr<Arm64SocketDescription> datagram_receiver;
        std::uint32_t owner_pid { };
        std::uint32_t owner_fd { };
        std::deque<PendingUnixConnection> pending_endpoints;
        std::optional<bsd::LocalSocketCredentials> credentials { };
        std::shared_ptr<SocketOptions> options;
        std::vector<std::byte> address { };
        std::size_t queue_limit { 128 };
        std::uint64_t connection_generation { };
        std::shared_ptr<std::atomic_uint64_t> readiness_generation { std::make_shared<std::atomic_uint64_t>(1) };
    };
    struct DescriptorTransfer {
        enum class Kind : std::uint8_t { File, Virtual };

        Kind kind { Kind::Virtual };
        std::filesystem::path file_path;
        OpenFileOffset file_offset;
        OpenFileStatusFlags file_status_flags;
        std::shared_ptr<bsd::RegularFileOpenDescription>
            regular_file_open_description;
        std::optional<std::pair<std::uint32_t, bool>> block_device;
        std::string virtual_type;
        std::shared_ptr<SemaphoreState> posix_semaphore;
        std::shared_ptr<FseventSubscription> fsevent_subscription;
        std::shared_ptr<bsd::baseband_device::OpenDescription>
            baseband_open_description;
        std::shared_ptr<bsd::offline_serial_device::ResetOpenDescription>
            bluetooth_reset_open_description;
        std::optional<SocketPairEndpoint> socket_endpoint;
        std::shared_ptr<UnixListener> unix_listener_state;
        std::shared_ptr<RouteSocketState> route_socket_state;
        std::shared_ptr<bsd::VirtualUdpSocket> virtual_udp_socket;
        std::shared_ptr<bsd::IsolatedStreamSocket> isolated_stream_socket;
        std::shared_ptr<HostSocket> host_socket;
        std::shared_ptr<SocketOptions> socket_options;
        std::shared_ptr<bsd::kernel_control::Endpoint> kernel_control_endpoint;
        std::string bound_name;
        bool listening { };
        std::vector<KeventRegistration> kqueue_registrations;
        std::shared_ptr<Arm64SocketDescription> arm64_socket;
        std::string guest_file_path;
        std::optional<int> arm64_console;

        [[nodiscard]] bool sendable_file_type() const
        {
            // Other represented descriptions are vnode, socket, pipe or shm.
            return !posix_semaphore && virtual_type != "kqueue" &&
                virtual_type != "fsevents-stream" &&
                virtual_type != "necp" && virtual_type != "nexus";
        }
    };
    struct SocketAncillaryRecord {
        std::uint64_t byte_offset { };
        std::vector<DescriptorTransfer> transfers;
    };
    enum class GraphicsInputAbi {
        LegacyMouse,
        Darwin9_0,
        Darwin9_3,
        Darwin9_4,
        Darwin11_0,
    };
    std::optional<PlatformTrustCache> platform_trust_cache;
    // Read-only firmware vnode generation and exact fsignatures_t request.
    // Protected by filesystem_mutex and scoped to this VM's trust cache.
    using VerifiedCodeKey = std::pair<GuestFileGeneration, std::array<std::uint64_t, 3>>;
    std::map<VerifiedCodeKey, std::shared_ptr<const GuestVerifiedCodeFile>> verified_code_files;
    std::uint32_t seatbelt_enforcement { };
    struct ProcessRecord {
        std::weak_ptr<EventPollGate::Signal> poll_signal;
        std::uint32_t parent_pid { };
        std::shared_ptr<ProcessMembership> membership { std::make_shared<ProcessMembership>() };
        std::uint32_t uid { };
        std::uint32_t effective_uid { };
        std::uint32_t gid { };
        std::uint32_t effective_gid { };
        std::optional<std::uint32_t> saved_uid;
        std::optional<std::uint32_t> saved_gid;
        CredentialGroups groups;
        std::shared_ptr<const PersonaInfo> persona;
        std::int32_t nice_value { };
        std::uint32_t exit_status { };
        std::uint32_t termination_signal { };
        bool exited { };
        // Host scheduler state is kept outside the process record; this flag
        // only records the Darwin pid-level suspension requested by guest
        // process control so repeated resume operations remain observable.
        bool pid_suspended { };
        // Job-control suspension is an independent scheduler hold. SIGCONT
        // must release this hold without undoing a concurrent pid_suspend.
        bool signal_stopped { };
        ChildWaitStatus child_wait_status;
        std::string command;
        std::string executable_path;
        bool vfs_no_remote_hang { };
        std::vector<std::string> arguments;
        std::vector<std::string> environment;
        GraphicsInputAbi graphics_input_abi { GraphicsInputAbi::Darwin9_0 };
        std::vector<std::byte> code_signature_entitlements;
        std::uint32_t code_signing_flags { };
        std::string code_signing_identity;
        std::shared_ptr<const bsd::sandbox::SeatbeltProfile> seatbelt_profile;
        std::optional<CoreAnimationRemoteAbi> core_animation_remote_abi;
        DisplayOrientation display_orientation { DisplayOrientation::Portrait };
        ApplicationDisplay application_display;
        // A PID can be reused after its zombie record is reaped. Keep a
        // monotonic product-internal identity so transition observations never
        // join facts from two different processes that share a PID.
        std::uint64_t incarnation { };
        std::uint64_t parent_incarnation { };
        std::uint64_t child_wait_generation { };
        bool suppress_child_exit_signal { };
        std::uint32_t voluntary_context_switches { };
        ProcessResourceUsage children_resource_usage;
        ProcessResourceUsage exit_resource_usage;
        std::uint64_t start_wall_nanoseconds { };
        std::array<std::byte, 16> executable_uuid { };
        // Audit tokens distinguish both PID reuse and replacement by exec.
        std::uint32_t audit_identity_version { };
        std::uint32_t audit_session_id { 1U };
        [[nodiscard]] std::array<std::uint32_t, 8> audit_token(
            std::uint32_t pid) const
        {
            // The existing audit session model has audit user ID zero,
            // as exposed by getaudit_addr; real/effective credentials differ.
            return { 0U, effective_uid, effective_gid, uid, gid, pid,
                audit_session_id, audit_identity_version };
        }
        darwin::memorystatus::ProcessState memory_status { };
        std::int32_t memory_limit_mb { -1 };
        std::uint64_t resource_coalition { };
        std::uint32_t dirty_tracking_flags { };
        bool dirty_self { };
        bool dirty_shutdown { };
        [[nodiscard]] const darwin::memorystatus::MemoryLimit& current_memory_limit() const
        {
            const bool active = (dirty_tracking_flags & darwin::proc_info::dirty_track)
                ? dirty_self || dirty_shutdown
                : memory_status.priority >= darwin::memorystatus::foreground_priority;
            return active ? memory_status.limits.active : memory_status.limits.inactive;
        }
        std::uint32_t dyld_all_image_info_address { };
        std::uint32_t dyld_all_image_info_size { };
        KeyboardWireProfile keyboard_wire_profile {
            KeyboardWireProfile::Unavailable
        };
        std::uint32_t task_user_stop_count { };
        std::uint32_t task_legacy_stop_count { };
        std::uint32_t task_resume_port { };
        std::shared_ptr<TaskSyscallCounters> syscall_counters;
        std::shared_ptr<TaskVmEvents> vm_events;
        // P_INVFORK/P_LINVFORK survives a failed exec attempt.
        bool in_vfork { };
        bool has_executed { };
        bool credentials_changed { };
        bool ptrace_attach_denied { };
        std::shared_ptr<ProcessExecutionPolicy> execution_policy {
            std::make_shared<ProcessExecutionPolicy>()
        };
        Arm64PidRusage arm64_pid_rusage;
    };
    struct ProcessKeventState {
        std::uint64_t exec_generation { };
        std::uint64_t exit_generation { };
        std::uint64_t fork_generation { };
        std::uint32_t wait_status { };
    };
    struct IOKitNotification {
        std::uint32_t owner_pid { };
        std::uint32_t notification_port { };
        std::string type;
        std::vector<std::byte> matching;
    };
    struct IOKitIterator {
        enum class Kind { Collection, MatchingNotification };
        std::deque<std::uint32_t> pending;
        Kind kind { Kind::Collection };

        [[nodiscard]] std::string_view class_name() const
        {
            return kind == Kind::MatchingNotification
                       ? "IOServiceUserNotification"
                       : "OSCollectionIterator";
        }
    };
    struct IOKitRegistryProperty {
        enum class Kind {
            String,
            Data,
            Boolean,
            Number,
            Array,
            Dictionary,
        };

        Kind kind { Kind::Data };
        std::vector<std::byte> value;
        std::vector<IOKitRegistryProperty> array_value;
        std::map<std::string, IOKitRegistryProperty> dictionary_value;

        IOKitRegistryProperty() = default;
        IOKitRegistryProperty(
            Kind property_kind, std::vector<std::byte> property_value)
            : kind(property_kind)
            , value(std::move(property_value))
        {
        }
    };
    enum class IOKitUserClientKind {
        None,
        Generic,
        SerialMultiplexer,
        Display,
        CoreSurface,
        Mbx,
        GraphicsAccelerator,
        CameraSensor,
        CameraAccelerator,
        JpegAccelerator,
        Audio,
        MobileFileIntegrity,
        AppleKeyStore,
        AppleEffaceableStorage,
        MultitouchHid,
        AmbientLightHid,
        HidEventService,
        PowerRoot,
        Baseband,
        NetworkStack,
        AesAccelerator,
        IpAppender,
    };
    struct IOKitService {
        std::string class_name;
        std::vector<std::string> conforms_to;
        std::map<std::string, IOKitRegistryProperty> properties;
        std::string registry_path;
        std::uint32_t parent_object { };
        IOKitUserClientKind user_client_kind {
            IOKitUserClientKind::None
        };

        IOKitService() = default;
        IOKitService(std::string service_class,
            std::vector<std::string> service_conformance,
            std::map<std::string, IOKitRegistryProperty>
                registry_properties = { },
            std::string service_registry_path = { },
            std::uint32_t service_parent_object = 0,
            IOKitUserClientKind service_user_client_kind =
                IOKitUserClientKind::None)
            : class_name(std::move(service_class))
            , conforms_to(std::move(service_conformance))
            , properties(std::move(registry_properties))
            , registry_path(std::move(service_registry_path))
            , parent_object(service_parent_object)
            , user_client_kind(service_user_client_kind)
        {
        }
    };
    struct IOKitConnection {
        std::uint32_t service_port { };
        std::uint32_t owner_pid { };
        std::uint32_t type { };
        std::string baseband_client_label { };
    };
    struct IOKitMbxConnectionState {
        struct Resource {
            std::uint32_t address { };
            std::uint32_t mapped_size { };
            std::uint32_t exposed_size { };
            std::uint32_t resource_type { };
            std::uint32_t alignment { };
        };
        struct CommandQueue {
            std::uint32_t control_address { };
            std::uint32_t buffer_address { };
            std::uint32_t mapped_size { };
            std::uint32_t buffer_size { };
        };

        std::uint32_t next_resource_handle { 1 };
        std::map<std::uint32_t, Resource> resources;
        std::optional<CommandQueue> command_queue;
    };
    struct IOKitGraphicsConnectionState {
        struct MemoryMapping {
            std::uint32_t address { };
            std::uint32_t mapped_size { };
            std::uint32_t exposed_size { };
        };

        struct Arm64SurfaceResource {
            std::uint64_t base { };
            std::uint64_t size { };
            std::shared_ptr<SurfaceTransportLease> surface;
        };

        struct Arm64MemoryMapping {
            std::uint64_t address { };
            std::vector<std::shared_ptr<GuestPageBacking>> pages;
        };

        std::map<std::uint32_t, MemoryMapping> memory_mappings;
        std::uint64_t arm64_device_arena { };
        std::map<std::uint32_t, Arm64MemoryMapping> arm64_memory_mappings;
        std::uint32_t next_arm64_resource_id { 1 };
        std::map<std::uint32_t, Arm64SurfaceResource> arm64_surfaces;
        bool shared_created { };
        bool context_created { };
        // Connection object named by IOConnectAddClient.  The SGX shared
        // connection and its context connection use separate user-client ports,
        // while selector 4 resolves the context's shared mapping through this
        // task-local relationship.
        std::uint32_t shared_connection_object { };
        // Opaque four-byte result returned by the firmware's shared-resource
        // method. It identifies the connection-local namespace; it is not a
        // host pointer and is never dereferenced by the emulator.
        std::uint32_t shared_resource_token { };
    };
    struct IOKitHidConnectionState {
        struct MemoryMapping {
            std::uint32_t address { };
            std::uint32_t mapped_size { };
            std::uint32_t exposed_size { };
        };

        std::uint32_t notification_port { };
        std::uint32_t notification_type { };
        std::uint32_t registration_reference { };
        std::map<std::uint32_t, MemoryMapping> memory_mappings;
        bool started { };
    };
    struct Arm64HidConnection {
        // The subscriber can forward input to another IODataQueue. A port
        // object and receive sequence identify its wake without holding a
        // right.
        struct ForwardedWake {
            std::uint32_t port;
            std::uint32_t sequence;
            bool observed { };
        };
        std::uint64_t queue { };
        std::uint32_t notification_port { };
        bool started { };
        std::optional<ForwardedWake> forwarded_wake;
    };
    struct IOKitInterestNotification {
        std::uint32_t owner_pid { };
        std::uint32_t wake_port { };
        std::string type;
        std::vector<std::uint64_t> reference;
        std::uint32_t service_object { };
        bool holds_wake_port { };
        bool wide_notification { false };
    };
    struct IOKitDisplayVSync {
        std::uint32_t owner_pid { };
        std::uint32_t notification_port { };
        std::uint32_t notification_type { };
        std::uint64_t registration_reference { };
        std::uint64_t registration_generation { };
        std::array<std::uint64_t, 8> async_reference { };
        bool wide_notification { };
        // Host-only observation of the guest thread that most recently entered
        // the real framebuffer notification callback. It is used only to choose
        // a bounded scheduler lease; it is not exposed to the guest and does
        // not affect VSync messages, deadlines, or callback semantics.
        std::optional<std::uint32_t> last_callback_processor;
        std::uint32_t callback_thread_object { };
        std::uint64_t callback_image_epoch { };
        mutable std::uint64_t callback_verified_thread_gen { }, callback_verified_proc_gen { };
        std::chrono::steady_clock::time_point callback_started { };
        // The receive can complete synchronously inside mach_msg while its
        // Guest thread is already running, bypassing the host polling wake
        // path. Retain that exact processor and notification sequence until
        // NotifyFunc consumes it so the scheduler can continue the real
        // callback dependency chain.
        std::optional<std::uint32_t> last_receiver_processor;
        // A runnable receive continuation can outlive one pulse. Validate the
        // real thread object before reusing its slot for a later notification.
        std::uint32_t last_receiver_thread_object { };
        // Pending notification age selects the dependency across clients.
        // Dispatch policy bounds preference; queued work retains its owner
        // until receive/callback consumption, rather than losing it to a timer.
        std::chrono::steady_clock::time_point notification_queued_at { };
        // Carry the physical edge and original enqueue time through copyout.
        // A newer notification may arrive before the previous callback begins.
        struct Pulse {
            std::uint64_t edge {};
            std::chrono::steady_clock::time_point queued {};
            std::chrono::steady_clock::time_point refreshed {};
            bool operator==(const Pulse&) const = default;
        };
        Pulse notification_pulse, receiver_pulse, callback_pulse;
        std::uint64_t receiver_sequence { };
        // Host-only completion watermark for queued VSync notifications. The
        // sequence advances only when a real Mach message is enqueued, and this
        // watermark catches up when firmware enters NotifyFunc. Their
        // difference identifies an actual callback handoff that still needs
        // Guest CPU time; it is never exposed in the notification payload.
        std::uint64_t callback_sequence { };
        // SwapEnd retires the callback work begun at NotifyFunc. Keeping this
        // separate from callback_sequence lets the host scheduler follow the
        // real callback processor through frame assembly without extending the
        // queued Mach-message lifetime or changing any Guest-visible
        // notification state.
        std::uint64_t swap_sequence { };
        std::optional<std::uint64_t> next_deadline;
        std::uint64_t sequence { };
        std::uint64_t method_call_count { };
        bool enabled { };
    };
    struct IOKitDisplayConnectionState {
        std::uint32_t requested_power_state { };
        std::uint32_t pending_swap_token { };
        std::uint32_t signaled_swap_layers { };
    };
    struct IOKitAudioConnectionState {
        struct MemoryMapping {
            std::uint32_t address { };
            std::uint32_t mapped_size { };
            std::uint32_t exposed_size { };
        };
        struct StreamState {
            std::vector<std::byte> current_format;
            // Some HALs select a source without setting stream activity.
            std::optional<bool> active;
        };

        std::uint32_t notification_port { };
        std::uint32_t notification_type { };
        std::uint32_t registration_reference { };
        std::map<std::uint32_t, MemoryMapping> memory_mappings;
        std::map<std::uint32_t, StreamState> streams;
        std::map<std::uint32_t, std::uint32_t> control_values;
        std::vector<std::byte> nominal_sample_rate;
        std::optional<bool> microphone_selected;
        bool running { };
    };
    struct IOKitCameraAcceleratorConnectionState {
        std::uint32_t notification_port { };
        std::uint32_t notification_type { };
        std::uint32_t registration_reference { };
        std::uint64_t capture_sequence { };
        std::optional<std::uint64_t> next_capture_deadline;
        std::optional<std::uint64_t> warmup_deadline;
        std::shared_ptr<class CameraStreamLease> stream { };
        std::shared_ptr<kernel_iokit::camera::IspClient> isp;
        std::shared_ptr<kernel_iokit::camera::H3Client> h3;
    };
    struct IOKitCameraCaptureRequest {
        std::uint32_t connection_object { };
        std::uint32_t callback { };
        std::uint32_t refcon { };
        std::uint32_t pixel_buffer { };
        std::uint32_t surface_id { };
        std::uint32_t capture_options { };
        std::uint64_t sequence { };
        std::uint64_t deadline { };
    };
    struct PendingGraphicsSystemEvent {
        std::uint32_t system_event_type { };
        std::uint64_t input_sequence { };
        MachMessage::GraphicsInputKind input_kind {
            MachMessage::GraphicsInputKind::None
        };
    };
    struct PendingBootstrapServiceRequest {
        enum class Kind {
            Lookup,
            CheckIn,
        };
        Kind kind { Kind::Lookup };
        std::string service_name;
        std::uint32_t requester_process_id { };
        std::uint64_t origin_touch_sequence { };
        bool application_launch_candidate { };
        std::uint32_t requester_thread_object { };
    };
    struct PendingApplicationEventLaunch {
        std::uint32_t springboard_process_id { };
        std::uint64_t origin_touch_sequence { };
    };
    enum class ApplicationSuspensionReason {
        None,
        Home,
        Lock,
    };
    enum class ApplicationLaunchOrigin {
        Spawn,
        EventServiceLookup,
        ForegroundLifecycle,
    };
    enum class ApplicationLaunchPhase {
        Launching,
        Active,
        Suspended,
        InterruptedHome,
        HeldLock,
    };
    struct ApplicationLaunchAttempt {
        std::uint64_t token { };
        std::uint64_t origin_touch_sequence { };
        ApplicationLaunchOrigin origin { ApplicationLaunchOrigin::Spawn };
        ApplicationLaunchPhase phase { ApplicationLaunchPhase::Launching };
        // A foreground App can ask SpringBoard to open another App without an
        // icon touch. Track that foreground ownership change independently
        // of the firmware's animation decisions.
        bool foreground_handoff { };
    };
    struct ForegroundTransitionProcess {
        std::uint32_t process_id { };
        std::uint64_t incarnation { };

        bool operator==(const ForegroundTransitionProcess&) const = default;
    };
    struct ForegroundTransitionTimestamp {
        std::uint64_t device_monotonic_time { };
        std::uint64_t host_steady_nanoseconds { };
    };
    enum class ForegroundTransitionMilestone {
        Spawned,
        EventPortReady,
        Lifecycle,
        SceneCommitted,
        VsyncDisabled,
        VsyncEnabled,
        DestinationFirstFrame,
    };
    enum class ForegroundTransitionTerminalState {
        Pending,
        Stable,
        Cancelled,
        Superseded,
    };
    struct ForegroundTransitionSnapshot {
        std::uint64_t generation { };
        std::uint64_t launch_token { };
        std::uint64_t input_sequence { };
        std::optional<ForegroundTransitionProcess> source;
        std::optional<ForegroundTransitionProcess> destination;
        std::optional<ForegroundTransitionTimestamp> input_completed;
        std::optional<ForegroundTransitionTimestamp> spawned;
        std::optional<ForegroundTransitionTimestamp> event_port_ready;
        std::optional<ForegroundTransitionTimestamp> lifecycle;
        std::optional<ForegroundTransitionTimestamp> scene_committed;
        std::optional<ForegroundTransitionTimestamp> vsync_disabled;
        std::optional<ForegroundTransitionTimestamp> vsync_enabled;
        std::optional<ForegroundTransitionTimestamp> destination_first_frame;
        std::uint64_t destination_first_frame_sequence { };
        std::optional<ForegroundTransitionTimestamp> first_content_change;
        std::optional<ForegroundTransitionTimestamp> last_content_change;
        std::uint64_t first_content_revision { };
        std::uint64_t last_content_revision { };
        ForegroundTransitionTerminalState terminal_state {
            ForegroundTransitionTerminalState::Pending
        };
        std::optional<ForegroundTransitionTimestamp> terminal;
    };
    struct ApplicationLaunchBarrier {
        ApplicationSuspensionReason reason {
            ApplicationSuspensionReason::None
        };
        std::uint64_t input_sequence { };
        // A Lock transaction owns the exact resident scene that was foreground
        // when the barrier was raised. Unlike the general suspension slot, this
        // identity survives asynchronous UIKit lifecycle notifications until
        // the matching unlock transaction consumes it.
        std::optional<std::uint32_t> retained_process_id;
    };
    struct HeldApplicationLaunch {
        std::uint64_t origin_touch_sequence { };
        std::uint64_t lock_input_sequence { };
        std::uint32_t process_id { };
        std::uint64_t launch_token { };
        std::uint64_t unlock_up_sequence { };
    };
    struct ApplicationTouchTransform {
        float presentation_offset_x { };
        float presentation_offset_y { };
        float screen_origin_y { };

        bool operator==(const ApplicationTouchTransform&) const = default;
    };
    struct PendingApplicationSceneTransform {
        std::uint32_t process_id { };
        ApplicationTouchTransform transform;
    };
    struct ActiveApplicationScene {
        std::uint32_t process_id { };
        std::uint32_t event_object { };
        std::optional<ApplicationTouchTransform> touch_transform;
    };
    enum class SpringBoardAlertPresentation {
        Pending,
        LockScreen,
        ApplicationOverlay,
    };
    struct SpringBoardAlertLayer {
        SpringBoardAlertPresentation presentation {
            SpringBoardAlertPresentation::Pending
        };
        std::uint64_t sequence { };
    };
    using MachSemaphore = SemaphoreState;
    struct MachTimer {
        std::uint32_t owner_pid { };
        std::optional<std::uint64_t> deadline;
    };
    struct ProcessIntervalTimer {
        std::optional<std::uint64_t> deadline;
        std::uint64_t interval { };
    };
    struct MachMemoryObject {
        std::vector<std::shared_ptr<GuestPageBacking>> pages;
        std::shared_ptr<VmPurgableObject> purgable { };
    };
    struct MachMemoryEntry {
        std::shared_ptr<MachMemoryObject> object;
        std::size_t first_page { };
        std::uint64_t size { };
        std::uint32_t protection { };
        bool purgable { };
    };
    struct TaskTraceMemory {
        std::uint32_t memory_object { };
        std::uint64_t buffer_size { };
        std::uint64_t mailbox_size { };
    };
    struct TaskExceptionAction {
        std::uint32_t port_object { };
        std::uint32_t behavior { };
        std::uint32_t flavor { };

        bool operator==(const TaskExceptionAction&) const = default;
    };
    static constexpr std::size_t task_exception_type_count = 14;
    using TaskExceptionActions =
        std::array<TaskExceptionAction, task_exception_type_count>;
    struct MachNotificationRequest {
        std::uint32_t notify_object { };
        std::uint32_t sync { };
    };
    // Dead-name and send-possible requests share one ipc_entry notification
    // slot, so replacement, rename and right teardown use the same lifecycle.
    struct MachDeadNameNotificationRequest {
        std::uint32_t target_object { };
        std::uint32_t notify_object { };
        std::uint32_t sync { };
        bool send_possible { };
        bool armed { };
    };
    // The caller must hold mach_mutex. This allocates a global ipc_port object
    // identifier, never a task-local Mach name. The stride keeps synthetic
    // object identifiers distinct from the fixed early-boot objects while
    // task-local names remain exclusively owned by MachNamespaceTable.
    static constexpr std::uint32_t first_synthetic_mach_object = 0x10000U;
    static constexpr std::uint32_t synthetic_mach_object_stride = 0x100U;
    [[nodiscard]] std::uint32_t allocate_mach_object()
    {
        const auto object = next_mach_object;
        next_mach_object += synthetic_mach_object_stride;
        return object;
    }

    std::uint32_t desired_vnodes { 65'536 };
    std::atomic<std::uint32_t> memorystatus_early_boot_level { };
    std::atomic<std::int32_t> security_level { };
    std::string hostname { "localhost" };
    std::array<std::uint32_t, 2> task_for_pid_groups { };
    mutable std::mutex network_mutex;
    std::uint32_t network_statistics_collection { 1 };
    // N51 configures CGA quiet mode. This setting is separate from SEND's
    // active state, which requires CGA setup in the IPv6 protocol backend.
    std::uint32_t ipv6_send_configured_mode { 1 };
    // Policy refresh is the only producer of *new* results for attached
    // NECP knotes. Initial clients are visible only at attach/touch. Keep
    // select/poll on the general descriptor epoch for their different
    // treatment of initial results and drains.
    struct NetworkPolicyClients : darwin::necp::Clients {
        std::shared_ptr<IoObjectGeneration> events;
        const std::uint32_t object { allocate_io_object_id() };
        std::atomic_uint64_t revision { 1 };
        bool refresh(const Evaluator& evaluate)
        {
            if (!Clients::refresh(evaluate))
                return false;
            revision.fetch_add(1, std::memory_order_release);
            if (events)
                events->note_enqueue(object);
            return true;
        }
    };
    std::shared_ptr<NetworkPolicyClients> network_policy_clients {
        std::make_shared<NetworkPolicyClients>()
    };
    std::map<std::string, NetworkInterface> network_interfaces {
        { "lo0", { darwin::network::interface_flag_loopback |
                         darwin::network::interface_flag_running,
                     1, darwin::network::interface_family_loopback, 0,
                     darwin::network::default_loopback_mtu,
                     darwin::network::interface_type_loopback, 0, { }, 0 } },
        { "en0", { darwin::network::interface_flag_broadcast |
                         darwin::network::interface_flag_simplex |
                         darwin::network::interface_flag_multicast,
                     2, darwin::network::interface_family_ethernet, 0,
                     darwin::network::default_ethernet_mtu,
                     darwin::network::interface_type_ethernet,
                     darwin::network::media_type_ieee80211,
                     virtual_network::interface_mac_address, 6 } },
    };
    // ARM64 wireless requests and their published events share socket_mutex.
    std::optional<std::uint64_t> arm64_wifi_scan_deadline;
    std::shared_ptr<Arm64WifiScanResults> arm64_wifi_scan_results;
    std::optional<std::uint64_t> arm64_wifi_association_deadline;
    std::uint32_t next_kernel_event_identifier { 1 };
    std::deque<KernelEvent> kernel_events; // ARM64 subscriptions use event IDs.
    // One listener per open description, shared by dup/fork. Both the
    // listener lists and the receive queues are protected by socket_mutex.
    std::vector<std::weak_ptr<SystemEventSocket>> system_event_listeners;
    std::vector<std::weak_ptr<darwin::network::apple80211_driver::EventStream>>
        wifi_event_listeners;
    darwin::route::Table route_table;
    mutable std::mutex route_socket_mutex;
    std::uint32_t next_route_message_identifier { 1 };
    std::uint64_t next_route_socket_identifier { 1 };
    std::deque<RouteSocketMessage> route_socket_messages;
    [[nodiscard]] std::vector<MountEntry> mount_snapshot() const
    {
        const std::shared_lock lock { filesystem_mutex };
        return mounts;
    }
    std::vector<MountEntry> mounts { { "hfs", "/", "/dev/disk0s1",
        0x00005001U } };
    std::vector<std::byte> nvram_serialized;
    std::uint32_t next_mach_object { first_synthetic_mach_object };
    std::uint32_t default_processor_set_name_object { };
    std::uint32_t default_processor_set_control_object { };
    // Keep the registry alive until the last ipc_space has retired its
    // one-shot name wake. All changes are serialized under mach_mutex.
    xnu::ipc::ReceiveQueueGeneration mach_queue_generation;
    xnu::ipc::IndexedMachNamespaceTable mach_namespaces;
    // Under mach_mutex. Colliding PIDs only rebuild an extra wait list.
    // A queue enqueue epoch misses ticket cancellation and MAKE_SEND_ONCE.
    struct MachWaitChanges {
        std::array<std::uint64_t, 256> tasks {};
        std::uint64_t membership {};
        // Only a published, pending display owner can have a cached FIFO
        // observation. The masks are writer-only under mach_mutex. Hash
        // collisions invalidate an extra snapshot, never suppress a wake.
        std::uint64_t display_owners {}, display_ports {};
        std::atomic_uint64_t display_ipc { 1 };
        static constexpr std::uint64_t port_bit(std::uint32_t object)
        {
            return std::uint64_t { 1 } << ((object ^ (object >> 8U)) & 63U);
        }
        void change_receiver(std::uint32_t pid)
        {
            if (display_owners & display_owner_bit(pid))
                display_ipc.fetch_add(1, std::memory_order_release);
        }
        void change_port(std::uint32_t object)
        {
            if (display_ports && (!object || (display_ports & port_bit(object))))
                display_ipc.fetch_add(1, std::memory_order_release);
        }
        std::uint64_t& task(std::uint32_t pid) { return tasks[pid % tasks.size()]; }
    } mach_wait_changes;
    struct MachWaitProviderCache {
        struct Object {
            explicit Object(std::uint32_t object) : id(object) {}
            std::uint32_t id;
            bool truncated {};
            std::uint64_t revision {};
            boost::container::small_vector<std::uint32_t, 1> holders;
        };
        std::uint32_t sender {};
        std::uint64_t task_generation {}, membership {}, names {};
        std::optional<std::uint64_t> earliest_wait_deadline;
        boost::container::small_vector<Object, 4> objects;
        bool truncated {};
        bool valid {};
        // A pure receive pass can reuse the ordered holder list without
        // probing the sender map for blocked sends and queued assertions.
        bool receives_only {};
        std::uint64_t outgoing {};
    };
    // Global ipc_port objects. Per-task names and rights live exclusively in
    // MachNamespaceTable and resolve to keys in this table.
    struct MachPortObjects : xnu::ipc::PortObjectTable {
        MachWaitChanges& changes;
        // Only the first token can add a candidate. Recheck surviving
        // candidates live on release, destruction and receive-right loss.
        void make_send_once(std::uint32_t object)
        {
            const auto* port = PortObjectTable::make_send_once(object);
            if (port && port->send_once_rights == 1U)
                ++changes.task(port->receive_owner);
        }
        [[nodiscard]] bool set_receive_owner(std::uint32_t object, std::uint32_t owner)
        {
            ++changes.task(owner);
            return PortObjectTable::set_receive_owner(object, owner);
        }
    } mach_port_objects { {}, mach_wait_changes };
    // XNU exposes an opaque context value on receive rights. The value
    // follows the ipc_port object when its receive right moves between tasks.
    std::unordered_map<std::uint32_t, std::uint64_t> mach_port_contexts;
    // Audit sessions expose stable kernel-owned receive objects. Processes
    // hold ordinary Send names and can use those capabilities to join.
    std::map<std::uint32_t, std::uint32_t> audit_session_port_objects;
    // XNU's mach_ports_register stash is inherited by forked tasks and exposed
    // as fresh Send rights by mach_ports_lookup. These are kernel-held object
    // references, not task-local names.
    std::map<std::uint32_t, std::array<std::uint32_t, 3>> mach_registered_ports;
    // Send rights captured by queued messages count as extant for no-senders
    // even though they no longer need a sender-local ipc_entry.
    std::unordered_map<std::uint32_t, std::uint32_t> mach_inflight_send_rights;
    // Kernel-owned task metadata (for example task special ports) retains a
    // Send-like reference independently of every guest ipc_space. Keep that
    // reference visible to no-senders and transient-object reclaimers.
    std::unordered_map<std::uint32_t, std::uint32_t> mach_kernel_send_rights;
    // Port teardown can discard a queued right that points back to the same
    // object. Keep removal idempotent while that recursive ipc_right path is
    // unwinding; otherwise the queue sidecar is visited after its owner has
    // already been moved out and freed.
    std::set<std::uint32_t> mach_ports_being_removed;
    struct MachPortSetLink {
        std::uint32_t set_object { };
        std::uint64_t wait_queue_sequence { };
    };
    // Synthetic object IDs advance by 0x100. Fold those bits into the
    // power-of-two table index. No set iterator escapes a locked operation.
    struct MachObjectHash {
        std::size_t operator()(std::uint32_t object) const noexcept
        {
            return object ^ (object >> 8U);
        }
    };
    template<class T>
    using MachObjectMap = tsl::robin_map<std::uint32_t, T, MachObjectHash>;
    MachObjectMap<std::vector<std::uint32_t>> mach_port_sets;
    // XNU links a port's wait queue to every containing port-set wait
    // queue. The links share FIFO order with direct receive waiters, so the
    // reverse topology and its insertion sequence are semantic state rather
    // than a derived lookup cache.
    MachObjectMap<std::vector<MachPortSetLink>> mach_port_set_links_by_member;
    // XNU keeps a prepost queue for each port set. A member is linked
    // while its message queue is non-empty and is moved to the tail after a
    // receive, so a busy timer port cannot starve an input port in the same
    // set. Keep this ready-member order separate from the membership order
    // returned by mach_port_get_set_status.
    using MachPreposts = boost::container::small_vector<std::uint32_t, 2>;
    MachObjectMap<MachPreposts> mach_port_set_preposts;
    void rotate_mach_prepost_locked(std::uint32_t set, MachPreposts& posts, MachPreposts::iterator member)
    {
        // Selection rotates even if MACH_RCV_LARGE leaves the head queued.
        if (posts.size() > 1U) {
            std::rotate(member, member + 1, posts.end());
            mach_queue_generation.note_enqueue(set);
        }
    }
    std::uint64_t next_mach_wait_queue_sequence { 1 };

    [[nodiscard]] std::uint64_t allocate_mach_wait_queue_sequence_locked()
    {
        auto sequence = next_mach_wait_queue_sequence++;
        if (sequence == 0U) {
            sequence = 1U;
            next_mach_wait_queue_sequence = 2U;
        }
        return sequence;
    }

    [[nodiscard]] bool create_mach_port_set_locked(std::uint32_t set_object)
    {
        ++mach_wait_changes.membership;
        return mach_port_sets.try_emplace(set_object).second;
    }

    // Receive selection advances the set even when MACH_RCV_LARGE leaves
    // the message queued. Readiness peeks must only inspect the preposts.
    template<class Eligible>
    [[nodiscard]] std::optional<std::uint32_t> select_mach_port_set_member_locked(
        std::uint32_t set_object, Eligible eligible)
    {
        const auto set = mach_port_set_preposts.find(set_object);
        if (set == mach_port_set_preposts.end())
            return std::nullopt;
        auto& posts = set.value();
        const auto member = std::find_if(posts.begin(), posts.end(), eligible);
        if (member == posts.end())
            return std::nullopt;
        const auto selected = *member;
        rotate_mach_prepost_locked(set_object, posts, member);
        return selected;
    }

    [[nodiscard]] bool insert_mach_port_set_member_locked(
        std::uint32_t set_object, std::uint32_t member_object)
    {
        const auto set = mach_port_sets.find(set_object);
        if (set == mach_port_sets.end() ||
            std::find(set->second.begin(), set->second.end(), member_object) !=
                set->second.end()) {
            return false;
        }
        ++mach_wait_changes.membership;
        set.value().push_back(member_object);
        mach_port_set_links_by_member[member_object].push_back(MachPortSetLink {
            set_object, allocate_mach_wait_queue_sequence_locked() });
        if (const auto queue = mach_queues.find(member_object);
            queue != mach_queues.end() && !queue->second.empty()) {
            mach_port_set_preposts[set_object].push_back(member_object);
        }
        note_mach_queue_topology_change_locked(member_object);
        note_mach_queue_topology_change_locked(set_object);
        handoff_queued_mach_messages_locked(member_object);
        return true;
    }

    [[nodiscard]] bool extract_mach_port_set_member_locked(
        std::uint32_t set_object, std::uint32_t member_object)
    {
        const auto set = mach_port_sets.find(set_object);
        if (set == mach_port_sets.end())
            return false;
        const auto member =
            std::find(set->second.begin(), set->second.end(), member_object);
        if (member == set->second.end())
            return false;
        ++mach_wait_changes.membership;
        set.value().erase(member);
        if (const auto links =
                mach_port_set_links_by_member.find(member_object);
            links != mach_port_set_links_by_member.end()) {
            std::erase_if(links.value(), [set_object](const auto& link) {
                return link.set_object == set_object;
            });
            if (links->second.empty())
                mach_port_set_links_by_member.erase(links);
        }
        remove_mach_prepost_locked(set_object, member_object);
        note_mach_queue_topology_change_locked(member_object);
        note_mach_queue_topology_change_locked(set_object);
        return true;
    }

    [[nodiscard]] bool remove_mach_port_set_member_from_all_locked(
        std::uint32_t member_object)
    {
        const auto links = mach_port_set_links_by_member.find(member_object);
        if (links == mach_port_set_links_by_member.end())
            return false;
        ++mach_wait_changes.membership;
        note_mach_queue_topology_change_locked(member_object);
        for (const auto& link : links->second) {
            note_mach_queue_topology_change_locked(link.set_object);
            if (const auto set = mach_port_sets.find(link.set_object);
                set != mach_port_sets.end()) {
                std::erase(set.value(), member_object);
            }
            remove_mach_prepost_locked(link.set_object, member_object);
        }
        mach_port_set_links_by_member.erase(links);
        return true;
    }

    [[nodiscard]] bool erase_mach_port_set_locked(std::uint32_t set_object)
    {
        const auto set = mach_port_sets.find(set_object);
        if (set == mach_port_sets.end())
            return false;
        ++mach_wait_changes.membership;
        for (const auto member_object : set->second) {
            note_mach_queue_topology_change_locked(member_object);
            if (const auto links =
                    mach_port_set_links_by_member.find(member_object);
                links != mach_port_set_links_by_member.end()) {
                std::erase_if(links.value(), [set_object](const auto& link) {
                    return link.set_object == set_object;
                });
                if (links->second.empty())
                    mach_port_set_links_by_member.erase(links);
            }
        }
        mach_port_set_preposts.erase(set_object);
        mach_port_sets.erase(set);
        note_mach_queue_topology_change_locked(set_object);
        return true;
    }
    // These maps are keyed by global IPC object identifiers, never by a
    // caller's task-local Mach name. Keep task identity separate from generic
    // receive ownership so pid_for_task cannot mistake a service for a task.
    std::map<std::uint32_t, std::uint32_t> task_port_pids;
    // Published by each ARM64 kernel for the lifetime of its guest map.
    std::map<std::uint32_t, AddressSpace64*> arm64_task_address_spaces;
    boost::container::flat_map<std::uint32_t, std::uint32_t> task_resume_port_pids;
    std::function<void(std::uint32_t, bool)> task_runnable_handler;
    std::function<void(std::uint32_t)> task_wait_handler;
    void note_task_wait_locked(std::uint32_t task)
    {
        if (task_wait_handler)
            task_wait_handler(task);
    }
    // XNU exposes itk_nself as a distinct, read-only task-name capability.
    // Keeping it separate prevents task_name_for_pid from accidentally
    // granting task-control MIG operations through an identity-only port.
    std::map<std::uint32_t, std::uint32_t> task_name_port_pids;
    // Global thread-port objects indexed by task PID and that task's logical
    // thread slot. Task-local names are produced only when a caller receives
    // task_threads(), preserving ipc_space separation.
    MachThreadObjectRegistry task_thread_port_objects;
    using MachSendWaiters = MachSendWaitQueue<MachMessage>;
    struct MachDependencies : QueuedMachDependencies<MachSendWaiters> {
        MachWaitChanges& changes;
        // New sends invalidate the receive-only shortcut, without forcing
        // an unrelated rescan of every member of the client's port sets.
        std::array<std::uint64_t, 256> outgoing_changes {};
        std::uint64_t& outgoing(std::uint32_t pid) { return outgoing_changes[pid % outgoing_changes.size()]; }
        void track_send_wait(const MachSendWaiters::Handle& ticket, const auto& virtual_clock)
        {
            ++outgoing(ticket->task);
            QueuedMachDependencies::track_send_wait(ticket, virtual_clock);
        }
        void track(std::uint32_t sender, std::uint32_t destination, std::uint32_t reply,
            const std::shared_ptr<xnu::ipc::TaskImportance>& sender_task,
            const std::shared_ptr<xnu::ipc::ImportancePort>& reply_port,
            const std::shared_ptr<xnu::ipc::ImportanceAssertion>& importance)
        {
            ++outgoing(sender);
            QueuedMachDependencies::track(sender, destination, reply, sender_task, reply_port, importance);
        }
        template<class Live>
        void track_wait(std::uint32_t sender, std::uint64_t sequence,
            std::size_t threshold, Live&& live)
        {
            ++changes.task(sender);
            QueuedMachDependencies::track_wait(sender, sequence, threshold, std::forward<Live>(live));
        }
        void erase_sender(std::uint32_t sender)
        {
            ++changes.task(sender);
            QueuedMachDependencies::erase_sender(sender);
        }
    } queued_mach_dependencies { {}, mach_wait_changes };
    // A server may dequeue a foreground request long before its worker
    // replies. Keep a short dispatch hint under mach_mutex across that gap.
    struct ForegroundIpcBoostEntry {
        std::uint32_t pid { };
        std::chrono::steady_clock::time_point deadline;
        // Separate bounds prevent a shorter chain from inheriting a longer
        // lifetime when a server reuses a reply port.
        std::chrono::steady_clock::time_point propagate_until;
        std::chrono::steady_clock::time_point relay_until;
        std::uint32_t reply_object {};
    };
    std::vector<ForegroundIpcBoostEntry> foreground_ipc_boosts;
    std::atomic<bool> foreground_ipc_boosts_active { false };
    std::size_t recent_foreground_boost {};
    // Erasure and lease extension can only make this lower bound earlier.
    std::chrono::steady_clock::time_point foreground_boost_expiry {
        std::chrono::steady_clock::time_point::max() };

    void prune_foreground_ipc_boosts_locked(std::chrono::steady_clock::time_point now)
    {
        if (now < foreground_boost_expiry)
            return;
        foreground_boost_expiry = std::chrono::steady_clock::time_point::max();
        std::erase_if(foreground_ipc_boosts, [&](const auto& entry) {
            if (entry.deadline <= now)
                return true;
            foreground_boost_expiry = std::min(foreground_boost_expiry, entry.deadline);
            return false;
        });
    }

    void note_foreground_ipc_boost_locked(std::uint32_t sender_pid,
        std::uint32_t target_pid, bool direct,
        std::chrono::steady_clock::time_point now, std::uint32_t reply_object)
    {
        constexpr std::size_t limit = 32;
        constexpr auto lease = std::chrono::milliseconds { 350 };
        auto& boosts = foreground_ipc_boosts;
        ForegroundIpcBoostEntry boost { target_pid, {}, {}, {}, reply_object };
        if (direct) {
            // Bound the entire three-server chain to the original request.
            boost.deadline = boost.propagate_until = boost.relay_until = now + lease;
        } else {
            // A forwarded reply right can belong to a different task. Its
            // object identifies the reply, while the sender supplies the grant.
            for (const auto& source : boosts) {
                if (source.pid != sender_pid || source.propagate_until <= now)
                    continue;
                boost.deadline = std::max(boost.deadline, source.propagate_until);
                boost.propagate_until = std::max(boost.propagate_until, source.relay_until);
            }
            if (boost.deadline <= now)
                return;
        }
        prune_foreground_ipc_boosts_locked(now);
        foreground_boost_expiry = std::min(foreground_boost_expiry, boost.deadline);
        // Both enqueue paths can note the same call. A reply or a prune
        // may have compacted the vector, so always verify the full key.
        const auto matches = [&](const auto& entry) {
            return entry.pid == target_pid && entry.reply_object == reply_object;
        };
        const auto found = recent_foreground_boost < boosts.size() && matches(boosts[recent_foreground_boost])
            ? boosts.begin() + static_cast<std::ptrdiff_t>(recent_foreground_boost)
            : std::find_if(boosts.begin(), boosts.end(), matches);
        if (found != boosts.end()) {
            recent_foreground_boost = static_cast<std::size_t>(found - boosts.begin());
            found->deadline = std::max(found->deadline, boost.deadline);
            found->propagate_until = std::max(found->propagate_until, boost.propagate_until);
            found->relay_until = std::max(found->relay_until, boost.relay_until);
        } else if (boosts.size() == limit) {
            const auto earliest = std::min_element(boosts.begin(), boosts.end(),
                [](const auto& a, const auto& b) { return a.deadline < b.deadline; });
            recent_foreground_boost = static_cast<std::size_t>(earliest - boosts.begin());
            *earliest = boost;
        } else {
            try {
                boosts.reserve(limit);
                boosts.push_back(boost);
                recent_foreground_boost = boosts.size() - 1U;
            } catch (const std::bad_alloc&) {
                // The message is already committed. Dispatch hints are optional.
                return;
            }
        }
        foreground_ipc_boosts_active.store(true, std::memory_order_release);
    }

    // A system UI task can send at default QoS before its Darwin role is
    // installed. Seed the same reply-scoped hint on both enqueue paths.
    void note_ui_request_locked(std::uint32_t sender, std::uint32_t destination,
        std::optional<std::uint32_t> reply)
    {
        if (!sender)
            return;
        const auto source = processes.find(sender);
        if (source == processes.end() ||
            (!source->second.executable_path.ends_with("/SpringBoard") &&
                !source->second.executable_path.ends_with("/backboardd")))
            return;
        const auto* port = mach_port_objects.find(destination);
        if (!port || !port->receive_owner || port->receive_owner == sender)
            return;
        if (!reply) {
            // One-way render and extension updates have no reply to retire
            // their hint. Limit these to known graphical clients.
            const auto target = processes.find(port->receive_owner);
            if (target == processes.end() || (!target->second.core_animation_remote_abi &&
                    target->second.executable_path.find(".appex/") == std::string::npos))
                return;
        }
        note_foreground_ipc_boost_locked(sender, port->receive_owner, true,
            std::chrono::steady_clock::now(), reply.value_or(0));
    }

    void erase_foreground_ipc_boost_locked(std::uint32_t pid)
    {
        if (foreground_ipc_boosts.empty())
            return;
        std::erase_if(foreground_ipc_boosts,
            [pid](const auto& entry) { return entry.pid == pid; });
        if (foreground_ipc_boosts.empty())
            foreground_ipc_boosts_active.store(false, std::memory_order_release);
    }

    void collect_foreground_ipc_boosts(std::chrono::steady_clock::time_point now,
        std::vector<std::uint32_t>& out)
    {
        out.clear();
        if (!foreground_ipc_boosts_active.load(std::memory_order_acquire))
            return;
        std::lock_guard lock { mach_mutex };
        prune_foreground_ipc_boosts_locked(now);
        if (foreground_ipc_boosts.empty())
            foreground_ipc_boosts_active.store(false, std::memory_order_release);
        for (const auto& entry : foreground_ipc_boosts)
            if (std::find(out.begin(), out.end(), entry.pid) == out.end())
                out.push_back(entry.pid);
    }

    // launchd's actual temporary-owner binding; the importance model remains
    // authoritative when a port changes owner, enters transit or is rebound.
    std::unordered_map<std::uint32_t, std::uint32_t> mach_importance_watch_tasks;
    std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>>
        task_special_ports;
    std::map<std::uint32_t, std::uint32_t> host_special_ports;
    // XNU stores exception actions on task/thread objects, not in the caller's
    // IPC namespace. Both owners and handler ports use global IPC objects.
    std::map<std::uint32_t, TaskExceptionActions> exception_port_actions;
    // Host exception handlers belong to the kernel host, independent of any
    // task's lifetime or namespace.
    TaskExceptionActions host_exception_actions { };
    MachSendWaiters mach_send_waiters;
    struct MachReceiveWaiters : MachReceiveWaitQueue<MachMessage, PendingMachReceive> {
        MachWaitChanges& changes;
        // Only wait() adds an entry to the FIFO. A miss therefore survives
        // completion, cancellation and removal. Never cache ticket pointers.
        std::array<std::uint32_t, 64> empty_fifos {};
        void wait(std::uint32_t task, const PendingMachReceive& receive, bool wide = false)
        {
            empty_fifos[MachObjectHash {}(*receive.receive_object) % empty_fifos.size()] = 0;
            MachReceiveWaitQueue::wait(task, receive, wide);
            changes.change_receiver(task);
        }
        Ticket* first(std::uint32_t object)
        {
            auto& empty = empty_fifos[MachObjectHash {}(object) % empty_fifos.size()];
            if (object && empty == object)
                return nullptr;
            auto* ticket = MachReceiveWaitQueue::first(object);
            if (!ticket)
                empty = object;
            return ticket;
        }
        void complete(Ticket& ticket, State state)
        {
            ++changes.task(ticket.task);
            changes.change_receiver(ticket.task);
            MachReceiveWaitQueue::complete(ticket, state);
        }
        template<class... Args>
        void retire(std::uint64_t sequence, Args&&... args)
        {
            const auto* ticket = find(sequence);
            if (!ticket)
                return;
            if (ticket->state == State::Waiting)
                ++changes.task(ticket->task);
            changes.change_receiver(ticket->task);
            MachReceiveWaitQueue::retire(sequence, std::forward<Args>(args)...);
        }
        template<class Discard>
        void cancel(std::uint32_t task, std::optional<std::uint32_t> processor, Discard discard)
        {
            ++changes.task(task);
            changes.change_receiver(task);
            MachReceiveWaitQueue::cancel(task, processor, std::move(discard));
        }
    } mach_receive_waiters { {}, mach_wait_changes };
    std::optional<std::size_t> preferred_pending_mach_receiver_locked(
        std::uint32_t task, std::uint32_t object) const;
    [[nodiscard]] MachReceiveWaiters::Ticket* preferred_mach_receive_waiter_locked(
        std::uint32_t destination);
    std::optional<XnuThreadId> handoff_mach_message_locked(std::uint32_t destination, MachMessage& message);
    std::optional<XnuThreadId> assign_mach_message_to_waiter_locked(
        std::uint32_t destination, MachMessage& message);
    void handoff_queued_mach_messages_locked(std::uint32_t destination);
    void cancel_mach_receives_locked(std::uint32_t task,
        std::optional<std::uint32_t> processor = std::nullopt);
    // Most ports are empty after delivery. A deque retains a multi-KiB
    // block per previously used port even when there are no queued messages.
    std::unordered_map<std::uint32_t, std::list<MachMessage>> mach_queues;
    // Only these queues can contain host input messages needing an explicit
    // receiver wake. Consumers may leave stale candidates; the wake boundary
    // rechecks their contents under mach_mutex and prunes empty matches.
    std::set<std::uint32_t> mach_graphics_input_queue_candidates;
    // Timer/deadline topology can change at any Guest kernel entry. Keep this
    // conservative generation separate from descriptor readiness: ordinary
    // syscalls must not invalidate every unrelated blocked kqueue.
    std::atomic_uint64_t kernel_event_generation { 1 };
    // Monotonic mutation stamp for process-local interval/audio device timers
    // and runtime lifecycle changes. Lets the serial JIT scheduler skip the
    // sibling device loop in O(1) when neither shared nor local timers are due.
    std::atomic_uint64_t local_device_timer_generation { 1 };
    // Process-local deadline trees are cached by their owning kernel. The
    // shared half is computed once per conservative generation instead of
    // making every process rescan the same Mach/device timer collections.
    // These cache fields are protected by mach_mutex.
    std::uint64_t shared_timer_deadline_cache_generation { };
    std::optional<std::uint64_t> shared_timer_deadline_cache;
    bool shared_timer_deadline_cache_valid { };
    // Non-Mach readiness producers advance this generation at the mutation
    // boundary. Host socket notifications carry their own producer generation.
    // Host completion publishers retain only this ticket, never the kernel.
    struct IoGenerations {
        std::atomic_uint64_t io { 1 };
        std::atomic_uint64_t file { 1 };
        std::atomic_uint64_t process { 1 };
    };
    std::shared_ptr<IoGenerations> io_generations { std::make_shared<IoGenerations>() };
    // Installed once before the first JIT task starts. Native keeps the
    // original aggregate producer and allocates no reverse index.
    std::shared_ptr<IoObjectGeneration> io_object_generation;
    Fsevents fsevents;

    [[nodiscard]] std::pair<SocketPairEndpoint, SocketPairEndpoint>
    make_socket_pair_endpoints(std::uint32_t pair,
        std::uint32_t type = darwin::socket::stream) const
    {
        auto lifetime = std::make_shared<SocketPairLifetime>(type, nullptr,
            std::shared_ptr<std::atomic_uint64_t> { io_generations, &io_generations->io });
        return { SocketPairEndpoint { pair, 0,
                     std::make_shared<SocketPairOpenDescription>(lifetime, 0) },
            SocketPairEndpoint { pair, 1,
                std::make_shared<SocketPairOpenDescription>(
                    std::move(lifetime), 1) } };
    }

    // The caller holds mach_mutex. Centralizing enqueue makes it impossible for
    // a new message source to publish data without also waking cached empty
    // receives on the next scheduler pass.
    std::optional<XnuThreadId> enqueue_mach_message_locked(
        std::uint32_t destination, MachMessage&& message)
    {
        const auto sender = message.sender_pid;
        const auto reply = message.reply_object;
        const auto receiver = handoff_mach_message_locked(destination, message);
        if (!receiver)
            queue_mach_message_locked(destination, std::move(message));
        else
            note_ui_request_locked(sender, destination, reply);
        return receiver;
    }

    // The caller has excluded direct and port-set waiters under mach_mutex.
    void queue_mach_message_locked(std::uint32_t destination, MachMessage&& message)
    {
        auto& queue = mach_queues[destination];
        const auto was_empty = queue.empty();
        if (message.graphics_input_sequence != 0U &&
            message.graphics_input_kind != MachMessage::GraphicsInputKind::None) {
            // Publish a conservative candidate before the message, so a
            // failed queue allocation cannot leave an unindexed input.
            mach_graphics_input_queue_candidates.insert(destination);
        }
        for (auto older = queue.rbegin();
            older != queue.rend() &&
            older->qos.override_tier < message.qos.override_tier;
            ++older)
            older->qos.override_tier = message.qos.override_tier;
        queue.push_back(std::move(message));
        note_ui_request_locked(queue.back().sender_pid, destination, queue.back().reply_object);
        note_mach_queue_activity_locked(destination, was_empty);
    }

    // A newly exposed head can change the QoS bucket of a busy Mach knote.
    void note_mach_queue_activity_locked(std::uint32_t destination, bool prepost = false)
    {
        const auto links = mach_port_set_links_by_member.find(destination);
        if (prepost && links != mach_port_set_links_by_member.end()) {
            for (const auto& link : links->second) {
                auto& posts = mach_port_set_preposts[link.set_object];
                if (std::find(posts.begin(), posts.end(), destination) == posts.end())
                    posts.push_back(destination);
            }
        }
        mach_wait_changes.change_port(destination);
        mach_queue_generation.note_enqueue(destination);
        if (links != mach_port_set_links_by_member.end()) {
            for (const auto& link : links->second)
                mach_queue_generation.note_enqueue(link.set_object);
        }
    }

    // The caller holds mach_mutex. Deliver armed name notifications when a
    // destination can accept another message.
    void notify_send_possible_locked(std::uint32_t destination);
    void grant_mach_send_slots_locked(std::uint32_t destination, std::size_t slots);
    void cancel_mach_sends_locked(std::uint32_t task, std::optional<std::uint32_t> processor = std::nullopt);
    std::size_t mach_message_count_locked(std::uint32_t object) const
    {
        const auto queue = mach_queues.find(object);
        return (queue == mach_queues.end() ? 0U : queue->second.size()) + mach_send_waiters.reserved(object);
    }

    // A canceled notification may leave a stale entry ahead of the head.
    // Return true only when removing this member exposes another prepost.
    bool remove_mach_prepost_locked(std::uint32_t set, std::uint32_t member)
    {
        const auto it = mach_port_set_preposts.find(set);
        if (it == mach_port_set_preposts.end())
            return false;
        auto& posts = it.value();
        const auto end = std::remove(posts.begin(), posts.end(), member);
        const bool removed = end != posts.end();
        posts.erase(end, posts.end());
        if (!posts.empty())
            return removed;
        mach_port_set_preposts.erase(it);
        return false;
    }

    // Remove empty members from every prepost queue after delivery/discard.
    void note_mach_message_dequeued_locked(std::uint32_t destination)
    {
        auto queue = mach_queues.find(destination);
        if (queue != mach_queues.end() && queue->second.empty()) {
            // Removing the last pulse changes the unread dependency even
            // though an ordinary empty receive needs no enqueue wake.
            mach_wait_changes.change_port(destination);
            mach_queues.erase(queue);
            queue = mach_queues.end();
        }
        if (!mach_send_waiters.empty() || !mach_send_possible_armed_destinations.empty()) {
            if (!mach_send_waiters.empty()) {
                const auto port = mach_port_objects.find(destination);
                if (port && mach_message_count_locked(destination) < port->queue_limit)
                    grant_mach_send_slots_locked(destination, 1);
            }
            notify_send_possible_locked(destination);
            // A grant or notification can enqueue and rehash mach_queues.
            queue = mach_queues.find(destination);
        }
        if (queue != mach_queues.end() && !queue->second.empty()) {
            note_mach_queue_activity_locked(destination);
            return;
        }
        const auto links = mach_port_set_links_by_member.find(destination);
        if (links == mach_port_set_links_by_member.end())
            return;
        for (const auto& link : links->second) {
            if (remove_mach_prepost_locked(link.set_object, destination))
                mach_queue_generation.note_enqueue(link.set_object);
        }
    }

    // Losing the receive right ends direct waits even if the same task
    // reacquires it before the scheduler next polls the ticket.
    void invalidate_mach_receivers_locked(std::uint32_t object)
    {
        mach_receive_waiters.port_changed(object);
        mach_queue_generation.note_enqueue(object);
    }

    // Adding a populated port to a set can make an already queued message
    // newly visible without enqueueing another message.
    void note_mach_queue_topology_change_locked(std::uint32_t object = 0U)
    {
        mach_wait_changes.change_port(object);
        mach_receive_waiters.topology_changed(object);
        // A known object's rights or membership change only invalidates
        // receivers of that object. Membership helpers also notify each set.
        // Keep the global generation for changes without a resolved object.
        if (object != 0U)
            mach_queue_generation.note_enqueue(object);
        else
            mach_queue_generation.note_topology_change();
    }

    [[nodiscard]] std::uint64_t mach_queue_generation_snapshot() const
    {
        return mach_queue_generation.snapshot();
    }

    [[nodiscard]] std::uint64_t mach_receive_generation_snapshot(
        std::uint32_t object) const
    {
        return mach_queue_generation.snapshot(object);
    }

    void note_kernel_event_transition()
    {
        kernel_event_generation.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] std::uint64_t kernel_event_generation_snapshot() const
    {
        return kernel_event_generation.load(std::memory_order_acquire);
    }

    void note_local_device_timer_transition() noexcept
    {
        local_device_timer_generation.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] std::uint64_t local_device_timer_generation_snapshot() const noexcept
    {
        return local_device_timer_generation.load(std::memory_order_acquire);
    }

    void note_io_object_transition(std::uint32_t id)
    {
        if (id && io_object_generation)
            io_object_generation->note_enqueue(id);
        else
            note_io_event_transition();
    }

    void note_io_event_transition()
    {
        io_generations->io.fetch_add(1, std::memory_order_release);
    }

    void note_file_event_transition()
    {
        io_generations->file.fetch_add(1, std::memory_order_release);
    }

    void note_process_event_transition()
    {
        io_generations->process.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] std::uint64_t descriptor_generation() const
    {
        return io_generations->io.load(std::memory_order_acquire) +
               HostSocketEvents::instance().committed_generation();
    }

    [[nodiscard]] std::uint64_t guest_io_event_generation_snapshot() const
    {
        return io_generations->io.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint64_t io_event_generation_snapshot() const
    {
        return io_generations->io.load(std::memory_order_acquire) +
               (io_object_generation ? io_object_generation->snapshot() : 0U) +
               fsevents.generation() +
               HostSocketEvents::instance().committed_generation() +
               guest_file_generation_registry->mutation_generation();
    }
    // launchd remains the authority for the bootstrap namespace. These caches
    // only remember replies already observed on the emulated Mach IPC path so
    // host devices can address the same global ipc_port objects.
    // A Mach reply port can carry more than one outstanding bootstrap request.
    // Replies preserve queue order, so retain every lookup/check-in instead of
    // letting a later request overwrite the service and expected right kind.
    std::map<std::uint32_t, std::deque<PendingBootstrapServiceRequest>>
        pending_bootstrap_service_requests;
    // An on-demand application's event service is still owned by launchd when
    // SpringBoard receives its lookup reply. Preserve that exact lookup intent
    // on the global port until the firmware event is consumed by the process
    // that ultimately checks in the receive right.
    std::map<std::uint32_t, PendingApplicationEventLaunch>
        pending_application_event_launches;
    std::map<std::string, std::uint32_t> bootstrap_service_objects;
    // A failed bootstrap lookup is commonly followed by a bounded polling
    // sleep while launchd starts an on-demand provider. Track the precise
    // service condition so registration can wake that retry without waiting
    // for an unrelated fixed timeout.
    std::map<std::uint32_t, PendingTimer::BootstrapRetry>
        pending_bootstrap_retries;
    std::map<std::string, std::uint64_t> bootstrap_service_generations;
    // A successful bootstrap_check_in is an observable guest boot milestone:
    // launchd accepted a service provider and transferred its receive right.
    // Keep names only to deduplicate retries; status reporting exposes a count
    // and does not depend on any firmware-specific service name.
    std::set<std::string> bootstrap_checked_in_services;
    // Provider identity comes from the firmware's launchd job declarations.
    // Load it once per emulated boot so every process observes the same
    // bootstrap namespace without rescanning plists during each lookup.
    std::once_flag launchd_job_catalog_once;
    std::optional<LaunchdJobCatalog> launchd_job_catalog;
    // A Purple application registers a bootstrap service backed by its own
    // receive right. When SpringBoard resolves that service, retain the global
    // port object so host touch input can follow Purple's foreground routing.
    std::uint32_t pending_application_event_object { };
    std::uint32_t active_application_event_object { };
    // Lifecycle delivery proves the exact UIKit event receive right even when a
    // later Home/alert transition clears the semantic foreground pointer. Keep
    // the PID-bound identity until process retirement so a completed display
    // transaction can resolve the visible producer without guessing a service.
    std::map<std::uint32_t, std::uint32_t> application_event_objects_by_process;
    bool application_touch_suspended { };
    ApplicationSuspensionReason application_suspension_reason {
        ApplicationSuspensionReason::None
    };
    std::optional<std::uint32_t> suspended_application_scene_process_id;
    std::uint64_t next_graphics_input_sequence { 1 };

    [[nodiscard]] std::uint64_t allocate_physical_input_sequence_locked()
    {
        auto sequence = next_graphics_input_sequence++;
        if (sequence == 0U) {
            sequence = 1U;
            next_graphics_input_sequence = 2U;
        }
        return sequence;
    }

    std::uint64_t springboard_last_consumed_touch_sequence { };
    // Launch causality belongs to the gesture that selected an icon, not its
    // final Up delivery. Home cancels that gesture; Lock only holds it until a
    // successful unlock.
    std::uint64_t springboard_active_touch_begin_sequence { };
    std::uint64_t springboard_last_touch_begin_sequence { };
    // At most one SpringBoard gesture may nominate the next foreground App.
    // Bootstrap lookups and spawn consume this exact sequence; historical
    // touches must never turn unrelated resident-service probes into launches.
    std::uint64_t springboard_pending_launch_touch_sequence { };
    // Input can be waiting in SpringBoard's Mach queue when a host Lock/Home
    // command arrives. Keep the host-enqueue gesture boundary as well as the
    // receive-side boundary above so a loaded guest cannot lose launch
    // causality merely because it has not drained the touch message yet.
    std::uint64_t springboard_enqueued_active_touch_begin_sequence { };
    std::uint64_t springboard_enqueued_last_touch_begin_sequence { };
    std::uint64_t springboard_enqueued_last_touch_end_sequence { };
    float springboard_enqueued_last_touch_end_x { };
    float springboard_enqueued_last_touch_end_y { };
    // The first SpringBoard-directed gesture after Home wakes a locked display
    // is the unlock gesture, not an application-launch intent. Retain its exact
    // sequence range so service lookups caused by unlock cannot revive a held
    // launch attempt.
    bool springboard_unlock_touch_pending { };
    bool springboard_unlock_touch_active { };
    // LCD power-off is also used for idle dimming. Retain the firmware's own
    // answer so a wake does not turn the next desktop tap into an unlock drag.
    std::optional<bool> springboard_lock_screen_active;
    std::uint64_t springboard_unlock_touch_begin_sequence { };
    std::uint64_t springboard_unlock_touch_end_sequence { };
    float springboard_unlock_touch_start_x { };
    float springboard_unlock_touch_start_y { };
    float springboard_unlock_touch_end_x { };
    float springboard_unlock_touch_end_y { };
    std::uint64_t next_application_launch_token { 1 };
    // A physical touch can start a launchd-mediated App before its event port
    // exists. Spawn consumes this candidate; Home cancels it, while Lock keeps
    // an in-flight selection available for the existing held-launch path.
    std::optional<std::uint64_t> pending_application_launch_touch_sequence;
    std::chrono::steady_clock::time_point pending_application_launch_touch_until {};
    // A delayed SETEXEC in an older background child cannot have been caused
    // by this physical gesture. Exact PID-owned handoffs remain independent.
    std::uint64_t pending_application_launch_incarnation_boundary { };
    std::uint64_t next_process_incarnation { 1 };
    std::uint32_t next_audit_identity_version { 1 };
    std::uint64_t next_foreground_transition_generation { 1 };
    // One active immutable observation is sufficient for the current
    // foreground handoff. Replacing it is explicit and bounded; no event path
    // may grow an unbounded trace buffer or use this state to make a decision.
    std::optional<ForegroundTransitionSnapshot> foreground_transition_snapshot;
    // Host control can finish a gesture before the guest creates the PID-bound
    // launch attempt. Keep only that one latest boundary so a late snapshot can
    // still report the real input-complete timestamp without retaining a trace.
    std::optional<ForegroundTransitionTimestamp>
        pending_foreground_transition_input_completion;
    std::optional<ApplicationLaunchBarrier> application_launch_barrier;
    // Home is a cancellation watermark independent of the latest Lock barrier.
    // Keeping it monotonic prevents a later Lock from reviving an older launch.
    std::uint64_t last_home_launch_barrier_sequence { };
    // Every attempt is bound to an exact PID and a reliable SpringBoard target
    // event. Scene/lifecycle callbacks may observe an attempt but never create
    // one, so an old callback cannot consume a newer foreground intent.
    std::map<std::uint32_t, ApplicationLaunchAttempt>
        application_launch_attempts;
    std::optional<std::uint32_t> foreground_application_attempt_process_id;
    // A Lock holds one exact foreground launch. The token may initially contain
    // only the selecting gesture; a later spawn or service lookup binds its
    // PID. Unlock records completion but activation remains owned by the
    // firmware's subsequent lifecycle/scene commit.
    std::optional<HeldApplicationLaunch> held_application_launch;
    // Lock can preempt an already-running Home exit after SpringBoard has
    // committed only a partial desktop transform. A deliberate unlock then
    // requests one final Home redraw, even if the outgoing App has exited.
    std::optional<std::uint64_t> interrupted_home_exit_lock_sequence;
    // IOSurface transports send a kernel-owned Mach port instead of exposing a
    // process-local client pointer. Keep the object-to-surface association in
    // shared kernel state so a receiving task can import the same backing.
    std::map<std::uint32_t, std::uint32_t> surface_transport_port_surfaces;
    std::map<std::uint32_t, std::uint32_t> surface_transport_surface_ports;
    std::map<std::uint32_t, std::shared_ptr<SurfaceTransportLease>>
        surface_transport_port_leases;
    // CoreSurface publication sequences are immutable even if a transport ID
    // or PID is later reused. Track only full-screen application publications:
    // SpringBoard's home-screen icons also retain application provenance and
    // must never be hidden merely because that application was interrupted.
    std::map<std::uint32_t, std::set<std::uint64_t>>
        application_fullscreen_surface_publications;
    // While a launch is causally interrupted, new full-screen publications
    // from that producer are suppressed as well as the ones already known.
    std::set<std::uint32_t>
        suppress_future_application_fullscreen_surface_processes;
    std::set<std::pair<std::uint32_t, std::uint64_t>>
        suppressed_application_fullscreen_surface_publications;
    std::atomic_bool application_fullscreen_surface_suppression_active {
        false
    };
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t>
        application_scene_context_owners;
    std::map<std::uint32_t, ApplicationTouchTransform>
        application_scene_transforms;
    std::optional<PendingApplicationSceneTransform>
        latest_application_scene_transform;
    std::optional<ActiveApplicationScene> active_application_scene;
    // A normal App-to-App handoff can deliver willResignActive before
    // SpringBoard spawns the replacement. Retain that one process identity
    // across the route teardown so the replacement spawn remains a foreground
    // intent without borrowing an unrelated touch sequence.
    std::optional<std::uint32_t> pending_application_handoff_process_id;
    // SpringBoard's firmware separates alerts handled by the lock scene from
    // ordinary modal overlays. Preserve that presentation as well as activation
    // order: a lock-scene item retained underneath an App cannot intercept the
    // App, while a newer application overlay can. Object identity keeps nested
    // and repeated callbacks balanced.
    std::uint64_t next_foreground_layer_sequence { 1 };
    std::uint64_t active_application_layer_sequence { };
    std::map<std::uint32_t, SpringBoardAlertLayer>
        active_springboard_alert_items;
    std::deque<PendingGraphicsSystemEvent> pending_graphics_system_events;
    std::map<std::uint32_t, MachSemaphore> mach_semaphores;
    // POSIX named semaphores use file descriptors in Darwin userland while
    // sharing the same kernel semaphore primitive underneath.
    std::map<std::string, std::shared_ptr<bsd::PosixSemaphoreObject>>
        posix_named_semaphore_objects;
    std::map<std::uint32_t, MachTimer> mach_timers;
    // Armed timers only; maintained with mach_timers under mach_mutex.
    DeadlineQueue<std::uint32_t, std::uint64_t> mach_timer_deadlines;
    std::map<std::uint32_t, ProcessIntervalTimer> process_interval_timers;
    // XNU named-memory entries are kernel ipc_port objects. The per-task Mach
    // namespace carries rights; this table carries the referenced VM object.
    std::map<std::uint32_t, MachMemoryEntry> mach_memory_entries;
    // A registration owns one kernel-held Send to its readonly memory entry.
    std::map<std::uint32_t, TaskTraceMemory> task_trace_memory;
    std::map<std::uint32_t, MachVoucherState> mach_vouchers;
    struct InternedVoucher {
        std::uint32_t object { };
        bool created { };
    };
    InternedVoucher intern_mach_voucher_locked(MachVoucherState voucher);
    std::uint64_t next_activity_id { 1 };
    std::uint64_t next_subactivity_id { 1 };
    // BSD fileports are send-only Mach objects whose payload is a transferable
    // open-file description. The key is the global object identifier; callers
    // hold mach_mutex while accessing this table.
    std::map<std::uint32_t, DescriptorTransfer> mach_fileports;
    // Deadline ordering makes the scheduler lookup constant-time.
    std::multimap<std::uint64_t, ClockAlarm> clock_alarms;
    using NotificationKey = std::pair<std::uint32_t, std::uint32_t>;
    struct NotificationHash {
        std::size_t operator()(NotificationKey key) const noexcept
        {
            // Synthetic port IDs advance by 0x100. Fold that stride into
            // the low bits for power-of-two bucket counts.
            return key.first ^ (key.first >> 8U) ^ (key.second * 0x9e3779b9U);
        }
    };
    std::unordered_map<NotificationKey, MachNotificationRequest, NotificationHash> mach_notifications;
    // host_request_notification owns one send-once token per calendar
    // notification port until the clock changes or that port is destroyed.
    // Keyed by global ipc_port object, not a task-local Mach name.
    std::map<std::uint32_t, std::uint32_t> host_calendar_notifications;
    std::map<std::pair<std::uint32_t, std::uint32_t>,
        MachDeadNameNotificationRequest>
        mach_dead_name_notifications;
    std::unordered_map<std::uint32_t, std::set<NotificationKey>> notifications_by_target;
    void unindex_notification(std::uint32_t object, NotificationKey key)
    {
        const auto it = notifications_by_target.find(object);
        if (it != notifications_by_target.end() && it->second.erase(key) && it->second.empty())
            notifications_by_target.erase(it);
    }
    std::set<std::uint32_t> exception_port_references;
    // A conservative index: cancellation can leave an entry until its next
    // dequeue. This avoids scanning all name notifications on ordinary IPC.
    std::set<std::uint32_t> mach_send_possible_armed_destinations;
    std::set<std::pair<std::uint32_t, std::uint32_t>> semaphore_wakeups;
    // Destruction wakes semaphore waiters with KERN_TERMINATED rather than as a
    // successful signal. Keep that result distinct from ordinary wakeups while
    // the owning CompatibilityKernel instances finish their blocked traps.
    std::set<std::pair<std::uint32_t, std::uint32_t>> semaphore_terminations;
    std::unordered_map<std::uint32_t, IOKitIterator> iokit_iterators;
    std::map<std::uint32_t, IOKitService> iokit_services;
    std::optional<BatteryStatus> published_battery_status;
    std::uint32_t iokit_registry_root_object {
        mach_task_identity::initial_io_registry_options_name
    };
    std::map<std::uint32_t, IOKitConnection> iokit_connections;
    std::map<std::uint32_t, Arm64HidConnection> arm64_hid_connections;
    // Digitizer origin qualifiers keyed by host contact ID, under mach_mutex.
    std::map<std::uint32_t, std::uint32_t> arm64_touch_origins;
    std::shared_ptr<Arm64DisplayResources> arm64_display;
    DisplayConsole display_console;
    std::map<std::uint32_t, IOKitInterestNotification>
        iokit_interest_notifications;
    // Only notifications awaiting a callback or SwapEnd can contribute
    // scheduling hints. Recompute the union under mach_mutex so that one
    // registration cannot retire another owner's colliding PID bit.
    std::atomic<std::uint64_t> display_vsync_pending_mask {};
    static constexpr std::uint64_t display_owner_bit(std::uint32_t pid)
    {
        return std::uint64_t { 1 } << (pid & 63U);
    }
    // Keyed by the global IOUserClient connection object. The notification
    // port is also a global ipc_port object, never a task-local Mach name.
    std::map<std::uint32_t, IOKitDisplayVSync> iokit_display_vsync;
    std::atomic_uint64_t display_vsync_generation { 1 }, next_display_vsync_deadline_ns { UINT64_MAX };
    std::atomic_uint32_t next_display_vsync_owner_pid { };
    std::atomic_bool display_powered_on_atomic { true };
    void publish_display_schedule_locked();
    std::uint64_t iokit_display_vsync_registration_generation { };
    std::uint64_t display_period_ns { iokit_abi::display_vsync::period_absolute_time };
    std::uint64_t display_anchor_ns {};
    std::optional<std::uint64_t> panel_phase;
    [[nodiscard]] std::uint64_t next_panel_pulse(std::uint64_t now) const
    {
        if (now < display_anchor_ns)
            return display_anchor_ns;
        return now + display_period_ns - (now - display_anchor_ns) % display_period_ns;
    }
    // Enabled registrations are indexed by their next timer deadline so the
    // kernel deadline path does not scan every display connection.
    std::set<std::pair<std::uint64_t, std::uint32_t>>
        iokit_display_vsync_deadlines;
    // Monotonic product-internal display pulse attribution. This is diagnostic
    // state only; it does not participate in the guest-visible VSync message
    // sequence or in deadline selection.
    std::uint64_t display_vsync_pulse_count { };
    std::uint64_t display_vsync_last_delivered_deadline { };
    std::map<std::uint32_t, IOKitDisplayConnectionState>
        iokit_display_connections;
    std::map<std::uint32_t, IOKitAudioConnectionState> iokit_audio_connections;
    std::shared_ptr<AudioOutputGain> audio_output_gain {
        std::make_shared<AudioOutputGain>()
    };
    std::map<std::uint32_t, IOKitCameraAcceleratorConnectionState>
        iokit_camera_accelerator_connections;
    std::deque<IOKitCameraCaptureRequest> iokit_camera_capture_requests;
    std::map<std::uint32_t, IOKitMbxConnectionState> iokit_mbx_connections;
    std::map<std::uint32_t, IOKitGraphicsConnectionState>
        iokit_graphics_connections;
    std::map<std::uint32_t, IOKitHidConnectionState>
        iokit_hid_connections;
    // The physical panel has one power state even though GraphicsServices and
    // LayerKit can open separate IOMobileFramebuffer user clients.
    DisplayGeometry display_geometry { default_display_geometry };
    DisplayGeometry user_interface_geometry { default_display_geometry };
    // The system UI publishes the panel orientation independently of the
    // process that owns the foreground scene or submits the next swap.
    std::optional<DisplayOrientation> system_interface_orientation;
    std::optional<std::uint32_t> requested_display_power_state;
    PanelBacklight panel_backlight;
    std::uint32_t baseband_service { };
    std::uint32_t serial_multiplexer_service { };
    std::uint32_t camera_sensor_service { };
    std::map<std::string, std::uint32_t> camera_accelerator_services;
    std::uint32_t jpeg_accelerator_service { };
    std::map<std::uint64_t, std::uint64_t> camera_sensor_variables;
    std::uint32_t mobile_file_integrity_service { };
    std::uint32_t apple_key_store_service { };
    std::uint32_t aes_accelerator_service { };
    std::uint32_t effaceable_storage_service { };
    std::uint32_t keybag_device_tree_defaults_service { };
    std::uint32_t keybag_device_tree_options_service { };
    std::uint64_t next_keybag_handle { 1 };
    std::uint64_t system_keybag_handle { };
    std::shared_ptr<KeyStore> key_store;
    bsd::baseband_device::State baseband_device_state;
    const std::shared_ptr<bsd::offline_serial_device::State> offline_serial =
        std::make_shared<bsd::offline_serial_device::State>();
    darwin::packet_filter::State packet_filter_device_state;
    std::uint32_t mobile_framebuffer_service { };
    std::uint32_t external_framebuffer_service { };
    std::uint32_t multitouch_hid_service { };
    std::uint32_t native_touch_hid_service { };
    std::uint32_t native_button_hid_service { };
    std::uint32_t button_hid_service { };
    // IOAudio2 publishes independent Codec/Baseband-style endpoints. Key by
    // firmware-facing UID so a released service can be recreated independently.
    std::map<std::string, std::uint32_t> ioaudio2_services;
    // One radio for the entire ARM64 session, including forked processes.
    std::shared_ptr<WifiState> arm64_wifi_state;
    bool wifi_service_available { };
    std::uint32_t wifi_service { };
    std::uint32_t wifi_interface_service { };
    std::vector<IOKitNotification> iokit_notifications;
    VirtualClock clock;
    std::uint32_t next_socket_pair { 1 };
    std::shared_ptr<bsd::VirtualUdpNetwork> virtual_udp_network {
        std::make_shared<bsd::VirtualUdpNetwork>()
    };
    std::shared_ptr<bsd::IsolatedStreamNetwork> isolated_stream_network {
        std::make_shared<bsd::IsolatedStreamNetwork>()
    };
    // A pathname is a registry entry, not an owner. The listening open file
    // description is retained by duplicated/inherited/transferred guest fds.
    std::map<std::string, std::weak_ptr<UnixListener>> unix_listeners;
    // bind(2) creates an AF_UNIX namespace node. Closing the socket does not
    // unlink that node; the guest must remove it explicitly, just as on XNU.
    std::map<std::string, UnixSocketNode> unix_socket_nodes;
    // Names retain objects independently of guest descriptors and mappings.
    std::map<std::string, std::shared_ptr<bsd::PosixSharedMemoryObject>>
        shared_memory_objects;
    // File-backed MAP_SHARED mappings use one physical page cache across tasks.
    // Guest stores become immediately visible through every mapping of the same
    // file identity, and dirty pages are persisted when mappings are released.
    std::shared_ptr<GuestFileGenerationRegistry>
        guest_file_generation_registry {
            std::make_shared<GuestFileGenerationRegistry>()
        };
    std::shared_ptr<FilePageCache> shared_mapping_page_cache {
        std::make_shared<FilePageCache>(
            FilePageCacheLimits { }, guest_file_generation_registry)
    };
    // Published under mach_mutex after a successful cache mapping.
    // Only the immutable cache layout and relocation metadata span tasks.
    std::shared_ptr<const struct LegacySharedRegionPlan> legacy_shared_region;
    // Hard links have distinct catalog IDs but share one HFS file record.
    // Metadata mutations therefore follow the permanent inode identity.
    std::map<hfs::HostIdentity, hfs::MetadataOverride> hfs_metadata_overrides;
    // A disengaged value is a guest-side removal tombstone hiding an
    // attribute preserved in the immutable extracted firmware tree.
    std::map<hfs::HostIdentity,
        std::map<std::string, std::optional<std::vector<std::byte>>>>
        hfs_named_attribute_overrides;
    struct SeatbeltContainerPath {
        std::filesystem::path path;
        hfs::HostIdentity vnode;
    };
    // Installd publishes signing-ID metadata under filesystem_mutex.
    std::map<std::string, SeatbeltContainerPath, std::less<>> seatbelt_container_paths;
    // LaunchServices installs this global XNU VFS table through
    // FSIOC_SET_PACKAGE_EXTS. HFS search/path-package operations consult the
    // extension names independently of the process that registered them.
    std::vector<std::string> package_extensions;
    PersonaRegistry personas;
    nexus::Registry nexus_registry;
    // Keep PID-ordered enumeration and stable records. IPC probes repeatedly
    // revisit the same client/server nodes under mach_mutex. Insertions and
    // in-place exec preserve iterators, and all erase paths retire the hint.
    class ProcessTable : private std::map<std::uint32_t, ProcessRecord> {
        using Table = std::map<std::uint32_t, ProcessRecord>;
        // Store live map iterators at insertion, including sparse PIDs.
        // An IPC miss is exact and never has to descend the ordered tree.
        static constexpr std::size_t direct_pids = 1024;
        std::array<Table::iterator, direct_pids> direct_;
        tsl::robin_map<std::uint32_t, Table::iterator> sparse_;

        auto install(std::pair<Table::iterator, bool> result)
        {
            if (result.second) {
                const auto pid = result.first->first;
                if (pid < direct_pids)
                    direct_[pid] = result.first;
                else {
                    try {
                        sparse_.try_emplace(pid, result.first);
                    } catch (...) {
                        Table::erase(result.first);
                        throw;
                    }
                }
            }
            return result;
        }
        void forget(std::uint32_t pid)
        {
            if (pid < direct_pids)
                direct_[pid] = end();
            else
                sparse_.erase(pid);
        }

    public:
        ProcessTable() { direct_.fill(end()); }
        ProcessTable(const ProcessTable&) = delete;
        ProcessTable& operator=(const ProcessTable&) = delete;
        using Table::at;
        using Table::begin;
        using Table::contains;
        using Table::empty;
        using Table::end;
        using Table::find;
        using Table::rbegin;
        using Table::rend;
        using Table::size;
        auto try_emplace(std::uint32_t pid, auto&&... args)
        {
            return install(Table::try_emplace(pid, std::forward<decltype(args)>(args)...));
        }
        auto insert_or_assign(std::uint32_t pid, ProcessRecord record)
        {
            return install(Table::insert_or_assign(pid, std::move(record)));
        }
        ProcessRecord& operator[](std::uint32_t pid) { return try_emplace(pid).first->second; }
        Table::iterator find_ipc(std::uint32_t pid)
        {
            if (pid < direct_pids)
                return direct_[pid];
            const auto entry = sparse_.find(pid);
            return entry == sparse_.end() ? end() : entry->second;
        }
        Table::iterator erase(Table::const_iterator entry)
        {
            forget(entry->first);
            return Table::erase(entry);
        }
        std::size_t erase(std::uint32_t pid)
        {
            forget(pid);
            return Table::erase(pid);
        }
    } processes;
    // EVFILT_PROC is edge-triggered and may outlive the process-table zombie.
    // Retain compact per-PID generations so an exec/exit between kevent
    // registration and the next scheduler poll cannot be lost.
    std::unordered_map<std::uint32_t, ProcessKeventState> process_kevent_states;
    std::atomic<std::uint64_t> process_kevent_generation { 1 };

    void note_process_kevent_change_locked()
    {
        process_kevent_generation.fetch_add(1, std::memory_order_release);
        if (kevent_notifications)
            kevent_notifications->note_process_change();
    }
    std::shared_ptr<KeventNotifications> kevent_notifications;
    // Indexed by open access mode and protected by filesystem_mutex.
    std::array<std::weak_ptr<const int>, 3> null_device_descriptors;
    std::shared_ptr<bsd::AdvisoryFileLockRegistry> advisory_file_locks {
        std::make_shared<bsd::AdvisoryFileLockRegistry>()
    };
    std::shared_ptr<DarwinPsynchRuntime> psynch_runtime {
        std::make_shared<DarwinPsynchRuntime>()
    };

    // Callback observations and thread/object associations share mach_mutex.
    [[nodiscard]] std::uint32_t display_thread_object_locked(
        std::uint32_t pid, std::uint32_t processor) const
    {
        const auto task = task_thread_port_objects.find(pid);
        if (task == task_thread_port_objects.end())
            return 0;
        const auto thread = task->second.find(processor);
        return thread == task->second.end() ? 0 : thread->second;
    }

    [[nodiscard]] std::uint64_t display_image_epoch_locked(std::uint32_t pid) const
    {
        const auto events = process_kevent_states.find(pid);
        return events == process_kevent_states.end() ? 0 : events->second.exec_generation;
    }

    [[nodiscard]] bool display_callback_current_locked(const IOKitDisplayVSync& registration) const
    {
        if (!registration.last_callback_processor || !registration.callback_thread_object)
            return false;
        const auto threads = task_thread_port_objects.thread_objects_generation.load(std::memory_order_relaxed);
        const auto processes_generation = io_generations->process.load(std::memory_order_acquire);
        if (registration.callback_verified_thread_gen == threads &&
            registration.callback_verified_proc_gen == processes_generation)
            return true;
        const bool current =
            registration.callback_image_epoch == display_image_epoch_locked(registration.owner_pid) &&
            registration.callback_thread_object == display_thread_object_locked(
                registration.owner_pid, *registration.last_callback_processor);
        if (current) {
            registration.callback_verified_thread_gen = threads;
            registration.callback_verified_proc_gen = processes_generation;
        }
        return current;
    }

    void clear_display_observations_locked(std::uint32_t pid,
        std::optional<std::uint32_t> processor = { })
    {
        bool changed = false;
        for (auto& [connection, registration] : iokit_display_vsync) {
            if (registration.owner_pid != pid)
                continue;
            if (!processor || registration.last_callback_processor == processor) {
                changed |= registration.last_callback_processor.has_value();
                registration.last_callback_processor.reset();
                registration.callback_thread_object = 0;
            }
            if (!processor || registration.last_receiver_processor == processor) {
                changed |= registration.last_receiver_processor.has_value();
                registration.last_receiver_processor.reset();
                registration.last_receiver_thread_object = 0;
            }
        }
        if (changed)
            display_vsync_generation.fetch_add(1, std::memory_order_release);
    }

    void begin_display_callback_locked(IOKitDisplayVSync& registration,
        std::uint32_t processor, std::uint64_t sequence)
    {
        // No replay, slot reuse or registration ordering change may renew
        // the lease or take ownership of a retired sequence.
        if (sequence <= registration.callback_sequence)
            return;
        registration.callback_pulse = sequence == registration.receiver_sequence
            ? registration.receiver_pulse : registration.notification_pulse;
        registration.callback_sequence = sequence;
        registration.callback_verified_thread_gen = 0;
        registration.last_callback_processor = processor;
        registration.callback_thread_object = display_thread_object_locked(registration.owner_pid, processor);
        registration.callback_image_epoch = display_image_epoch_locked(registration.owner_pid);
        registration.callback_started = std::chrono::steady_clock::now();
        publish_display_schedule_locked();
    }

    // The caller holds mach_mutex. Observe only the boundary executed by the
    // firmware callback; no host-generated callback or payload interpretation
    // participates in this bookkeeping.
    std::optional<std::uint64_t> observe_display_vsync_callback_locked(
        std::uint32_t process_id,
        std::uint32_t framebuffer_refcon, std::uint32_t processor_id)
    {
        std::optional<std::uint64_t> observed_sequence;
        for (auto& [connection_object, registration] : iokit_display_vsync) {
            static_cast<void>(connection_object);
            if (registration.owner_pid != process_id ||
                registration.async_reference
                        [iokit_abi::display_vsync::async_refcon_index] !=
                    framebuffer_refcon) {
                continue;
            }
            // Prefer the exact successfully received notification. A later
            // pulse may already be queued after this message left the Mach
            // queue; retiring registration.sequence here would hide that newer
            // callback dependency.
            const auto completed_sequence =
                registration.receiver_sequence > registration.callback_sequence
                    ? registration.receiver_sequence
                    : registration.sequence;
            begin_display_callback_locked(registration, processor_id,
                std::min(registration.sequence, completed_sequence));
            observed_sequence = registration.callback_sequence;
        }
        return observed_sequence;
    }

    // The caller holds mach_mutex. Some framebuffer callbacks proceed directly
    // from their Mach receive to frame construction without querying the
    // notification count. SwapBegin is then the first common firmware boundary
    // that proves the already-received notification entered its callback. Do
    // not consume a merely queued pulse here: only the receive watermark may
    // advance callback ownership.
    std::optional<std::uint64_t> observe_display_vsync_frame_begin_locked(
        std::uint32_t process_id,
        std::uint32_t framebuffer_refcon, std::uint32_t processor_id)
    {
        std::optional<std::uint64_t> advanced_sequence;
        for (auto& [connection_object, registration] : iokit_display_vsync) {
            static_cast<void>(connection_object);
            if (registration.owner_pid != process_id ||
                registration.async_reference
                        [iokit_abi::display_vsync::async_refcon_index] !=
                    framebuffer_refcon) {
                continue;
            }
            if (registration.receiver_sequence <=
                registration.callback_sequence) {
                continue;
            }
            begin_display_callback_locked(registration, processor_id,
                std::min(registration.sequence, registration.receiver_sequence));
            advanced_sequence = registration.callback_sequence;
        }
        return advanced_sequence;
    }

    // The caller holds mach_mutex. Observe only a successful Mach copyout of a
    // real kernel-generated VSync message. Registration generation prevents a
    // stale queued message from attaching to a replacement IOUserClient.
    void observe_display_vsync_receive_locked(std::uint32_t process_id,
        std::uint32_t connection_object, std::uint64_t registration_generation,
        std::uint64_t notification_sequence, std::uint32_t processor_id)
    {
        const auto found = iokit_display_vsync.find(connection_object);
        if (found == iokit_display_vsync.end())
            return;
        auto& registration = found->second;
        if (!registration.enabled || registration.owner_pid != process_id ||
            registration.registration_generation != registration_generation ||
            notification_sequence == 0U ||
            notification_sequence > registration.sequence ||
            notification_sequence <= registration.callback_sequence ||
            notification_sequence < registration.receiver_sequence) {
            return;
        }
        registration.last_receiver_processor = processor_id;
        registration.last_receiver_thread_object = 0U;
        if (const auto task = task_thread_port_objects.find(process_id);
            task != task_thread_port_objects.end()) {
            if (const auto thread = task->second.find(processor_id);
                thread != task->second.end())
                registration.last_receiver_thread_object = thread->second;
        }
        registration.receiver_pulse = notification_sequence == registration.sequence
            ? registration.notification_pulse : IOKitDisplayVSync::Pulse {};
        registration.receiver_sequence = notification_sequence;
        // Direct handoff never occupies a queue. Even a repeated sequence
        // can have a different receiver or thread identity.
        display_vsync_generation.fetch_add(1, std::memory_order_release);
    }

    // The caller holds mach_mutex. Retire only callback work that has reached
    // the firmware's real SwapEnd boundary; a newer queued notification remains
    // represented by registration.sequence and is unaffected.
    void observe_display_vsync_swap_end_locked(
        std::uint32_t process_id, std::uint32_t framebuffer_refcon)
    {
        bool retired = false;
        for (auto& [connection_object, registration] : iokit_display_vsync) {
            static_cast<void>(connection_object);
            if (registration.owner_pid != process_id ||
                registration.async_reference
                        [iokit_abi::display_vsync::async_refcon_index] !=
                    framebuffer_refcon) {
                continue;
            }
            if (registration.swap_sequence < registration.callback_sequence) {
                registration.swap_sequence = registration.callback_sequence;
                retired = true;
            }
        }
        if (retired)
            publish_display_schedule_locked();
    }

    [[nodiscard]] static std::uint64_t
    foreground_transition_host_steady_nanoseconds()
    {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    [[nodiscard]] ForegroundTransitionTimestamp
    foreground_transition_timestamp_locked() const
    {
        return ForegroundTransitionTimestamp { clock.now(),
            foreground_transition_host_steady_nanoseconds() };
    }

    [[nodiscard]] std::optional<ForegroundTransitionProcess>
    process_identity_locked(std::uint32_t process_id) const
    {
        const auto process = processes.find(process_id);
        if (process == processes.end())
            return std::nullopt;
        return ForegroundTransitionProcess { process_id,
            process->second.incarnation };
    }

    [[nodiscard]] static bool foreground_spawn_policy(const ProcessExecutionPolicy& policy)
    {
        const auto qos = policy.qos_policy();
        return policy.type() != DarwinProcessType::LegacyAppleDaemon &&
               !policy.darwin_backgrounded() && !qos.background &&
               (qos.clamp == XnuQosTier::Unspecified || qos.clamp > XnuQosTier::Background) &&
               policy.visible().value_or(true);
    }

    [[nodiscard]] bool matches_launch_gesture_locked(std::uint32_t pid) const
    {
        const auto process = processes.find(pid);
        if (process == processes.end() || process->second.exited ||
            !foreground_spawn_policy(*process->second.execution_policy))
            return false;
        // Older launchd versions leave interactive applications untyped.
        // A daemon in an app bundle is not a foreground application.
        const auto type = process->second.execution_policy->type();
        if (type != DarwinProcessType::Unspecified && type != DarwinProcessType::App &&
            type != DarwinProcessType::TalApp)
            return false;
        if (foreground_application_attempt_process_id == pid ||
            pending_application_handoff_process_id == pid)
            return true;
        return pending_application_launch_touch_sequence &&
               process->second.incarnation >= pending_application_launch_incarnation_boundary &&
               std::chrono::steady_clock::now() < pending_application_launch_touch_until &&
               hid_event_queue.system_ui_touch(*pending_application_launch_touch_sequence);
    }

    [[nodiscard]] bool foreground_application_owns_home_locked() const
    {
        const auto process_id = foreground_application_attempt_process_id;
        if (!process_id)
            return false;
        const auto role = processes.at(*process_id).execution_policy->role();
        return role == DarwinProcessRole::FocalUi ||
            (role == DarwinProcessRole::Default &&
                application_launch_attempts.at(*process_id).phase ==
                    ApplicationLaunchPhase::Launching);
    }

    void begin_foreground_transition_locked(std::uint64_t launch_token,
        std::uint64_t input_sequence,
        std::optional<ForegroundTransitionProcess> source,
        std::optional<ForegroundTransitionProcess> destination)
    {
        if (launch_token == 0U || !destination)
            return;
        if (foreground_transition_snapshot &&
            foreground_transition_snapshot->launch_token == launch_token &&
            foreground_transition_snapshot->destination == destination) {
            if (!foreground_transition_snapshot->input_completed &&
                pending_foreground_transition_input_completion) {
                foreground_transition_snapshot->input_completed =
                    pending_foreground_transition_input_completion;
                pending_foreground_transition_input_completion.reset();
            }
            return;
        }
        if (foreground_transition_snapshot &&
            foreground_transition_snapshot->terminal_state ==
                ForegroundTransitionTerminalState::Pending) {
            foreground_transition_snapshot->terminal_state =
                ForegroundTransitionTerminalState::Superseded;
            foreground_transition_snapshot->terminal =
                foreground_transition_timestamp_locked();
        }
        ForegroundTransitionSnapshot snapshot;
        snapshot.generation = next_foreground_transition_generation++;
        if (snapshot.generation == 0U)
            snapshot.generation = next_foreground_transition_generation++;
        snapshot.launch_token = launch_token;
        snapshot.input_sequence = input_sequence;
        snapshot.source = std::move(source);
        snapshot.destination = std::move(destination);
        if (pending_foreground_transition_input_completion) {
            snapshot.input_completed =
                pending_foreground_transition_input_completion;
            pending_foreground_transition_input_completion.reset();
        }
        foreground_transition_snapshot = std::move(snapshot);
    }

    void mark_foreground_transition_locked(
        ForegroundTransitionMilestone milestone,
        std::optional<std::uint32_t> process_id = std::nullopt,
        std::uint64_t frame_sequence = 0U)
    {
        if (!foreground_transition_snapshot ||
            foreground_transition_snapshot->terminal_state !=
                ForegroundTransitionTerminalState::Pending)
            return;
        if (process_id) {
            if (!foreground_transition_snapshot->destination ||
                foreground_transition_snapshot->destination->process_id !=
                    *process_id) {
                return;
            }
            const auto process = process_identity_locked(*process_id);
            if (!process ||
                *process != *foreground_transition_snapshot->destination)
                return;
        }
        const auto timestamp = foreground_transition_timestamp_locked();
        switch (milestone) {
        case ForegroundTransitionMilestone::Spawned:
            if (!foreground_transition_snapshot->spawned)
                foreground_transition_snapshot->spawned = timestamp;
            break;
        case ForegroundTransitionMilestone::EventPortReady:
            if (!foreground_transition_snapshot->event_port_ready)
                foreground_transition_snapshot->event_port_ready = timestamp;
            break;
        case ForegroundTransitionMilestone::Lifecycle:
            if (!foreground_transition_snapshot->lifecycle)
                foreground_transition_snapshot->lifecycle = timestamp;
            break;
        case ForegroundTransitionMilestone::SceneCommitted:
            if (!foreground_transition_snapshot->scene_committed)
                foreground_transition_snapshot->scene_committed = timestamp;
            break;
        case ForegroundTransitionMilestone::VsyncDisabled:
            if (!foreground_transition_snapshot->vsync_disabled)
                foreground_transition_snapshot->vsync_disabled = timestamp;
            break;
        case ForegroundTransitionMilestone::VsyncEnabled:
            if (!foreground_transition_snapshot->vsync_enabled)
                foreground_transition_snapshot->vsync_enabled = timestamp;
            break;
        case ForegroundTransitionMilestone::DestinationFirstFrame:
            if (!foreground_transition_snapshot->destination_first_frame) {
                foreground_transition_snapshot->destination_first_frame =
                    timestamp;
                foreground_transition_snapshot
                    ->destination_first_frame_sequence = frame_sequence;
            }
            break;
        }
    }

    void mark_foreground_transition_input_complete_locked()
    {
        const auto timestamp = foreground_transition_timestamp_locked();
        if (!foreground_transition_snapshot ||
            foreground_transition_snapshot->terminal_state !=
                ForegroundTransitionTerminalState::Pending) {
            pending_foreground_transition_input_completion = timestamp;
            return;
        }
        if (!foreground_transition_snapshot->input_completed)
            foreground_transition_snapshot->input_completed = timestamp;
    }

    void note_foreground_transition_content_change_locked(
        std::uint32_t process_id, std::uint64_t content_revision)
    {
        if (!foreground_transition_snapshot || process_id == 0U ||
            foreground_transition_snapshot->terminal_state !=
                ForegroundTransitionTerminalState::Pending ||
            !foreground_transition_snapshot->destination ||
            foreground_transition_snapshot->destination->process_id !=
                process_id ||
            process_identity_locked(process_id) !=
                foreground_transition_snapshot->destination ||
            content_revision == 0U ||
            (foreground_transition_snapshot->last_content_change &&
                foreground_transition_snapshot->last_content_revision ==
                    content_revision)) {
            return;
        }
        const auto timestamp = foreground_transition_timestamp_locked();
        if (!foreground_transition_snapshot->first_content_change) {
            foreground_transition_snapshot->first_content_change = timestamp;
            foreground_transition_snapshot->first_content_revision =
                content_revision;
        }
        foreground_transition_snapshot->last_content_change = timestamp;
        foreground_transition_snapshot->last_content_revision =
            content_revision;
    }

    void mark_foreground_transition_stable_locked()
    {
        if (!foreground_transition_snapshot ||
            foreground_transition_snapshot->terminal_state !=
                ForegroundTransitionTerminalState::Pending)
            return;
        foreground_transition_snapshot->terminal_state =
            ForegroundTransitionTerminalState::Stable;
        foreground_transition_snapshot->terminal =
            foreground_transition_timestamp_locked();
    }

    void mark_foreground_transition_cancelled_for_process_locked(
        std::uint32_t process_id)
    {
        if (!foreground_transition_snapshot ||
            foreground_transition_snapshot->terminal_state !=
                ForegroundTransitionTerminalState::Pending ||
            !foreground_transition_snapshot->destination ||
            foreground_transition_snapshot->destination->process_id !=
                process_id ||
            process_identity_locked(process_id) !=
                foreground_transition_snapshot->destination) {
            return;
        }
        foreground_transition_snapshot->terminal_state =
            ForegroundTransitionTerminalState::Cancelled;
        foreground_transition_snapshot->terminal =
            foreground_transition_timestamp_locked();
    }

    std::mutex mach_mutex;
    std::shared_ptr<bsd::sandbox::Extensions> sandbox_extensions;
    mutable std::mutex socket_mutex;
    // Created on first use under filesystem_mutex; shared across processes.
    mutable std::recursive_mutex file_io_mutex;
    FileIoQueue file_io { file_io_mutex };
    std::shared_ptr<HostSharedFileWriter> shared_file_writer {
        std::make_shared<HostSharedFileWriter>()
    };
    // Readers pin the namespace, mounts and metadata overrides. Namespace
    // mutations and rename admission take exclusive ownership.
    mutable std::shared_mutex filesystem_mutex;
    std::shared_ptr<HostFileRenamer> file_renamer;
    std::atomic<std::size_t> filesystem_renames_pending { 0 };
    // Completion survives the originating thread/process, including slot reuse.
    std::mutex file_rename_completions_mutex;
    std::deque<std::shared_ptr<PendingFileRename>> file_rename_completions;
    std::shared_ptr<HostFileMappingPreparer> file_mapping_preparer;
    // The filesystem mutex serializes cloning, publishing and reading.
    std::vector<std::weak_ptr<bsd::FseventWatch>> fsevent_watchers;
    // Live ARM64 workqueues, registered and released under mach_mutex.
    std::map<std::uint32_t, const DarwinPthreadRuntime*> arm64_workqueues;
};

// Queue mutations are protected by KernelSharedState::socket_mutex. Queue
// destruction never reacquires it: disposing SCM_RIGHTS can close another
// receiving description recursively while that mutex is already held.
struct SocketReceiveQueue {
    std::deque<std::byte> bytes;
    std::deque<KernelSharedState::SocketAncillaryRecord> ancillary;
    std::uint64_t read_offset {};

    // Under socket_mutex the receive tail counts all bytes ever appended.
    // Reads and flushes move bytes into read_offset without moving the tail.
    [[nodiscard]] std::uint64_t read_generation(bool eof, bool control_ready = false) const
    {
        return (read_offset + bytes.size()) * 4U + (control_ready ? 2U : 0U) + eof;
    }

    void flush()
    {
        read_offset += bytes.size();
        bytes.clear();
        ancillary.clear();
    }
};

inline SocketPairOpenDescription::SocketPairOpenDescription(
    std::shared_ptr<SocketPairLifetime> pair_lifetime,
    std::uint32_t endpoint_side)
    : lifetime { std::move(pair_lifetime) }
    , side { endpoint_side }
    , receive_queue { std::make_shared<SocketReceiveQueue>() }
{
    lifetime->receive_queues[side] = receive_queue;
}

inline SocketReceiveQueue& SocketPairEndpoint::receive_queue() const
{
    return *description->receive_queue;
}

inline void SocketPairEndpoint::shutdown_read() const
{
    if (description && description->lifetime) {
        description->lifetime->read_open[side].store(
            false, std::memory_order_release);
        receive_queue().flush();
        ++description->lifetime->readiness_generation;
    }
}

// The caller must hold mach_mutex. A remote application may own cached scene
// state while suspended, and a prelaunched application may publish a scene
// before SpringBoard promotes its event port. Only the intersection with a
// currently active semantic scene is the visible App allowed to write the
// panel. A disengaged migrated_scene_committed retains the legacy transform
// fallback.
[[nodiscard]] inline bool active_application_owns_display_locked(
    const KernelSharedState& state, std::uint32_t process_id,
    std::optional<bool> migrated_scene_committed = std::nullopt)
{
    // The outgoing App remains sampleable as a texture for SpringBoard's native
    // shrink animation, but suspension immediately revokes direct panel
    // ownership. Conflating the two lets a late first App frame flash
    // fullscreen after Home.
    if (state.application_touch_suspended ||
        state.active_application_event_object == 0U ||
        !state.active_application_scene ||
        state.active_application_scene->process_id != process_id ||
        !migrated_scene_committed.value_or(
            state.active_application_scene->touch_transform.has_value())) {
        return false;
    }
    const auto event_port =
        state.mach_port_objects.lookup(state.active_application_event_object);
    return event_port && event_port->receive_owner == process_id;
}

} // namespace ilemu
