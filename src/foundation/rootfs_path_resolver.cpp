// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve guest paths and symbolic links within the selected firmware
// root filesystem.

#include "foundation/rootfs_path_resolver.hpp"

#include <string>
#include <sys/stat.h>
#include <system_error>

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
                struct stat status { };
                const auto symlink = ::lstat(host.c_str(), &status) == 0 &&
                    S_ISLNK(status.st_mode);
                host[prefix_length] = saved;
                if (symlink) {
                    std::error_code error;
                    const auto target = std::filesystem::read_symlink(
                        std::filesystem::path { std::string_view { host.data(), prefix_length } }, error);
                    if (error)
                        return relative.empty() ? rootfs_ : std::filesystem::path { host };
                    std::string redirected;
                    if (!target.is_absolute() && begin != 0U)
                        redirected.assign(relative, 0U, begin - 1U);
                    append_normalized(redirected, target.native());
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
