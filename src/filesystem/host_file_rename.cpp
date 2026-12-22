// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "filesystem/host_file_rename.hpp"
#include "filesystem/hfs_metadata.hpp"
#include <chrono>
#include <sys/stat.h>
#include <utility>

namespace ilemu {
namespace {
    void rename_host_file(const std::filesystem::path& source,
        const std::filesystem::path& destination, HostFileRenameResult& result)
    {
        // Only the host vnodes matter here. Do not follow the final symlink
        // or read unrelated catalog attributes before the atomic rename.
        struct stat original { }, replaced { };
        const bool have_source = ::lstat(source.c_str(), &original) == 0;
        const bool have_target = ::lstat(destination.c_str(), &replaced) == 0;
        if (have_source && have_target && original.st_dev == replaced.st_dev &&
            original.st_ino == replaced.st_ino)
            return; // Same inode, including hard links. Leave sidecars alone.
        result.directory = have_source && S_ISDIR(original.st_mode);
        std::filesystem::rename(source, destination, result.error);
        if (result.error)
            return;
        result.renamed = true;
        if (have_target && (S_ISDIR(replaced.st_mode) || replaced.st_nlink <= 1U))
            result.replaced_identity = hfs::HostIdentity {
                static_cast<std::uint64_t>(replaced.st_dev),
                static_cast<std::uint64_t>(replaced.st_ino) };
        const auto source_resource =
            hfs::MetadataProvider::resource_sidecar(source);
        const auto destination_resource =
            hfs::MetadataProvider::resource_sidecar(destination);
        std::error_code error;
        if (std::filesystem::is_regular_file(source_resource, error)) {
            error.clear();
            static_cast<void>(
                std::filesystem::remove(destination_resource, error));
            error.clear();
            std::filesystem::rename(
                source_resource, destination_resource, error);
        } else {
            error.clear();
            static_cast<void>(
                std::filesystem::remove(destination_resource, error));
            error.clear();
        }
        result.error = error;
        return;
    }
} // namespace

std::optional<HostFileRenameResult> HostFileRenameRequest::result() const
{
    if (!finished_.load(std::memory_order_acquire))
        return std::nullopt;
    return result_;
}
HostFileRenamer::~HostFileRenamer() { worker_.wait_idle(); }
std::shared_ptr<HostFileRenameRequest> HostFileRenamer::rename(
    std::filesystem::path source, std::filesystem::path destination,
    std::function<void()> completion_wake)
{
    auto request = std::make_shared<HostFileRenameRequest>();
    const auto task = worker_.submit(HostWorkKind::Maintenance, std::nullopt,
        [request, source = std::move(source),
            destination = std::move(destination)] {
            try {
                rename_host_file(source, destination, request->result_);
            } catch (const std::system_error& error) {
                request->result_.error = error.code();
            } catch (...) {
                request->result_.error =
                    std::make_error_code(std::errc::io_error);
            }
            request->finished_.store(true, std::memory_order_release);
        }, std::chrono::nanoseconds::zero(), std::move(completion_wake));
    if (!task) {
        request->result_.error = std::make_error_code(std::errc::io_error);
        request->finished_.store(true, std::memory_order_release);
    }
    return request;
}
} // namespace ilemu
