// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement guest flock and process/open-description byte-range locking.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_descrip.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_lockf.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-2782.1.97/bsd/kern/kern_descrip.c

#include "filesystem/bsd_file_lock.hpp"
#include "foundation/open_path_cache.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"
#include "fsevent_info.hpp"

#include <algorithm>
#include <limits>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <dynarmic/interface/A32/a32.h>

#include "../support.hpp"

namespace ilemu::bsd {
namespace {

    bool ranges_overlap(const RecordLockRange& lhs, const RecordLockRange& rhs)
    {
        const auto lhs_before_rhs = lhs.end && *lhs.end <= rhs.start;
        const auto rhs_before_lhs = rhs.end && *rhs.end <= lhs.start;
        return !lhs_before_rhs && !rhs_before_lhs;
    }

    bool locks_conflict(AdvisoryLockKind lhs, AdvisoryLockKind rhs)
    {
        return lhs == AdvisoryLockKind::Exclusive ||
               rhs == AdvisoryLockKind::Exclusive;
    }

} // namespace

RegularFileOpenDescription::RegularFileOpenDescription(std::uint64_t identifier,
    std::uint32_t permanent_file_id, int host_descriptor,
    std::weak_ptr<AdvisoryFileLockRegistry> lock_registry)
    : identifier_ { identifier }
    , permanent_file_id_ { permanent_file_id }
    , host_descriptor_ { host_descriptor }
    , lock_registry_ { std::move(lock_registry) }
{
    // An open object's type is immutable, even after rename or unlink.
    // Cache it once so mmap validation needs no host filesystem operation.
    struct stat status { };
    regular_file_ = host_descriptor_ >= 0 &&
        ::fstat(host_descriptor_, &status) == 0 && S_ISREG(status.st_mode);
}

RegularFileOpenDescription::~RegularFileOpenDescription()
{
    // Like fileglob's FWASWRITTEN, this survives dup/fork/SCM_RIGHTS and
    // outstanding I/O references. Report only when the last holder closes.
    if (written_ && final_close_handler_ && host_descriptor_ >= 0)
        final_close_handler_(host_descriptor_, close_owner_);
    if (const auto registry = lock_registry_.lock()) {
        registry->release(*this);
        registry->unlock_record_lock(permanent_file_id_,
            RecordLockOwner::open_description(identifier_),
            { AdvisoryLockKind::Shared, 0, std::nullopt });
    }
    if (host_descriptor_ >= 0) {
        forget_open_path(host_descriptor_);
        static_cast<void>(::close(host_descriptor_));
    }
}

std::shared_ptr<RegularFileOpenDescription> AdvisoryFileLockRegistry::open(
    std::uint32_t permanent_file_id, int host_descriptor)
{
    std::lock_guard lock { mutex_ };
    return std::make_shared<RegularFileOpenDescription>(
        next_description_identifier_++, permanent_file_id, host_descriptor,
        weak_from_this());
}

bool AdvisoryFileLockRegistry::try_acquire(
    const RegularFileOpenDescription& description, AdvisoryLockKind kind)
{
    std::lock_guard lock { mutex_ };
    auto& file_lock = locks_[description.permanent_file_id()];
    const auto owner = description.identifier();

    if (kind == AdvisoryLockKind::Shared) {
        if (file_lock.exclusive_owner && *file_lock.exclusive_owner != owner)
            return false;
        const bool downgraded = file_lock.exclusive_owner.has_value();
        file_lock.exclusive_owner.reset();
        file_lock.shared_owners.insert(owner);
        if (downgraded && notify_)
            notify_(description.permanent_file_id());
        return true;
    }

    if ((file_lock.exclusive_owner && *file_lock.exclusive_owner != owner) ||
        (!file_lock.shared_owners.empty() &&
            !(file_lock.shared_owners.size() == 1 &&
                file_lock.shared_owners.contains(owner)))) {
        return false;
    }
    file_lock.shared_owners.erase(owner);
    file_lock.exclusive_owner = owner;
    return true;
}

bool AdvisoryFileLockRegistry::has_locks_for_close(
    const RegularFileOpenDescription& description,
    std::optional<std::uint32_t> closing_pid) const
{
    std::lock_guard lock { mutex_ };
    const auto file = description.permanent_file_id();
    const auto owner = description.identifier();
    if (const auto flock = locks_.find(file); flock != locks_.end() &&
        (flock->second.exclusive_owner == owner ||
            flock->second.shared_owners.contains(owner)))
        return true;
    const auto records = record_locks_.find(file);
    return records != record_locks_.end() &&
        std::any_of(records->second.begin(), records->second.end(),
            [&](const auto& record) {
                return record.owner == RecordLockOwner::open_description(owner) ||
                    (closing_pid && record.owner == RecordLockOwner::process(*closing_pid));
            });
}

void AdvisoryFileLockRegistry::release(
    const RegularFileOpenDescription& description)
{
    std::lock_guard lock { mutex_ };
    const auto found = locks_.find(description.permanent_file_id());
    if (found == locks_.end())
        return;
    const auto owner = description.identifier();
    const bool exclusive = found->second.exclusive_owner == owner;
    if (exclusive)
        found->second.exclusive_owner.reset();
    if ((found->second.shared_owners.erase(owner) || exclusive) && notify_)
        notify_(description.permanent_file_id());
    if (!found->second.exclusive_owner && found->second.shared_owners.empty())
        locks_.erase(found);
}

std::optional<RecordLockConflict> AdvisoryFileLockRegistry::record_conflict(
    std::uint32_t permanent_file_id, RecordLockOwner owner,
    const RecordLockRange& request) const
{
    std::lock_guard lock { mutex_ };
    const auto file = record_locks_.find(permanent_file_id);
    if (file == record_locks_.end())
        return std::nullopt;
    for (const auto& candidate : file->second) {
        if (candidate.owner != owner &&
            ranges_overlap(candidate, request) &&
            locks_conflict(candidate.kind, request.kind)) {
            return RecordLockConflict { candidate, candidate.owner.reported_pid() };
        }
    }
    return std::nullopt;
}

bool AdvisoryFileLockRegistry::try_set_record_lock(
    std::uint32_t permanent_file_id, RecordLockOwner owner,
    const RecordLockRange& request)
{
    std::lock_guard lock { mutex_ };
    auto& file = record_locks_[permanent_file_id];
    for (const auto& candidate : file) {
        if (candidate.owner != owner &&
            ranges_overlap(candidate, request) &&
            locks_conflict(candidate.kind, request.kind)) {
            return false;
        }
    }

    // POSIX replaces the caller's locks only within the requested byte range.
    // Preserve any non-overlapping prefix/suffix when changing lock type.
    std::vector<OwnedRecordLock> replacement;
    replacement.reserve(file.size() + 1U);
    bool downgraded = false;
    for (const auto& candidate : file) {
        if (candidate.owner != owner ||
            !ranges_overlap(candidate, request)) {
            replacement.push_back(candidate);
            continue;
        }
        downgraded |= candidate.kind == AdvisoryLockKind::Exclusive &&
            request.kind == AdvisoryLockKind::Shared;
        if (candidate.start < request.start) {
            replacement.push_back(OwnedRecordLock {
                { candidate.kind, candidate.start, request.start }, owner });
        }
        if (request.end && (!candidate.end || *request.end < *candidate.end)) {
            replacement.push_back(OwnedRecordLock {
                { candidate.kind, *request.end, candidate.end }, owner });
        }
    }
    replacement.push_back(OwnedRecordLock { request, owner });
    file = std::move(replacement);
    // A partial conversion to shared can admit another reader.
    if (downgraded && notify_)
        notify_(permanent_file_id);
    return true;
}

void AdvisoryFileLockRegistry::unlock_record_lock(
    std::uint32_t permanent_file_id, RecordLockOwner owner,
    const RecordLockRange& range)
{
    std::lock_guard lock { mutex_ };
    const auto found = record_locks_.find(permanent_file_id);
    if (found == record_locks_.end())
        return;
    std::vector<OwnedRecordLock> replacement;
    replacement.reserve(found->second.size() + 1U);
    bool released = false;
    for (const auto& candidate : found->second) {
        if (candidate.owner != owner ||
            !ranges_overlap(candidate, range)) {
            replacement.push_back(candidate);
            continue;
        }
        released = true;
        if (candidate.start < range.start) {
            replacement.push_back(OwnedRecordLock {
                { candidate.kind, candidate.start, range.start }, owner });
        }
        if (range.end && (!candidate.end || *range.end < *candidate.end)) {
            replacement.push_back(OwnedRecordLock {
                { candidate.kind, *range.end, candidate.end }, owner });
        }
    }
    if (replacement.empty()) {
        record_locks_.erase(found);
    } else {
        found->second = std::move(replacement);
    }
    if (released && notify_)
        notify_(permanent_file_id);
}

void AdvisoryFileLockRegistry::release_process_record_locks(
    std::uint32_t owner_pid)
{
    std::lock_guard lock { mutex_ };
    for (auto file = record_locks_.begin(); file != record_locks_.end();) {
        const auto released = std::erase_if(file->second, [owner_pid](const auto& candidate) {
            return candidate.owner == RecordLockOwner::process(owner_pid);
        });
        if (released && notify_)
            notify_(file->first);
        if (file->second.empty()) {
            file = record_locks_.erase(file);
        } else {
            ++file;
        }
    }
}

} // namespace ilemu::bsd

