/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "filesystem/hfs_metadata.hpp"
#include "kernel/fsevents.hpp"

namespace ilemu {

// A namespace mutation can remove the path before its event is published.
// Keep the Guest vnode identity, rather than looking the pathname up again.
inline FseventFileInfo make_fsevent_file_info(const hfs::Metadata& metadata,
    const hfs::MetadataOverride* update = nullptr)
{
    return { metadata.permanent_id, metadata.device_number,
        update ? update->mode.value_or(metadata.mode) : metadata.mode,
        update ? update->owner.value_or(metadata.owner) : metadata.owner,
        update ? update->group.value_or(metadata.group) : metadata.group };
}

} // namespace ilemu
