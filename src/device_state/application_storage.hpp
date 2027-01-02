/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/application_path.hpp"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <plist/plist.h>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace ilemu::application_storage {
inline constexpr char installation_cache[] =
    "com.apple.mobile.installation.plist";
inline constexpr std::string_view applications_prefix {
    "/var/mobile/Applications/"
};
inline constexpr std::string_view private_prefix { "/private" };
inline constexpr int directory_flags =
    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

struct Descriptor {
    explicit Descriptor(int fd)
        : value { fd }
    {
    }
    ~Descriptor()
    {
        if (value >= 0)
            ::close(value);
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    const int value;
};

[[noreturn]] inline void fail(const char* operation)
{
    throw std::system_error(errno, std::generic_category(), operation);
}

inline std::string_view plist_string(plist_t node)
{
    std::uint64_t size { };
    const auto* value = plist_get_string_ptr(node, &size);
    return value ? std::string_view { value, static_cast<std::size_t>(size) }
                 : std::string_view { };
}

inline std::string_view without_private_prefix(std::string_view path)
{
    if (path.starts_with("/private/"))
        path.remove_prefix(private_prefix.size());
    return path;
}

using Plist = std::unique_ptr<void, decltype(&plist_free)>;

Descriptor open_var(const std::filesystem::path& rootfs);
Plist read_dictionary(int fd, struct stat& info, plist_format_t& format);
void write_dictionary(int fd, plist_t dictionary, plist_format_t format);
bool ensure_mobile_directory(int parent, const char* name);
bool prepare_home(int data);
bool prepare_record(int applications, plist_t record);
bool publish_cache(int caches, int input, const struct stat& original,
    plist_t root, plist_format_t format);
} // namespace ilemu::application_storage