namespace ilemu {
namespace {

    struct GuestRecordLock {
        std::int64_t start { };
        std::int64_t length { };
        std::uint32_t pid { };
        std::uint16_t type { };
        std::uint16_t whence { };
    };

    std::optional<GuestRecordLock> read_guest_record_lock(
        AddressSpace& memory, std::uint32_t address)
    {
        const auto start =
            memory.read64(address + darwin::record_lock::start_offset);
        const auto length =
            memory.read64(address + darwin::record_lock::length_offset);
        const auto pid =
            memory.read32(address + darwin::record_lock::pid_offset);
        const auto type =
            memory.read16(address + darwin::record_lock::type_offset);
        const auto whence =
            memory.read16(address + darwin::record_lock::whence_offset);
        if (!start || !length || !pid || !type || !whence)
            return std::nullopt;
        return GuestRecordLock { static_cast<std::int64_t>(*start),
            static_cast<std::int64_t>(*length), *pid, *type, *whence };
    }

} // namespace

std::shared_ptr<bsd::RegularFileOpenDescription>
CompatibilityKernel::ensure_regular_file_open_description(std::uint32_t fd)
{
    if (const auto found = regular_file_open_descriptions_.find(fd);
        found != regular_file_open_descriptions_.end()) {
        return found->second;
    }
    const auto file = file_descriptors_.find(fd);
    if (file == file_descriptors_.end())
        return { };
    const auto guest_flags = file_status_flags_.contains(fd)
                                 ? file_status_flags_.at(fd)
                                 : darwin::open_flag::read_only;
    const auto access = guest_flags & darwin::open_flag::access_mode;
    const std::shared_lock lock { shared_state_->filesystem_mutex };
    auto description = open_file_description_locked(file->second, access);
    if (description)
        regular_file_open_descriptions_.emplace(fd, description);
    return description;
}

std::shared_ptr<bsd::RegularFileOpenDescription>
CompatibilityKernel::open_file_description_locked(
    const std::filesystem::path& host, std::uint32_t access)
{
    const auto host_access = access == darwin::open_flag::write_only ? O_WRONLY
                             : access == darwin::open_flag::read_write
                                 ? O_RDWR
                                 : O_RDONLY;
    struct PendingFile {
        int descriptor;
        ~PendingFile()
        {
            if (descriptor >= 0)
                ::close(descriptor);
        }
    } file_handle { ::open(host.c_str(), host_access | O_CLOEXEC) };
    if (file_handle.descriptor < 0)
        return { };
    // Resolve catalog identity on the opened vnode. A rename between a
    // path lookup and open must not associate its locks with a replacement.
    auto metadata = hfs_metadata_.query(host, true, false,
        file_handle.descriptor, hfs::MetadataQueryFields::Identity);
    if (!metadata)
        return { };
    apply_volume_metadata_locked(*metadata);
    auto description = shared_state_->advisory_file_locks->open(
        metadata->permanent_id, file_handle.descriptor);
    file_handle.descriptor = -1;
    description->set_volume_identity(metadata->device_number, metadata->filesystem_type);
    description->set_close_owner(process_.pid);
    if (description->is_regular_file() && access == darwin::open_flag::read_only)
        bind_open_path(description->host_descriptor(), rootfs_, host,
            metadata->host_identity[0], metadata->host_identity[1]);
    if (description->is_regular_file() && access != darwin::open_flag::read_only)
        description->set_final_close_handler(
        [weak_state = std::weak_ptr { shared_state_ }, root = rootfs_,
            fallback = host, provider = hfs_metadata_,
            device = metadata->device_number,
            filesystem_type = metadata->filesystem_type](
            int descriptor, std::uint32_t pid) {
            const auto state = weak_state.lock();
            if (!state || !state->fsevents.interested(FseventType::ContentModified))
                return;
            auto path = fallback;
            std::error_code error;
#if defined(__linux__)
            const auto current = std::filesystem::read_symlink(
                "/proc/self/fd/" + std::to_string(descriptor), error);
            if (!error) {
                auto name = current.native();
                struct stat status {};
                constexpr std::string_view deleted_suffix { " (deleted)" };
                if (::fstat(descriptor, &status) == 0 && status.st_nlink == 0 &&
                    name.ends_with(deleted_suffix))
                    name.resize(name.size() - deleted_suffix.size());
                path = std::move(name);
            }
#elif defined(__APPLE__)
            std::array<char, 1024> current {};
            if (::fcntl(descriptor, F_GETPATH, current.data()) == 0)
                path = current.data();
#endif
            auto relative = path.lexically_relative(root);
            if (relative.empty() || *relative.begin() == "..") {
                error.clear();
                const auto canonical_root = std::filesystem::weakly_canonical(root, error);
                if (error)
                    return;
                relative = path.lexically_relative(canonical_root);
                if (relative.empty() || *relative.begin() == "..")
                    return;
                path = root / relative;
            }
            auto vnode = provider.query(path, true, false, descriptor,
                hfs::MetadataQueryFields::Stat);
            if (!vnode)
                return;
            {
                const std::shared_lock lock { state->filesystem_mutex };
                if (const auto update = state->hfs_metadata_overrides.find(vnode->host_identity);
                    update != state->hfs_metadata_overrides.end())
                    hfs::MetadataProvider::apply_override(*vnode, update->second);
                // A mount over this pathname cannot change an already open
                // vnode's volume. Its descriptor and Guest identity stay live.
                vnode->device_number = device;
                vnode->filesystem_type = filesystem_type;
            }
            publish_fsevent_record(*state, root, FseventType::ContentModified,
                pid, path, {}, make_fsevent_file_info(*vnode));
        });
    return description;
}

void CompatibilityKernel::release_record_locks_for_descriptor(std::uint32_t fd)
{
    const auto description = regular_file_open_descriptions_.find(fd);
    if (description != regular_file_open_descriptions_.end()) {
        shared_state_->advisory_file_locks->unlock_record_lock(
            description->second->permanent_file_id(),
            bsd::RecordLockOwner::process(process_.pid),
            bsd::RecordLockRange {
                bsd::AdvisoryLockKind::Shared, 0, std::nullopt });
        return;
    }
    if (file_descriptors_.contains(fd)) {
        if (const auto created = ensure_regular_file_open_description(fd)) {
            shared_state_->advisory_file_locks->unlock_record_lock(
                created->permanent_file_id(),
                bsd::RecordLockOwner::process(process_.pid),
                bsd::RecordLockRange {
                    bsd::AdvisoryLockKind::Shared, 0, std::nullopt });
        }
    }
}

bool CompatibilityKernel::dispatch_bsd_record_locking(
    Cpu& cpu, std::uint32_t command, bool thread_only)
{
    // F_SETLKWTIMEOUT uses the same flocktimeout as the later OFD command,
    // but its locks are owned by the process and released on close.
    constexpr std::uint32_t set_record_lock_timeout = 10;
    const bool timed_posix = command == set_record_lock_timeout &&
        shared_state_->darwin_version >= DarwinGeneration::Ios7;
    const bool ofd = command == darwin::fcntl_command::set_ofd_lock ||
                     command == darwin::fcntl_command::set_ofd_lock_wait ||
                     command == darwin::fcntl_command::get_ofd_lock ||
                     command == darwin::fcntl_command::set_ofd_lock_timeout;
    const bool query = command == darwin::fcntl_command::get_record_lock ||
                       command == darwin::fcntl_command::get_ofd_lock;
    if (!ofd && !timed_posix && !query &&
        command != darwin::fcntl_command::set_record_lock &&
        command != darwin::fcntl_command::set_record_lock_wait) {
        return false;
    }

    auto fd = cpu.registers()[0];
    if (const auto duplicate = duplicated_descriptors_.find(fd);
        duplicate != duplicated_descriptors_.end()) {
        fd = duplicate->second;
    }
    const auto file = file_descriptors_.find(fd);
    const auto description = ensure_regular_file_open_description(fd);
    if (file == file_descriptors_.end() || !description) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return true;
    }

