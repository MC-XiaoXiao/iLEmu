// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve guest paths and symbolic links within the selected firmware
// root filesystem.

#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/open_path_cache.hpp"

#include <array>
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

    // Cache only directory prefixes. The last component is always inspected,
    // including redirects that restart resolution at the guest root.
    struct OpenPaths {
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

        struct Entry {
            std::string root;
            std::string guest;
            std::string host;
            std::string canonical;
        };
        struct Proof {
            int fd { -1 };
            std::uint64_t epoch { }, device { }, inode { };
            std::size_t parent { };
            std::string path;

            bool matches(int descriptor, std::uint64_t current,
                const std::filesystem::path& name, std::uint64_t dev,
                std::uint64_t ino) const
            {
                return fd == descriptor && epoch == current && device == dev &&
                    inode == ino && path == name.native();
            }
        };
        std::array<Proof, 128> proofs;
        std::mutex mutex;
        std::array<Entry, 8> entries;
        std::string previous_parent;
        std::size_t next { };
        std::uint64_t epoch { 1 };
        int events { -1 };
        // All entries in an epoch share the same host root and ancestor watches.
        std::filesystem::path root;
        Identity root_identity { };
        bool root_fully_watched { };

        Proof& slot(int fd)
        {
            return proofs[static_cast<unsigned>(fd) % proofs.size()];
        }

        std::size_t find_parent(const std::filesystem::path& volume,
            const std::filesystem::path& path) const
        {
            const auto name = std::string_view { path.native() };
            const auto parent = name.substr(0, name.rfind('/'));
            for (std::size_t i = 0; i < next; ++i) {
                if (entries[i].root == volume.native() && entries[i].host == parent)
                    return i;
            }
            return next;
        }

        ~OpenPaths()
        {
            if (events >= 0)
                ::close(events);
        }

        void reset()
        {
            if (events >= 0)
                ::close(events);
            events = -1;
            root.clear();
            next = 0;
            ++epoch;
        }

        void refresh()
        {
            if (events < 0)
                return;
            // Any event, overflow or unexpected error drops the whole proof.
            alignas(std::uint64_t) char buffer[512];
            if (::read(events, buffer, sizeof(buffer)) >= 0 || errno != EAGAIN ||
                (!root_fully_watched && !root_identity.matches(root)))
                reset();
        }

        enum class Watch { Ancestor, Root, Guest };

        bool watch(const std::filesystem::path& directory, Watch kind)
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
            return events >= 0 &&
                ::inotify_add_watch(events, directory.c_str(), mask) >= 0;
#else
            return false;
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
                if (!watch(current, Watch::Ancestor))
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
            return watch(root, Watch::Root) && root_identity.matches(root);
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
    const std::lock_guard lock { open_paths.mutex };
    open_paths.refresh();
    const auto parent = open_paths.find_parent(root, path);
    if (parent == open_paths.next)
        return;
    // The watch pins the parent resolution. Verify the leaf itself is
    // the opened regular vnode, including for descriptors opened elsewhere.
    struct stat leaf { };
    if (::lstat(path.c_str(), &leaf) != 0 || !S_ISREG(leaf.st_mode) ||
        leaf.st_dev != device || leaf.st_ino != inode)
        return;
    open_paths.slot(fd) =
        { fd, open_paths.epoch, device, inode, parent, path.native() };
#endif
}

void forget_open_path(int fd)
{
    const std::lock_guard lock { open_paths.mutex };
    auto& proof = open_paths.slot(fd);
    if (proof.fd == fd)
        proof.fd = -1;
}

std::optional<std::string> canonical_open_path(int fd,
    const std::filesystem::path& path,
    std::uint64_t device, std::uint64_t inode)
{
    const std::lock_guard lock { open_paths.mutex };
    open_paths.refresh();
    const auto& proof = open_paths.slot(fd);
    if (!proof.matches(fd, open_paths.epoch, path, device, inode))
        return std::nullopt;
    const auto& parent = open_paths.entries[proof.parent];
    auto key = parent.canonical;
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
    const std::lock_guard lock { open_paths.mutex };
    open_paths.refresh();
    if (fd >= 0) {
        const auto& proof = open_paths.slot(fd);
        if (proof.matches(fd, open_paths.epoch, path, device, inode) &&
            open_paths.entries[proof.parent].root == root.native())
            return open_paths.epoch;
    }
    return open_paths.find_parent(root, path) == open_paths.next
        ? 0 : open_paths.epoch;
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
    const std::lock_guard lock { cache.mutex };
    cache.refresh();
    for (std::size_t i = 0; i < cache.next; ++i) {
        const auto& entry = cache.entries[i];
        if (entry.root != root.native() || entry.guest != parent)
            continue;
        auto host = entry.host + "/" + std::string { leaf };
        char byte;
        if (::readlink(host.c_str(), &byte, 1) < 0 && errno == EINVAL)
            return host;
        return resolver.resolve(path);
    }

    // Avoid setting up watches for isolated lookups during boot.
    if (cache.previous_parent != parent) {
        cache.previous_parent = parent;
        return resolver.resolve(path);
    }

    // Watch the containing directory of every link as well as the resolved
    // chain. Repeat the walk under observation to close the setup race.
    std::vector<std::filesystem::path> dependencies;
    const auto host = resolver.resolve(parent, "/", true, &dependencies);
    if (dependencies.size() > 24 || host.native().size() > 512)
        return resolver.resolve(path);
    if (cache.next == cache.entries.size() || (cache.next && cache.root != root))
        cache.reset();
    bool covered = cache.next || cache.watch_root(root);
    // The resolver records prefixes in traversal order, restarting at root
    // after each redirect. Watch each link's parent before its target chain.
    std::vector<std::pair<std::filesystem::path, OpenPaths::Identity>> watched;
    auto cover = [&](const std::filesystem::path& directory) {
        if (directory == root)
            return true;
        struct stat status { };
        if (::lstat(directory.c_str(), &status) != 0 || !S_ISDIR(status.st_mode))
            return false;
        watched.emplace_back(directory, OpenPaths::Identity { status.st_dev, status.st_ino });
        return cache.watch(directory, OpenPaths::Watch::Guest);
    };
    for (const auto& dependency : dependencies)
        covered = covered && cover(dependency.parent_path());
    covered = covered && cover(host);
    std::vector<std::filesystem::path> checked;
    std::error_code error;
    // Android can expose the same root through /data/user/0 and /data/data.
    // Keep the namespace spelling separate from the pager's canonical key.
    const auto canonical = covered ? std::filesystem::canonical(host, error)
                                   : std::filesystem::path { };
    covered = !error && !canonical.empty() && canonical.native().size() <= 512 &&
        resolver.resolve(parent, "/", true, &checked) == host &&
        checked == dependencies && cache.root_identity.matches(root);
    for (const auto& [directory, identity] : watched)
        covered = covered && identity.matches(directory);

    const auto epoch = cache.epoch;
    cache.refresh();
    if (covered && cache.epoch == epoch) {
        cache.entries[cache.next++] =
            { root.native(), std::string { parent }, host.native(), canonical.native() };
    } else if (cache.epoch == epoch) {
        cache.reset();
    }
    return resolver.resolve(path);
}

} // namespace ilemu
