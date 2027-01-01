// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Model open-description flock ownership and process-owned byte-range
// locks.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_descrip.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_lockf.c

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace ilemu {
struct GuestVerifiedCodeFile;
struct SemaphoreState;
}

namespace ilemu::bsd {

struct FseventWatch;

enum class AdvisoryLockKind : std::uint8_t {
    Shared,
    Exclusive,
};

struct RecordLockRange {
    AdvisoryLockKind kind { AdvisoryLockKind::Shared };
    std::uint64_t start { };
    // A disengaged end is the POSIX l_len == 0 form extending through EOF.
    std::optional<std::uint64_t> end;
};

// Process locks and open-description locks occupy distinct ownership domains.
struct RecordLockOwner {
    enum class Kind { Process, OpenDescription };
    Kind kind { Kind::Process };
    std::uint64_t identifier { };
    bool operator==(const RecordLockOwner&) const = default;

    static RecordLockOwner process(std::uint32_t pid)
    {
        return { Kind::Process, pid };
    }
    static RecordLockOwner open_description(std::uint64_t identifier)
    {
        return { Kind::OpenDescription, identifier };
    }
    std::uint32_t reported_pid() const
    {
        return kind == Kind::Process ? static_cast<std::uint32_t>(identifier)
                                     : UINT32_MAX;
    }
};

struct RecordLockConflict : RecordLockRange {
    std::uint32_t owner_pid { };
};

class AdvisoryFileLockRegistry;
struct PosixSharedMemoryObject;

// XNU attaches flock locks to struct fileglob (the open file description),
// rather than to a process or an fd-table slot.  This object is consequently
// shared by dup(2), fork(2), and SCM_RIGHTS transfers.
class RegularFileOpenDescription {
public:
    RegularFileOpenDescription(std::uint64_t identifier,
        std::uint32_t permanent_file_id, int host_descriptor,
        std::weak_ptr<AdvisoryFileLockRegistry> lock_registry);
    RegularFileOpenDescription(const RegularFileOpenDescription&) = delete;
    RegularFileOpenDescription& operator=(
        const RegularFileOpenDescription&) = delete;
    ~RegularFileOpenDescription();

    [[nodiscard]] std::uint64_t identifier() const { return identifier_; }
    [[nodiscard]] std::uint32_t permanent_file_id() const
    {
        return permanent_file_id_;
    }
    [[nodiscard]] int host_descriptor() const
    {
        return device_descriptor ? *device_descriptor : host_descriptor_;
    }
    [[nodiscard]] bool is_regular_file() const { return regular_file_; }
    [[nodiscard]] const std::shared_ptr<FseventWatch>& fsevent_watch() const
    {
        return fsevent_watch_;
    }
    void set_fsevent_watch(std::shared_ptr<FseventWatch> watch)
    {
        fsevent_watch_ = std::move(watch);
    }
    // A stateless device can share a host handle without sharing guest
    // open descriptions, lock owners or status flags.
    std::shared_ptr<const int> device_descriptor;
    // Directory-backed HFS devices share their seek position across dup and fork.
    // ARM64 readers and seekers serialize it with the filesystem mutex.
    std::optional<std::uint64_t> hfs_device_offset;
    std::shared_ptr<PosixSharedMemoryObject> posix_shared_memory;
    std::shared_ptr<SemaphoreState> posix_semaphore;
    // ARM64 registration and mmap access hold KernelSharedState's VFS lock.
    std::shared_ptr<const GuestVerifiedCodeFile> verified_code;
    [[nodiscard]] std::uint32_t device_number() const { return device_number_; }
    [[nodiscard]] std::uint32_t filesystem_type() const { return filesystem_type_; }
    void set_volume_identity(std::uint32_t device, std::uint32_t type)
    {
        device_number_ = device;
        filesystem_type_ = type;
    }
    [[nodiscard]] bool written() const { return written_; }
    void mark_written() { written_ = true; }
    void set_close_owner(std::uint32_t pid) { close_owner_ = pid; }
    void set_final_close_handler(std::function<void(int, std::uint32_t)> handler)
    {
        final_close_handler_ = std::move(handler);
    }

private:
    std::uint64_t identifier_ { };
    std::uint32_t permanent_file_id_ { };
    int host_descriptor_ { -1 };
    bool regular_file_ { false };
    std::uint32_t device_number_ {};
    std::uint32_t filesystem_type_ {};
    bool written_ {};
    std::uint32_t close_owner_ {};
    std::function<void(int, std::uint32_t)> final_close_handler_;
    std::weak_ptr<AdvisoryFileLockRegistry> lock_registry_;
    std::shared_ptr<FseventWatch> fsevent_watch_;
};

class AdvisoryFileLockRegistry
    : public std::enable_shared_from_this<AdvisoryFileLockRegistry> {
public:
    [[nodiscard]] std::shared_ptr<RegularFileOpenDescription> open(
        std::uint32_t permanent_file_id, int host_descriptor);

    // Called under the registry lock, including on final description release.
    void set_change_notifier(std::function<void(std::uint32_t)> notify)
    {
        std::lock_guard lock { mutex_ };
        notify_ = std::move(notify);
    }

    // Returns false only when another open description owns an incompatible
    // lock.  Conversion of a description's own lock is atomic.
    [[nodiscard]] bool try_acquire(
        const RegularFileOpenDescription& description, AdvisoryLockKind kind);
    void release(const RegularFileOpenDescription& description);
    // close(2) drops process locks even if another fd retains the fileglob.
    // A final I/O reference drops only flock and open-description locks.
    [[nodiscard]] bool has_locks_for_close(const RegularFileOpenDescription& description,
        std::optional<std::uint32_t> closing_pid = std::nullopt) const;

    [[nodiscard]] std::optional<RecordLockConflict> record_conflict(
        std::uint32_t permanent_file_id, RecordLockOwner owner,
        const RecordLockRange& request) const;
    [[nodiscard]] bool try_set_record_lock(std::uint32_t permanent_file_id,
        RecordLockOwner owner, const RecordLockRange& request);
    void unlock_record_lock(std::uint32_t permanent_file_id,
        RecordLockOwner owner, const RecordLockRange& range);
    void release_process_record_locks(std::uint32_t owner_pid);

private:
    struct FileLock {
        std::optional<std::uint64_t> exclusive_owner;
        std::set<std::uint64_t> shared_owners;
    };

    struct OwnedRecordLock : RecordLockRange {
        RecordLockOwner owner;
    };

    mutable std::mutex mutex_;
    std::function<void(std::uint32_t)> notify_;
    std::uint64_t next_description_identifier_ { 1 };
    std::map<std::uint32_t, FileLock> locks_;
    std::map<std::uint32_t, std::vector<OwnedRecordLock>> record_locks_;
};

} // namespace ilemu::bsd
