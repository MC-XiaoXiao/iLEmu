/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/native_memory.hpp"

#include <cerrno>
#include <fcntl.h>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>

namespace ilemu::execution::native_a32 {

// The file only stages runner writes. Guest physical memory remains in
// AddressSpace and is updated at publication using the previous staged image.
class DataAliasBacking {
public:
    explicit DataAliasBacking(const NativePageBytes& bytes)
        : image(bytes)
    {
        fd = static_cast<int>(syscall(SYS_memfd_create, "ilemu-native-a32-alias",
            MFD_CLOEXEC | MFD_ALLOW_SEALING));
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "create native-a32 alias backing");
        if (ftruncate(fd, native_page_size) == 0 &&
            pwrite(fd, image.data(), image.size(), 0) == static_cast<ssize_t>(image.size()) &&
            fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) == 0)
            return;
        const auto error = errno;
        close(fd);
        throw std::system_error(error ? error : EIO, std::generic_category(),
            "initialize native-a32 alias backing");
    }

    ~DataAliasBacking() { close(fd); }
    DataAliasBacking(const DataAliasBacking&) = delete;
    DataAliasBacking& operator=(const DataAliasBacking&) = delete;

    NativePageBytes image;
    int fd = -1;
    std::size_t writers = 0;
};

} // namespace ilemu::execution::native_a32
