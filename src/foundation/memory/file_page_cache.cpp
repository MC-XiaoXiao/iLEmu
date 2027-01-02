// SPDX-License-Identifier: GPL-3.0-or-later
//
// Cache file-backed guest pages while tracking host-file generations
// and writeback identity.

#include "foundation/file_page_cache.hpp"
#include "foundation/native_canonical_storage.hpp"
#include "foundation/open_path_cache.hpp"
#include "foundation/performance.hpp"
#include "foundation/prepared_file_pages.hpp"
#include "foundation/shared_file_writeback.hpp"
#include "../native_file_visibility.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <list>
#include <limits>
#include <string_view>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif
#endif

namespace ilemu {
namespace {

    std::atomic<std::uint64_t> global_shared_write_tracking_epoch { };
    std::atomic<std::uint64_t> global_shared_execution_generation { };
    std::atomic<std::uint64_t> tracked_write_generation { };
    std::mutex tracked_write_mutex;
    std::array<std::uint64_t, 64> tracked_writes {};
    std::atomic<std::uint64_t> next_reservation_identity { 1 };
    std::atomic<std::size_t> live_page_backings { };

    [[nodiscard]] int open_file_descriptor(const std::filesystem::path& path)
    {
        auto descriptor = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (descriptor < 0) {
            descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        }
        return descriptor;
    }

    [[nodiscard]] bool reusable_pager_descriptor(int descriptor)
    {
        const auto flags = ::fcntl(descriptor, F_GETFL);
        return flags >= 0 && (flags & O_ACCMODE) == O_RDWR &&
               (flags & O_APPEND) == 0;
    }

    [[nodiscard]] int open_mapping_descriptor(
        const std::filesystem::path& path, int source_descriptor)
    {
        if (source_descriptor < 0)
            return open_file_descriptor(path);
        if (reusable_pager_descriptor(source_descriptor))
            return ::fcntl(source_descriptor, F_DUPFD_CLOEXEC, 0);
#if defined(__linux__)
        // Reopen the pinned object, not its potentially replaced pathname.
        // Preserve pager access independently of the guest descriptor mode;
        // guest protection checks precede preparation.
        const auto reopened = open_file_descriptor(
            std::filesystem::path { "/proc/self/fd" } /
            std::to_string(source_descriptor));
        if (reopened >= 0)
            return reopened;
#endif
        return ::fcntl(source_descriptor, F_DUPFD_CLOEXEC, 0);
    }

    [[nodiscard]] std::filesystem::file_time_type file_time_from_stat(
        const struct stat& file_stat)
    {
        using namespace std::chrono;
        const auto duration = seconds { file_stat.st_mtim.tv_sec } +
                              nanoseconds { file_stat.st_mtim.tv_nsec };
        return std::filesystem::file_time_type {
            duration_cast<std::filesystem::file_time_type::duration>(duration)
        };
    }

    [[nodiscard]] GuestFileGeneration generation_from_stat(
        const struct stat& file_stat)
    {
        return GuestFileGeneration { static_cast<std::uint64_t>(
                                         file_stat.st_dev),
            static_cast<std::uint64_t>(file_stat.st_ino),
            static_cast<std::uint64_t>(file_stat.st_size),
            static_cast<std::int64_t>(file_stat.st_mtim.tv_sec),
            static_cast<std::int64_t>(file_stat.st_mtim.tv_nsec),
            static_cast<std::int64_t>(file_stat.st_ctim.tv_sec),
            static_cast<std::int64_t>(file_stat.st_ctim.tv_nsec) };
    }

    constexpr std::uint64_t shared_immutable_file_budget_bytes =
        std::uint64_t { 1 } * 1024U * 1024U * 1024U;

    using ImmutableViewKey = std::pair<GuestFileGeneration, ContentIdentity>;
    struct ImmutablePublisher {
        std::mutex mutex;
        std::map<ImmutableViewKey, std::weak_ptr<const ImmutableFileView>> views;
    };

    auto& immutable_publishers()
    {
        static std::array<ImmutablePublisher, 64> publishers;
        return publishers;
    }

    [[nodiscard]] std::filesystem::path shared_immutable_directory()
    {
        // Android sets this for the active container. libc++ can otherwise
        // choose /data/local/tmp, which is inaccessible to app UIDs.
        const char* root = std::getenv("ILEMU_SHARED_CACHE_DIR");
        if (!root || !*root) {
            root = std::getenv("TMPDIR");
#if defined(__ANDROID__)
            if (!root || !*root)
                return {};
#else
            if (!root || !*root || ::access(root, W_OK | X_OK) != 0)
                root = "/tmp";
#endif
        }
        return std::filesystem::path { root } /
               ("ilemu-shared-cache-" + std::to_string(::getuid()));
    }

    [[nodiscard]] std::filesystem::path shared_immutable_file_path(
        const ContentIdentity& content_identity, std::uint64_t byte_size)
    {
        const auto root = shared_immutable_directory();
        if (root.empty())
            return {};
        return root / (content_identity.hex() + "-" + std::to_string(byte_size) + ".bin");
    }

    [[nodiscard]] bool process_is_alive(std::uint64_t process_id)
    {
        if (process_id == 0U ||
            process_id >
                static_cast<std::uint64_t>(std::numeric_limits<pid_t>::max())) {
            return false;
        }
        if (::kill(static_cast<pid_t>(process_id), 0) == 0)
            return true;
        return errno == EPERM;
    }

    [[nodiscard]] bool has_live_shared_file_lease(
        const std::filesystem::path& backing_path)
    {
        const auto root = backing_path.parent_path();
        const auto prefix = backing_path.filename().string() + ".lease-";
        std::error_code error;
        for (const auto& entry :
            std::filesystem::directory_iterator(root, error)) {
            if (error)
                return true;
            const auto name = entry.path().filename().string();
            if (!name.starts_with(prefix))
                continue;
            const auto process_text = name.substr(prefix.size());
            const auto process_separator = process_text.find('-');
            const auto process_end = process_separator == std::string::npos
                                         ? process_text.size()
                                         : process_separator;
            std::uint64_t process_id { };
            const auto [end, parse_error] = std::from_chars(process_text.data(),
                process_text.data() + process_end, process_id);
            if (parse_error == std::errc { } &&
                end == process_text.data() + process_end &&
                process_is_alive(process_id)) {
                return true;
            }
            std::filesystem::remove(entry.path(), error);
            error.clear();
        }
        return false;
    }

    void reclaim_shared_immutable_files(const std::filesystem::path& incoming_path,
        std::uint64_t incoming_size)
    {
        struct Candidate {
            std::filesystem::path path;
            std::uint64_t bytes { };
            std::filesystem::file_time_type modified { };
        };
        std::vector<Candidate> candidates;
        std::uint64_t total_bytes = incoming_size;
        std::error_code error;
        for (const auto& entry :
            std::filesystem::directory_iterator(incoming_path.parent_path(), error)) {
            if (error)
                return;
            if (entry.path().extension() != ".bin" || entry.path() == incoming_path)
                continue;
            const auto size = entry.file_size(error);
            if (error) {
                error.clear();
                continue;
            }
            const auto modified = entry.last_write_time(error);
            if (error) {
                error.clear();
                continue;
            }
            candidates.push_back(Candidate { entry.path(), size, modified });
            total_bytes += size;
        }
        if (total_bytes <= shared_immutable_file_budget_bytes)
            return;
        std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& left, const Candidate& right) {
                return left.modified < right.modified;
            });
        for (const auto& candidate : candidates) {
            if (total_bytes <= shared_immutable_file_budget_bytes)
                break;
            if (has_live_shared_file_lease(candidate.path)) {
                continue;
            }
            if (std::filesystem::remove(candidate.path, error)) {
                total_bytes -= candidate.bytes;
            }
            error.clear();
        }
    }

    [[nodiscard]] bool write_all(
        int descriptor, const std::byte* data, std::size_t size)
    {
        std::size_t written = 0;
        while (written < size) {
            const auto count = ::write(descriptor,
                reinterpret_cast<const char*>(data + written), size - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                return false;
            written += static_cast<std::size_t>(count);
        }
        return true;
    }

    // The content stripe is held through publication. Keep the winning inode
    // so an evicted descriptor can be reacquired by an existing view.
    [[nodiscard]] bool publish_immutable_temporary(
        const std::filesystem::path& temporary, const std::filesystem::path& backing_path)
    {
        if (::link(temporary.c_str(), backing_path.c_str()) == 0 || errno == EEXIST)
            return true;
        if (errno != EACCES && errno != EPERM && errno != EXDEV && errno != ENOSYS)
            return false;

        // Android app domains may deny hard links even within the same cache.
#ifdef SYS_renameat2
        if (::syscall(SYS_renameat2, AT_FDCWD, temporary.c_str(), AT_FDCWD,
                backing_path.c_str(), RENAME_NOREPLACE) == 0 || errno == EEXIST)
            return true;
        if (errno != ENOSYS && errno != EINVAL && errno != EPERM && errno != EACCES)
            return false;
#endif
        struct stat existing {};
        if (::lstat(backing_path.c_str(), &existing) == 0)
            return true;
        if (errno != ENOENT)
            return false;
        return ::rename(temporary.c_str(), backing_path.c_str()) == 0 || errno == EEXIST;
    }

    [[nodiscard]] bool copy_immutable_source(int source, int destination,
        const GuestFileGeneration& generation)
    {
        struct stat st {};
        if (::fstat(source, &st) != 0 || !S_ISREG(st.st_mode) ||
            generation_from_stat(st) != generation)
            return false;
#if defined(FICLONE)
        if (::ioctl(destination, FICLONE, source) != 0)
#endif
        {
            if (::ftruncate(destination, 0) != 0 || ::lseek(destination, 0, SEEK_SET) < 0)
                return false;
            std::vector<std::byte> buffer(std::min<std::uint64_t>(
                generation.file_size, 1024U * 1024U));
            std::uint64_t offset = 0;
            while (offset < generation.file_size) {
                const auto requested = static_cast<std::size_t>(std::min<std::uint64_t>(
                    buffer.size(), generation.file_size - offset));
                ssize_t count;
                do {
                    count = ::pread(source, buffer.data(), requested, static_cast<off_t>(offset));
                } while (count < 0 && errno == EINTR);
                if (count != static_cast<ssize_t>(requested) ||
                    !write_all(destination, buffer.data(), requested))
                    return false;
                offset += requested;
            }
        }
        return ::fstat(source, &st) == 0 && generation_from_stat(st) == generation;
    }

    [[nodiscard]] bool create_shared_immutable_file(
        const std::filesystem::path& source_path, const GuestFileGeneration& generation,
        const std::filesystem::path& backing_path, std::span<const std::byte> generated)
    {
        const auto root = backing_path.parent_path();
        std::error_code error;
        std::filesystem::create_directories(root, error);
        if (error || ::chmod(root.c_str(), 0700) != 0)
            return false;

        // Make room before copying. A large dyld cache can hit the host quota
        // before publication if eviction waits until the copy is complete.
        reclaim_shared_immutable_files(backing_path, generation.file_size);
        auto temporary = backing_path.string() + ".tmp-XXXXXX";
        const int fd = ::mkostemp(temporary.data(), O_CLOEXEC);
        if (fd < 0)
            return false;
        bool copied = false;
        if (!generated.empty()) {
            copied = write_all(fd, generated.data(), generated.size());
        } else {
            int source;
            do {
                source = ::open(source_path.c_str(), O_RDONLY | O_CLOEXEC);
            } while (source < 0 && errno == EINTR);
            if (source >= 0) {
                copied = copy_immutable_source(source, fd, generation);
                ::close(source);
            }
        }
        // This cache is disposable. Complete and seal the file before making
        // its final name visible, without a synchronous storage flush per image.
        const bool sealed = copied && ::fchmod(fd, 0444) == 0;
        const bool closed = ::close(fd) == 0;
        const bool published = sealed && closed &&
            publish_immutable_temporary(temporary, backing_path);
        ::unlink(temporary.c_str());
        return published;
    }

    [[nodiscard]] bool same_file_stat(
        const struct stat& first, const struct stat& second)
    {
        return generation_from_stat(first) == generation_from_stat(second);
    }

    [[nodiscard]] std::string stable_path(const std::filesystem::path& path)
    {
        std::error_code error;
        const auto canonical = std::filesystem::canonical(path, error);
        return (error ? path.lexically_normal() : canonical).string();
    }

    [[nodiscard]] std::string namespace_path(const std::filesystem::path& path)
    {
        std::error_code error;
        const auto absolute = std::filesystem::absolute(path, error);
        return (error ? path : absolute).lexically_normal().string();
    }

    struct GlobalIdentityRecord {
        GuestFileGeneration generation;
        std::optional<std::uint64_t> generation_revision;
        ContentIdentity content_identity;
        std::weak_ptr<GuestFileIoState> io_state;
        std::list<std::string>::iterator lru_position;
    };

    struct GlobalIdentityFlight {
        GuestFileGeneration generation;
        std::optional<std::uint64_t> generation_revision;
        std::mutex mutex;
        std::condition_variable condition;
        bool complete { };
        bool computed { };
        std::optional<ContentIdentity> content_identity;
    };

    std::mutex global_identity_mutex;
    std::map<std::string, GlobalIdentityRecord> global_identities;
    // A secondary index into the same bounded LRU. Hard links can reuse the
    // digest, but never borrow another path's pager or namespace revision.
    // The full descriptor generation includes nanosecond mtime AND ctime.
    std::map<GuestFileGeneration, decltype(global_identities)::iterator> identities_by_generation;
    std::list<std::string> global_identity_lru;
    std::map<std::string, std::shared_ptr<GlobalIdentityFlight>>
        global_identity_flights;

    constexpr std::size_t maximum_global_identity_entries = 32U * 1024U;

    struct ImmutableSnapshotKey {
        GuestFileGeneration generation;
        ContentIdentity content_identity;
        std::uint64_t byte_size { };
        std::uint64_t layout_tag { };
        ImmutableSnapshotKind kind { ImmutableSnapshotKind::RuntimeHot };

        friend constexpr auto operator<=>(
            const ImmutableSnapshotKey&, const ImmutableSnapshotKey&) = default;
    };

    struct ImmutableSnapshotRecord {
        std::shared_ptr<const std::vector<std::byte>> snapshot;
        std::uint64_t byte_size { };
        std::list<ImmutableSnapshotKey>::iterator lru_position;
    };

    // The LRU owns only a short reparse window. Keep a weak index for
    // snapshots still held by mappings, even if larger than the budget.
    std::map<ImmutableSnapshotKey, std::weak_ptr<const std::vector<std::byte>>> live_snapshots;
    constexpr std::uint64_t maximum_immutable_snapshot_bytes =
        std::uint64_t { 16 } * 1024U * 1024U;
    constexpr std::uint64_t minimum_immutable_snapshot_bytes =
        std::uint64_t { 8 } * 1024U * 1024U;
    constexpr std::uint64_t immutable_snapshot_budget_divisor = 32U;
    constexpr std::uint64_t immutable_snapshot_available_divisor = 8U;
    constexpr std::uint64_t immutable_snapshot_scan_fraction = 4U;
    constexpr std::uint64_t immutable_snapshot_entry_granularity =
        std::uint64_t { 64 } * 1024U;
    constexpr std::size_t minimum_immutable_snapshot_entries = 128U;
    constexpr std::size_t maximum_immutable_snapshot_entries = 4096U;
    std::mutex immutable_snapshot_mutex;
    std::map<ImmutableSnapshotKey, ImmutableSnapshotRecord> immutable_snapshots;
    std::list<ImmutableSnapshotKey> immutable_snapshot_lru;
    std::uint64_t immutable_snapshot_bytes { };
    std::uint64_t immutable_snapshot_runtime_hot_entries { };
    std::uint64_t immutable_snapshot_runtime_hot_bytes { };
    std::uint64_t immutable_snapshot_catalog_scan_entries { };
    std::uint64_t immutable_snapshot_catalog_scan_bytes { };
    std::uint64_t immutable_snapshot_hits { };
    std::uint64_t immutable_snapshot_evictions { };

    struct ImmutableSnapshotLimits {
        std::uint64_t bytes { };
        std::uint64_t catalog_scan_bytes { };
        std::size_t entries { };
    };

    [[nodiscard]] std::optional<std::uint64_t> read_uint64_file(
        const char* path)
    {
        std::ifstream input { path };
        std::string value;
        if (!(input >> value) || value == "max")
            return std::nullopt;
        std::uint64_t result { };
        const auto [end, error] =
            std::from_chars(value.data(), value.data() + value.size(), result);
        if (error != std::errc { } || end != value.data() + value.size())
            return std::nullopt;
        return result;
    }

    [[nodiscard]] std::optional<std::uint64_t> proc_meminfo_bytes(
        std::string_view wanted_key)
    {
        std::ifstream input { "/proc/meminfo" };
        std::string key;
        std::uint64_t value { };
        std::string unit;
        while (input >> key >> value >> unit) {
            if (key != wanted_key)
                continue;
            if (unit == "kB" &&
                value <= std::numeric_limits<std::uint64_t>::max() / 1024U)
                return value * 1024U;
            return value;
        }
        return std::nullopt;
    }

    struct HostMemoryAvailability {
        std::uint64_t total_bytes { };
        std::uint64_t available_bytes { };
    };

    [[nodiscard]] HostMemoryAvailability host_memory_availability()
    {
        HostMemoryAvailability result;
        struct sysinfo information { };
        if (::sysinfo(&information) == 0) {
            result.total_bytes =
                static_cast<std::uint64_t>(information.totalram) *
                static_cast<std::uint64_t>(information.mem_unit);
        }
        result.available_bytes =
            proc_meminfo_bytes("MemAvailable:").value_or(result.total_bytes);

        // Use the cgroup limit when the emulator runs in a memory-constrained
        // container. The /proc value describes the host and can otherwise make
        // the snapshot cache claim far more memory than this process can
        // actually use.
        const auto cgroup_limit =
            read_uint64_file("/sys/fs/cgroup/memory.max")
                .value_or(read_uint64_file(
                    "/sys/fs/cgroup/memory/memory.limit_in_bytes")
                        .value_or(0));
        const auto cgroup_current =
            read_uint64_file("/sys/fs/cgroup/memory.current")
                .value_or(read_uint64_file(
                    "/sys/fs/cgroup/memory/memory.usage_in_bytes")
                        .value_or(0));
        if (cgroup_limit &&
            (!result.total_bytes || cgroup_limit < result.total_bytes))
            result.total_bytes = cgroup_limit;
        if (cgroup_limit && cgroup_current < cgroup_limit) {
            const auto cgroup_available = cgroup_limit - cgroup_current;
            if (!result.available_bytes ||
                cgroup_available < result.available_bytes)
                result.available_bytes = cgroup_available;
        }
        return result;
    }

    [[nodiscard]] ImmutableSnapshotLimits immutable_snapshot_limits()
    {
        const auto memory = host_memory_availability();
        const auto total_based =
            memory.total_bytes
                ? memory.total_bytes / immutable_snapshot_budget_divisor
                : maximum_immutable_snapshot_bytes;
        const auto available_based =
            memory.available_bytes
                ? memory.available_bytes / immutable_snapshot_available_divisor
                : maximum_immutable_snapshot_bytes;
        const auto bytes = std::clamp(
            std::min({ maximum_immutable_snapshot_bytes, total_based,
                available_based }),
            minimum_immutable_snapshot_bytes, maximum_immutable_snapshot_bytes);
        const auto entries = std::clamp<std::size_t>(
            static_cast<std::size_t>(
                bytes / immutable_snapshot_entry_granularity),
            minimum_immutable_snapshot_entries,
            maximum_immutable_snapshot_entries);
        return ImmutableSnapshotLimits { bytes,
            std::max<std::uint64_t>(
                1U, bytes / immutable_snapshot_scan_fraction),
            entries };
    }

    [[nodiscard]] bool is_catalog_scan(const ImmutableSnapshotKey& key)
    {
        return key.kind == ImmutableSnapshotKind::CatalogScan;
    }

    [[nodiscard]] bool identity_revision_matches(
        const std::optional<std::uint64_t>& published_revision,
        const std::optional<std::uint64_t>& requested_revision)
    {
        return !requested_revision || !published_revision ||
               *published_revision == *requested_revision;
    }

    void touch_global_identity_locked(
        std::map<std::string, GlobalIdentityRecord>::iterator iterator)
    {
        global_identity_lru.splice(global_identity_lru.end(),
            global_identity_lru, iterator->second.lru_position);
        iterator->second.lru_position = std::prev(global_identity_lru.end());
    }

    std::optional<ContentIdentity> lookup_identity_locked(const std::string& path,
        const GuestFileGeneration& generation, std::optional<std::uint64_t> revision)
    {
        auto entry = global_identities.find(path);
        if (entry == global_identities.end() || entry->second.generation != generation) {
            const auto alias = identities_by_generation.find(generation);
            if (alias == identities_by_generation.end())
                return {};
            entry = alias->second;
        }
        if (!identity_revision_matches(entry->second.generation_revision, revision))
            return {};
        touch_global_identity_locked(entry);
        return entry->second.content_identity;
    }

    void erase_global_identity_locked(decltype(global_identities)::iterator entry)
    {
        const auto index = identities_by_generation.find(entry->second.generation);
        if (index != identities_by_generation.end() && index->second == entry)
            identities_by_generation.erase(index);
        global_identity_lru.erase(entry->second.lru_position);
        global_identities.erase(entry);
    }

    void store_global_identity_locked(
        const std::string& normalized_path, GlobalIdentityRecord record)
    {
        // A forced watcher sample through a hard link supersedes the old
        // digest even if the filesystem did not advance its timestamps.
        const auto alias = identities_by_generation.find(record.generation);
        if (alias != identities_by_generation.end() && alias->second->first != normalized_path)
            erase_global_identity_locked(alias->second);
        auto existing = global_identities.find(normalized_path);
        if (existing != global_identities.end() && existing->second.generation != record.generation) {
            erase_global_identity_locked(existing);
            existing = global_identities.end();
        }
        if (existing == global_identities.end()) {
            global_identity_lru.push_back(normalized_path);
            record.lru_position = std::prev(global_identity_lru.end());
            existing = global_identities.emplace(normalized_path, std::move(record)).first;
        } else {
            record.lru_position = existing->second.lru_position;
            existing->second = std::move(record);
            touch_global_identity_locked(existing);
        }
        identities_by_generation.insert_or_assign(existing->second.generation, existing);
        if (global_identities.size() > maximum_global_identity_entries)
            erase_global_identity_locked(global_identities.find(global_identity_lru.front()));
    }

    void publish_global_identity(const std::string& normalized_path,
        const GuestFileGeneration& generation,
        std::optional<std::uint64_t> generation_revision,
        const ContentIdentity& content_identity)
    {
        std::shared_ptr<GlobalIdentityFlight> flight;
        {
            const std::scoped_lock lock { global_identity_mutex };
            std::weak_ptr<GuestFileIoState> io_state;
            const auto existing_identity =
                global_identities.find(normalized_path);
            if (existing_identity != global_identities.end() &&
                existing_identity->second.generation == generation &&
                identity_revision_matches(
                    existing_identity->second.generation_revision,
                    generation_revision) &&
                existing_identity->second.content_identity ==
                    content_identity) {
                io_state = existing_identity->second.io_state;
            }
            store_global_identity_locked(normalized_path,
                GlobalIdentityRecord { generation,
                    std::move(generation_revision), content_identity,
                    std::move(io_state), { } });
            const auto existing = global_identity_flights.find(normalized_path);
            const auto published = global_identities.find(normalized_path);
            if (existing != global_identity_flights.end() &&
                published != global_identities.end() &&
                existing->second->generation == generation &&
                identity_revision_matches(existing->second->generation_revision,
                    published->second.generation_revision)) {
                flight = existing->second;
                global_identity_flights.erase(existing);
            }
        }
        if (!flight)
            return;
        {
            const std::scoped_lock flight_lock { flight->mutex };
            if (!flight->complete) {
                flight->content_identity = content_identity;
                flight->complete = true;
            }
        }
        flight->condition.notify_all();
    }

    void invalidate_global_identity(const std::string& normalized_path,
        const std::optional<GuestFileGeneration>& generation = std::nullopt, bool observation = false)
    {
        // The registry uses lexical names while loader entries use resolved
        // names. Resolve before taking the process-wide lock.
        const auto object_path = stable_path(normalized_path);
        const std::scoped_lock lock { global_identity_mutex };
        if (!observation && generation) {
            const auto alias = identities_by_generation.find(*generation);
            if (alias != identities_by_generation.end())
                erase_global_identity_locked(alias->second);
        }
        const auto invalidate = [&](const std::string& key) {
            // First observation by a new registry is not a write. Keep an
            // exact loader digest (or flight) for that very same vnode.
            const auto entry = global_identities.find(key);
            if (entry != global_identities.end() && (!observation || entry->second.generation != generation))
                erase_global_identity_locked(entry);
            const auto flight = global_identity_flights.find(key);
            if (flight != global_identity_flights.end() && (!observation || flight->second->generation != generation))
                global_identity_flights.erase(flight);
        };
        invalidate(normalized_path);
        if (object_path != normalized_path)
            invalidate(object_path);
    }

    [[nodiscard]] unsigned mutation_priority(GuestFileMutationKind mutation)
    {
        switch (mutation) {
        case GuestFileMutationKind::Observation:
        case GuestFileMutationKind::Metadata:
            return 0;
        case GuestFileMutationKind::SharedWriteback:
        case GuestFileMutationKind::Write:
            return 1;
        case GuestFileMutationKind::Truncate:
            return 2;
        case GuestFileMutationKind::InstallReplace:
            return 3;
        case GuestFileMutationKind::Rename:
        case GuestFileMutationKind::Unlink:
            return 4;
        case GuestFileMutationKind::SubtreeCreate:
        case GuestFileMutationKind::SubtreeRemove:
            return 5;
        }
        return 0;
    }

} // namespace

