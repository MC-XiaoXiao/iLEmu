// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Release guest file descriptors and close-on-exec resources.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_descrip.c

#include "kernel/kernel.hpp"
#include "kernel/darwin_kqueue_abi.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ilemu {

bool CompatibilityKernel::release_file_descriptor(std::uint32_t descriptor)
{
    // The workqueue kqueue is process-private and is not an open file
    // descriptor. close(-1) must report EBADF without destroying it.
    if (descriptor == darwin::kqueue::workqueue_descriptor)
        return false;
    release_record_locks_for_descriptor(descriptor);
    if (files_.has<&SocketBackend::host>(descriptor) || socket_descriptor_waiters_.contains(descriptor))
        close_socket_waits(descriptor);
    if (!files_.contains(descriptor))
        return false;
    detach_kevents_for_descriptor(descriptor);
    return files_.release(descriptor);
}

void CompatibilityKernel::release_close_on_exec_descriptors()
{
    std::vector<std::uint32_t> descriptors;
    descriptors.reserve(files_.field_count<&FileProc::flags>());
    for (const auto& [descriptor, flags] : files_.entries<&FileProc::flags>()) {
        if ((flags & 1U) != 0U)
            descriptors.push_back(descriptor);
    }
    for (const auto descriptor : descriptors)
        static_cast<void>(release_file_descriptor(descriptor));
    if (!descriptors.empty()) {
        output_.write(
            "[process] exec close-on-exec pid=" + std::to_string(process_.pid) +
            " count=" + std::to_string(descriptors.size()) + "\n");
    }
}

} // namespace ilemu
