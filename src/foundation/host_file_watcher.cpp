// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Monitor filesystem structure changes and report bounded executable-
// catalog invalidations.

#include "foundation/host_file_watcher.hpp"

#include "foundation/host_resource_controller.hpp"
#include "foundation/application_path.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ilemu {
namespace {

    // Watch ancestors non-recursively so installs also work on an initially
    // empty data volume. Never follow the firmware /var symlink into the host.
    template <class Watch>
    void watch_application_roots(const std::filesystem::path& root_, Watch watch)
    {
        for (auto prefix : application_path_prefixes) {
            const std::filesystem::path relative { prefix.substr(1, prefix.size() - 2) };
            auto directory = root_;
            for (const auto& component : relative) {
                directory /= component;
                std::error_code error;
                if (!std::filesystem::is_directory(
                        std::filesystem::symlink_status(directory, error)))
                    break;
                watch(directory, directory == root_ / relative);
            }
        }
    }

    constexpr auto stable_delay = std::chrono::milliseconds { 50 };
    constexpr std::size_t maximum_watches = 16'384;
    constexpr std::size_t maximum_dirty_subtrees = 64;

    [[nodiscard]] int mutation_priority(GuestFileMutationKind mutation)
    {
        switch (mutation) {
        case GuestFileMutationKind::InstallReplace:
        case GuestFileMutationKind::Rename:
        case GuestFileMutationKind::Unlink:
            return 3;
        case GuestFileMutationKind::SubtreeCreate:
        case GuestFileMutationKind::SubtreeRemove:
            return 4;
        case GuestFileMutationKind::Truncate:
        case GuestFileMutationKind::SharedWriteback:
            return 2;
        case GuestFileMutationKind::Write:
            return 1;
        case GuestFileMutationKind::Observation:
        case GuestFileMutationKind::Metadata:
            return 0;
        }
        return 0;
    }

    [[nodiscard]] std::filesystem::path normalize_path(
        const std::filesystem::path& path)
    {
        std::error_code error;
        const auto absolute = std::filesystem::absolute(path, error);
        return (error ? path : absolute).lexically_normal();
    }

    [[nodiscard]] bool is_in_subtree(
        const std::filesystem::path& path, const std::filesystem::path& subtree)
    {
        if (path == subtree)
            return true;
        const auto relative = path.lexically_relative(subtree);
        return !relative.empty() && relative != "." &&
               relative.begin() != relative.end() && *relative.begin() != "..";
    }

#if defined(__linux__)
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

    class OwnedFileDescriptor {
    public:
        explicit OwnedFileDescriptor(int descriptor)
            : descriptor_ { descriptor }
        {
        }
        ~OwnedFileDescriptor()
        {
            if (descriptor_ >= 0)
                static_cast<void>(::close(descriptor_));
        }

        OwnedFileDescriptor(const OwnedFileDescriptor&) = delete;
        OwnedFileDescriptor& operator=(const OwnedFileDescriptor&) = delete;

        [[nodiscard]] int get() const noexcept { return descriptor_; }
        int release() noexcept
        {
            const int result = descriptor_;
            descriptor_ = -1;
            return result;
        }

    private:
        int descriptor_ { };
    };

    // Open each component beneath the firmware root without following aliases,
    // including ancestors that changed after their children were queued.
    int open_directory(const std::filesystem::path& root,
        const std::filesystem::path& directory)
    {
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        const auto relative = directory.lexically_relative(root);
        if (relative.empty())
            return -1;
        int fd = ::open(root.c_str(), flags);
        for (const auto& component : relative) {
            if (fd < 0 || component == ".")
                break;
            const int next = component == ".." ? -1 : ::openat(fd, component.c_str(), flags);
            ::close(fd);
            fd = next;
        }
        return fd;
    }

    bool still_named(const std::filesystem::path& root,
        const std::filesystem::path& directory, int pinned)
    {
        OwnedFileDescriptor current { open_directory(root, directory) };
        struct stat before{}, after{};
        return current.get() >= 0 && ::fstat(pinned, &before) == 0 &&
            ::fstat(current.get(), &after) == 0 && before.st_dev == after.st_dev &&
            before.st_ino == after.st_ino;
    }
#endif

} // namespace

