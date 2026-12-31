// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve guest paths and symbolic links within the selected firmware
// root filesystem.

#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/open_path_cache.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <cerrno>
#include <deque>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#if defined(__linux__)
#include <sys/inotify.h>
#endif

namespace ilemu {
namespace {

    void append_normalized(std::string& relative, std::string_view path)
    {
        for (std::size_t begin = 0; begin < path.size();) {
            const auto separator = path.find('/', begin);
            const auto end = separator == std::string_view::npos ? path.size() : separator;
            const auto component = path.substr(begin, end - begin);
            if (component == "..") {
                const auto parent = relative.rfind('/');
                relative.resize(parent == std::string::npos ? 0U : parent);
            } else if (!component.empty() && component != ".") {
                if (!relative.empty())
                    relative += '/';
                relative.append(component);
            }
            begin = end + 1U;
        }
    }

} // namespace

std::filesystem::path RootfsPathResolver::resolve(std::string_view guest_path,
    const std::filesystem::path& guest_working_directory,
    bool follow_final_symlink,
    std::vector<std::filesystem::path>* traversed_paths) const
{
    std::string relative;
    if (guest_path.empty() || guest_path.front() != '/')
        append_normalized(relative, guest_working_directory.native());
    append_normalized(relative, guest_path);

    auto host = rootfs_.native();
    if (!host.empty() && host.back() != '/')
        host += '/';
    const auto root_length = host.size();
    for (unsigned depth = 0; depth < 16; ++depth) {
        host.resize(root_length);
        host += relative;
        bool restarted = false;
        for (std::size_t begin = 0; begin < relative.size();) {
            const auto separator = relative.find('/', begin);
            const auto end = separator == std::string::npos ? relative.size() : separator;
            const auto prefix_length = root_length + end;
            if (traversed_paths)
                traversed_paths->emplace_back(std::string_view { host.data(), prefix_length });
            const auto final_component = end == relative.size();
            if (!final_component || follow_final_symlink) {
                // Inspect prefixes in one buffer rather than constructing a path
                // and a components vector for every component and redirect.
                const auto saved = host[prefix_length];
                host[prefix_length] = '\0';
                // A non-link reports EINVAL. For a short link the same
                // syscall also returns the target, with no separate lstat.
                std::string target;
                char buffer[512];
                const auto size =
                    ::readlink(host.c_str(), buffer, sizeof(buffer));
                if (size > 0 &&
                    static_cast<std::size_t>(size) < sizeof(buffer)) {
                    target.assign(buffer, static_cast<std::size_t>(size));
                } else if (size >= 0 ||
                           (errno != EINVAL && errno != ENOENT &&
                               errno != ENOTDIR)) {
                    // A full buffer may have been truncated. Preserve the
                    // original error handling on unusual or inaccessible nodes.
                    struct stat status { };
                    if (::lstat(host.c_str(), &status) == 0 &&
                        S_ISLNK(status.st_mode)) {
                        std::error_code error;
                        target = std::filesystem::read_symlink(
                            host.c_str(), error).native();
                        if (error) {
                            host[prefix_length] = saved;
                            return relative.empty()
                                       ? rootfs_
                                       : std::filesystem::path { host };
                        }
                    }
                }
                host[prefix_length] = saved;
                if (!target.empty()) {
                    std::string redirected;
                    if (target.front() != '/' && begin != 0U)
                        redirected.assign(relative, 0U, begin - 1U);
                    append_normalized(redirected, target);
                    if (!final_component) {
                        if (!redirected.empty())
                            redirected += '/';
                        redirected.append(relative, end + 1U, std::string::npos);
                    }
                    relative = std::move(redirected);
                    restarted = true;
                    break;
                }
            }
            begin = end + 1U;
        }
        if (!restarted)
            return relative.empty() ? rootfs_ : std::filesystem::path { host };
    }
    return relative.empty() ? rootfs_ : rootfs_ / relative;
}

namespace {

    // A miss pins the watch descriptor while doing the full walk outside the
    // cache lock. A reset detaches the whole epoch, including in-flight walks.
    struct Watches {
        struct Identity {
            dev_t device;
            ino_t inode;

            bool matches(const std::filesystem::path& directory) const
            {
                struct stat status { };
                return ::stat(directory.c_str(), &status) == 0 &&
                    status.st_dev == device && status.st_ino == inode;
            }
        };

