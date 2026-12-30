// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "filesystem/bsd_file_lock.hpp"
#include "foundation/host_file_io.hpp"
#include "foundation/host_file_sync.hpp"
#include "foundation/shared_file_writeback.hpp"
#include "kernel/guest_read_buffer.hpp"
#include "kernel/open_file_offset.hpp"
#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <filesystem>
#include <functional>

namespace ilemu {
struct KernelSharedState;
namespace hfs { class VolumeLayout; }

// Caller holds filesystem_mutex or owns serialized filesystem dispatch.
[[nodiscard]] bool independent_firmware_read(const KernelSharedState& state,
    const hfs::VolumeLayout& volumes, const std::filesystem::path& root,
    const std::filesystem::path& path, int descriptor);

struct FileIoOperation {
    enum class Kind { Read, Write, Synchronize, MappingSync, HostCall };
    Kind kind;
    std::uint32_t owner;
    std::uint32_t descriptor;
    std::uint64_t description_identifier { };
    std::shared_ptr<bsd::RegularFileOpenDescription> description;
    std::filesystem::path path;
    OpenFileOffset cursor;
    std::shared_ptr<const GuestFileIoState> mapping_identity;
    std::uint64_t writeback_revision { };
    std::optional<std::uint64_t> position;
    bool append { false };
    bool read_only_host_call { false };
    // Set at admission only for pinned, positioned firmware reads.
    bool independent_read { false };
    // Only the control owner fills the cache, after a successful host read.
    std::optional<GuestFileGeneration> firmware_generation;
    std::uint64_t firmware_epoch {};
    // Immutable while queued, including while commit drops the description.
    std::optional<std::pair<std::uint64_t, std::uint64_t>> mutation_vnode;
    void identify_mutation();
    std::uint32_t address { };
    std::vector<GuestReadVector> vectors;
    std::vector<std::byte> input;
    std::size_t size { };
    std::shared_ptr<HostFileIoRequest> request;
    std::shared_ptr<HostFileSyncRequest> sync_request;
    std::shared_ptr<FileWritebackRequest> mapping_sync;
    std::shared_ptr<HostWorkToken> host_work;
    std::function<void()> host_call;
    // Return false after installing the next host_call to retain the same
    // FIFO slot across a host/kernel/host operation. Only terminal completion
    // may publish a result or wake its guest continuation.
    std::function<bool(FileIoOperation&, AddressSpace*)> host_complete;
    std::uint32_t notification_signal { };
    std::int32_t result { -1 };
    std::uint32_t error { };
    bool synchronous { true };
    bool abandoned { false };
    bool cancelled { false };
    bool committed { false };
    std::function<std::uint32_t(std::uint64_t, std::size_t)> admit_write;
    std::function<void()> finish_write;
    [[nodiscard]] bool ready() const;
};

// Lock only queue operations. The control owner performs guest copies and
// completion callbacks after releasing the queue lock. Slots include
// host execution AND kernel commit, bounding all in-flight payload storage.
// Only proven independent reads may pass the head. All mutations and
// shared cursor operations still start and commit at the FIFO head.
class FileIoQueue {
public:
    explicit FileIoQueue(std::recursive_mutex& mutex) : mutex_(mutex) {}
    // Bind before the first submission. Worker callbacks publish readiness and
    // a host wake. The serial owner still performs every guest commit.
    void set_completion_wake(std::function<void()> wake, bool reliable)
    {
        const std::lock_guard lock { mutex_ };
        reliable_completion_wake_ = reliable && static_cast<bool>(wake);
        completion_wake_ = std::move(wake);
    }
    [[nodiscard]] std::function<void()> completion_wake() const
    {
        const std::lock_guard lock { mutex_ };
        return completion_wake_;
    }
    [[nodiscard]] bool requires_host_poll() const
    {
        const std::lock_guard lock { mutex_ };
        return !reliable_completion_wake_ ||
               (shared_file_writer_ && shared_file_writer_->pending());
    }
    [[nodiscard]] bool admits(std::size_t size) const;
    [[nodiscard]] bool conflicts_with_read(int descriptor,
        std::optional<std::uint64_t> description = {}) const;
    [[nodiscard]] bool only_reads() const;
    void push(std::shared_ptr<FileIoOperation> operation);
    // Serialized callers can separate the FIFO mutation from worker start.
    void stage(std::shared_ptr<FileIoOperation> operation);
    void retire_front();
    [[nodiscard]] std::shared_ptr<FileIoOperation> front() const;
    [[nodiscard]] std::shared_ptr<FileIoOperation> completed(
        std::uint32_t owner) const;
    [[nodiscard]] bool empty() const
    {
        return ownership_.load(std::memory_order_acquire) == 0U;
    }
    [[nodiscard]] bool abandoned_head() const;
    [[nodiscard]] bool needs_service(std::uint32_t owner) const;
    [[nodiscard]] bool can_submit(std::size_t size) const
    {
        const std::lock_guard lock { mutex_ };
        return admissions_.empty() && admits(size);
    }
    void wait(std::shared_ptr<FileIoOperation> operation)
    {
        const std::lock_guard lock { mutex_ };
        const std::lock_guard owners { owners_mutex_ };
        operation->identify_mutation();
        admissions_.push_back(std::move(operation));
        publish_ownership_locked();
    }
    [[nodiscard]] std::shared_ptr<FileIoOperation> admission() const;
    [[nodiscard]] std::shared_ptr<FileIoOperation> admissible(
        std::uint32_t owner) const;
    void retire_admission()
    {
        const std::lock_guard lock { mutex_ };
        const std::lock_guard owners { owners_mutex_ };
        admissions_.pop_front();
        publish_ownership_locked();
    }
    // Admissions carry no issued host work and can be freed on image exit.
    void prune_abandoned_admissions()
    {
        const std::lock_guard lock { mutex_ };
        const std::lock_guard owners { owners_mutex_ };
        std::erase_if(admissions_,
            [](const auto& operation) { return operation->abandoned; });
        publish_ownership_locked();
    }
    void pop(const std::shared_ptr<FileIoOperation>& operation = {});
    void abandon(std::uint32_t owner);
    void abandon(std::uint32_t owner,
        const std::function<bool(const FileIoOperation&)>& matches)
    {
        const std::lock_guard lock { mutex_ };
        for (const auto* list : { &operations_, &admissions_ }) {
            for (const auto& operation : *list) {
                if (operation->owner != owner || !matches(*operation))
                    continue;
                operation->abandoned = true;
                if (!operation->request && !operation->sync_request &&
                    !operation->host_work)
                    operation->cancelled = true;
            }
        }
    }
    void repeat_write(FileIoOperation& operation);
    void cancel(const std::shared_ptr<FileIoOperation>& operation);
    [[nodiscard]] bool owns(std::uint32_t owner) const
    {
        const auto snapshot = ownership_.load(std::memory_order_acquire);
        return snapshot == multiple_entries ? owns_multiple(owner, false) : snapshot == owner_key(owner);
    }
    // A busy queue can conservatively force a serial retry.
    [[nodiscard]] bool owns_concurrent(std::uint32_t owner) const
    {
        const auto snapshot = ownership_.load(std::memory_order_acquire);
        return snapshot == multiple_entries ? owns_multiple(owner, true) : snapshot == owner_key(owner);
    }
    void set_shared_file_writer(std::shared_ptr<HostSharedFileWriter> writer)
    {
        const std::lock_guard lock { mutex_ };
        shared_file_writer_ = std::move(writer);
    }
    void start_ready();

private:
    // Writers hold mutex_ before owners_mutex_. Ownership queries only
    // inspect queue membership and the immutable owner of each entry.
    std::recursive_mutex& mutex_;
    mutable std::mutex owners_mutex_;
    // Publish membership and the sole immutable owner in one observation.
    // A separate PID load could race a retire followed by a new admission.
    static constexpr std::uint64_t multiple_entries = UINT64_MAX;
    static constexpr std::uint64_t owner_key(std::uint32_t owner)
    {
        return std::uint64_t { owner } + 1U;
    }
    std::atomic_uint64_t ownership_ { };
    void publish_ownership_locked()
    {
        const auto size = operations_.size() + admissions_.size();
        const auto snapshot = !size ? 0U : size > 1U ? multiple_entries :
            owner_key((operations_.empty() ? admissions_ : operations_).front()->owner);
        ownership_.store(snapshot, std::memory_order_release);
    }
    [[nodiscard]] bool owns_multiple(std::uint32_t owner, bool concurrent) const;
    void start(FileIoOperation& operation, std::unique_ptr<HostFileIo>& worker);
    void retire(const std::shared_ptr<FileIoOperation>& operation);
    [[nodiscard]] bool can_progress(const FileIoOperation& operation) const;
    struct Reader {
        std::unique_ptr<HostFileIo> worker;
        const FileIoOperation* active {};
    };
    std::array<Reader, 2> readers_;
    std::function<void()> completion_wake_;
    bool reliable_completion_wake_ { };
    static constexpr std::size_t maximum_operations = 64;
    static constexpr std::size_t maximum_bytes = 64U * 1024U * 1024U;
    std::size_t bytes_ { };
    std::deque<std::shared_ptr<FileIoOperation>> operations_;
    std::deque<std::shared_ptr<FileIoOperation>> admissions_;
    std::unique_ptr<HostFileIo> io_;
    std::unique_ptr<HostFileSynchronizer> synchronizer_;
    std::unique_ptr<HostResourceController> metadata_worker_;
    std::shared_ptr<HostSharedFileWriter> shared_file_writer_;
};
} // namespace ilemu
