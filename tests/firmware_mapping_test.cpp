// SPDX-License-Identifier: MPL-2.0
#include "foundation/macho.hpp"
#include "host/firmware_storage.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sys/xattr.h>

using namespace ilemu;

static void check_archive(const std::filesystem::path& root)
{
    constexpr auto compression = "user.com.apple.decmpfs";
    constexpr std::array names { "user.com.apple.FinderInfo",
        "user.com.apple.ResourceFork", "user.hfsfuse.record.custom",
        "user.com.apple.decmpfs.extra", "user.other" };
    std::array<char, 32768> tar {};
    std::size_t used = 0;
    auto* writer = archive_write_new();
    assert(archive_write_set_format_pax(writer) == ARCHIVE_OK);
    assert(archive_write_open_memory(writer, tar.data(), tar.size(), &used) == ARCHIVE_OK);
    auto* entry = archive_entry_new();
    archive_entry_set_pathname(entry, "file");
    archive_entry_set_mode(entry, AE_IFREG | 0644);
    archive_entry_set_size(entry, 4);
    std::array<char, 5040> payload {};
    archive_entry_xattr_add_entry(entry, compression, payload.data(), payload.size());
    for (auto name : names)
        archive_entry_xattr_add_entry(entry, name, "xyz", 3);
    assert(archive_write_header(writer, entry) == ARCHIVE_OK);
    assert(archive_write_data(writer, "data", 4) == 4);
    archive_entry_free(entry);
    assert(archive_write_free(writer) == ARCHIVE_OK);

    std::size_t offset = 0;
    FirmwareArchive::unpack([&](void* dest, std::size_t size) {
        const auto count = std::min(used - offset, size);
        std::memcpy(dest, tar.data() + offset, count);
        offset += count;
        return count;
    }, root / "unpacked");
    const auto verify = [&](const std::filesystem::path& path) {
        std::string data;
        std::ifstream(path) >> data;
        assert(data == "data");
        assert(::getxattr(path.c_str(), compression, nullptr, 0) == -1 && errno == ENODATA);
        for (auto name : names) {
            char value[3];
            assert(::getxattr(path.c_str(), name, value, sizeof(value)) == 3);
            assert(std::memcmp(value, "xyz", 3) == 0);
        }
    };
    const auto file = root / "unpacked/file";
    verify(file);
    assert(::setxattr(file.c_str(), compression, "old", 3, 0) == 0);
    FirmwareStorage::copy(file, root / "copy");
    verify(root / "copy");
}

static void check_identity(const std::filesystem::path& root)
{
    const auto path = root / "image";
    std::array<std::uint32_t, 7> header { 0xfeedface, 12, 6, 6, 0, 0, 0 };
    const auto write_image = [&](const auto& file) {
        std::ofstream(file, std::ios::binary)
            .write(reinterpret_cast<const char*>(header.data()), sizeof(header));
    };
    write_image(path);
    const auto first = MachOImage::parse(path);
    assert(cached_file_identity(path, *first.file_generation()) == first.content_identity());
    const auto hits = immutable_snapshot_stats().hits;
    const auto second = MachOImage::parse(path);
    assert(second.content_identity() == first.content_identity());
    assert(immutable_snapshot_stats().hits > hits);
    header.back() = 1;
    write_image(root / "replacement");
    std::filesystem::last_write_time(root / "replacement",
        std::filesystem::last_write_time(path));
    std::filesystem::rename(root / "replacement", path);
    const auto replaced = MachOImage::parse(path);
    assert(replaced.content_identity() != first.content_identity());
    assert(replaced.content_identity() == sha256(std::as_bytes(std::span(header))));
}

int main()
{
    char dir[] = "/tmp/ilemu-firmware-XXXXXX";
    assert(::mkdtemp(dir));
    check_archive(dir);
    check_identity(dir);
    std::filesystem::remove_all(dir);
}