        int events { -1 };
        std::filesystem::path root;
        Identity root_identity {};
        bool root_fully_watched {};
        std::unordered_set<int> permanent;
        std::unordered_map<int, unsigned> references;

        ~Watches()
        {
            if (events >= 0)
                ::close(events);
        }

        enum class Watch { Ancestor, Root, Guest };

        int watch(const std::filesystem::path& directory, Watch kind)
        {
#if defined(__linux__)
            if (events < 0)
                events = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            // Host ancestors only protect existing names. Ignore unrelated
            // writes and creates there, and never weaken an existing watch.
            const auto mask = IN_ONLYDIR | IN_MASK_ADD | IN_MOVE_SELF |
                IN_DELETE_SELF | IN_MOVE | IN_DELETE |
                (kind == Watch::Root ? 0U : IN_DONT_FOLLOW) |
                (kind == Watch::Ancestor ? 0U : IN_ATTRIB | IN_CREATE | IN_MODIFY);
            const int id = events < 0 ? -1 : ::inotify_add_watch(events, directory.c_str(), mask);
            if (id >= 0 && kind != Watch::Guest)
                permanent.insert(id);
            return id;
#else
            return -1;
#endif
        }

        bool watch_root(const std::filesystem::path& directory)
        {
            struct stat status { };
            if (::stat(directory.c_str(), &status) != 0)
                return false;
            root = directory;
            root_identity = { status.st_dev, status.st_ino };
            root_fully_watched = true;

            // Observe each containing directory before inspecting its child.
            // Expand host links in place, including relative targets and "..".
            auto current = directory.root_path();
            std::deque<std::filesystem::path> remaining;
            auto prepend = [&](const std::filesystem::path& path) {
                if (path.is_absolute())
                    current = path.root_path();
                const auto relative = path.relative_path();
                remaining.insert(remaining.begin(), relative.begin(), relative.end());
            };
            prepend(directory);
            for (unsigned count = 0; !remaining.empty(); ++count) {
                if (count == 32) {
                    root_fully_watched = false;
                    break;
                }
                if (watch(current, Watch::Ancestor) < 0)
                    root_fully_watched = false;
                const auto child = current / remaining.front();
                remaining.pop_front();
                if (::lstat(child.c_str(), &status) != 0) {
                    root_fully_watched = false;
                    break;
                }
                if (S_ISLNK(status.st_mode)) {
                    std::error_code error;
                    auto target = std::filesystem::read_symlink(child, error);
                    if (error) {
                        root_fully_watched = false;
                        break;
                    }
                    prepend(target);
                } else {
                    current = child.lexically_normal();
                }
            }
            // Follow the final host link even for a partially watchable root.
            return watch(root, Watch::Root) >= 0 && root_identity.matches(root);
        }
    };

    struct OpenPaths {
        struct Entry {
            std::string guest, host, canonical;
            std::vector<int> watches;
            std::uint64_t serial {}, used {};
        };
        struct Proof {
            std::uint64_t serial, device, inode;
            std::size_t parent;
            std::string path;
            std::uint64_t used;
        };
        std::mutex mutex, setup;
        std::shared_ptr<Watches> watches;
        std::array<Entry, 128> entries;
        std::unordered_map<int, Proof> proofs;
        std::size_t count {};
        std::uint64_t epoch { 1 }, clock {};
        std::string previous_parent;

        void reset()
        {
            watches.reset();
            proofs.clear();
            count = 0;
            ++epoch;
        }

        void refresh(std::unique_lock<std::mutex>& lock)
        {
            while (watches && !watches->root_fully_watched) {
                const auto snapshot = watches;
                lock.unlock();
                const bool valid = snapshot->root_identity.matches(snapshot->root);
                lock.lock();
                if (snapshot != watches)
                    continue;
                if (!valid)
                    reset();
                break;
            }
#if defined(__linux__)
            // Eviction removes only unreferenced watches. Ignore their
            // IN_IGNORED acknowledgements, never a live watch or overflow.
            while (watches) {
                alignas(inotify_event) char buffer[4096];
                const auto n = ::read(watches->events, buffer, sizeof(buffer));
                if (n < 0 && errno == EAGAIN)
                    return;
                if (n <= 0) {
                    reset();
                    return;
                }
                for (ssize_t i = 0; i < n;) {
                    const auto& event = *reinterpret_cast<const inotify_event*>(buffer + i);
                    if (event.mask != IN_IGNORED || watches->permanent.contains(event.wd) ||
                        watches->references.contains(event.wd)) {
                        reset();
                        return;
                    }
                    i += sizeof(event) + event.len;
                }
            }
#endif
        }