ImmutableFileView::ImmutableFileView(std::uint64_t device, std::uint64_t inode, void* mapping,
    std::uint64_t byte_size, std::filesystem::path backing_path,
    std::filesystem::path lease_path, GuestFileGeneration generation,
    ContentIdentity content_identity) noexcept
    : device_ { device }, inode_ { inode }
    , mapping_ { mapping }
    , byte_size_ { byte_size }
    , backing_path_ { std::move(backing_path) }
    , lease_path_ { std::move(lease_path) }
    , generation_ { generation }
    , content_identity_ { content_identity }
{
}

ImmutableFileView::~ImmutableFileView()
{
    if (mapping_ && byte_size_ != 0U) {
        static_cast<void>(
            ::munmap(mapping_, static_cast<std::size_t>(byte_size_)));
    }
    if (!lease_path_.empty()) {
        std::error_code error;
        std::filesystem::remove(lease_path_, error);
    }
}

std::span<const std::byte> ImmutableFileView::bytes() const noexcept
{
    if (!mapping_ || byte_size_ == 0U)
        return { };
    return { reinterpret_cast<const std::byte*>(mapping_),
        static_cast<std::size_t>(byte_size_) };
}

std::span<const std::byte> ImmutableFileView::range(
    std::uint64_t offset, std::uint64_t size) const noexcept
{
    if (offset > byte_size_ || size > byte_size_ - offset ||
        offset > std::numeric_limits<std::size_t>::max() ||
        size > std::numeric_limits<std::size_t>::max()) {
        return { };
    }
    return bytes().subspan(
        static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
}

std::shared_ptr<const ImmutableFileView> ImmutableFileView::snapshot(
    const GuestFileGeneration& generation, const ContentIdentity& identity,
    std::span<const std::byte> bytes)
{
    // Do not mmap the guest inode. MAP_PRIVATE does not protect clean
    // pages against descriptor writes or truncation of the source.
    using Key = std::pair<GuestFileGeneration, ContentIdentity>;
    static std::mutex mutex;
    static std::map<Key, std::weak_ptr<const ImmutableFileView>> views;
    const Key key { generation, identity };
    {
        std::lock_guard lock { mutex };
        if (const auto it = views.find(key); it != views.end()) {
            if (auto view = it->second.lock())
                return view;
            views.erase(it);
        }
    }
    const auto size = static_cast<std::size_t>(generation.file_size);
    int fd = -1;
    std::shared_ptr<const int> pin;
    if (bytes.empty()) {
        // A standalone Mach-O may already use the shared immutable cache.
        // Give snapshot callers a descriptor-free private mapping of those
        // same pages. Never reopen the possibly changed guest inode.
        auto& publishers = immutable_publishers();
        auto& publisher = publishers[ContentIdentityHash {}(identity) % publishers.size()];
        std::shared_ptr<const ImmutableFileView> live;
        {
            std::lock_guard lock { publisher.mutex };
            if (const auto it = publisher.views.find(key); it != publisher.views.end())
                live = it->second.lock();
        }
        if (!live || !(pin = live->acquire_read_only_descriptor()))
            return {};
        fd = *pin;
    } else {
        if (bytes.size() != generation.file_size)
            return {};
        std::error_code error;
        auto root = std::filesystem::temp_directory_path(error);
        if (error)
            return {};
        auto path = (root / "ilemu-snapshot-XXXXXX").string();
        fd = ::mkostemp(path.data(), O_CLOEXEC);
        if (fd < 0)
            return {};
        if (::unlink(path.c_str()) != 0 || !write_all(fd, bytes.data(), bytes.size())) {
            ::close(fd);
            return {};
        }
    }
#if defined(__x86_64__)
    // As in open(), ordered JIT loads can use locked RMW instructions.
    constexpr int protection = PROT_READ | PROT_WRITE;
#else
    constexpr int protection = PROT_READ;
#endif
    auto* mapping = ::mmap(nullptr, size, protection, MAP_PRIVATE, fd, 0);
    if (!pin)
        ::close(fd);
    if (mapping == MAP_FAILED)
        return {};
    auto view = std::shared_ptr<const ImmutableFileView> { new ImmutableFileView(
        0, 0, mapping, size, {}, {}, generation, identity) };
    std::lock_guard lock { mutex };
    if (views.size() >= maximum_immutable_snapshot_entries)
        std::erase_if(views, [](const auto& entry) { return entry.second.expired(); });
    auto& slot = views[key];
    if (auto existing = slot.lock())
        return existing;
    slot = view;
    return view;
}

int ImmutableFileView::read_only_descriptor() const noexcept
{
    if (backing_path_.empty())
        return -1;
    try {
        std::call_once(descriptor_once_, [this] {
            borrowed_descriptor_ = acquire_read_only_descriptor();
        });
    } catch (...) {
        return -1;
    }
    return borrowed_descriptor_ ? *borrowed_descriptor_ : -1;
}

std::shared_ptr<const int> ImmutableFileView::acquire_read_only_descriptor() const
{
    if (backing_path_.empty())
        return {};
    struct Entry {
        std::uint64_t device, inode;
        std::shared_ptr<const int> fd;
    };
    static std::mutex mutex;
    static std::list<Entry> pool;
    std::lock_guard lock { mutex };
    for (auto it = pool.begin(); it != pool.end(); ++it) {
        if (it->device == device_ && it->inode == inode_) {
            pool.splice(pool.begin(), pool, it);
            return pool.front().fd;
        }
    }
    if (pool.size() >= 64)
        pool.pop_back();
    const int fd = ::open(backing_path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return {};
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 0222) ||
        st.st_dev != device_ || st.st_ino != inode_ ||
        static_cast<std::uint64_t>(st.st_size) != byte_size_) {
        ::close(fd);
        return {};
    }
    auto pin = std::shared_ptr<const int>(new int(fd), [](const int* value) {
        ::close(*value);
        delete value;
    });
    pool.push_front({ device_, inode_, pin });
    return pin;
}

std::shared_ptr<const ImmutableFileView> ImmutableFileView::publish(
    std::span<const std::byte> bytes)
{
    if (bytes.empty())
        return {};
    // Generated content has no source vnode. Its cache key is identity
    // plus size, and the resulting view records the published generation.
    return open_impl({}, GuestFileGeneration { .file_size = bytes.size() },
        sha256(bytes), bytes);
}

std::shared_ptr<const ImmutableFileView> ImmutableFileView::open(
    const std::filesystem::path& source_path,
    const GuestFileGeneration& generation,
    const ContentIdentity& content_identity, std::uint64_t byte_size)
{
    if (!byte_size || byte_size > std::numeric_limits<std::size_t>::max() ||
        byte_size != generation.file_size)
        return {};
    return open_impl(source_path, generation, content_identity, {});
}

