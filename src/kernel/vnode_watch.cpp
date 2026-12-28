// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Track guest vnode changes and notify registered filesystem
// watchers.

#include "kernel/vnode_watch.hpp"

#include "kernel/darwin_kqueue_abi.hpp"

#include <utility>

namespace ilemu {

VnodeWatch::VnodeWatch(
    std::filesystem::path path, GuestFileGenerationRegistry& files)
    : path_ { std::move(path) }
    , normalized_path_ { GuestFileGenerationRegistry::normalize_watch_path(path_) }
{
    mutation_generation_ = files.mutation_generation();
    observed_ = files.observe(path_);
    handle_ = files.acquire_watch(normalized_path_, observed_);
}

std::uint32_t VnodeWatch::pending(GuestFileGenerationRegistry& files) const
{
    if (detached_)
        return pending_;
    if (handle_) {
        if (handle_->revision.load(std::memory_order_acquire) == observed_.revision)
            return pending_;
    } else {
        const auto generation = files.mutation_generation();
        if (generation == mutation_generation_)
            return pending_;
        mutation_generation_ = generation;
    }
    VnodeWatchHandle::Changes changes;
    const auto current = files.observe_watch(normalized_path_, path_, handle_.get(), changes);
    const auto& before = observed_.generation;
    const auto& after = current.generation;
    using namespace darwin::kqueue;
    if (handle_ && before) {
        const auto since = observed_.revision;
        if (changes.write > since)
            pending_ |= vnode_note_write;
        if (changes.extend > since)
            pending_ |= vnode_note_extend;
        if (changes.attrib > since)
            pending_ |= vnode_note_attrib;
        if (changes.renamed > since || changes.removed > since) {
            pending_ |= changes.renamed > since &&
                    (changes.removed <= since || changes.renamed < changes.removed)
                ? vnode_note_rename : vnode_note_delete;
            detached_ = true;
        }
    } else if (before && (!after || before->device != after->device ||
                             before->inode != after->inode)) {
        pending_ |= current.last_mutation == GuestFileMutationKind::Rename
                        ? vnode_note_rename
                        : vnode_note_delete;
        // Replacing the pathname must not silently retarget an existing knote
        // to the new file object. The client can reopen and register it again.
        detached_ = true;
    } else if (before && after && current.revision != observed_.revision) {
        if (before->file_size != after->file_size ||
            before->modified_seconds != after->modified_seconds ||
            before->modified_nanoseconds != after->modified_nanoseconds ||
            current.last_mutation == GuestFileMutationKind::Write ||
            current.last_mutation == GuestFileMutationKind::SharedWriteback ||
            current.last_mutation == GuestFileMutationKind::Truncate) {
            pending_ |= vnode_note_write;
        }
        if (after->file_size > before->file_size)
            pending_ |= vnode_note_extend;
        if (current.last_mutation == GuestFileMutationKind::Metadata ||
            before->changed_seconds != after->changed_seconds ||
            before->changed_nanoseconds != after->changed_nanoseconds) {
            pending_ |= vnode_note_attrib;
        }
    }
    observed_ = current;
    return pending_;
}

void VnodeWatch::acknowledge(std::uint32_t flags) const
{
    pending_ &= ~flags;
}

} // namespace ilemu
