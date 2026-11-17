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
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <vector>
#include <unordered_map>
#include <variant>

namespace ilemu {
struct WaitNode;
class WaitQueue;
class WaitCompletionQueue;
}

namespace ilemu::bsd {

struct AdvisoryLockWait {
    WaitNode& node;
    WaitCompletionQueue& completions;
    std::optional<std::uint64_t> deadline;
};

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
    [[nodiscard]] int host_descriptor() const { return host_descriptor_; }
    [[nodiscard]] bool is_regular_file() const { return regular_file_; }

private:
    std::uint64_t identifier_ { };
    std::uint32_t permanent_file_id_ { };
    int host_descriptor_ { -1 };
    bool regular_file_ { false };
    std::weak_ptr<AdvisoryFileLockRegistry> lock_registry_;
};

class AdvisoryFileLockRegistry
    : public std::enable_shared_from_this<AdvisoryFileLockRegistry> {
public:
    explicit AdvisoryFileLockRegistry(WaitQueue& waitq) : waitq_ { waitq } {}
    [[nodiscard]] std::shared_ptr<RegularFileOpenDescription> open(
        std::uint32_t permanent_file_id, int host_descriptor);

    // Returns false only when another open description owns an incompatible
    // lock.  Conversion of a description's own lock is atomic.
    [[nodiscard]] bool try_acquire(
        const RegularFileOpenDescription& description, AdvisoryLockKind kind,
        std::optional<AdvisoryLockWait> wait = std::nullopt);
    void release(const RegularFileOpenDescription& description);

    [[nodiscard]] std::optional<RecordLockConflict> record_conflict(
        std::uint32_t permanent_file_id, RecordLockOwner owner,
        const RecordLockRange& request) const;
    [[nodiscard]] bool try_set_record_lock(std::uint32_t permanent_file_id,
        RecordLockOwner owner, const RecordLockRange& request,
        std::optional<AdvisoryLockWait> wait = std::nullopt);
    void unlock_record_lock(std::uint32_t permanent_file_id,
        RecordLockOwner owner, const RecordLockRange& range);
    void release_process_record_locks(std::uint32_t owner_pid);
    void cancel_wait(WaitNode& node);

private:
    struct FileLock {
        std::optional<std::uint64_t> exclusive_owner;
        std::set<std::uint64_t> shared_owners;
    };

    struct OwnedRecordLock : RecordLockRange {
        RecordLockOwner owner;
    };

    struct FlockRequest {
        std::uint64_t owner;
        AdvisoryLockKind kind;
    };
    struct RecordRequest {
        RecordLockOwner owner;
        RecordLockRange range;
    };
    [[nodiscard]] bool try_acquire_locked(std::uint32_t file,
        std::uint64_t owner, AdvisoryLockKind kind);
    [[nodiscard]] bool try_set_record_lock_locked(std::uint32_t file,
        RecordLockOwner owner, const RecordLockRange& request);
    void grant_flocks_locked(std::uint32_t file);
    void grant_record_locks_locked(std::uint32_t file);

    WaitQueue& waitq_;
    std::unordered_map<WaitNode*, std::variant<FlockRequest, RecordRequest>> waiters_;
    mutable std::mutex mutex_;
    std::uint64_t next_description_identifier_ { 1 };
    std::map<std::uint32_t, FileLock> locks_;
    std::map<std::uint32_t, std::vector<OwnedRecordLock>> record_locks_;
};

} // namespace ilemu::bsd