std::shared_ptr<const ImmutableFileView> ImmutableFileView::open_impl(
    const std::filesystem::path& source_path, const GuestFileGeneration& generation,
    const ContentIdentity& content_identity, std::span<const std::byte> generated)
{
    const auto byte_size = generation.file_size;
    const auto backing_path = shared_immutable_file_path(content_identity, byte_size);
    if (backing_path.empty())
        return {};
    using Key = ImmutableViewKey;
    auto& publishers = immutable_publishers();
    auto& publisher = publishers[ContentIdentityHash {}(content_identity) % publishers.size()];
    std::lock_guard lock { publisher.mutex };
    auto& views = publisher.views;
    const Key key { generation, content_identity };
    if (auto it = views.find(key); it != views.end()) {
        if (auto live = it->second.lock(); live && live->backing_path() == backing_path)
            return live;
    }

    int descriptor = ::open(backing_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    const bool creating = descriptor < 0 && errno == ENOENT;
    if (creating) {
        if (!create_shared_immutable_file(
                source_path, generation, backing_path, generated)) {
            return { };
        }
        descriptor = ::open(backing_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    }
    if (descriptor < 0)
        return { };

    struct stat backing_stat { };
    if (::fstat(descriptor, &backing_stat) != 0 ||
        !S_ISREG(backing_stat.st_mode) ||
        (backing_stat.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)) != 0 ||
        static_cast<std::uint64_t>(backing_stat.st_size) != byte_size) {
        static_cast<void>(::close(descriptor));
        return { };
    }

#if defined(__x86_64__)
    // Dynarmic uses locked read-modify-write instructions for ordered loads.
    // A private view allows these loads to complete without modifying the
    // cached file. Ordinary reads still share its clean page-cache pages.
    constexpr int protection = PROT_READ | PROT_WRITE;
    constexpr int flags = MAP_PRIVATE;
#else
    constexpr int protection = PROT_READ;
    constexpr int flags = MAP_SHARED;
#endif
    void* mapping = ::mmap(nullptr, static_cast<std::size_t>(byte_size),
        protection, flags, descriptor, 0);
    if (mapping == MAP_FAILED) {
        static_cast<void>(::close(descriptor));
        return { };
    }

    std::filesystem::path lease_path;
    const auto candidate_lease =
        backing_path.string() + ".lease-" + std::to_string(::getpid()) + "-" +
        std::to_string(
            next_reservation_identity.fetch_add(1, std::memory_order_relaxed));
    const auto lease_descriptor = ::open(
        candidate_lease.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (lease_descriptor < 0) {
        static_cast<void>(
            ::munmap(mapping, static_cast<std::size_t>(byte_size)));
        static_cast<void>(::close(descriptor));
        return { };
    }
    static_cast<void>(::close(lease_descriptor));
    lease_path = candidate_lease;
    ::close(descriptor);
    auto view = std::shared_ptr<const ImmutableFileView> { new ImmutableFileView(
        backing_stat.st_dev, backing_stat.st_ino, mapping, byte_size, backing_path,
        std::move(lease_path), generated.empty() ? generation : generation_from_stat(backing_stat),
        content_identity) };
    if (views.size() >= maximum_immutable_snapshot_entries / publishers.size())
        std::erase_if(views, [](const auto& entry) { return entry.second.expired(); });
    views.insert_or_assign(key, view);
    if (!generated.empty())
        views.insert_or_assign(Key { view->generation(), content_identity }, view);
    return view;
}

SharedFileIdentityResult shared_file_identity(const std::filesystem::path& path,
    int descriptor, const GuestFileGeneration& generation,
    std::optional<std::uint64_t> generation_revision, bool force_recompute)
{
    if (descriptor < 0)
        return { };
    const auto normalized_path = stable_path(path);
    std::optional<ContentIdentity> content_identity;
    std::shared_ptr<GlobalIdentityFlight> flight;
    bool compute = false;
    {
        const std::scoped_lock lock { global_identity_mutex };
        if (!force_recompute)
            content_identity = lookup_identity_locked(normalized_path, generation, generation_revision);
        if (!content_identity) {
            const auto existing_flight =
                global_identity_flights.find(normalized_path);
            if (existing_flight != global_identity_flights.end() &&
                existing_flight->second->generation == generation &&
                identity_revision_matches(
                    existing_flight->second->generation_revision,
                    generation_revision)) {
                flight = existing_flight->second;
            } else {
                flight = std::make_shared<GlobalIdentityFlight>();
                flight->generation = generation;
                flight->generation_revision = generation_revision;
                global_identity_flights[normalized_path] = flight;
                compute = true;
            }
        }
    }
    if (content_identity)
        return { content_identity, false };

    if (compute) {
        // Full-file I/O deliberately stays outside global_identity_mutex. The
        // second locked section only publishes if this flight still owns the
        // same generation/revision key; replacement invalidation can discard
        // it.
        auto computed_identity = sha256_file(descriptor);
        if (computed_identity && file_descriptor_generation(descriptor) != generation)
            computed_identity.reset();
        {
            const std::scoped_lock lock { global_identity_mutex };
            const auto existing_flight =
                global_identity_flights.find(normalized_path);
            if (existing_flight != global_identity_flights.end() &&
                existing_flight->second == flight &&
                existing_flight->second->generation == generation &&
                identity_revision_matches(
                    existing_flight->second->generation_revision,
                    generation_revision)) {
                if (computed_identity) {
                    store_global_identity_locked(normalized_path,
                        GlobalIdentityRecord { generation, generation_revision,
                            *computed_identity, { }, { } });
                }
                global_identity_flights.erase(existing_flight);
            }
        }
        bool flight_computed = false;
        {
            const std::scoped_lock flight_lock { flight->mutex };
            if (!flight->complete) {
                flight->content_identity = computed_identity;
                flight->computed = true;
                flight->complete = true;
            }
            content_identity = flight->content_identity;
            flight_computed = flight->computed;
        }
        flight->condition.notify_all();
        return { content_identity, flight_computed };
    }

    if (!flight)
        return { };
    bool flight_computed = false;
    {
        std::unique_lock flight_lock { flight->mutex };
        flight->condition.wait(
            flight_lock, [&flight] { return flight->complete; });
        content_identity = flight->content_identity;
        flight_computed = flight->computed;
    }
    return { content_identity, flight_computed };
}

SharedFileIdentityResult shared_file_identity(const std::filesystem::path& path,
    std::optional<std::uint64_t> generation_revision)
{
    // Identity queries never write. A writable descriptor would emit a
    // write-close notification even without a write, causing the file watcher
    // to rehash and potentially invalidate an unchanged backing generation.
    const auto descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return { };
    struct stat file_stat { };
    if (::fstat(descriptor, &file_stat) != 0 || !S_ISREG(file_stat.st_mode) ||
        file_stat.st_size < 0) {
        static_cast<void>(::close(descriptor));
        return { };
    }
    const auto result = shared_file_identity(
        path, descriptor, generation_from_stat(file_stat), generation_revision);
    static_cast<void>(::close(descriptor));
    return result;
}

std::optional<ContentIdentity> cached_file_identity(
    const std::filesystem::path& path, const GuestFileGeneration& generation)
{
    const auto key = stable_path(path);
    const std::scoped_lock lock { global_identity_mutex };
    return lookup_identity_locked(key, generation, std::nullopt);
}

void seed_shared_file_identity(const std::filesystem::path& path,
    const GuestFileGeneration& generation,
    const ContentIdentity& content_identity,
    std::optional<std::uint64_t> generation_revision)
{
    publish_global_identity(stable_path(path), generation,
        std::move(generation_revision), content_identity);
}

ImmutableArtifactView::ImmutableArtifactView(int descriptor, void* mapping,
    std::size_t byte_size, std::filesystem::path lease_path) noexcept
    : descriptor_ { descriptor }
    , mapping_ { mapping }
    , byte_size_ { byte_size }
    , lease_path_ { std::move(lease_path) }
{
}

ImmutableArtifactView::~ImmutableArtifactView()
{
    if (mapping_ != nullptr && byte_size_ != 0U)
        static_cast<void>(::munmap(mapping_, byte_size_));
    if (descriptor_ >= 0)
        static_cast<void>(::close(descriptor_));
    if (!lease_path_.empty()) {
        std::error_code error;
        std::filesystem::remove(lease_path_, error);
    }
}

std::shared_ptr<const ImmutableArtifactView> ImmutableArtifactView::open(
    const std::filesystem::path& path, std::size_t maximum_size)
{
    const auto descriptor =
        ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0)
        return { };
    struct stat artifact_stat { };
    if (::fstat(descriptor, &artifact_stat) != 0 ||
        !S_ISREG(artifact_stat.st_mode) ||
        (artifact_stat.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)) != 0 ||
        artifact_stat.st_size <= 0 ||
        static_cast<std::uint64_t>(artifact_stat.st_size) > maximum_size) {
        static_cast<void>(::close(descriptor));
        return { };
    }
    const auto byte_size = static_cast<std::size_t>(artifact_stat.st_size);
    void* mapping =
        ::mmap(nullptr, byte_size, PROT_READ, MAP_SHARED, descriptor, 0);
    if (mapping == MAP_FAILED) {
        static_cast<void>(::close(descriptor));
        return { };
    }
    const auto lease_path = std::filesystem::path {
        path.string() + ".lease-" + std::to_string(::getpid()) + "-" +
        std::to_string(
            next_reservation_identity.fetch_add(1, std::memory_order_relaxed))
    };
    const auto lease_descriptor = ::open(
        lease_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (lease_descriptor < 0) {
        static_cast<void>(::munmap(mapping, byte_size));
        static_cast<void>(::close(descriptor));
        return { };
    }
    static_cast<void>(::close(lease_descriptor));
    return std::shared_ptr<const ImmutableArtifactView> {
        new ImmutableArtifactView { descriptor, mapping, byte_size, lease_path }
    };
}

std::span<const std::byte> ImmutableArtifactView::bytes() const noexcept
{
    return { reinterpret_cast<const std::byte*>(mapping_), byte_size_ };
}

std::filesystem::path shared_immutable_artifact_root()
{
    return shared_immutable_directory();
}

std::filesystem::path shared_immutable_artifact_named_path(
    std::string_view name)
{
    const auto root = shared_immutable_artifact_root();
    if (root.empty())
        return {};
    return root / std::string { name };
}

bool publish_shared_immutable_artifact(
    const std::filesystem::path& path, std::span<const std::byte> bytes)
{
    if (path.filename().empty() || bytes.empty())
        return false;

    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error)
        return false;
    std::filesystem::permissions(path.parent_path(),
        std::filesystem::perms::owner_all,
        std::filesystem::perm_options::replace, error);
    error.clear();

    const auto existing =
        ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (existing >= 0) {
        struct stat existing_stat { };
        const bool valid =
            ::fstat(existing, &existing_stat) == 0 &&
            S_ISREG(existing_stat.st_mode) &&
            (existing_stat.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)) == 0 &&
            static_cast<std::uint64_t>(existing_stat.st_size) == bytes.size();
        static_cast<void>(::close(existing));
        if (valid)
            return true;
    }

    const auto temporary = std::filesystem::path {
        path.string() + ".tmp-artifact-" + std::to_string(::getpid()) + "-" +
        std::to_string(
            next_reservation_identity.fetch_add(1, std::memory_order_relaxed))
    };
    const auto descriptor = ::open(
        temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (descriptor < 0)
        return false;

    bool published = write_all(descriptor, bytes.data(), bytes.size()) &&
                     ::fsync(descriptor) == 0;
    if (published)
        static_cast<void>(::fchmod(descriptor, 0444));
    static_cast<void>(::close(descriptor));
    if (!published) {
        std::filesystem::remove(temporary, error);
        return false;
    }

    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        std::filesystem::remove(temporary, error);
        return false;
    }
    return true;
}

std::optional<std::vector<std::byte>> read_shared_immutable_artifact(
    const std::filesystem::path& path, std::size_t maximum_size)
{
    const auto descriptor =
        ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0)
        return std::nullopt;
    struct stat artifact_stat { };
    if (::fstat(descriptor, &artifact_stat) != 0 ||
        !S_ISREG(artifact_stat.st_mode) ||
        (artifact_stat.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)) != 0 ||
        artifact_stat.st_size <= 0 ||
        static_cast<std::uint64_t>(artifact_stat.st_size) > maximum_size) {
        static_cast<void>(::close(descriptor));
        return std::nullopt;
    }

    std::vector<std::byte> bytes(
        static_cast<std::size_t>(artifact_stat.st_size));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = ::pread(descriptor,
            bytes.data() + static_cast<std::ptrdiff_t>(offset),
            bytes.size() - offset, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            static_cast<void>(::close(descriptor));
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
    }
    static_cast<void>(::close(descriptor));
    return bytes;
}

std::shared_ptr<const std::vector<std::byte>> share_immutable_snapshot(
    const GuestFileGeneration& generation, const ContentIdentity& identity,
    std::shared_ptr<const std::vector<std::byte>> snapshot,
    std::uint64_t layout_tag, ImmutableSnapshotKind kind)
{
    if (!snapshot)
        return { };
    const auto byte_size = static_cast<std::uint64_t>(snapshot->size());
    const ImmutableSnapshotKey key { generation, identity, byte_size,
        layout_tag, kind };
    const auto limits = immutable_snapshot_limits();
    std::lock_guard lock { immutable_snapshot_mutex };
    if (const auto existing = immutable_snapshots.find(key);
        existing != immutable_snapshots.end()) {
        ++immutable_snapshot_hits;
        immutable_snapshot_lru.splice(immutable_snapshot_lru.end(),
            immutable_snapshot_lru, existing->second.lru_position);
        existing->second.lru_position = std::prev(immutable_snapshot_lru.end());
        return existing->second.snapshot;
    }

    static std::size_t publications_since_prune = 0;
    if (++publications_since_prune >= std::max(maximum_immutable_snapshot_entries, live_snapshots.size())) {
        std::erase_if(live_snapshots, [](const auto& entry) { return entry.second.expired(); });
        publications_since_prune = 0;
    }
    auto& live = live_snapshots[key];
    if (auto existing = live.lock()) {
        ++immutable_snapshot_hits;
        return existing;
    }
    live = snapshot;
    if (byte_size > (is_catalog_scan(key) ? limits.catalog_scan_bytes : limits.bytes)) {
        ++immutable_snapshot_evictions;
        return snapshot;
    }
    immutable_snapshot_lru.push_back(key);
    const auto lru_position = std::prev(immutable_snapshot_lru.end());
    immutable_snapshots.emplace(
        key, ImmutableSnapshotRecord { snapshot, byte_size, lru_position });
    immutable_snapshot_bytes += byte_size;
    if (is_catalog_scan(key)) {
        ++immutable_snapshot_catalog_scan_entries;
        immutable_snapshot_catalog_scan_bytes += byte_size;
    } else {
        ++immutable_snapshot_runtime_hot_entries;
        immutable_snapshot_runtime_hot_bytes += byte_size;
    }
    while (
        (immutable_snapshot_bytes > limits.bytes ||
            immutable_snapshot_catalog_scan_bytes > limits.catalog_scan_bytes ||
            immutable_snapshots.size() > limits.entries) &&
        !immutable_snapshot_lru.empty()) {
        // Catalog scans are disposable metadata work. Prefer evicting them
        // while the combined cache is full so runtime mappings retain their hot
        // bytes.
        auto eviction_position = immutable_snapshot_lru.begin();
        if (const auto catalog_scan = std::find_if(
                immutable_snapshot_lru.begin(), immutable_snapshot_lru.end(),
                [](const ImmutableSnapshotKey& candidate) {
                    return is_catalog_scan(candidate);
                });
            catalog_scan != immutable_snapshot_lru.end()) {
            eviction_position = catalog_scan;
        }
        const auto evict_key = *eviction_position;
        immutable_snapshot_lru.erase(eviction_position);
        const auto evicted = immutable_snapshots.find(evict_key);
        if (evicted == immutable_snapshots.end())
            continue;
        immutable_snapshot_bytes -= evicted->second.byte_size;
        if (is_catalog_scan(evicted->first)) {
            --immutable_snapshot_catalog_scan_entries;
            immutable_snapshot_catalog_scan_bytes -= evicted->second.byte_size;
        } else {
            --immutable_snapshot_runtime_hot_entries;
            immutable_snapshot_runtime_hot_bytes -= evicted->second.byte_size;
        }
        ++immutable_snapshot_evictions;
        immutable_snapshots.erase(evicted);
    }
    return snapshot;
}