struct HostFileWatcher::ActiveRegistration {
    std::filesystem::path directory;
#if defined(__linux__)
    struct CloseDirectory {
        void operator()(DIR* handle) const noexcept { ::closedir(handle); }
    };
    std::unique_ptr<DIR, CloseDirectory> stream;
#endif
};

HostFileWatcher::HostFileWatcher(
    std::filesystem::path root, std::size_t maximum_pending)
    : root_ { normalize_path(root) }
    , maximum_pending_ { std::max<std::size_t>(maximum_pending, 1U) }
{
#if defined(__linux__)
    std::error_code error;
    if (!std::filesystem::is_directory(root_, error) || error)
        return;
    notification_descriptor_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (notification_descriptor_ < 0)
        return;
    register_roots();
#else
    static_cast<void>(root);
#endif
}

void HostFileWatcher::register_roots()
{
    add_watch(root_);
    watch_application_roots(root_, [this](const auto& directory, bool recursive) {
        add_watch(directory);
        if (recursive)
            queue_watch_tree(directory);
    });
}

HostFileWatcher::~HostFileWatcher()
{
#if defined(__linux__)
    if (notification_descriptor_ >= 0) {
        static_cast<void>(::close(notification_descriptor_));
        notification_descriptor_ = -1;
    }
#endif
}

bool HostFileWatcher::enabled() const noexcept
{
    return notification_descriptor_ >= 0;
}

std::size_t HostFileWatcher::pending_count() const noexcept
{
    return pending_.size() + structural_events_.size();
}

std::size_t HostFileWatcher::watch_count() const noexcept
{
    return watches_.size();
}

bool HostFileWatcher::registration_pending() const noexcept
{
    return rebuilding_watches_ || pending_overflow_reconcile_ || deferred_reconcile_ ||
           active_registration_ || !registration_queue_.empty();
}

HostFileWatchStats HostFileWatcher::stats() const noexcept { return stats_; }

void HostFileWatcher::queue_watch_tree(const std::filesystem::path& directory)
{
#if defined(__linux__)
    if (notification_descriptor_ < 0)
        return;
    const auto normalized = directory.lexically_normal();
    if (active_registration_ && active_registration_->directory == normalized) {
        return;
    }
    if (completed_registrations_.contains(normalized) ||
        !queued_registrations_.insert(normalized).second) {
        return;
    }
    registration_queue_.push_back(normalized);
#else
    static_cast<void>(directory);
#endif
}

void HostFileWatcher::advance_active_registration(std::chrono::steady_clock::time_point now)
{
    using namespace std::chrono_literals;
    if (!registration_pending())
        return;
    const bool recovery = rebuilding_watches_ || pending_overflow_reconcile_;
    deferred_reconcile_ = true;
    if (last_active_registration_ &&
        now - *last_active_registration_ < (recovery ? 100ms : 250ms))
        return;
    last_active_registration_ = now;
    advance_registration(recovery ? 32 : 16, recovery ? 80us : 60us, recovery ? 4 : 2);
}

