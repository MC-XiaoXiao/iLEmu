// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve guest paths and symbolic links within the selected firmware
// root filesystem.

#include "foundation/rootfs_path_resolver.hpp"

#include <cerrno>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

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

} // namespace ilemu
