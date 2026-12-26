// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Track guest vnode changes and notify registered filesystem
// watchers.

#pragma once

#include "foundation/file_page_cache.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace ilemu {

// Descriptor-bound kqueue state. The existing VFS generation registry also
// publishes host watcher changes; no host timer or second filesystem watcher
// is needed to wake a guest waiting on a file or directory.
class VnodeWatch {
public:
    VnodeWatch(std::filesystem::path path, GuestFileGenerationRegistry& files);

    [[nodiscard]] std::uint32_t pending(
        GuestFileGenerationRegistry& files) const;
    [[nodiscard]] std::uint32_t io_object_id() const noexcept
    {
        return handle_ ? handle_->io_object_id : 0;
    }
    std::uint64_t revision() const noexcept
    {
        return handle_ ? handle_->revision.load(std::memory_order_acquire) : 0;
    }
    void acknowledge(std::uint32_t flags) const;

private:
    std::filesystem::path path_;
    std::string normalized_path_;
    std::shared_ptr<const VnodeWatchHandle> handle_;
    mutable GuestFileGenerationSnapshot observed_;
    mutable std::uint64_t mutation_generation_ { };
    mutable std::uint32_t pending_ { };
    mutable bool detached_ { };
};

} // namespace ilemu