std::shared_ptr<const std::vector<std::byte>> find_immutable_snapshot(
    const GuestFileGeneration& generation, const ContentIdentity& identity,
    std::uint64_t byte_size, std::uint64_t layout_tag,
    ImmutableSnapshotKind kind)
{
    const ImmutableSnapshotKey key { generation, identity, byte_size,
        layout_tag, kind };
    std::lock_guard lock { immutable_snapshot_mutex };
    const auto existing = immutable_snapshots.find(key);
    if (existing == immutable_snapshots.end()) {
        const auto live = live_snapshots.find(key);
        if (live == live_snapshots.end())
            return {};
        auto snapshot = live->second.lock();
        if (snapshot)
            ++immutable_snapshot_hits;
        else
            live_snapshots.erase(live);
        return snapshot;
    }
    ++immutable_snapshot_hits;
    immutable_snapshot_lru.splice(immutable_snapshot_lru.end(),
        immutable_snapshot_lru, existing->second.lru_position);
    existing->second.lru_position = std::prev(immutable_snapshot_lru.end());
    return existing->second.snapshot;
}

ImmutableSnapshotStats immutable_snapshot_stats()
{
    std::lock_guard lock { immutable_snapshot_mutex };
    const auto limits = immutable_snapshot_limits();
    return ImmutableSnapshotStats { static_cast<std::uint64_t>(
                                        immutable_snapshots.size()),
        immutable_snapshot_bytes, immutable_snapshot_runtime_hot_entries,
        immutable_snapshot_runtime_hot_bytes,
        immutable_snapshot_catalog_scan_entries,
        immutable_snapshot_catalog_scan_bytes, limits.bytes,
        limits.catalog_scan_bytes, immutable_snapshot_hits,
        immutable_snapshot_evictions };
}

std::string GuestFileGenerationRegistry::normalize_watch_path(
    const std::filesystem::path& path)
{
    return normalize_path(path);
}

std::string GuestFileGenerationRegistry::normalize_path(
    const std::filesystem::path& path)
{
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    return (error ? path : absolute).lexically_normal().string();
}

std::optional<GuestFileGeneration> GuestFileGenerationRegistry::read_generation(
    const std::filesystem::path& path)
{
    struct stat file_stat { };
    if (::stat(path.c_str(), &file_stat) != 0)
        return std::nullopt;
    return generation_from_stat(file_stat);
}

GuestFileGenerationRegistry::EntryMap::iterator
GuestFileGenerationRegistry::ensure_entry_locked(
    const std::string& normalized_path)
{
    const auto [iterator, inserted] = entries_.try_emplace(normalized_path);
    if (inserted) {
        entry_lru_.push_back(normalized_path);
        iterator->second.lru_position = std::prev(entry_lru_.end());
    } else {
        touch_entry_locked(iterator);
    }
    return iterator;
}

void GuestFileGenerationRegistry::touch_entry_locked(
    EntryMap::iterator iterator)
{
    entry_lru_.splice(
        entry_lru_.end(), entry_lru_, iterator->second.lru_position);
    iterator->second.lru_position = std::prev(entry_lru_.end());
}

void GuestFileGenerationRegistry::erase_entry_locked(
    EntryMap::iterator iterator)
{
    set_snapshot_locked(iterator, { });
    entry_lru_.erase(iterator->second.lru_position);
    entries_.erase(iterator);
}

void GuestFileGenerationRegistry::set_watch_notifier(
    std::function<void(std::uint32_t)> notify)
{
    std::lock_guard lock { mutex_ };
    notify_watch_ = std::move(notify);
}

std::shared_ptr<const VnodeWatchHandle> GuestFileGenerationRegistry::acquire_watch(
    const std::string& normalized_path, GuestFileGenerationSnapshot& initial)
{
    std::lock_guard lock { mutex_ };
    if (!notify_watch_)
        return { }; // Native polling retains the existing mutation epoch.
    const auto it = entries_.find(normalized_path);
    if (it == entries_.end())
        return { };
    auto& entry = it->second;
    initial = entry.snapshot;
    if (auto watch = entry.watch.lock())
        return watch;
    // Always leave room for an unpinned LRU victim, even with a full
    // registry of knotes. Overflow falls back to the shared vnode epoch.
    if (entries_.size() >= maximum_tracked_paths &&
        std::none_of(entries_.begin(), entries_.end(), [&](const auto& other) {
            return &other.second != &entry && other.second.watch.expired();
        }))
        return { };
    auto watch = std::make_shared<VnodeWatchHandle>();
    if (!entry.needs_reobserve)
        watch->revision.store(entry.snapshot.revision, std::memory_order_release);
    entry.watch = watch;
    return watch;
}

void GuestFileGenerationRegistry::invalidate_watch_locked(Entry& entry)
{
    entry.needs_reobserve = true;
    if (const auto watch = entry.watch.lock()) {
        watch->revision.store(0, std::memory_order_release);
        mutation_generation_.fetch_add(1U, std::memory_order_release);
        notify_watch_(watch->io_object_id);
    }
}

void GuestFileGenerationRegistry::set_snapshot_locked(
    EntryMap::iterator iterator, GuestFileGenerationSnapshot snapshot)
{
    const auto identity = [](const std::optional<GuestFileGeneration>& generation)
        -> std::optional<VnodeIdentity> {
        if (!generation)
            return std::nullopt;
        return VnodeIdentity { generation->device, generation->inode };
    };
    const auto previous = identity(iterator->second.snapshot.generation);
    const auto next = identity(snapshot.generation);
    const auto mark_other_aliases = [&](const std::optional<VnodeIdentity>& vnode) {
        if (!vnode)
            return;
        if (const auto aliases = vnode_aliases_.find(*vnode);
            aliases != vnode_aliases_.end()) {
            for (const auto alias : aliases->second) {
                if (alias != iterator)
                    invalidate_watch_locked(alias->second);
            }
        }
    };
    if (snapshot.last_mutation != GuestFileMutationKind::Observation) {
        mark_other_aliases(previous);
        if (next != previous)
            mark_other_aliases(next);
    }
    if (previous != next) {
        if (next)
            vnode_aliases_[*next].insert(iterator);
        if (previous) {
            auto& aliases = vnode_aliases_.at(*previous);
            aliases.erase(iterator);
            if (aliases.empty())
                vnode_aliases_.erase(*previous);
        }
    }
    const auto watch = iterator->second.watch.lock();
    if (watch && previous) {
        auto& changes = watch->changes;
        const auto& before = *iterator->second.snapshot.generation;
        const auto kind = snapshot.last_mutation;
        if (previous != next) {
            auto& terminal = kind == GuestFileMutationKind::Rename
                ? changes.renamed : changes.removed;
            terminal = snapshot.revision;
            // Existing observers own the frozen history. The pathname can
            // now be reused, or evicted, independently of those observers.
            iterator->second.watch.reset();
        } else {
            const auto& after = *snapshot.generation;
            if (before.file_size != after.file_size ||
                before.modified_seconds != after.modified_seconds ||
                before.modified_nanoseconds != after.modified_nanoseconds ||
                kind == GuestFileMutationKind::Write || kind == GuestFileMutationKind::Truncate ||
                kind == GuestFileMutationKind::SharedWriteback)
                changes.write = snapshot.revision;
            if (after.file_size > before.file_size)
                changes.extend = snapshot.revision;
            if (before.changed_seconds != after.changed_seconds ||
                before.changed_nanoseconds != after.changed_nanoseconds)
                changes.attrib = snapshot.revision;
        }
    }
    iterator->second.snapshot = std::move(snapshot);
    iterator->second.needs_reobserve = false;
    if (watch) {
        watch->revision.store(iterator->second.snapshot.revision, std::memory_order_release);
        mutation_generation_.fetch_add(1U, std::memory_order_release);
        notify_watch_(watch->io_object_id);
    }
}

void GuestFileGenerationRegistry::erase_subtree_entries_locked(
    const std::string& normalized_path, GuestFileMutationKind mutation)
{
    // Normalized keys are ordered by pathname. Visit the exact root
    // separately: siblings (e.g. "foo-bar") can sort before "foo/".
    auto root = std::string_view { normalized_path };
    while (root.size() > 1 && root.back() == '/')
        root.remove_suffix(1);
    const auto invalidate = [&](EntryMap::iterator iterator) {
        const auto path = iterator->first;
        if (iterator->second.watch.expired()) {
            erase_entry_locked(iterator);
        } else if (mutation != GuestFileMutationKind::SubtreeCreate) {
            // Preserve the terminal event even if a hard link to the same
            // inode is installed at this path before the next knote probe.
            set_snapshot_locked(iterator, { next_revision_++, std::nullopt,
                mutation, std::nullopt });
        } else {
            // Retain the handle and aliases until the new namespace is probed.
            invalidate_watch_locked(iterator->second);
        }
        invalidate_global_identity(path);
    };
    std::string prefix { root };
    if (root != "/") {
        if (const auto exact = entries_.find(root); exact != entries_.end())
            invalidate(exact);
        prefix += '/';
    }
    for (auto it = entries_.lower_bound(prefix);
        it != entries_.end() && it->first.starts_with(prefix);)
        invalidate(it++);
}

