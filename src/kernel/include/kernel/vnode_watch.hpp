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

namespace ilemu {

// Descriptor-bound kqueue state. The existing VFS generation registry also
// publishes host watcher changes; no host timer or second filesystem watcher
// is needed to wake a guest waiting on a file or directory.
class VnodeWatch {
public:
    VnodeWatch(std::filesystem::path path, GuestFileGenerationRegistry& files);

    [[nodiscard]] std::uint32_t pending(
        GuestFileGenerationRegistry& files) const;
    void acknowledge(std::uint32_t flags) const;
    [[nodiscard]] const IoEventSource& events() const { return watch_->events; }

private:
    std::filesystem::path path_;
    std::shared_ptr<GuestFileGenerationRegistry::MutationWatch> watch_;
    mutable GuestFileGenerationSnapshot observed_;
    mutable std::uint64_t mutation_generation_ { };
    mutable std::uint32_t pending_ { };
    mutable bool detached_ { };
};

} // namespace ilemu