void HostFileWatcher::advance_registration(std::size_t maximum_entries,
    std::chrono::steady_clock::duration budget, std::size_t maximum_directories)
{
#if defined(__linux__)
    if (notification_descriptor_ < 0 || maximum_entries == 0U ||
        budget <= std::chrono::steady_clock::duration::zero()) {
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + budget;
    std::size_t inspected { };
    std::size_t directories { };
    while (inspected < maximum_entries &&
           std::chrono::steady_clock::now() < deadline) {
        // Drain stale state under the same entry/time budget as enumeration.
        // Lost move/delete events mean even completed paths may now be aliases.
        if (rebuilding_watches_) {
            if (directories++ >= maximum_directories)
                return;
            ++inspected;
            if (!watches_.empty()) {
                remove_watch(watches_.begin()->first);
            } else if (!registration_queue_.empty()) {
                queued_registrations_.erase(registration_queue_.front());
                registration_queue_.pop_front();
            } else if (!completed_registrations_.empty()) {
                completed_registrations_.erase(completed_registrations_.begin());
            } else {
                rebuilding_watches_ = false;
                register_roots();
                queue_dirty_subtree(root_);
            }
            continue;
        }
        if (!active_registration_) {
            while (!registration_queue_.empty() && !active_registration_) {
                if (inspected >= maximum_entries || directories++ >= maximum_directories ||
                    std::chrono::steady_clock::now() >= deadline)
                    return;
                auto directory = std::move(registration_queue_.front());
                registration_queue_.pop_front();
                queued_registrations_.erase(directory);
                if (completed_registrations_.contains(directory))
                    continue;
                ++inspected;
                OwnedFileDescriptor pinned { open_directory(root_, directory) };
                if (pinned.get() < 0) {
                    queue_dirty_subtree(directory);
                    continue;
                }
                if (!add_watch(directory, pinned.get()))
                    continue;
                auto registration = std::make_unique<ActiveRegistration>();
                registration->directory = std::move(directory);
                registration->stream.reset(::fdopendir(pinned.get()));
                if (!registration->stream) {
                    queue_dirty_subtree(registration->directory);
                    continue;
                }
                pinned.release(); // fdopendir owns the descriptor on success.
                active_registration_ = std::move(registration);
                if (inspected >= maximum_entries)
                    return;
            }
            if (!active_registration_)
                break;
        }

        auto& registration = *active_registration_;
        const int pinned = ::dirfd(registration.stream.get());
        ++inspected;
        // A newly installed watch was just verified. Recheck on each resumed
        // turn and at EOF. All intervening entry queries use the pinned fd.
        const auto retry_replacement = [&] {
            auto directory = std::move(registration.directory);
            active_registration_.reset();
            queue_dirty_subtree(directory);
            queue_watch_tree(directory);
        };
        if (inspected == 1 && !still_named(root_, registration.directory, pinned)) {
            retry_replacement();
            continue;
        }
        errno = 0;
        const auto* entry = ::readdir(registration.stream.get());
        if (!entry) {
            if (errno)
                queue_dirty_subtree(registration.directory);
            else if (!still_named(root_, registration.directory, pinned)) {
                retry_replacement();
                continue;
            } else
                completed_registrations_.insert(registration.directory);
            active_registration_.reset();
            continue;
        }
        const std::string_view name { entry->d_name };
        if (name == "." || name == "..")
            continue;
        struct stat status{};
        if (::fstatat(pinned, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) != 0)
            queue_dirty_subtree(registration.directory);
        else if (S_ISDIR(status.st_mode))
            queue_watch_tree(registration.directory / entry->d_name);
    }
    // The initial rescan may have missed changes in unwatched descendants.
    if (!rebuilding_watches_ && !active_registration_ && registration_queue_.empty()) {
        if (pending_overflow_reconcile_) {
            queue_dirty_subtree(root_);
            pending_overflow_reconcile_ = false;
        } else if (deferred_reconcile_) {
            // Descendant edits before watch installation produce no inotify
            // record. Reconcile only the recursively watched application roots.
            for (const auto prefix : application_path_prefixes) {
                const auto path = root_ / prefix.substr(1, prefix.size() - 2);
                if (watched_directories_.contains(path))
                    queue_dirty_subtree(path);
            }
        }
        deferred_reconcile_ = false;
    }
#else
    static_cast<void>(maximum_directories);
    static_cast<void>(maximum_entries);
    static_cast<void>(budget);
#endif
}

bool HostFileWatcher::add_watch(const std::filesystem::path& directory, int pinned)
{
#if defined(__linux__)
    const auto normalized = directory.lexically_normal();
    OwnedFileDescriptor owned { pinned < 0 ? open_directory(root_, normalized) : -1 };
    if (pinned < 0)
        pinned = owned.get();
    const auto old = watched_directories_.find(normalized);
    if (pinned < 0 || notification_descriptor_ < 0 ||
        (old == watched_directories_.end() && watches_.size() >= maximum_watches)) {
        queue_dirty_subtree(directory);
        return false;
    }
    // Follow only our own descriptor link. The namespace path was opened
    // without following symlinks and fdopendir will enumerate this same inode.
    constexpr auto mask = IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_CREATE |
                          IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                          IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;
    const auto path = "/proc/self/fd/" + std::to_string(pinned);
    const int wd = ::inotify_add_watch(notification_descriptor_, path.c_str(), mask);
    if (wd < 0 || !still_named(root_, normalized, pinned)) {
        if (wd >= 0 && !watches_.contains(wd))
            ::inotify_rm_watch(notification_descriptor_, wd);
        queue_dirty_subtree(directory);
        return false;
    }
    if (old != watched_directories_.end() && old->second != wd)
        remove_watch(old->second);
    if (auto prior = watches_.find(wd); prior != watches_.end() && prior->second != normalized) {
        completed_registrations_.erase(prior->second);
        watched_directories_.erase(prior->second);
        queue_dirty_subtree(prior->second);
    }
    watches_[wd] = normalized;
    watched_directories_[normalized] = wd;
    return true;
#else
    static_cast<void>(directory);
    static_cast<void>(pinned);
    return false;
#endif
}

void HostFileWatcher::remove_watch(int watch_descriptor)
{
#if defined(__linux__)
    if (notification_descriptor_ >= 0) {
        static_cast<void>(
            ::inotify_rm_watch(notification_descriptor_, watch_descriptor));
    }
#else
    static_cast<void>(watch_descriptor);
#endif
    if (const auto watch = watches_.find(watch_descriptor);
        watch != watches_.end()) {
        completed_registrations_.erase(watch->second);
        watched_directories_.erase(watch->second);
        watches_.erase(watch);
    }
}

void HostFileWatcher::queue_dirty_subtree(const std::filesystem::path& path)
{
    if (root_.empty())
        return;
    auto normalized = normalize_path(path.empty() ? root_ : path);
    if (!is_in_subtree(normalized, root_))
        normalized = root_;
    if (std::find(dirty_subtrees_.begin(), dirty_subtrees_.end(), normalized) !=
        dirty_subtrees_.end()) {
        overflow_ = true;
        return;
    }
    if (dirty_subtrees_.size() >= maximum_dirty_subtrees) {
        dirty_subtrees_.clear();
        dirty_subtrees_.push_back(root_);
    } else {
        dirty_subtrees_.push_back(std::move(normalized));
    }
    overflow_ = true;
}

void HostFileWatcher::queue_path(
    const std::filesystem::path& path, GuestFileMutationKind mutation)
{
    if (root_.empty())
        return;
    const auto normalized = normalize_path(path);
    if (!is_in_subtree(normalized, root_))
        return;
    const auto now = std::chrono::steady_clock::now();
    if (const auto existing = pending_.find(normalized);
        existing != pending_.end()) {
        if (mutation_priority(mutation) >
            mutation_priority(existing->second.mutation)) {
            existing->second.mutation = mutation;
        }
        existing->second.last_event = now;
        existing->second.sample.reset();
        existing->second.event_sequence = next_event_sequence_++;
        return;
    }
    if (pending_.size() >= maximum_pending_) {
        queue_dirty_subtree(normalized.parent_path());
        return;
    }
    pending_.emplace(normalized, PendingPath { mutation, now, std::nullopt,
                                     next_event_sequence_++, false });
}

void HostFileWatcher::queue_structural_event(
    const std::filesystem::path& path, GuestFileMutationKind mutation)
{
    if (root_.empty())
        return;
    const auto normalized = normalize_path(path);
    if (!is_in_subtree(normalized, root_))
        return;
    for (const auto& event : structural_events_) {
        if (event.path == normalized && event.mutation == mutation)
            return;
    }
    if (structural_events_.size() >= maximum_pending_) {
        structural_events_.clear();
        queue_dirty_subtree(root_);
        return;
    }
    structural_events_.push_back(
        HostFileWatchDrain::StructuralEvent { normalized, mutation });
}

void HostFileWatcher::poll()
{
#if defined(__linux__)
    if (notification_descriptor_ < 0)
        return;
    // read initializes the returned prefix; parsing never visits the tail.
    // Leave excess events queued in the kernel for the next 16 ms turn.
    alignas(inotify_event) std::array<std::byte, 4096> buffer;
    for (;;) {
        const auto received =
            ::read(notification_descriptor_, buffer.data(), buffer.size());
        if (received < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            queue_dirty_subtree(root_);
            break;
        }
        if (received == 0)
            break;
        std::size_t offset = 0;
        const auto available = static_cast<std::size_t>(received);
        while (offset + sizeof(inotify_event) <= available) {
            const auto* event = reinterpret_cast<const inotify_event*>(
                buffer.data() + static_cast<std::ptrdiff_t>(offset));
            const auto event_size = sizeof(inotify_event) + event->len;
            if (event_size > available - offset) {
                queue_dirty_subtree(root_);
                break;
            }
            handle_event(event, available - offset);
            offset += event_size;
        }
        break;
    }
#endif
}

void HostFileWatcher::handle_event(
    const void* event_data, std::size_t available_bytes)
{
#if defined(__linux__)
    if (event_data == nullptr || available_bytes < sizeof(inotify_event))
        return;
    const auto& event = *static_cast<const inotify_event*>(event_data);
    if (event.mask & IN_Q_OVERFLOW) {
        pending_.clear();
        active_registration_.reset();
        rebuilding_watches_ = true;
        pending_overflow_reconcile_ = true;
        queue_dirty_subtree(root_);
        return;
    }
    if (rebuilding_watches_)
        return;
    const auto watch = watches_.find(event.wd);
    if (watch == watches_.end())
        return;
    const auto watched_directory = watch->second;
    if (event.mask & IN_IGNORED) {
        completed_registrations_.erase(watch->second);
        watched_directories_.erase(watch->second);
        watches_.erase(watch);
        return;
    }

    std::filesystem::path path = watched_directory;
    if (event.len != 0U) {
        const auto length = std::min<std::size_t>(
            event.len, available_bytes - sizeof(inotify_event));
        const auto name_length = ::strnlen(event.name, length);
        if (name_length != 0U)
            path /= std::string { event.name, name_length };
    }
    path = normalize_path(path);

    const auto is_directory = (event.mask & IN_ISDIR) != 0U;
    if ((event.mask & (IN_DELETE_SELF | IN_MOVE_SELF)) ||
        (is_directory && (event.mask & (IN_DELETE | IN_MOVED_FROM)))) {
        // inotify follows inodes across renames. Forget the whole old tree
        // before a replacement can reuse any of its namespace paths.
        const auto under = [&path](const std::filesystem::path& candidate) {
            return is_in_subtree(candidate, path);
        };
        if (active_registration_ && under(active_registration_->directory))
            active_registration_.reset();
        std::erase_if(registration_queue_, under);
        std::erase_if(queued_registrations_, under);
        std::erase_if(completed_registrations_, under);
        for (auto it = watches_.begin(); it != watches_.end();) {
            const auto current = it++;
            if (under(current->second))
                remove_watch(current->first);
        }
    }
    const auto relative = path.lexically_relative(root_).generic_string();
    const auto app_path = "/" + relative + "/";
    if (path != root_ && !is_application_path(app_path)) {
        // Ignore unrelated siblings on the sentinel watches, including
        // newly created OS trees. A whole ancestor can be moved into place.
        if (is_directory && (event.mask & (IN_CREATE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM))) {
            for (auto prefix : application_path_prefixes) {
                if (!prefix.starts_with(app_path))
                    continue;
                if (event.mask & (IN_DELETE | IN_MOVED_FROM)) {
                    queue_structural_event(root_ / prefix.substr(1, prefix.size() - 2),
                        GuestFileMutationKind::SubtreeRemove);
                    continue;
                }
                watch_application_roots(root_,
                    [this](const auto& directory, bool recursive) {
                        add_watch(directory);
                        if (recursive)
                            queue_watch_tree(directory);
                    });
                queue_structural_event(root_ / prefix.substr(1, prefix.size() - 2),
                    GuestFileMutationKind::SubtreeCreate);
            }
        }
        return;
    }
    if (event.mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
        // The watch itself was a directory.  IN_DELETE_SELF/IN_MOVE_SELF has no
        // name payload, so retain the watched directory as an explicit subtree
        // removal instead of manufacturing a file mutation for its parent.
        queue_structural_event(
            watched_directory, GuestFileMutationKind::SubtreeRemove);
        return;
    }

    // Closing an O_RDWR descriptor does not imply that bytes were written.
    // IN_MODIFY/IN_ATTRIB and namespace events retain their stronger mutation
    // kinds; queue_path never downgrades an already pending mutation.
    GuestFileMutationKind mutation = (event.mask &
        (IN_MODIFY | IN_ATTRIB | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO))
        ? GuestFileMutationKind::Write : GuestFileMutationKind::Observation;
    if (event.mask & (IN_DELETE | IN_MOVED_FROM)) {
        mutation = GuestFileMutationKind::Unlink;
    } else if (event.mask & (IN_CREATE | IN_MOVED_TO)) {
        mutation = GuestFileMutationKind::InstallReplace;
    }
    if (is_directory && (event.mask & (IN_CREATE | IN_MOVED_TO))) {
        add_watch(path);
        queue_watch_tree(path);
        queue_structural_event(path, GuestFileMutationKind::SubtreeCreate);
        return;
    }
    if (is_directory && (event.mask & (IN_DELETE | IN_MOVED_FROM))) {
        queue_structural_event(path, GuestFileMutationKind::SubtreeRemove);
        return;
    }
    queue_path(path, mutation);
#else
    static_cast<void>(event_data);
    static_cast<void>(available_bytes);
#endif
}

HostFileWatcher::AsyncCompletion HostFileWatcher::inspect_path(
    const std::filesystem::path& path, GuestFileMutationKind mutation,
    std::uint64_t event_sequence,
    const std::optional<StableSample>& expected_sample,
    GuestFileGenerationRegistry& registry)
{
    AsyncCompletion completion { path, event_sequence,
        AsyncCompletionKind::Retry, std::nullopt, false, 0 };
#if defined(__linux__)
    int descriptor_value = -1;
    do {
        descriptor_value = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    } while (descriptor_value < 0 && errno == EINTR);
    const OwnedFileDescriptor descriptor { descriptor_value };
    if (descriptor.get() < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            static_cast<void>(
                registry.publish(path, GuestFileMutationKind::Unlink));
            completion.kind = AsyncCompletionKind::Changed;
        }
        return completion;
    }

    struct stat before { };
    if (::fstat(descriptor.get(), &before) != 0)
        return completion;
    const auto observed_generation = generation_from_stat(before);
    const auto current_generation = registry.current(path);
    if (!S_ISREG(before.st_mode)) {
        static_cast<void>(registry.publish(path, mutation));
        completion.kind = AsyncCompletionKind::Changed;
        return completion;
    }

    // A close-only observation can reuse an established identity when all
    // descriptor generation fields still match (including nanosecond ctime).
    // Content-changing events always retain the full stable-hash protocol.
    if (mutation == GuestFileMutationKind::Observation && current_generation &&
        current_generation->generation == observed_generation &&
        current_generation->content_identity) {
        completion.kind = AsyncCompletionKind::Discarded;
        return completion;
    }

    struct stat after { };
    std::optional<std::uint64_t> generation_revision;
    if (current_generation && current_generation->generation &&
        *current_generation->generation == observed_generation) {
        generation_revision = current_generation->revision;
    }
    const auto identity_result = shared_file_identity(
        path, descriptor.get(), observed_generation, generation_revision, true);
    const auto& identity = identity_result.content_identity;
    if (identity && identity_result.computed) {
        completion.sha_computed = true;
        if (before.st_size > 0) {
            completion.sha_bytes = static_cast<std::uint64_t>(before.st_size);
        }
    }
    const auto stable =
        identity && ::fstat(descriptor.get(), &after) == 0 &&
        generation_from_stat(before) == generation_from_stat(after);
    if (!stable)
        return completion;
    const StableSample sample { generation_from_stat(after), *identity };
    completion.sample = sample;
    if (!expected_sample || *expected_sample != sample) {
        completion.kind = AsyncCompletionKind::Sample;
        return completion;
    }
    const auto current = registry.current(path);
    const auto already_published =
        current && current->generation &&
        *current->generation == sample.generation &&
        current->content_identity &&
        *current->content_identity == sample.content_identity &&
        current->last_mutation != GuestFileMutationKind::Observation;
    if (already_published) {
        completion.kind = AsyncCompletionKind::Discarded;
    } else {
        static_cast<void>(registry.publish_descriptor(
            path, descriptor.get(), mutation, sample.content_identity));
        completion.kind = AsyncCompletionKind::Changed;
    }
#else
    static_cast<void>(expected_sample);
    static_cast<void>(registry.publish(path, mutation));
    completion.kind = AsyncCompletionKind::Changed;
#endif
    return completion;
}

