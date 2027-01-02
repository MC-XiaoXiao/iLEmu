/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "device_state/factory_data_volume.hpp"

#include "foundation/rootfs_path_resolver.hpp"

#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <system_error>
#include <unistd.h>

namespace ilemu {
namespace {

    constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;

    struct Directory {
        explicit Directory(int descriptor)
            : fd { descriptor }
        {
            if (fd < 0)
                throw std::system_error(errno, std::generic_category(),
                    "open factory data directory");
        }
        ~Directory() { ::close(fd); }
        Directory(const Directory&) = delete;
        Directory& operator=(const Directory&) = delete;
        const int fd;
    };

    void record(int fd, const char* attribute, unsigned value)
    {
        const auto text = std::to_string(value);
        if (::fsetxattr(fd, attribute, text.c_str(), text.size() + 1, 0) != 0)
            throw std::system_error(errno, std::generic_category(),
                "record factory data directory metadata");
    }

    Directory ensure_directory(const Directory& parent, const char* name,
        unsigned mode = 0755, unsigned owner = 0, unsigned group = 0)
    {
        const bool created = ::mkdirat(parent.fd, name, 0700) == 0;
        if (!created && errno != EEXIST)
            throw std::system_error(errno, std::generic_category(), name);
        const auto fd = ::openat(parent.fd, name, directory_flags | O_NOFOLLOW);
        if (created && fd >= 0) {
            // Keep host access private. Only the guest sees Darwin ownership
            // and permissions, including the sticky bit on /var/tmp.
            try {
                record(fd, "user.hfsfuse.record.file_mode", S_IFDIR | mode);
                record(fd, "user.hfsfuse.record.owner_id", owner);
                record(fd, "user.hfsfuse.record.group_id", group);
            } catch (...) {
                ::close(fd);
                ::unlinkat(parent.fd, name, AT_REMOVEDIR);
                throw;
            }
        }
        return Directory { fd };
    }

} // namespace

void prepare_factory_data_volume(const std::filesystem::path& rootfs)
{
    // Factory system images can ship with an empty data mount point.
    // launchd needs /var/tmp for its socket before any jobs can run.
    const RootfsPathResolver paths { rootfs };
    std::error_code error;
    if (!std::filesystem::is_regular_file(paths.resolve(
            "/System/Library/LaunchDaemons/com.apple.SwitchBoard.plist"), error) ||
        !std::filesystem::is_regular_file(paths.resolve(
            "/AppleInternal/Applications/SwitchBoard.app/SwitchBoard"), error))
        return;

    const auto relative = paths.resolve("/var").lexically_relative(rootfs);
    if (relative != "private/var" && relative != "var")
        return;
    const Directory root { ::open(rootfs.c_str(), directory_flags) };
    const Directory parent { ::openat(root.fd,
        relative == "private/var" ? "private" : ".", directory_flags | O_NOFOLLOW) };
    const Directory var { ::openat(parent.fd, "var", directory_flags | O_NOFOLLOW) };
    ensure_directory(var, "tmp", 01777);
    ensure_directory(var, "run", 0775, 0, 1);
    ensure_directory(var, "log");
    ensure_directory(var, "logs");
    const auto db = ensure_directory(var, "db");
    const auto jobs = ensure_directory(db, "launchd.db");
    ensure_directory(jobs, "com.apple.launchd");
    for (const auto uid : { 0U, 501U }) {
        const auto home = ensure_directory(
            var, uid == 0 ? "root" : "mobile", 0755, uid, uid);
        const auto library = ensure_directory(home, "Library", 0755, uid, uid);
        ensure_directory(library, "Preferences", 0755, uid, uid);
    }
}

} // namespace ilemu