    const auto address = cpu.registers()[2];
    const bool timed = timed_posix || command == darwin::fcntl_command::set_ofd_lock_timeout;
    const auto argument_size = darwin::record_lock::size + (timed ? 8U : 0U);
    if (address > UINT32_MAX - (argument_size - 1U)) {
        bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    const auto guest = read_guest_record_lock(memory_, address);
    if (!guest) {
        bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    if (guest->type != darwin::record_lock::read &&
        guest->type != darwin::record_lock::write &&
        guest->type != darwin::record_lock::unlock) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    if (query && guest->type == darwin::record_lock::unlock) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }

    std::int64_t base = 0;
    switch (guest->whence) {
    case 0: // SEEK_SET
        break;
    case 1: { // SEEK_CUR
        const auto current = file_offsets_.find(fd);
        if (current == file_offsets_.end() ||
            current->second > static_cast<std::uint64_t>(
                                  std::numeric_limits<std::int64_t>::max())) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        base = static_cast<std::int64_t>(current->second);
        break;
    }
    case 2: { // SEEK_END
        std::error_code error;
        const auto size = std::filesystem::file_size(file->second, error);
        if (error || size > static_cast<std::uint64_t>(
                                std::numeric_limits<std::int64_t>::max())) {
            bsd_error(cpu, darwin::error::io);
            return true;
        }
        base = static_cast<std::int64_t>(size);
        break;
    }
    default:
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    if (guest->start == std::numeric_limits<std::int64_t>::min() ||
        (guest->start > 0 &&
            base > std::numeric_limits<std::int64_t>::max() - guest->start) ||
        (guest->start < 0 && base < -guest->start)) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    auto start = base + guest->start;
    auto length = guest->length;
    if (start < 0 || length == std::numeric_limits<std::int64_t>::min()) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    if (length < 0) {
        if (start < -length) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        start += length;
        length = -length;
    }
    if (length > 0 &&
        start > std::numeric_limits<std::int64_t>::max() - length) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }

    std::optional<std::uint64_t> deadline;
    if (timed) {
        // ARM32 flocktimeout appends an eight-byte timespec to flock.
        const auto seconds = memory_.read32(address + darwin::record_lock::size);
        const auto nanoseconds = memory_.read32(address + darwin::record_lock::size + 4U);
        if (!seconds || !nanoseconds) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
        if (static_cast<std::int32_t>(*seconds) < 0 || *nanoseconds >= 1'000'000'000U) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return true;
        }
        // XNU msleep treats a zero timespec as an indefinite wait.
        if (*seconds != 0 || *nanoseconds != 0) {
            const auto interval = static_cast<std::uint64_t>(*seconds) *
                                  1'000'000'000ULL + *nanoseconds;
            const auto now = shared_state_->clock.now();
            deadline = interval > std::numeric_limits<std::uint64_t>::max() - now
                ? std::numeric_limits<std::uint64_t>::max() : now + interval;
        }
    }

    const auto kind = guest->type == darwin::record_lock::write
                          ? bsd::AdvisoryLockKind::Exclusive
                          : bsd::AdvisoryLockKind::Shared;
    const bsd::RecordLockRange range { kind, static_cast<std::uint64_t>(start),
        length == 0
            ? std::nullopt
            : std::optional { static_cast<std::uint64_t>(start + length) } };
    const auto permanent_file_id = description->permanent_file_id();
    const auto owner = ofd
        ? bsd::RecordLockOwner::open_description(description->identifier())
        : bsd::RecordLockOwner::process(process_.pid);

    if (query) {
        if (!memory_.accessible(
                address, darwin::record_lock::size, MemoryPermission::Write)) {
            bsd_error(cpu, bsd_support::bad_address);
            return true;
        }
        const auto conflict =
            shared_state_->advisory_file_locks->record_conflict(
                permanent_file_id, owner, range);
        if (!conflict) {
            static_cast<void>(
                memory_.write16(address + darwin::record_lock::type_offset,
                    darwin::record_lock::unlock));
        } else {
            const auto conflict_length =
                conflict->end ? *conflict->end - conflict->start : 0;
            static_cast<void>(memory_.write64(
                address + darwin::record_lock::start_offset, conflict->start));
            static_cast<void>(memory_.write64(
                address + darwin::record_lock::length_offset, conflict_length));
            static_cast<void>(
                memory_.write32(address + darwin::record_lock::pid_offset,
                    conflict->owner_pid));
            static_cast<void>(
                memory_.write16(address + darwin::record_lock::type_offset,
                    conflict->kind == bsd::AdvisoryLockKind::Exclusive
                        ? darwin::record_lock::write
                        : darwin::record_lock::read));
            static_cast<void>(memory_.write16(
                address + darwin::record_lock::whence_offset, 0));
        }
        bsd_success(cpu, 0);
        return true;
    }

    if (guest->type == darwin::record_lock::unlock) {
        shared_state_->advisory_file_locks->unlock_record_lock(
            permanent_file_id, owner, range);
        if (!poll_gate_.attached())
            shared_state_->note_io_event_transition();
        output_.write("[vfs] fcntl unlock pid=" + std::to_string(process_.pid) +
                      " fd=" + std::to_string(fd) + "\n");
        bsd_success(cpu, 0);
        return true;
    }

    const auto access_flags = file_status_flags_.contains(fd)
                                  ? file_status_flags_.at(fd)
                                  : darwin::open_flag::read_only;
    const auto access_mode = access_flags & darwin::open_flag::access_mode;
    if ((kind == bsd::AdvisoryLockKind::Shared &&
            access_mode == darwin::open_flag::write_only) ||
        (kind == bsd::AdvisoryLockKind::Exclusive &&
            access_mode == darwin::open_flag::read_only)) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return true;
    }
    if (shared_state_->advisory_file_locks->try_set_record_lock(
            permanent_file_id, owner, range)) {
        output_.write(
            "[vfs] fcntl lock pid=" + std::to_string(process_.pid) +
            " fd=" + std::to_string(fd) + " mode=" +
            (kind == bsd::AdvisoryLockKind::Exclusive ? "write" : "read") +
            "\n");
        bsd_success(cpu, 0);
        return true;
    }
    if (command == darwin::fcntl_command::set_record_lock ||
        command == darwin::fcntl_command::set_ofd_lock) {
        bsd_error(cpu, bsd_support::would_block);
        return true;
    }

