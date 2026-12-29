// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "foundation/jit_page_table.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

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
void JitPageTableStorage::clear_range(std::size_t first, std::size_t end) noexcept
{
    end = std::min(end, size_ / sizeof(*entries()));
    if (first >= end)
        return;
#if defined(__linux__)
    // MAP_PRIVATE anonymous mappings fault back as zero after DONTNEED.
    // Round inward using the host granularity (including 16 KiB Android).
    static const auto per_page = static_cast<std::size_t>(::getpagesize()) / sizeof(*entries());
    if (end - first >= 4 * per_page) {
        const auto begin_page = ((first + per_page - 1) / per_page) * per_page;
        const auto end_page = end / per_page * per_page;
        if (::madvise(entries() + begin_page, (end_page - begin_page) * sizeof(*entries()),
                MADV_DONTNEED) == 0) {
            for (; first < begin_page; ++first)
                set_entry(first, nullptr);
            first = end_page;
        }
    }
#endif
    for (; first < end; ++first)
        set_entry(first, nullptr);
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