void GuestFileGenerationRegistry::evict_entries_locked()
{
    while (entries_.size() > maximum_tracked_paths && !entry_lru_.empty()) {
        const auto victim = entries_.find(entry_lru_.front());
        if (victim->second.watch.expired())
            erase_entry_locked(victim);
        else
            touch_entry_locked(victim);
    }
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::record(
    const std::filesystem::path& path,
    std::optional<GuestFileGeneration> generation,
    GuestFileMutationKind mutation, bool force_revision,
    std::optional<ContentIdentity> content_identity)
{
    return record_normalized(normalize_path(path), std::move(generation),
        mutation, force_revision, std::move(content_identity));
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::record_normalized(
    const std::string& key,
    std::optional<GuestFileGeneration> generation,
    GuestFileMutationKind mutation, bool force_revision,
    std::optional<ContentIdentity> content_identity)
{
    std::lock_guard lock { mutex_ };
    const auto iterator = ensure_entry_locked(key);
    auto& entry = iterator->second;
    if (!force_revision && entry.snapshot.revision != 0 &&
        entry.snapshot.generation == generation) {
        entry.needs_reobserve = false;
        if (const auto watch = entry.watch.lock())
            watch->revision.store(entry.snapshot.revision, std::memory_order_release);
        return entry.snapshot;
    }
    set_snapshot_locked(iterator, { next_revision_++,
        std::move(generation), mutation, std::move(content_identity) });
    invalidate_global_identity(key, entry.snapshot.generation, !force_revision);
    enqueue_mutation_locked(key, mutation);
    evict_entries_locked();
    return entry.snapshot;
}

void GuestFileGenerationRegistry::enqueue_mutation_locked(
    const std::string& normalized_path, GuestFileMutationKind mutation)
{
    if (mutation == GuestFileMutationKind::Observation)
        return;
    mutation_generation_.fetch_add(1U, std::memory_order_release);
    std::string_view trimmed = normalized_path;
    while (trimmed.size() > 1U && trimmed.back() == '/')
        trimmed.remove_suffix(1U);
    if (const auto slash = trimmed.rfind('/');
        slash != std::string_view::npos) {
        const std::string_view parent =
            slash == 0U ? std::string_view { "/" } : trimmed.substr(0U, slash);
        if (parent != normalized_path) {
            if (const auto parent_entry = entries_.find(parent);
                parent_entry != entries_.end()) {
                invalidate_watch_locked(parent_entry->second);
            }
        }
    }
    for (auto event = pending_mutations_.rbegin();
        event != pending_mutations_.rend(); ++event) {
        if (event->path.string() != normalized_path)
            continue;
        if (mutation_priority(mutation) > mutation_priority(event->mutation)) {
            event->mutation = mutation;
        }
        return;
    }
    if (pending_mutations_.size() >= maximum_pending_mutations) {
        // Once an event is evicted, retaining the remaining path-level queue is
        // no longer a complete description of the tree.  Publish one structural
        // marker instead; the catalog consumer will rescan its bounded root and
        // recover every lost create, rename, and unlink deterministically.
        pending_mutations_.clear();
        pending_mutations_.push_back(GuestFileMutationEvent {
            next_mutation_sequence_++, std::filesystem::path { "/" },
            GuestFileMutationKind::Rename, true });
        return;
    }
    pending_mutations_.push_back(
        GuestFileMutationEvent { next_mutation_sequence_++,
            std::filesystem::path { normalized_path }, mutation });
    mutations_pending_.store(true, std::memory_order_release);
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::observe_normalized(
    std::string normalized_path, const GuestFileGeneration& generation)
{
    const auto key = normalized_path;
    std::lock_guard lock { mutex_ };
    const auto iterator = ensure_entry_locked(normalized_path);
    auto& entry = iterator->second;
    if (entry.snapshot.revision != 0 &&
        entry.snapshot.generation == generation) {
        return entry.snapshot;
    }
    set_snapshot_locked(iterator, { next_revision_++, generation,
        GuestFileMutationKind::Observation, std::nullopt });
    invalidate_global_identity(key, generation, true);
    evict_entries_locked();
    return entry.snapshot;
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::record_descriptor(
    const std::filesystem::path& path, const GuestFileGeneration& generation,
    GuestFileMutationKind mutation,
    std::optional<ContentIdentity> content_identity)
{
    const auto key = normalize_path(path);
    // The descriptor may have outlived an atomic replacement or unlink.  A
    // descriptor opened by the watcher is current only if the pathname still
    // resolves to the same vnode when publication reaches this point; this
    // check prevents detached Guest writeback from resurrecting an old path.
    const auto current_path_generation = read_generation(path);
    std::lock_guard lock { mutex_ };
    const auto current_entry = entries_.find(key);
    if (!current_path_generation || *current_path_generation != generation) {
        if (current_entry != entries_.end())
            return current_entry->second.snapshot;
        return { };
    }
    std::optional<GuestFileGenerationSnapshot> result;
    bool matched_key = false;
    const auto aliases = vnode_aliases_.find(
        { generation.device, generation.inode });
    if (aliases != vnode_aliases_.end()) {
        for (const auto iterator : aliases->second) {
            auto& [entry_path, entry] = *iterator;
            if (entry_path == key)
                matched_key = true;
            touch_entry_locked(iterator);
            set_snapshot_locked(iterator, { next_revision_++,
                generation, mutation, content_identity });
            invalidate_global_identity(entry_path, generation);
            enqueue_mutation_locked(entry_path, mutation);
            if (entry_path == key || !result)
                result = entry.snapshot;
        }
    }
    if (!matched_key) {
        // Descriptor identity and namespace identity are separate. A descriptor
        // may refer to an inode already known through another alias, but the
        // event's pathname still needs its own generation record. The
        // current-path check above has already ruled out a detached old vnode.
        const auto iterator = ensure_entry_locked(key);
        auto& entry = iterator->second;
        set_snapshot_locked(iterator, { next_revision_++,
            generation, mutation, std::move(content_identity) });
        invalidate_global_identity(key, generation);
        enqueue_mutation_locked(key, mutation);
        result = entry.snapshot;
    }
    evict_entries_locked();
    return *result;
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::observe(
    const std::filesystem::path& path)
{
    return record(
        path, read_generation(path), GuestFileMutationKind::Observation, false);
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::observe_watch(
    const std::string& normalized_path, const std::filesystem::path& path,
    const VnodeWatchHandle* handle, VnodeWatchHandle::Changes& changes)
{
    {
        std::lock_guard lock { mutex_ };
        if (handle && (handle->changes.removed || handle->changes.renamed)) {
            changes = handle->changes;
            return { }; // Never resolve a detached watch against a replacement.
        }
        if (const auto iterator = entries_.find(normalized_path);
            iterator != entries_.end() &&
            iterator->second.snapshot.revision != 0) {
            auto& entry = iterator->second;
            if (const auto watch = entry.watch.lock()) {
                if (!entry.needs_reobserve) {
                    changes = watch->changes;
                    return entry.snapshot;
                }
                // A second publisher must not be overwritten by a stale stat
                // after it has already signalled this handle.
                const auto generation = read_generation(path);
                if (entry.snapshot.generation != generation) {
                    set_snapshot_locked(iterator, { next_revision_++, generation,
                        GuestFileMutationKind::Observation, std::nullopt });
                    invalidate_global_identity(normalized_path);
                } else {
                    entry.needs_reobserve = false;
                    watch->revision.store(entry.snapshot.revision, std::memory_order_release);
                }
                changes = watch->changes;
                return entry.snapshot;
            }
            if (!entry.needs_reobserve)
                return entry.snapshot;
        }
    }
    return record_normalized(normalized_path, read_generation(path),
        GuestFileMutationKind::Observation, false);
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::publish(
    const std::filesystem::path& path, GuestFileMutationKind mutation)
{
    return record(path, read_generation(path), mutation, true);
}

GuestFileGenerationSnapshot GuestFileGenerationRegistry::publish_descriptor(
    const std::filesystem::path& path, int file_descriptor,
    GuestFileMutationKind mutation,
    std::optional<ContentIdentity> content_identity)
{
    struct stat file_stat { };
    if (file_descriptor < 0 || ::fstat(file_descriptor, &file_stat) != 0) {
        return publish(path, mutation);
    }
    auto result = record_descriptor(path, generation_from_stat(file_stat),
        mutation, std::move(content_identity));
    if (result.generation && result.content_identity) {
        seed_shared_file_identity(path, *result.generation,
            *result.content_identity, result.revision);
    }
    return result;
}

void GuestFileGenerationRegistry::publish_rename(
    const std::filesystem::path& source,
    const std::filesystem::path& destination)
{
    static_cast<void>(publish(source, GuestFileMutationKind::Rename));
    static_cast<void>(publish(destination, GuestFileMutationKind::Rename));
}

void GuestFileGenerationRegistry::publish_subtree_create(
    const std::filesystem::path& path)
{
    const auto normalized = normalize_path(path);
    {
        std::lock_guard lock { mutex_ };
        erase_subtree_entries_locked(normalized, GuestFileMutationKind::SubtreeCreate);
    }
    static_cast<void>(publish(path, GuestFileMutationKind::SubtreeCreate));
}

void GuestFileGenerationRegistry::publish_subtree_remove(
    const std::filesystem::path& path)
{
    const auto normalized = normalize_path(path);
    {
        std::lock_guard lock { mutex_ };
        erase_subtree_entries_locked(normalized, GuestFileMutationKind::SubtreeRemove);
    }
    static_cast<void>(publish(path, GuestFileMutationKind::SubtreeRemove));
}

void GuestFileGenerationRegistry::publish_subtree_rename(
    const std::filesystem::path& source,
    const std::filesystem::path& destination)
{
    const auto key = normalize_path(source);
    bool watched;
    {
        std::lock_guard lock { mutex_ };
        erase_subtree_entries_locked(key, GuestFileMutationKind::Rename);
        // The root knote has already recorded Rename. Keep the catalog's
        // subtree boundary without overwriting that descriptor observation.
        watched = entries_.contains(key);
        if (watched)
            enqueue_mutation_locked(key, GuestFileMutationKind::SubtreeRemove);
    }
    if (!watched)
        static_cast<void>(publish(source, GuestFileMutationKind::SubtreeRemove));
    publish_subtree_create(destination);
}

std::vector<GuestFileMutationEvent> GuestFileGenerationRegistry::take_mutations(
    std::size_t maximum_events)
{
    std::vector<GuestFileMutationEvent> result;
    if (maximum_events == 0)
        return result;
    std::lock_guard lock { mutex_ };
    const auto count = std::min(maximum_events, pending_mutations_.size());
    result.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        result.push_back(std::move(pending_mutations_.front()));
        pending_mutations_.pop_front();
    }
    mutations_pending_.store(!pending_mutations_.empty(), std::memory_order_release);
    return result;
}

std::size_t GuestFileGenerationRegistry::pending_mutation_count() const
{
    std::lock_guard lock { mutex_ };
    return pending_mutations_.size();
}

std::optional<GuestFileGenerationSnapshot> GuestFileGenerationRegistry::current(
    const std::filesystem::path& path) const
{
    const auto key = normalize_path(path);
    std::lock_guard lock { mutex_ };
    const auto entry = entries_.find(key);
    if (entry == entries_.end() ||
        (entry->second.needs_reobserve && !entry->second.watch.expired()))
        return std::nullopt;
    return entry->second.snapshot;
}

std::size_t GuestFileGenerationRegistry::tracked_path_count() const
{
    std::lock_guard lock { mutex_ };
    return entries_.size();
}

GuestFileIoState::~GuestFileIoState()
{
    if (file_descriptor >= 0) {
        static_cast<void>(::close(file_descriptor));
    }
}

bool GuestFileIoState::synchronize()
{
    // Published descriptors are immutable and the caller retains this owner.
    // A persistence wait must not hold the lazy-page/prefetch mutex.
    if (file_descriptor < 0)
        return false;
    int result;
    do {
        result = ::fsync(file_descriptor);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

std::optional<std::uint64_t> GuestSurfaceWriteTracker::generation() const noexcept
{
    const auto state = state_.load(std::memory_order_acquire);
    return state <= version_mask ? std::optional { state } : std::nullopt;
}

bool GuestSurfaceWriteTracker::usable() const noexcept
{
    return state_.load(std::memory_order_acquire) < disabled;
}

void GuestSurfaceWriteTracker::disable() noexcept
{
    state_.store(disabled, std::memory_order_release);
}

void GuestSurfaceWriteTracker::begin() noexcept
{
    auto state = state_.load(std::memory_order_relaxed);
    while (state < disabled) {
        const auto next = std::min(state + writer, disabled);
        if (state_.compare_exchange_weak(state, next, std::memory_order_acq_rel,
                std::memory_order_relaxed))
            return;
    }
}

void GuestSurfaceWriteTracker::finish() noexcept
{
    auto state = state_.load(std::memory_order_relaxed);
    while (state < disabled) {
        // Exhausting either packed field disables the shortcut permanently
        // so an old retained version can never appear current after wrap.
        const auto next = (state & version_mask) == version_mask
            ? disabled : state - writer + 1;
        if (state_.compare_exchange_weak(state, next, std::memory_order_release,
                std::memory_order_relaxed))
            return;
    }
}

bool GuestPageBacking::bind_surface_tracker(
    const std::shared_ptr<GuestSurfaceWriteTracker>& tracker)
{
    const auto lock = lock_instruction_write();
    if (file_backed() || surface_tracker_owner_)
        return false;
    static_cast<void>(enable_shared_write_tracking());
    surface_tracker_owner_ = tracker;
    surface_tracker_.store(tracker.get(), std::memory_order_release);
    return true;
}

GuestPageBacking::GuestPageBacking()
    : owned_bytes_ { std::make_unique<OwnedBytes>() }
    , bytes_ { owned_bytes_->bytes.data() }
    , reservation_identity_ { next_reservation_identity.fetch_add(
          1, std::memory_order_relaxed) }
{
    owned_backing_pages.fetch_add(1, std::memory_order_relaxed);
    live_page_backings.fetch_add(1, std::memory_order_relaxed);
}

GuestPageBacking::GuestPageBacking(InitialTracking) : GuestPageBacking()
{
    // No CPU table can yet contain this backing.
    shared_write_tracking_.store(true, std::memory_order_relaxed);
}

GuestPageBacking::GuestPageBacking(std::shared_ptr<NativeCanonicalSlot> slot)
    : native_slot_ { std::move(slot) }
    , native_bytes_ { &native_slot_->bytes() }
    , bytes_ { native_bytes_->data() }
    , reservation_identity_ { next_reservation_identity.fetch_add(
          1, std::memory_order_relaxed) }
{
    live_page_backings.fetch_add(1, std::memory_order_relaxed);
}

GuestPageBacking::GuestPageBacking(BorrowedBytes source)
    : bytes_ { source.bytes.data() }
    , file_writeback_ { std::move(source.file) }
    , file_offset_ { source.file_offset }
    , file_byte_count_ { guest_memory_page_size }
    , reservation_identity_ { next_reservation_identity.fetch_add(
          1, std::memory_order_relaxed) }
{
    borrowed_backing_pages.fetch_add(1, std::memory_order_relaxed);
    live_page_backings.fetch_add(1, std::memory_order_relaxed);
}

GuestPageBacking::GuestPageBacking(const GuestPageBacking& other)
    : owned_bytes_ { std::make_unique_for_overwrite<OwnedBytes>() }
    , bytes_ { owned_bytes_->bytes.data() }
    , reservation_identity_ { next_reservation_identity.fetch_add(
          1, std::memory_order_relaxed) }
{
    other.materialize();
    const std::scoped_lock lock { other.mutex_ };
    std::ranges::copy(other.bytes(), writable_bytes().begin());
    verified_code_range_.store(other.verified_code_range_.load(std::memory_order_acquire),
        std::memory_order_relaxed);
    owned_backing_pages.fetch_add(1, std::memory_order_relaxed);
    live_page_backings.fetch_add(1, std::memory_order_relaxed);
}

GuestPageBacking::~GuestPageBacking()
{
    delete reservation_granules_.load(std::memory_order_relaxed);
    if (owned_bytes_)
        owned_backing_pages.fetch_sub(1, std::memory_order_relaxed);
    else if (!native_slot_)
        borrowed_backing_pages.fetch_sub(1, std::memory_order_relaxed);
    live_page_backings.fetch_sub(1, std::memory_order_relaxed);
}

std::size_t GuestPageBacking::live_count() noexcept
{
    return live_page_backings.load(std::memory_order_relaxed);
}

void GuestPageBacking::mark_verified_code(
    std::uint32_t start, std::uint32_t end) noexcept
{
    if (start < end && end <= guest_memory_page_size)
        verified_code_range_.store(start | (end << 16U), std::memory_order_release);
}

bool GuestPageBacking::verified_code(
    std::uint32_t start, std::size_t size) const noexcept
{
    const auto range = verified_code_range_.load(std::memory_order_acquire);
    const auto end = range >> 16U;
    return range != 0 && start >= (range & 0xffffU) && start <= end &&
        size <= end - start;
}

void GuestPageBacking::invalidate_verified_code() noexcept
{
    if (verified_code_range_.load(std::memory_order_relaxed))
        verified_code_range_.store(0, std::memory_order_release);
}

GuestPageBytes GuestPageBacking::copy_bytes() const
{
    GuestPageBytes copy;
    std::ranges::copy(bytes(), copy.begin());
    return copy;
}

std::uint64_t GuestPageBacking::reservation_identity(
    std::uint32_t offset) const noexcept
{
    auto* granules = reservation_granules_.load(std::memory_order_acquire);
    if (granules == nullptr) {
        auto candidate = std::make_unique<ReservationGranules>();
        const auto identity =
            reservation_identity_.load(std::memory_order_relaxed);
        for (auto& granule : *candidate)
            granule.store(identity, std::memory_order_relaxed);
        granules = nullptr;
        if (reservation_granules_.compare_exchange_strong(granules,
                candidate.get(), std::memory_order_release,
                std::memory_order_acquire))
            granules = candidate.release();
    }
    return (*granules)[offset / guest_exclusive_granule_size].load(
        std::memory_order_acquire);
}

void GuestPageBacking::invalidate_reservation_identity(
    std::uint32_t offset, std::size_t size) noexcept
{
    auto* granules = reservation_granules_.load(std::memory_order_acquire);
    if (granules == nullptr || size == 0)
        return;
    const auto end =
        std::min<std::size_t>(guest_memory_page_size, offset + size);
    const auto identity =
        next_reservation_identity.fetch_add(1, std::memory_order_relaxed);
    for (auto index = offset / guest_exclusive_granule_size;
        index <
        (end + guest_exclusive_granule_size - 1) / guest_exclusive_granule_size;
        ++index)
        (*granules)[index].store(identity, std::memory_order_release);
}

std::optional<GuestFileGeneration> file_descriptor_generation(int descriptor)
{
    struct stat status {};
    if (::fstat(descriptor, &status) != 0)
        return std::nullopt;
    return generation_from_stat(status);
}

bool GuestPageBacking::needs_file_read() const
{
    if (!file_read_pending_.load(std::memory_order_acquire))
        return false;
    const std::lock_guard lock { mutex_ };
    return file_backing_ && !file_backing_->immutable_snapshot &&
           !file_backing_->immutable_file_view;
}

bool GuestPageBacking::materialize() const
{
    if (!file_read_pending_.load(std::memory_order_acquire))
        return false;
    const std::scoped_lock page_lock { mutex_ };
    if (!file_backing_)
        return false;

    const auto& file = file_backing_;
    auto& page_bytes = writable_bytes();
    std::fill(page_bytes.begin(), page_bytes.end(), std::byte { });
    if (file->immutable_file_view) {
        const auto snapshot =
            file->immutable_file_view->range(file_offset_, file_byte_count_);
        std::copy(snapshot.begin(), snapshot.end(), page_bytes.begin());
        finish_file_read_locked();
        return true;
    }
    if (file->immutable_snapshot) {
        const auto& snapshot = *file->immutable_snapshot;
        if (file_offset_ < snapshot.size()) {
            const auto available =
                snapshot.size() - static_cast<std::size_t>(file_offset_);
            const auto copied =
                std::min<std::size_t>(file_byte_count_, available);
            std::copy_n(
                snapshot.begin() + static_cast<std::ptrdiff_t>(file_offset_),
                copied, page_bytes.begin());
        }
        finish_file_read_locked();
        return true;
    }
    const auto io_state = file->io_state;
    const auto& vnode = file->object_identity;
    const std::scoped_lock pending_lock { vnode->writeback_mutex };
    const std::scoped_lock file_lock { io_state->mutex };
    std::size_t received = 0;
    while (received < file_byte_count_) {
        ssize_t count;
        do {
            count = ::pread(io_state->file_descriptor, page_bytes.data() + received,
                file_byte_count_ - received,
                static_cast<off_t>(file_offset_ + received));
        } while (count < 0 && errno == EINTR);
        if (count <= 0)
            break;
        received += static_cast<std::size_t>(count);
    }
    if (const auto pending = vnode->pending_writeback_pages.find(file_offset_);
        pending != vnode->pending_writeback_pages.end())
        std::copy_n(pending->second->begin(), file_byte_count_, page_bytes.begin());
    finish_file_read_locked();
    return received != 0;
}

bool GuestPageBacking::enable_shared_write_tracking()
{
    bool expected = false;
    if (!shared_write_tracking_.compare_exchange_strong(expected, true,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        return false;
    }
    static_cast<void>(global_shared_write_tracking_epoch.fetch_add(
        1, std::memory_order_release));
    return true;
}

std::uint64_t GuestPageBacking::shared_write_tracking_epoch()
{
    return global_shared_write_tracking_epoch.load(std::memory_order_acquire);
}

std::uint64_t GuestPageBacking::shared_write_generation() const
{
    return shared_write_generation_.load(std::memory_order_acquire);
}

void GuestPageBacking::enable_shared_execution_tracking()
{
    shared_execution_tracking_.store(true, std::memory_order_release);
    static_cast<void>(enable_shared_write_tracking());
}

std::uint64_t GuestPageBacking::shared_execution_generation() noexcept
{
    return global_shared_execution_generation.load(std::memory_order_acquire);
}

std::shared_ptr<const std::atomic<std::uint64_t>> GuestPageBacking::pin_shared_write_generation()
{
    const std::scoped_lock lock { mutex_ };
    auto& token = cold().token;
    if (!token) {
        token = std::make_shared<std::atomic<std::uint64_t>>(0);
        shared_write_token_ptr_.store(token.get(), std::memory_order_release);
    }
    return token;
}

void GuestPageBacking::mark_shared_write()
{
    if (!shared_write_tracking_enabled())
        return;
    publish_shared_write();
}

void GuestPageBacking::publish_shared_write() noexcept
{
    invalidate_verified_code();
    static_cast<void>(
        shared_write_generation_.fetch_add(1, std::memory_order_release));
    if (shared_execution_tracking_.load(std::memory_order_acquire))
        global_shared_execution_generation.fetch_add(
            1, std::memory_order_release);
    if (auto* token = shared_write_token_ptr_.load(std::memory_order_acquire)) {
        token->fetch_add(1, std::memory_order_release);
        // Publish the aggregate last. Acquiring it must also observe the
        // individual backing token, including writes from other tasks.
        const std::lock_guard lock { tracked_write_mutex };
        const auto next = tracked_write_generation.load(std::memory_order_relaxed);
        tracked_writes[next % tracked_writes.size()] = storage_identity();
        tracked_write_generation.store(next + 1, std::memory_order_release);
    }
}

bool GuestPageBacking::file_backed() const
{
    return static_cast<bool>(file_writeback_);
}

std::shared_ptr<GuestFileIoState> GuestPageBacking::writeback_io_state() const
{
    return file_writeback_ ? file_writeback_->io_state : nullptr;
}

std::optional<SharedMemoryIdentity> GuestPageBacking::shared_file_identity(
    std::uint32_t offset) const
{
    if (!shared_vnode_ || !file_writeback_ || !file_writeback_->object_identity)
        return std::nullopt;
    return SharedMemoryIdentity { file_writeback_->object_identity,
        file_offset_ + offset };
}

std::uint32_t FilePageCache::page_hash(const Key& key) noexcept
{
    // Offsets are usually page aligned. Spread their high bits across
    // buckets even on implementations that use a power-of-two table.
    std::uint64_t hash = ContentIdentityHash {}(key.content_identity);
    const auto mix = [&](std::uint64_t value) {
        hash ^= std::hash<std::uint64_t> {}(value) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    };
    mix(key.file_offset / guest_memory_page_size);
    mix(key.file_offset % guest_memory_page_size);
    mix(key.generation.inode);
    mix(key.generation_revision);
    mix(key.byte_count);
    return static_cast<std::uint32_t>(hash ^ (hash >> 32U));
}

FilePageCache::PageId FilePageCache::page_id_locked(const Key& key) const noexcept
{
    const auto hash = page_hash(key);
    const auto mask = page_index_.size() - 1U;
    for (auto i = hash & mask;; i = (i + 1U) & mask) {
        const auto bucket = page_index_[i];
        if (bucket.id == no_page)
            return no_page;
        if (bucket.hash == hash && pages_[bucket.id].key == key)
            return bucket.id;
    }
}

void FilePageCache::index_page_locked(PageBucket bucket) noexcept
{
    const auto mask = page_index_.size() - 1U;
    auto i = bucket.hash & mask;
    while (page_index_[i].id != no_page)
        i = (i + 1U) & mask;
    page_index_[i] = bucket;
}

void FilePageCache::erase_slot_locked(PageId id) noexcept
{
    auto& record = pages_[id];
    const auto mask = page_index_.size() - 1U;
    auto hole = record.hash & mask;
    while (page_index_[hole].id != id)
        hole = (hole + 1U) & mask;
    // Shift only buckets whose probe crosses the hole, including wraparound.
    for (auto i = (hole + 1U) & mask; page_index_[i].id != no_page; i = (i + 1U) & mask) {
        const auto home = page_index_[i].hash & mask;
        if (((hole - home) & mask) < ((i - home) & mask)) {
            page_index_[hole] = page_index_[i];
            hole = i;
        }
    }
    page_index_[hole] = {};
    record = {};
    record.newer = std::exchange(free_page_, id);
}

void FilePageCache::unlink_page_locked(PageList& list, PageId id) noexcept
{
    const auto& record = pages_[id];
    if (record.older == no_page)
        list.first = record.newer;
    else
        pages_[record.older].newer = record.newer;
    if (record.newer == no_page)
        list.last = record.older;
    else
        pages_[record.newer].older = record.older;
    --list.size;
}

void FilePageCache::append_page_locked(PageList& list, PageId id) noexcept
{
    auto& record = pages_[id];
    record.older = list.last;
    record.newer = no_page;
    if (list.last == no_page)
        list.first = id;
    else
        pages_[list.last].newer = id;
    list.last = id;
    ++list.size;
}

void FilePageCache::touch_identity_locked(
    std::map<std::string, Identity>::iterator iterator)
{
    identity_lru_.splice(
        identity_lru_.end(), identity_lru_, iterator->second.lru_position);
    iterator->second.lru_position = std::prev(identity_lru_.end());
}

void FilePageCache::store_identity_locked(
    const std::string& path, Identity identity)
{
    const auto existing = identities_.find(path);
    if (existing == identities_.end()) {
        identity_lru_.push_back(path);
        identity.lru_position = std::prev(identity_lru_.end());
        identities_.emplace(path, std::move(identity));
    } else {
        identity.lru_position = existing->second.lru_position;
        existing->second = std::move(identity);
        touch_identity_locked(existing);
    }
    evict_identity_locked();
}

void FilePageCache::erase_identity_locked(
    std::map<std::string, Identity>::iterator iterator)
{
    identity_lru_.erase(iterator->second.lru_position);
    identities_.erase(iterator);
}

void FilePageCache::evict_identity_locked()
{
    if (limits_.maximum_identity_entries == 0U)
        return;
    while (identities_.size() > limits_.maximum_identity_entries &&
           !identity_lru_.empty()) {
        const auto key = std::move(identity_lru_.front());
        identity_lru_.pop_front();
        const auto identity = identities_.find(key);
        if (identity != identities_.end())
            identities_.erase(identity);
    }
}

void FilePageCache::erase_path_locked(const std::string& path)
{
    if (const auto identity = identities_.find(path);
        identity != identities_.end()) {
        erase_identity_locked(identity);
    }
    const auto found = pages_by_path_.find(path);
    if (found == pages_by_path_.end())
        return;
    for (const auto id : found->second) {
        unlink_page_locked(pages_[id].page ? lru_ : evicted_, id);
        erase_slot_locked(id);
    }
    pages_by_path_.erase(found);
}

// Caller has already unlinked the record from its recency list.
void FilePageCache::erase_indexed_page_locked(PageId id)
{
    const auto found = pages_by_path_.find(pages_[id].key.path);
    auto& group = found->second;
    const auto index = pages_[id].path_index;
    group[index] = group.back();
    pages_[group[index]].path_index = index;
    group.pop_back();
    erase_slot_locked(id);
    if (group.empty())
        pages_by_path_.erase(found);
}

bool FilePageCache::release_idle_page(const std::shared_ptr<GuestPageBacking>& page)
{
    if (page.use_count() == 1)
        return true;
    if (page.use_count() != 2 || !page->file_writeback_)
        return false;
    const auto key = file_page_key(*page->file_writeback_, page->file_offset_,
        page->file_byte_count_, false);
    std::lock_guard lock { mutex_ };
    const auto id = page_id_locked(key);
    if (id == no_page || pages_[id].page != page || page.use_count() != 2)
        return false;
    // The caller is retiring the last private mapping of this immutable
    // page. Avoid retaining one expired weak record per idle eviction.
    if (!key.immutable_snapshot)
        return false;
    unlink_page_locked(lru_, id);
    erase_indexed_page_locked(id);
    return true;
}

void FilePageCache::trim_idle()
{
    std::lock_guard lock { mutex_ };
    evict_locked(limits_.maximum_pages / 2);
}

void FilePageCache::evict_locked(std::size_t limit)
{
    if (limits_.maximum_pages == 0U)
        return;
    while (lru_.size > limit) {
        // Inspect at most two older weak entries per eviction. This keeps
        // up with insertion without a full sweep on a page fault.
        const auto count = std::min<std::size_t>(2, evicted_.size);
        for (std::size_t i = 0; i < count; ++i) {
            const auto entry = evicted_.first;
            unlink_page_locked(evicted_, entry);
            if (pages_[entry].backing.expired()) {
                erase_indexed_page_locked(entry);
            } else {
                append_page_locked(evicted_, entry);
            }
        }

        const auto victim = lru_.first;
        unlink_page_locked(lru_, victim);
        pages_[victim].page.reset();
        if (pages_[victim].backing.expired()) {
            erase_indexed_page_locked(victim);
        } else {
            append_page_locked(evicted_, victim);
        }
    }
}

std::shared_ptr<GuestPageBacking> FilePageCache::find_page_locked(
    const Key& key)
{
    // Shared aliases follow the live vnode across generation changes and LRU
    // eviction; private mappings retain their exact generation key.
    if (key.shared_vnode && !key.immutable_snapshot) {
        const auto [first, last] = mutable_pages_.equal_range(
            MutablePageKey { key.generation.device, key.generation.inode, key.file_offset });
        for (auto it = first; it != last; ++it)
            if (auto page = it->second.lock(); page && page->shared_vnode_)
                return page;
    }
    const auto id = page_id_locked(key);
    if (id == no_page)
        return {};
    auto& record = pages_[id];
    if (record.page) {
        if (id != lru_.last) {
            unlink_page_locked(lru_, id);
            append_page_locked(lru_, id);
        }
    } else {
        unlink_page_locked(evicted_, id);
        record.page = record.backing.lock();
        if (!record.page) {
            erase_indexed_page_locked(id);
            return {};
        }
        append_page_locked(lru_, id);
        evict_locked(limits_.maximum_pages);
    }
    return record.page;
}

FilePageCache::Key FilePageCache::file_page_key(const GuestFileBacking& mapping,
    std::uint64_t file_offset, std::uint32_t byte_count, bool shared_vnode)
{
    return { mapping.cache_path, mapping.generation, mapping.generation_revision,
        mapping.content_identity, file_offset, byte_count,
        static_cast<bool>(mapping.immutable_snapshot) ||
            static_cast<bool>(mapping.immutable_file_view), shared_vnode,
        false, mapping.immutable_data_only };
}

void FilePageCache::insert_page_locked(Key key,
    const std::shared_ptr<GuestPageBacking>& page)
{
    if (free_page_ == no_page) {
        // All slots are live. Keep the probe table at most half full.
        if (pages_.size() == page_index_.size() / 2U) {
            std::vector<PageBucket> old(page_index_.size() * 2U);
            page_index_.swap(old);
            for (const auto bucket : old)
                if (bucket.id != no_page)
                    index_page_locked(bucket);
        }
        pages_.emplace_back();
        free_page_ = static_cast<PageId>(pages_.size() - 1U);
    }
    const auto id = free_page_;
    // Intern once per path. Rehash preserves references to unordered_map keys.
    auto group = pages_by_path_.find(key.path);
    if (group == pages_by_path_.end())
        group = pages_by_path_.try_emplace(std::string { key.path }).first;
    key.path = group->first;
    auto& entries = group->second;
    const auto path_index = static_cast<PageId>(entries.size());
    try {
        entries.push_back(id);
        page->reflects_file_writes_ = !key.immutable_snapshot;
        if (page->reflects_file_writes()) {
            mutable_pages_.emplace(MutablePageKey { key.generation.device,
                                       key.generation.inode, key.file_offset }, page);
            ++mutable_page_insertions_since_prune_;
        }
    } catch (...) {
        if (entries.size() > path_index)
            entries.pop_back();
        if (entries.empty())
            pages_by_path_.erase(group);
        throw;
    }
    free_page_ = pages_[id].newer;
    const auto hash = page_hash(key);
    pages_[id] = PageRecord { key, page, page, hash, path_index };
    index_page_locked({ hash, id });
    append_page_locked(lru_, id);
}

void FilePageCache::maintain_pages_locked()
{
    // Charge each full weak-index sweep to at least one index-size worth of
    // new entries, rather than repeatedly scanning an expanding live set.
    if (mutable_page_insertions_since_prune_ >= mutable_page_prune_interval_)
        prune_mutable_pages_locked();
    evict_locked(limits_.maximum_pages);
}

std::shared_ptr<GuestPageBacking> FilePageCache::try_resident_private_page(
    const GuestFileBacking& mapping, std::uint64_t file_offset, std::uint32_t byte_count)
{
    const auto key = file_page_key(mapping, file_offset, byte_count, false);
    std::shared_lock cache_lock { mutex_, std::try_to_lock };
    if (!cache_lock)
        return {};
    const auto id = page_id_locked(key);
    if (id == no_page || !pages_[id].page)
        return {};
    auto page = pages_[id].page;
    cache_lock.unlock();

    // A mapped file can require a lazy page-in. Heap snapshots, like
    // owned cache pages, were already populated by the loader.
    if (page->file_read_pending_.load(std::memory_order_acquire))
        return {};
    if (page->has_immutable_bytes() && !page->file_writeback_->immutable_snapshot) {
#if defined(__linux__)
        unsigned char resident = 0;
        if (::mincore(const_cast<std::byte*>(page->bytes_), guest_memory_page_size, &resident) ||
            !(resident & 1U))
            return {};
#else
        return {};
#endif
    }
    return page;
}

bool FilePageCache::needs_file_read(const std::shared_ptr<GuestFileBacking>& mapping,
    std::uint64_t file_offset, std::uint32_t byte_count, bool shared_vnode)
{
    if (mapping->shared_anonymous_pages)
        return false;
    // Loader snapshots materialize from retained immutable bytes, not a vnode
    // read. Match GuestPageBacking::needs_file_read even on a cache miss.
    if (mapping->immutable_snapshot || mapping->immutable_file_view)
        return false;
    const auto key = file_page_key(*mapping, file_offset, byte_count, shared_vnode);
    if (!shared_vnode) {
        std::shared_lock lock { mutex_ };
        const auto id = page_id_locked(key);
        if (id == no_page)
            return true;
        if (pages_[id].page)
            return pages_[id].page->needs_file_read();
    }
    const std::unique_lock lock { mutex_ };
    auto page = find_page_locked(key);
    return !page || page->needs_file_read();
}

void FilePageCache::publish_pages(PreparedFilePages& prepared, bool shared_vnode)
{
    const auto& file = prepared.file_;
    const auto& vnode = file->object_identity;
    auto key = file_page_key(*file, file->first_offset, 0, shared_vnode);
    const std::scoped_lock cache_lock { mutex_ };
    for (const auto& candidate : prepared.pages_) {
        key.file_offset = candidate->file_offset_;
        key.byte_count = candidate->file_byte_count_;
        auto page = find_page_locked(key);
        if (!page) {
            candidate->shared_vnode_ = shared_vnode;
            const std::lock_guard pending_lock { vnode->writeback_mutex };
            if (const auto pending = vnode->pending_writeback_pages.find(key.file_offset);
                pending != vnode->pending_writeback_pages.end())
                std::copy_n(pending->second->begin(), key.byte_count,
                    candidate->writable_bytes().begin());
            insert_page_locked(key, candidate);
            continue;
        }
        const std::lock_guard page_lock { page->mutex_ };
        // Resident aliases, including completed descriptor writes, win.
        // A detached read of a shorter mapping cannot initialize a longer
        // live page. Leave it lazy so the fault reads the current extent.
        if (!page->file_backing_ ||
            (shared_vnode && page->file_byte_count_ != key.byte_count))
            continue;
        const std::lock_guard pending_lock { vnode->writeback_mutex };
        page->writable_bytes() = candidate->writable_bytes();
        if (const auto pending = vnode->pending_writeback_pages.find(key.file_offset);
            pending != vnode->pending_writeback_pages.end())
            std::copy_n(pending->second->begin(), key.byte_count,
                page->writable_bytes().begin());
        page->finish_file_read_locked();
    }
    maintain_pages_locked();
}

void FilePageCache::prune_mutable_pages_locked()
{
    const PerformanceLatencyScope timing { PerfLatencyKind::VmCachePrune };
    std::erase_if(mutable_pages_,
        [](const auto& entry) { return entry.second.expired(); });
    mutable_page_insertions_since_prune_ = 0;
    mutable_page_prune_interval_ = std::max<std::size_t>(1024U, mutable_pages_.size());
}

FilePageCache::FilePageCache(FilePageCacheLimits limits,
    std::shared_ptr<GuestFileGenerationRegistry> generation_registry)
    : limits_ { limits }
    , generation_registry_ {
        generation_registry ? std::move(generation_registry)
                            : std::make_shared<GuestFileGenerationRegistry>()
    }
{
}

void FilePageCache::set_generation_registry(
    std::shared_ptr<GuestFileGenerationRegistry> generation_registry)
{
    if (!generation_registry) {
        generation_registry = std::make_shared<GuestFileGenerationRegistry>();
    }
    std::lock_guard lock { mutex_ };
    generation_registry_ = std::move(generation_registry);
}

std::optional<std::shared_ptr<GuestFileBacking>> FilePageCache::open_mapping(
    const std::filesystem::path& path, std::uint64_t file_offset,
    std::uint64_t size, std::optional<GuestFileGeneration> expected_generation,
    std::optional<ContentIdentity> expected_content_identity,
    std::shared_ptr<const std::vector<std::byte>> immutable_snapshot,
    std::shared_ptr<const ImmutableFileView> immutable_file_view,
    std::shared_ptr<const GuestFileBacking> reusable_mapping)
{
    auto preparation =
        prepare_mapping(path, file_offset, size, std::move(expected_generation),
            std::move(expected_content_identity), std::move(immutable_snapshot),
            std::move(immutable_file_view), std::move(reusable_mapping));
    if (!preparation)
        return std::nullopt;
    preparation->complete();
    const auto result = preparation->result();
    return result && *result ? result : std::nullopt;
}

std::shared_ptr<FileMappingPreparation> FileMappingPreparation::begin(
    std::shared_ptr<FilePageCache> cache, const std::filesystem::path& path,
    std::uint64_t file_offset, std::uint64_t size, int source_descriptor,
    bool defer_completion, std::uint64_t eof_alignment, Extent extent, Identity identity)
{
    if (!cache || (extent == Extent::LiveVnode && source_descriptor < 0))
        return { };
    auto preparation = cache->prepare_mapping(
        path, file_offset, size, std::nullopt, std::nullopt, { }, { }, { },
        source_descriptor, defer_completion, eof_alignment, extent, identity);
    if (preparation) {
        preparation->cache_ = std::move(cache);
        // HostFileMappingPreparer owns two single-worker lanes. Distribute
        // cold work across both, without counting synchronous loader opens.
        // The completion closure enforces the same digest on either lane.
        if (preparation->use_identity_lane_) {
            static std::atomic_uint next_lane {};
            preparation->use_identity_lane_ =
                next_lane.fetch_add(1, std::memory_order_relaxed) % 2 == 0;
        }
    }
    return preparation;
}

bool FileMappingPreparation::ready() const noexcept
{
    return ready_.load(std::memory_order_acquire);
}

std::optional<std::shared_ptr<GuestFileBacking>>
FileMappingPreparation::result() const
{
    return ready() ? std::optional { result_ } : std::nullopt;
}

void FileMappingPreparation::complete()
{
    if (started_.test_and_set(std::memory_order_acq_rel))
        return;
    try {
        result_ = completion_();
    } catch (...) {
        result_.reset();
    }
    completion_ = { };
    ready_.store(true, std::memory_order_release);
}

void FileMappingPreparation::commit()
{
    const PerformanceLatencyScope timing { PerfLatencyKind::VmMappingCommit };
    admission_.reset();
}

std::shared_ptr<FileMappingPreparation> FilePageCache::prepare_mapping(
    const std::filesystem::path& path, std::uint64_t file_offset,
    std::uint64_t size, std::optional<GuestFileGeneration> expected_generation,
    std::optional<ContentIdentity> expected_content_identity,
    std::shared_ptr<const std::vector<std::byte>> immutable_snapshot,
    std::shared_ptr<const ImmutableFileView> immutable_file_view,
    std::shared_ptr<const GuestFileBacking> reusable_mapping,
    int source_descriptor, bool defer_completion, std::uint64_t eof_alignment,
    FileMappingPreparation::Extent extent, FileMappingPreparation::Identity identity_policy)
{
    if (size == 0 || eof_alignment == 0 ||
        file_offset % guest_memory_page_size != 0) {
        return { };
    }

    // Descriptorless snapshots still follow ordinary VFS generation,
    // pathname and vnode checks, including replacement before mapping.
    std::shared_ptr<const ImmutableFileView> snapshot_view;
    if (immutable_file_view && immutable_file_view->backing_path().empty())
        snapshot_view = std::move(immutable_file_view);
    const auto reusable =
        reusable_mapping && !immutable_file_view &&
                reusable_mapping->immutable_file_view == snapshot_view &&
                reusable_mapping->immutable_snapshot == immutable_snapshot &&
                reusable_mapping->path == path &&
                (!expected_generation ||
                    *expected_generation == reusable_mapping->generation) &&
                (!expected_content_identity ||
                    *expected_content_identity ==
                        reusable_mapping->content_identity)
            ? std::move(reusable_mapping)
            : std::shared_ptr<const GuestFileBacking> { };
    std::shared_ptr<GuestFileIoState> descriptor_owner;
    int descriptor = -1;
    if (reusable) {
        const auto& io_state = reusable->io_state;
        if (!io_state)
            return { };
        const std::scoped_lock lock { io_state->mutex };
        descriptor = io_state->file_descriptor;
        if (descriptor < 0)
            return { };
        descriptor_owner = io_state;
    } else if (source_descriptor >= 0) {
        // Borrow only during begin(). Pin an independent pager owner below
        // before a cold hash can leave the dispatch thread.
        descriptor = source_descriptor;
    } else if (!immutable_file_view) {
        descriptor = open_mapping_descriptor(path, source_descriptor);
        if (descriptor < 0)
            return { };
        descriptor_owner = std::make_shared<GuestFileIoState>();
        descriptor_owner->file_descriptor = descriptor;
    }

    struct stat file_stat { };
    std::uintmax_t file_size { };
    GuestFileGeneration generation { };
    std::filesystem::file_time_type modified { };
    if (immutable_file_view) {
        file_size = immutable_file_view->size();
        generation = immutable_file_view->generation();
    } else {
        if (::fstat(descriptor, &file_stat) != 0 ||
            !S_ISREG(file_stat.st_mode) || file_stat.st_size < 0) {
            return { };
        }
        file_size = static_cast<std::uintmax_t>(file_stat.st_size);
        generation = generation_from_stat(file_stat);
        modified = file_time_from_stat(file_stat);
    }
    if (reusable && generation != reusable->generation) {
        return { };
    }
    if (snapshot_view && (snapshot_view->generation() != generation ||
            !expected_content_identity || snapshot_view->content_identity() != *expected_content_identity))
        return {};
    if (immutable_snapshot && immutable_snapshot->size() != file_size) {
        return { };
    }
    if (expected_generation && *expected_generation != generation) {
        return { };
    }
    const auto available =
        file_offset < file_size ? file_size - file_offset : 0;
    if (extent == FileMappingPreparation::Extent::LiveVnode) {
        constexpr std::uint64_t limit = std::numeric_limits<off_t>::max();
        if (file_offset > limit || size > limit - file_offset)
            return { };
    } else {
        const auto remainder = available % eof_alignment;
        const auto padding = remainder == 0 ? 0 : eof_alignment - remainder;
        if (size > available && size - available > padding)
            return { };
    }
    // The private page key already compares the entire fstat generation
    // (including ctime), the registry revision, range and sharing mode.
    // Never publish a synthetic digest into a content-addressed index.
    const bool data = identity_policy == FileMappingPreparation::Identity::Generation &&
        !expected_content_identity && !immutable_file_view && !immutable_snapshot &&
        !snapshot_view && !reusable;
    // An immutable view already carries the exact generation and content
    // identity. Use its content-addressed backing as the page-cache key and
    // avoid rebuilding the guest namespace path for every shared-cache range.
    // Ordinary mappings retain the namespace/canonical split below because
    // their path can be replaced while a descriptor remains alive.
    const auto normalized_path = [&] {
        if (data)
            return std::string {}; // A vnode key is independent of the spelling of an alias.
        if (immutable_file_view)
            return immutable_file_view->backing_path().string();
        if (reusable)
            return reusable->cache_path;
        if (source_descriptor >= 0) {
            if (auto key = canonical_open_path(source_descriptor, path,
                    generation.device, generation.inode))
                return std::move(*key);
        }
        return stable_path(path);
    }();
    std::shared_ptr<GuestFileGenerationRegistry> generation_registry;
    std::uint64_t generation_revision = 0;
    {
        const std::scoped_lock lock { mutex_ };
        generation_registry = generation_registry_;
    }
    if (reusable) {
        generation_revision = reusable->generation_revision;
    } else if (generation_registry && !immutable_file_view) {
        if (source_descriptor >= 0) {
            // Detached open vnodes cannot replace the namespace record of a
            // new file at the same path. Warm mappings reuse its revision.
            auto observed = generation_registry->current(path);
            if (!observed || observed->generation != generation)
                observed = generation_registry->observe(path);
            if (observed->generation == generation)
                generation_revision = observed->revision;
        } else {
            const auto observed = generation_registry->observe_normalized(
                namespace_path(path), generation);
            generation_revision = observed.revision;
        }
    }
    if (data && generation_registry && (file_stat.st_nlink > 1 || !generation_revision)) {
        // Hard links have separate namespace records. Use the oldest matching
        // observation until a guest mutation establishes a newer boundary.
        // Detached descriptors never borrow the replacement's revision.
        auto& registry = *generation_registry;
        const std::lock_guard lock { registry.mutex_ };
        const auto aliases = registry.vnode_aliases_.find({ generation.device, generation.inode });
        std::uint64_t first = 0, mutation = 0;
        if (aliases != registry.vnode_aliases_.end()) {
            for (const auto alias : aliases->second) {
                const auto& observed = alias->second.snapshot;
                if (observed.generation != generation)
                    continue;
                if (!first || first > observed.revision)
                    first = observed.revision;
                if (observed.last_mutation != GuestFileMutationKind::Observation)
                    mutation = std::max(mutation, observed.revision);
            }
        }
        generation_revision = first ? std::max(first, mutation) : registry.next_revision_++;
    }
    std::optional<ContentIdentity> content_identity;
    if (data) {
        // Empty means no portable identity. The vnode key is always checked
        // independently of this field, including on a detached descriptor.
        content_identity.emplace();
    } else if (immutable_file_view) {
        content_identity = immutable_file_view->content_identity();
    } else if (reusable) {
        const std::scoped_lock lock { mutex_ };
        ++stats_.identity_queries;
        ++stats_.identity_hits;
        content_identity = reusable->content_identity;
    } else {
        const std::scoped_lock lock { mutex_ };
        ++stats_.identity_queries;
        const auto identity = identities_.find(normalized_path);
        if (identity != identities_.end() &&
            identity->second.generation == generation &&
            identity->second.generation_revision == generation_revision) {
            touch_identity_locked(identity);
            content_identity = identity->second.content_identity;
            ++stats_.identity_hits;
        } else {
            if (identity != identities_.end()) {
                erase_path_locked(normalized_path);
                ++stats_.generation_invalidations;
            }
        }
    }
    if (!content_identity && expected_content_identity && (immutable_snapshot || snapshot_view)) {
        // MachOImage has already read and generation-validated this immutable
        // snapshot. Reuse its identity directly so mapping the parsed image
        // does not hash the same bytes a second time.
        content_identity = *expected_content_identity;
        seed_shared_file_identity(normalized_path, generation,
            *content_identity, generation_revision);
        const std::scoped_lock lock { mutex_ };
        store_identity_locked(
            normalized_path, Identity { generation, generation_revision,
                                 *content_identity, { } });
        ++stats_.identity_hits;
    }
    if (!content_identity) {
        {
            const std::scoped_lock lock { global_identity_mutex };
            content_identity = lookup_identity_locked(normalized_path, generation, generation_revision);
        }
        if (content_identity) {
            const std::scoped_lock cache_lock { mutex_ };
            store_identity_locked(
                normalized_path, Identity { generation, generation_revision,
                                     *content_identity, { } });
            ++stats_.identity_hits;
        }
    }
    bool retained_pager = false;
    if (source_descriptor >= 0 && !immutable_file_view && !reusable) {
        if (data) {
            const std::shared_lock lock { mutex_ };
            const auto it = data_pagers_.find({ generation.device, generation.inode });
            if (it != data_pagers_.end()) {
                auto pager = it->second.lock();
                if (pager && reusable_pager_descriptor(pager->file_descriptor))
                    descriptor_owner = std::move(pager);
            }
        } else if (content_identity) {
            const std::scoped_lock lock { global_identity_mutex };
            const auto entry = global_identities.find(normalized_path);
            if (entry != global_identities.end() &&
                entry->second.generation == generation &&
                identity_revision_matches(entry->second.generation_revision,
                    generation_revision) &&
                entry->second.content_identity == *content_identity)
                descriptor_owner = entry->second.io_state.lock();
        }
        if (descriptor_owner) {
            retained_pager = true;
            descriptor = descriptor_owner->file_descriptor;
        } else {
            descriptor = open_mapping_descriptor(path, source_descriptor);
            if (descriptor < 0)
                return { };
            descriptor_owner = std::make_shared<GuestFileIoState>();
            descriptor_owner->file_descriptor = descriptor;
        }
    }
    auto preparation = std::make_shared<FileMappingPreparation>();
    const auto cached_identity = content_identity.has_value();
    preparation->use_identity_lane_ = !cached_identity;
    preparation->completion_ =
        [this, path, file_offset, size, expected_content_identity,
            immutable_snapshot = std::move(immutable_snapshot),
            immutable_file_view = std::move(immutable_file_view), reusable,
            snapshot_view = std::move(snapshot_view),
            descriptor_owner = std::move(descriptor_owner), descriptor,
            file_stat, file_size, available, generation, modified,
            normalized_path, generation_registry, generation_revision,
            content_identity, retained_pager, data]() mutable -> std::shared_ptr<GuestFileBacking> {
        if (!content_identity) {
            const auto identity_result = shared_file_identity(
                normalized_path, descriptor, generation, generation_revision);
            content_identity = identity_result.content_identity;
            if (!content_identity) {
                return { };
            }
            const std::scoped_lock lock { mutex_ };
            if (identity_result.computed) {
                ++stats_.sha_computations;
                stats_.sha_bytes += static_cast<std::uint64_t>(file_size);
            } else {
                ++stats_.identity_hits;
            }
            store_identity_locked(
                normalized_path, Identity { generation, generation_revision,
                                     *content_identity, { } });
        }
        if (!immutable_file_view) {
            struct stat final_file_stat { };
            if (::fstat(descriptor, &final_file_stat) != 0 ||
                !same_file_stat(file_stat, final_file_stat)) {
                return { };
            }
        }
        if (expected_content_identity &&
            *expected_content_identity != *content_identity) {
            return { };
        }

        // Every immutable executable mapping used to retain its own descriptor.
        // Firmware fork fan-out maps the same binaries into many AddressSpaces
        // and can therefore exhaust a normal host RLIMIT_NOFILE even though
        // only a modest number of distinct vnodes are in use. Share the
        // descriptor for an unchanged canonical path/generation; replacement
        // installs a new record while existing mappings keep the old vnode
        // alive through their shared state.
        std::shared_ptr<GuestFileIoState> io_state;
        if (reusable) {
            io_state = reusable->io_state;
        } else if (data || retained_pager) {
            io_state = descriptor_owner;
        } else if (!immutable_file_view) {
            const std::scoped_lock lock { global_identity_mutex };
            const auto identity = global_identities.find(normalized_path);
            if (identity != global_identities.end() &&
                identity->second.generation == generation &&
                identity_revision_matches(identity->second.generation_revision,
                    generation_revision) &&
                identity->second.content_identity == *content_identity) {
                touch_global_identity_locked(identity);
                io_state = identity->second.io_state.lock();
                if (!io_state) {
                    io_state = descriptor_owner;
                    identity->second.io_state = io_state;
                }
            }
        }
        if (!io_state) {
            io_state = descriptor_owner ? descriptor_owner
                                        : std::make_shared<GuestFileIoState>();
        }

        auto mapping = std::make_shared<GuestFileBacking>(path, file_offset,
            file_offset + std::min<std::uintmax_t>(size, available));
        mapping->cache_path = normalized_path;
        mapping->file_size = file_size;
        mapping->modified = modified;
        mapping->generation = generation;
        mapping->generation_revision = generation_revision;
        mapping->content_identity = *content_identity;
        mapping->immutable_snapshot = std::move(immutable_snapshot);
        mapping->immutable_file_view = snapshot_view ? std::move(snapshot_view)
                                                     : std::move(immutable_file_view);
        mapping->generation_registry = generation_registry;
        mapping->io_state = std::move(io_state);
        if (mapping->io_state->file_descriptor >= 0) {
            const std::scoped_lock lock { mutex_ };
            // A concurrent preparation may have published another pager.
            // Only share descriptors suitable for positioned writeback.
            if (data && reusable_pager_descriptor(mapping->io_state->file_descriptor)) {
                auto& pager = data_pagers_[{ generation.device, generation.inode }];
                if (auto existing = pager.lock(); existing &&
                    reusable_pager_descriptor(existing->file_descriptor))
                    mapping->io_state = std::move(existing);
                else
                    pager = mapping->io_state;
            }
            auto& owner = file_objects_[{ generation.device, generation.inode }];
            mapping->object_identity = owner.lock();
            if (!mapping->object_identity) {
                mapping->object_identity = mapping->io_state;
                owner = mapping->object_identity;
                maintain_file_objects_locked();
            }
        }
        return mapping;
    };
    if (cached_identity && !defer_completion)
        preparation->complete();
    return preparation;
}

std::shared_ptr<GuestPageBacking> SharedAnonymousPages::at(std::uint64_t offset)
{
    const std::lock_guard lock { mutex_ };
    const auto page = pages_.lower_bound(offset);
    if (page != pages_.end() && page->first == offset)
        return page->second;
    auto backing = std::make_shared<GuestPageBacking>();
    return pages_.emplace_hint(page, offset, std::move(backing))->second;
}

// The instruction and page locks protect both the visible bytes and the
// extent captured by writeback. A fault may discover unreported host growth;
// read only that suffix so dirty bytes in the old extent always survive.
void FilePageCache::resize_shared_page_locked(GuestPageBacking& page,
    std::uint64_t size, int growth_descriptor)
{
    const auto count = static_cast<std::uint32_t>(size > page.file_offset_
        ? std::min<std::uint64_t>(guest_memory_page_size, size - page.file_offset_)
        : 0);
    const auto old = page.file_byte_count_;
    if (old == count)
        return;
    page.file_byte_count_ = count;
    if (page.file_backing_)
        return;

    auto& bytes = page.writable_bytes();
    const auto begin = std::min(old, count);
    const auto end = count < old ? guest_memory_page_size : count;
    std::fill(bytes.begin() + begin, bytes.begin() + end, std::byte {});
    if (growth_descriptor >= 0) {
        auto pos = old;
        while (pos < count) {
            const auto n = ::pread(growth_descriptor, bytes.data() + pos,
                count - pos, static_cast<off_t>(page.file_offset_ + pos));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            pos += static_cast<std::uint32_t>(n);
        }
    }
    page.cold().flushed.reset();
    page.invalidate_reservation_identity(begin, end - begin);
    page.publish_shared_write();
}

bool FilePageCache::load_immutable_pages(const std::shared_ptr<GuestFileBacking>& mapping,
    std::uint64_t file_offset, std::span<std::shared_ptr<GuestPageBacking>> pages)
{
    if (pages.empty() || pages.size() > guest_file_read_batch_pages ||
        file_offset % guest_memory_page_size || mapping->shared_anonymous_pages)
        return false;
    const auto count = pages.size() * guest_memory_page_size;
    if (file_offset < mapping->first_offset || file_offset > mapping->end_offset ||
        count > mapping->end_offset - file_offset)
        return false;
    std::span<const std::byte> bytes;
    if (mapping->immutable_file_view) {
        bytes = mapping->immutable_file_view->range(file_offset, count);
    } else if (const auto& snapshot = mapping->immutable_snapshot;
               snapshot && file_offset <= snapshot->size() && count <= snapshot->size() - file_offset) {
        bytes = std::span(*snapshot).subspan(static_cast<std::size_t>(file_offset), count);
    }
    if (bytes.size() != count)
        return false;

    // No descriptor access, transformation or I/O under this lock. Each
    // backing pins a subspan of the validated snapshot. Preserve weak-index
    // resurrection and enforce the strong-page limit after each insertion.
    auto key = file_page_key(*mapping, file_offset, guest_memory_page_size, false);
    const std::unique_lock lock { mutex_ };
    for (auto& page : pages) {
        page = find_page_locked(key);
        if (!page) {
            page = std::make_shared<GuestPageBacking>(GuestPageBacking::BorrowedBytes {
                bytes.first<guest_memory_page_size>(), mapping, key.file_offset });
            insert_page_locked(key, page);
            maintain_pages_locked();
        }
        key.file_offset += guest_memory_page_size;
        bytes = bytes.subspan(guest_memory_page_size);
    }
    return true;
}

std::shared_ptr<GuestPageBacking> FilePageCache::load_page(
    const std::shared_ptr<GuestFileBacking>& mapping, std::uint64_t file_offset,
    std::uint32_t byte_count, bool shared_vnode)
{
    if (mapping->shared_anonymous_pages)
        return mapping->shared_anonymous_pages->at(file_offset);
    const auto key = file_page_key(*mapping, file_offset, byte_count, shared_vnode);
    bool absent = false;
    if (!shared_vnode) {
        const std::shared_lock lock { mutex_ };
        const auto id = page_id_locked(key);
        absent = id == no_page;
        if (!absent && pages_[id].page &&
            (lru_.size + evicted_.size < limits_.maximum_pages - limits_.maximum_pages / 4U ||
                id == lru_.last))
            return pages_[id].page;
    }
    // Recheck EOF after publication, outside the cache lock. An old mapping
    // can win the insertion race even after a new generation has been opened.
    const auto refresh = [&](const std::shared_ptr<GuestPageBacking>& page) {
        if (!shared_vnode || key.immutable_snapshot)
            return;
        const auto instruction_lock = page->lock_instruction_write();
        const std::lock_guard page_lock { page->mutex_ };
        const int fd = mapping->io_state->file_descriptor;
        if (const auto current = file_descriptor_generation(fd))
            resize_shared_page_locked(*page, current->file_size, fd);
    };
    std::shared_ptr<GuestPageBacking> page;
    if (!shared_vnode && key.immutable_snapshot && byte_count == guest_memory_page_size &&
        load_immutable_pages(mapping, file_offset, { &page, 1U }))
        return page;
    // A private miss is rechecked at publication. Shared aliases still
    // need the live-vnode index before we allocate a new physical page.
    if (!absent) {
        const std::scoped_lock lock { mutex_ };
        page = find_page_locked(key);
    }
    if (page) {
        refresh(page);
        return page;
    }

    page = std::make_shared<GuestPageBacking>();
    page->file_backing_ = mapping;
    page->file_read_pending_.store(true, std::memory_order_relaxed);
    page->file_writeback_ = mapping;
    page->file_offset_ = file_offset;
    page->file_byte_count_ = byte_count;
    page->has_file_source_ = true;
    page->shared_vnode_ = shared_vnode;
    {
        const std::scoped_lock lock { mutex_ };
        if (auto cached = find_page_locked(key)) {
            page = std::move(cached);
        } else {
            insert_page_locked(key, page);
            maintain_pages_locked();
        }
    }
    refresh(page);
    return page;
}

std::optional<std::vector<std::shared_ptr<GuestPageBacking>>>
FilePageCache::load_pages(const std::filesystem::path& path,
    std::uint64_t file_offset, std::uint32_t size)
{
    const auto mapping = open_mapping(path, file_offset, size);
    if (!mapping)
        return std::nullopt;

    std::vector<std::shared_ptr<GuestPageBacking>> result;
    result.reserve(static_cast<std::size_t>(
        (static_cast<std::uint64_t>(size) + guest_memory_page_size - 1U) /
        guest_memory_page_size));
    for (std::uint64_t offset = file_offset; offset < file_offset + size;
        offset += guest_memory_page_size) {
        const auto byte_count =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(
                guest_memory_page_size, file_offset + size - offset));
        if (offset > static_cast<std::uint64_t>(
                         std::numeric_limits<std::streamoff>::max())) {
            return std::nullopt;
        }
        result.push_back(load_page(*mapping, offset, byte_count));
    }
    return result;
}

bool FilePageCache::pending_writeback(int descriptor) const
{
    const auto generation = file_descriptor_generation(descriptor);
    if (!generation)
        return true;
    std::shared_ptr<const GuestFileIoState> vnode;
    {
        const std::shared_lock lock { mutex_ };
        const auto it = file_objects_.find({ generation->device, generation->inode });
        if (it != file_objects_.end())
            vnode = it->second.lock();
    }
    if (!vnode)
        return false;
    const std::lock_guard lock { vnode->writeback_mutex };
    return !vnode->pending_writeback_pages.empty();
}

std::shared_ptr<const GuestFileIoState> FilePageCache::retain_file_object(int descriptor)
{
    struct stat status { };
    if (::fstat(descriptor, &status) != 0)
        return {};
    const std::scoped_lock lock { mutex_ };
    auto& owner = file_objects_[{ static_cast<std::uint64_t>(status.st_dev),
        static_cast<std::uint64_t>(status.st_ino) }];
    if (auto existing = owner.lock())
        return existing;
    auto identity = std::make_shared<GuestFileIoState>();
    do {
        identity->file_descriptor = ::fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
    } while (identity->file_descriptor < 0 && errno == EINTR);
    if (identity->file_descriptor < 0)
        return {};
    owner = identity;
    maintain_file_objects_locked();
    return identity;
}

void FilePageCache::maintain_file_objects_locked()
{
    if (++file_object_insertions_since_prune_ < 64U)
        return;
    file_object_insertions_since_prune_ = 0;

    // A scan of many small files can leave one pager descriptor per file
    // in the page LRU after munmap. When vnodes occupy a quarter of the host
    // descriptor budget, drop private pages held only by the cache. Leave
    // live mappings, shared writeback and descriptor-free snapshots alone.
    struct rlimit limit {};
    if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 &&
        file_objects_.size() > limit.rlim_cur / 4) {
        for (auto id = lru_.first; id != no_page;) {
            const auto& entry = pages_[id];
            const auto next = entry.newer;
            if (!entry.key.immutable_snapshot && !entry.key.shared_vnode &&
                entry.page.use_count() == 1) {
                unlink_page_locked(lru_, id);
                erase_indexed_page_locked(id);
            }
            id = next;
        }
    }
    std::erase_if(file_objects_, [](const auto& entry) { return entry.second.expired(); });
    std::erase_if(data_pagers_, [](const auto& entry) { return entry.second.expired(); });
}

void FilePageCache::reflect_truncate(const GuestFileGeneration& generation)
{
    const auto end = generation.file_size;
    std::vector<std::shared_ptr<GuestPageBacking>> pages;
    {
        const std::scoped_lock lock { mutex_ };
        // The same live vnode may have multiple pathname aliases. Also
        // reject detached page-ins over a truncate/regrow cycle, even on
        // hosts with coarse timestamps and no resident pages yet.
        const auto owner = file_objects_.find(
            { generation.device, generation.inode });
        if (owner != file_objects_.end()) {
            if (const auto vnode = owner->second.lock())
                vnode->writeback_revision.fetch_add(1, std::memory_order_release);
        }
        auto it = mutable_pages_.lower_bound(
            { generation.device, generation.inode, 0 });
        while (it != mutable_pages_.end() &&
            it->first.device == generation.device &&
            it->first.inode == generation.inode) {
            if (auto page = it->second.lock()) {
                pages.push_back(std::move(page));
                ++it;
            } else {
                it = mutable_pages_.erase(it);
            }
        }
    }

    for (const auto& page : pages) {
        if (page->shared_vnode_) {
            const auto instruction_lock = page->lock_instruction_write();
            const std::lock_guard page_lock { page->mutex_ };
            resize_shared_page_locked(*page, end);
            continue;
        }
        if (end >= page->file_offset_ + guest_memory_page_size)
            continue;
        const auto offset = static_cast<std::uint32_t>(
            end > page->file_offset_ ? end - page->file_offset_ : 0);
        if (offset >= page->file_byte_count_)
            continue;
        auto instruction_write = page->lock_instruction_write();
        {
            const std::scoped_lock page_lock { page->mutex_ };
            // Unfaulted pages will read the updated descriptor. Private
            // copies detached on write are not in the vnode index.
            if (page->file_backing_)
                continue;
            auto& bytes = page->writable_bytes();
            std::fill(bytes.begin() + offset,
                bytes.begin() + page->file_byte_count_, std::byte { });
            page->cold().flushed.reset();
        }
        page->invalidate_reservation_identity(offset, page->file_byte_count_ - offset);
        page->publish_shared_write();
    }
}

std::size_t FilePageCache::reflect_descriptor_write(int file_descriptor,
    std::uint64_t file_offset, std::span<const std::byte> bytes)
{
    if (file_descriptor < 0 || bytes.empty() ||
        bytes.size() - 1U >
            std::numeric_limits<std::uint64_t>::max() - file_offset) {
        return 0;
    }

    struct stat status { };
    if (::fstat(file_descriptor, &status) != 0)
        return 0;

    const auto device = static_cast<std::uint64_t>(status.st_dev);
    const auto inode = static_cast<std::uint64_t>(status.st_ino);
    const auto last_offset = file_offset + bytes.size() - 1U;
    const auto first_page =
        file_offset & ~(std::uint64_t { guest_memory_page_size } - 1U);
    const auto last_page =
        last_offset & ~(std::uint64_t { guest_memory_page_size } - 1U);

    std::vector<std::shared_ptr<GuestPageBacking>> pages;
    {
        const std::scoped_lock lock { mutex_ };
        // A sparse extending write can expose a gap on earlier resident
        // pages. Walk the index, never the (potentially huge) hole.
        const auto start = last_offset + 1 == static_cast<std::uint64_t>(status.st_size)
            ? 0 : first_page;
        auto it = mutable_pages_.lower_bound({ device, inode, start });
        while (it != mutable_pages_.end() && it->first.device == device &&
            it->first.inode == inode && it->first.file_offset <= last_page) {
            if (auto page = it->second.lock()) {
                if (page->shared_vnode_ || it->first.file_offset >= first_page)
                    pages.push_back(std::move(page));
                ++it;
            } else {
                it = mutable_pages_.erase(it);
            }
        }
    }

    std::size_t updated_pages = 0;
    for (const auto& page : pages) {
        auto instruction_write = page->lock_instruction_write();
        // Unfaulted pages read the completed descriptor bytes on demand.
        // Do not turn descriptor reflection into a synchronous page-in or
        // let an in-flight detached read publish an older image over it.
        const std::lock_guard page_lock { page->mutex_ };
        if (page->shared_vnode_)
            resize_shared_page_locked(*page, static_cast<std::uint64_t>(status.st_size));
        if (page->file_backing_)
            continue;
        const auto page_begin = page->file_offset_;
        const auto page_end = page_begin + page->file_byte_count_;
        const auto update_begin = std::max(file_offset, page_begin);
        const auto update_end = std::min(file_offset + bytes.size(), page_end);
        if (update_begin >= update_end)
            continue;

        const auto source_offset =
            static_cast<std::size_t>(update_begin - file_offset);
        const auto page_offset =
            static_cast<std::size_t>(update_begin - page_begin);
        const auto count = static_cast<std::size_t>(update_end - update_begin);
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(source_offset),
            count, page->writable_bytes().begin() + static_cast<std::ptrdiff_t>(page_offset));
        page->cold().flushed.reset();
        page->invalidate_reservation_identity(
            static_cast<std::uint32_t>(page_offset), count);
        page->publish_shared_write();
        ++updated_pages;
    }
    return updated_pages;
}

std::vector<std::shared_ptr<GuestPageBacking>> FilePageCache::shared_vnode_pages(
    int descriptor, std::uint64_t first_offset)
{
    struct stat status { };
    if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode))
        return { };
    const auto device = static_cast<std::uint64_t>(status.st_dev);
    const auto inode = static_cast<std::uint64_t>(status.st_ino);
    std::vector<std::shared_ptr<GuestPageBacking>> result;
    const std::scoped_lock lock { mutex_ };
    auto entry = mutable_pages_.lower_bound(MutablePageKey { device, inode, first_offset });
    for (; entry != mutable_pages_.end() && entry->first.device == device &&
        entry->first.inode == inode; ++entry) {
        if (auto page = entry->second.lock(); page && page->shared_file_vnode())
            result.push_back(std::move(page));
    }
    return result;
}

std::shared_ptr<SharedFileWriteback> FilePageCache::capture_shared_vnode(int descriptor)
{
    std::shared_ptr<SharedFileWriteback> writeback;
    for (const auto& page : shared_vnode_pages(descriptor, 0)) {
        if (page->shared_write_generation() == 0)
            continue;
        if (!writeback)
            writeback = std::make_shared<SharedFileWriteback>();
        const auto lock = page->lock_instruction_read();
        writeback->append(page);
    }
    return writeback;
}

bool FilePageCache::flush_shared_vnode(int descriptor,
    std::uint64_t begin, std::uint64_t end, bool synchronous)
{
    std::optional<SharedFileWriteback> writeback;
    constexpr auto mask = std::uint64_t { guest_memory_page_size } - 1U;
    for (const auto& page : shared_vnode_pages(descriptor, begin & ~mask)) {
        if (page->file_offset_ >= end)
            break;
        if (page->shared_write_generation() == 0)
            continue;
        if (!writeback)
            writeback.emplace(nullptr);
        const auto lock = page->lock_instruction_read();
        writeback->append(page);
    }
    return !writeback || writeback->finish(synchronous)->succeeded();
}

void FilePageCache::reflect_shared_vnode_truncate(int descriptor, std::uint64_t size)
{
    for (const auto& page : shared_vnode_pages(descriptor, 0)) {
        const auto instruction_lock = page->lock_instruction_write();
        const std::lock_guard page_lock { page->mutex_ };
        resize_shared_page_locked(*page, size);
    }
}

std::uint64_t native_tracked_write_generation() noexcept
{
    return tracked_write_generation.load(std::memory_order_acquire);
}

bool native_tracked_writes(std::uint64_t from, std::uint64_t to,
    std::span<std::uint64_t> storage) noexcept
{
    if (to < from || to - from != storage.size())
        return false;
    const std::lock_guard lock { tracked_write_mutex };
    const auto current = tracked_write_generation.load(std::memory_order_relaxed);
    if (to > current || current - from > tracked_writes.size())
        return false;
    for (auto& id : storage)
        id = tracked_writes[from++ % tracked_writes.size()];
    return true;
}

std::size_t FilePageCache::page_count() const
{
    const std::shared_lock lock { mutex_ };
    return lru_.size;
}

FilePageCacheStats FilePageCache::stats() const
{
    const std::shared_lock lock { mutex_ };
    return stats_;
}

} // namespace ilemu