    if (thread_only)
        return false;
    record_bsd_sleep();
    pending_record_locks_[cpu.processor_id()] =
        PendingRecordLock { fd, permanent_file_id, range, cpu.processor_id(),
            owner, description, deadline };
    process_.waiting_for_events = true;
    output_.write("[vfs] fcntl lock wait pid=" + std::to_string(process_.pid) +
                  " fd=" + std::to_string(fd) + "\n");
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
    return true;
}

bool CompatibilityKernel::dispatch_bsd_filesystem_locking(
    Cpu& cpu, std::uint32_t number)
{
    if (number != darwin::syscall::flock)
        return false;

    const auto fd = cpu.registers()[0];
    const auto how = cpu.registers()[1];
    const auto description = ensure_regular_file_open_description(fd);
    if (!description) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return true;
    }

    if ((how & darwin::flock_operation::unlock) != 0) {
        shared_state_->advisory_file_locks->release(*description);
        if (!poll_gate_.attached())
            shared_state_->note_io_event_transition();
        output_.write("[vfs] flock unlock pid=" + std::to_string(process_.pid) +
                      " fd=" + std::to_string(fd) + "\n");
        bsd_success(cpu, 0);
        return true;
    }

    const auto kind = (how & darwin::flock_operation::exclusive) != 0
                          ? std::optional { bsd::AdvisoryLockKind::Exclusive }
                      : (how & darwin::flock_operation::shared) != 0
                          ? std::optional { bsd::AdvisoryLockKind::Shared }
                          : std::nullopt;
    if (!kind) {
        // Darwin 8's flock implementation returns EBADF when neither lock mode
        // bit is present, even though later APIs often use EINVAL here.
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return true;
    }

    if (shared_state_->advisory_file_locks->try_acquire(*description, *kind)) {
        output_.write(
            "[vfs] flock acquired pid=" + std::to_string(process_.pid) +
            " fd=" + std::to_string(fd) + " mode=" +
            (*kind == bsd::AdvisoryLockKind::Exclusive ? "exclusive"
                                                       : "shared") +
            "\n");
        bsd_success(cpu, 0);
        return true;
    }

    if ((how & darwin::flock_operation::non_blocking) != 0) {
        bsd_error(cpu, bsd_support::would_block);
        return true;
    }

    record_bsd_sleep();
    pending_flocks_[cpu.processor_id()] =
        PendingFlock { fd, *kind, description, cpu.processor_id() };
    process_.waiting_for_events = true;
    output_.write("[vfs] flock wait pid=" + std::to_string(process_.pid) +
                  " fd=" + std::to_string(fd) + "\n");
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
    return true;
}

} // namespace ilemu