HostFileWatchDrain HostFileWatcher::publish_stable(
    HostResourceController& host_resources,
    GuestFileGenerationRegistry& registry, std::size_t maximum_events,
    bool include_dirty_subtrees)
{
    HostFileWatchDrain drain;
    drain.overflow = overflow_;

    std::deque<AsyncCompletion> completions;
    {
        const std::lock_guard lock { async_state_->mutex };
        completions.swap(async_state_->completions);
    }
    const auto now = std::chrono::steady_clock::now();
    for (auto& completion : completions) {
        ++stats_.completed;
        if (completion.sha_computed) {
            ++stats_.sha_computations;
            stats_.sha_bytes += completion.sha_bytes;
        }
        const auto pending = pending_.find(completion.path);
        if (pending == pending_.end())
            continue;
        pending->second.in_flight = false;
        if (pending->second.event_sequence != completion.event_sequence)
            continue;
        switch (completion.kind) {
        case AsyncCompletionKind::Sample:
            pending->second.sample = std::move(completion.sample);
            pending->second.last_event = now;
            break;
        case AsyncCompletionKind::Retry:
            pending->second.sample.reset();
            pending->second.last_event = now;
            break;
        case AsyncCompletionKind::Changed:
            confirmed_paths_.push_back(completion.path);
            if (completion.sample) {
                confirmed_identities_[completion.path] =
                    HostFileWatchDrain::StableIdentity {
                        completion.sample->generation,
                        completion.sample->content_identity
                    };
            }
            ++stats_.confirmed_changes;
            pending_.erase(pending);
            break;
        case AsyncCompletionKind::Discarded:
            pending_.erase(pending);
            break;
        }
    }

    while (drain.changed_paths.size() < maximum_events &&
           !confirmed_paths_.empty()) {
        auto path = std::move(confirmed_paths_.front());
        confirmed_paths_.pop_front();
        if (const auto identity = confirmed_identities_.find(path);
            identity != confirmed_identities_.end()) {
            drain.stable_identities.emplace(path, std::move(identity->second));
            confirmed_identities_.erase(identity);
        }
        drain.changed_paths.push_back(std::move(path));
    }

    while (drain.structural_events.size() < maximum_events &&
           !structural_events_.empty()) {
        drain.structural_events.push_back(
            std::move(structural_events_.front()));
        structural_events_.pop_front();
    }

    constexpr std::size_t maximum_concurrent_hashes = 2;
    const auto in_flight =
        static_cast<std::size_t>(std::count_if(pending_.begin(), pending_.end(),
            [](const auto& entry) { return entry.second.in_flight; }));
    const auto available_hash_slots =
        now >= next_hash_submission_ && in_flight < maximum_concurrent_hashes
            ? maximum_concurrent_hashes - in_flight
            : 0U;
    std::size_t scheduled { };
    std::size_t attempted { };
    for (auto& [path, pending] : pending_) {
        if (scheduled >= maximum_events || attempted >= available_hash_slots)
            break;
        if (pending.in_flight || now - pending.last_event < stable_delay)
            continue;
        const auto event_sequence = pending.event_sequence;
        const auto mutation = pending.mutation;
        const auto expected_sample = pending.sample;
        const auto state = async_state_;
        auto* registry_pointer = &registry;
        ++attempted;
        const auto token = host_resources.submit(
            HostWorkKind::Maintenance, std::nullopt,
            [state, path, mutation, event_sequence, expected_sample,
                registry_pointer] {
                AsyncCompletion completion { path, event_sequence,
                    AsyncCompletionKind::Retry, std::nullopt, false, 0 };
                try {
                    completion = inspect_path(path, mutation, event_sequence,
                        expected_sample, *registry_pointer);
                } catch (...) {
                    // A failed maintenance observation remains pending for a
                    // later bounded retry; it must never strand the path as
                    // in-flight.
                }
                const std::lock_guard lock { state->mutex };
                state->completions.push_back(std::move(completion));
            },
            std::chrono::milliseconds { 5 });
        if (token) {
            pending.in_flight = true;
            ++stats_.scheduled;
            ++scheduled;
        } else {
            ++stats_.rejected;
            pending.last_event = now;
            next_hash_submission_ = now + stable_delay;
            break;
        }
    }

    if (include_dirty_subtrees) {
        constexpr std::size_t maximum_returned_dirty_subtrees = 16;
        const auto count =
            std::min(maximum_returned_dirty_subtrees, dirty_subtrees_.size());
        drain.dirty_subtrees.insert(drain.dirty_subtrees.end(),
            dirty_subtrees_.begin(),
            dirty_subtrees_.begin() + static_cast<std::ptrdiff_t>(count));
        dirty_subtrees_.erase(dirty_subtrees_.begin(),
            dirty_subtrees_.begin() + static_cast<std::ptrdiff_t>(count));
        if (dirty_subtrees_.empty())
            overflow_ = false;
    }
    drain.overflow = drain.overflow || overflow_;
    return drain;
}

} // namespace ilemu
