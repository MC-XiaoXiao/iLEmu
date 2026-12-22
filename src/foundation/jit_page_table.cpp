// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "foundation/jit_page_table.hpp"
#include <cstring>
#include <limits>
#include <new>
#include <sys/mman.h>

namespace ilemu {
JitPageTableStorage::JitPageTableStorage(std::size_t entries)
{
    if (entries == 0 ||
        entries > std::numeric_limits<std::size_t>::max() / sizeof(std::uint8_t*))
        throw std::bad_alloc { };
    size_ = entries * sizeof(std::uint8_t*);
    mapping_ = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping_ == MAP_FAILED)
        throw std::bad_alloc { };
}
JitPageTableStorage::~JitPageTableStorage()
{
    ::munmap(mapping_, size_);
}
void JitPageTableStorage::clear()
{
    if (::madvise(mapping_, size_, MADV_DONTNEED) != 0)
        std::memset(mapping_, 0, size_);
}
JitPageBitmapStorage::JitPageBitmapStorage()
{
    mapping_ = ::mmap(nullptr, byte_size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping_ == MAP_FAILED)
        throw std::bad_alloc { };
}
JitPageBitmapStorage::~JitPageBitmapStorage()
{
    ::munmap(mapping_, byte_size);
}
void JitPageBitmapStorage::clear()
{
    if (::madvise(mapping_, byte_size, MADV_DONTNEED) != 0)
        std::memset(mapping_, 0, byte_size);
}
} // namespace ilemu