        void release(const std::vector<int>& ids)
        {
#if defined(__linux__)
            for (auto id : ids) {
                if (--watches->references.at(id) == 0) {
                    watches->references.erase(id);
                    if (!watches->permanent.contains(id))
                        ::inotify_rm_watch(watches->events, id);
                }
            }
#endif
        }

        std::size_t find_parent(const std::filesystem::path& volume,
            const std::filesystem::path& path)
        {
            if (!watches || watches->root != volume)
                return count;
            const auto name = std::string_view { path.native() };
            const auto parent = name.substr(0, name.rfind('/'));
            for (std::size_t i = 0; i < count; ++i) {
                if (entries[i].host == parent) {
                    entries[i].used = ++clock;
                    return i;
                }
            }
            return count;
        }

        const Entry* proof(int fd, const std::filesystem::path& path,
            std::uint64_t device, std::uint64_t inode)
        {
            const auto it = proofs.find(fd);
            if (it == proofs.end())
                return nullptr;
            auto& proof = it->second;
            auto& parent = entries[proof.parent];
            if (proof.serial != parent.serial || proof.device != device ||
                proof.inode != inode || proof.path != path.native())
                return nullptr;
            proof.used = parent.used = ++clock;
            return &parent;
        }
    };

    OpenPaths open_paths;

} // namespace

void bind_open_path(int fd, const std::filesystem::path& root,
    const std::filesystem::path& path, std::uint64_t device, std::uint64_t inode)
{
#if defined(__linux__)
    if (fd < 0 || path.native().size() > 512)
        return;
    auto& cache = open_paths;
    std::unique_lock lock { cache.mutex };
    cache.refresh(lock);
    const auto parent = cache.find_parent(root, path);
    if (parent == cache.count)
        return;
    const auto serial = cache.entries[parent].serial;
    lock.unlock();
    struct stat leaf {};
    if (::lstat(path.c_str(), &leaf) != 0 || !S_ISREG(leaf.st_mode) ||
        leaf.st_dev != device || leaf.st_ino != inode)
        return;
    lock.lock();
    cache.refresh(lock);
    if (parent >= cache.count || cache.entries[parent].serial != serial)
        return;
    if (cache.proofs.size() >= 512 && !cache.proofs.contains(fd))
        cache.proofs.erase(std::ranges::min_element(cache.proofs, {},
            [](const auto& item) { return item.second.used; }));
    cache.proofs.insert_or_assign(fd, OpenPaths::Proof {
        serial, device, inode, parent, path.native(), ++cache.clock });
#endif
}

void forget_open_path(int fd)
{
    const std::lock_guard lock { open_paths.mutex };
    open_paths.proofs.erase(fd);
}

std::optional<std::string> canonical_open_path(int fd,
    const std::filesystem::path& path, std::uint64_t device, std::uint64_t inode)
{
    std::unique_lock lock { open_paths.mutex };
    open_paths.refresh(lock);
    const auto* parent = open_paths.proof(fd, path, device, inode);
    if (!parent)
        return std::nullopt;
    auto key = parent->canonical;
    if (key.back() != '/')
        key += '/';
    key += path.filename().native();
    return key;
}

void invalidate_open_paths()
{
    const std::lock_guard lock { open_paths.mutex };
    open_paths.reset();
}

std::uint64_t watched_parent_epoch(const std::filesystem::path& root,
    const std::filesystem::path& path, int fd, std::uint64_t device,
    std::uint64_t inode)
{
    auto& cache = open_paths;
    std::unique_lock lock { cache.mutex };
    cache.refresh(lock);
    if (!cache.watches || cache.watches->root != root)
        return 0;
    if (fd >= 0)
        if (const auto* entry = cache.proof(fd, path, device, inode))
            return entry->serial;
    const auto index = cache.find_parent(root, path);
    return index == cache.count ? 0 : cache.entries[index].serial;
}

std::filesystem::path resolve_read_only_open(
    const std::filesystem::path& root, std::string_view path)
{
    const RootfsPathResolver resolver { root };
    const auto split = path.rfind('/');
    const auto parent = path.substr(0, split);
    const auto leaf = path.substr(split + 1);
    if (!root.is_absolute() || root.native().size() > 512 || path.size() > 512 ||
        parent.empty() || leaf.empty() || leaf == "." || leaf == ".." ||
        path.front() != '/' || path.find("/../") != path.npos)
        return resolver.resolve(path);

    auto& cache = open_paths;
    std::unique_lock lock { cache.mutex };
    cache.refresh(lock);
    if (cache.watches && cache.watches->root != root)
        cache.reset();
    const auto epoch = cache.epoch;
    for (std::size_t i = 0; i < cache.count; ++i) {
        auto& entry = cache.entries[i];
        if (entry.guest != parent)
            continue;
        entry.used = ++cache.clock;
        const auto serial = entry.serial;
        auto host = entry.host + "/" + std::string { leaf };
        lock.unlock();
        char byte;
        if (::readlink(host.c_str(), &byte, 1) < 0 && (errno == EINVAL || errno == ENOENT)) {
            lock.lock();
            cache.refresh(lock);
            if (i < cache.count && cache.entries[i].serial == serial)
                return host;
            lock.unlock();
        }
        return resolver.resolve(path);
    }

    const bool repeat = cache.previous_parent == parent;
    cache.previous_parent = parent;
    auto watches = cache.watches;
    lock.unlock();
    // Only one installer changes the shared watch set. Other misses can
    // always resolve normally, without waiting behind setup or filesystem I/O.
    const std::unique_lock setup { cache.setup, std::try_to_lock };
    if (!repeat || !setup)
        return resolver.resolve(path);
    std::vector<std::filesystem::path> dependencies;
    const auto host = resolver.resolve(parent, "/", true, &dependencies);
    if (dependencies.size() > 24 || host.native().size() > 512)
        return resolver.resolve(path);
    if (!watches) {
        watches = std::make_shared<Watches>();
        if (!watches->watch_root(root))
            return resolver.resolve(path);
    }
    std::vector<std::pair<std::filesystem::path, Watches::Identity>> watched;
    std::vector<int> ids;
    auto cover = [&](const std::filesystem::path& directory) {
        if (directory == root)
            return true;
        struct stat status {};
        if (::lstat(directory.c_str(), &status) != 0 || !S_ISDIR(status.st_mode))
            return false;
        const auto id = watches->watch(directory, Watches::Watch::Guest);
        if (id < 0)
            return false;
        ids.push_back(id);
        watched.emplace_back(directory, Watches::Identity { status.st_dev, status.st_ino });
        return true;
    };
    bool covered = true;
    for (const auto& dependency : dependencies)
        covered = covered && cover(dependency.parent_path());
    covered = covered && cover(host);
    std::vector<std::filesystem::path> checked;
    std::error_code error;
    const auto canonical = covered ? std::filesystem::canonical(host, error)
                                   : std::filesystem::path {};
    covered = !error && !canonical.empty() && canonical.native().size() <= 512 &&
        resolver.resolve(parent, "/", true, &checked) == host &&
        checked == dependencies && watches->root_identity.matches(root);
    for (const auto& [directory, identity] : watched)
        covered = covered && identity.matches(directory);

    lock.lock();
    if (cache.epoch == epoch && (!cache.watches || cache.watches == watches)) {
        cache.watches = watches;
        for (auto id : ids)
            ++watches->references[id];
        cache.refresh(lock);
        if (cache.epoch == epoch) {
            if (covered) {
                auto slot = cache.count;
                if (slot == cache.entries.size()) {
                    slot = std::ranges::min_element(cache.entries, {}, &OpenPaths::Entry::used)
                        - cache.entries.begin();
                    cache.release(cache.entries[slot].watches);
                } else {
                    ++cache.count;
                }
                cache.entries[slot] = { std::string { parent }, host.native(), canonical.native(),
                    std::move(ids), ++cache.clock, cache.clock };
            } else {
                cache.release(ids);
            }
        }
    }
    lock.unlock();
    return resolver.resolve(path);
}

} // namespace ilemu
