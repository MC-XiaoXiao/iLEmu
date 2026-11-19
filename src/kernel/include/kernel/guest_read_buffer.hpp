// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <foundation/guest_copy_window.hpp>
#include <kernel/darwin_abi.hpp>
#include <network/darwin_socket_abi.hpp>
#include <network/darwin_version_route.hpp>
#include <span>
#include <vector>

namespace ilemu {
struct GuestReadVector {
    std::uint32_t address;
    std::uint32_t length;
};

inline bool read_guest_iovec_array(AddressSpace& memory, std::uint32_t address,
    std::uint32_t count, std::vector<GuestReadVector>& vectors)
{
    // kern_subr.c: copyin_user_iovec_array imports the array before unpacking.
    if (count > darwin::io::maximum_vector_count ||
        (count != 0U && address == 0U))
        return false;
    std::vector<std::byte> bytes(
        static_cast<std::size_t>(count) * darwin::socket::arm32_iovec::size);
    if (!GuestCopyWindow { memory }.read(address, bytes))
        return false;
    const auto word = [&](std::size_t offset) {
        std::uint32_t value = 0U;
        for (std::size_t i = 0; i < sizeof(value); ++i)
            value |= std::to_integer<std::uint32_t>(bytes[offset + i]) << (i * 8U);
        return value;
    };
    vectors.reserve(vectors.size() + count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto entry =
            static_cast<std::size_t>(i) * darwin::socket::arm32_iovec::size;
        vectors.push_back({
            word(entry + darwin::socket::arm32_iovec::base_offset),
            word(entry + darwin::socket::arm32_iovec::length_offset),
        });
    }
    return true;
}

// A scalar target stays allocation-free. Imported vectors are owned by the
// syscall until completion, or moved into its existing pending read record.
class GuestReadBuffer {
public:
    GuestReadBuffer(std::uint32_t address,
        std::span<const GuestReadVector> vectors = {})
        : address_(address), vectors_(vectors) {}

    static std::uint32_t import(AddressSpace& memory, std::uint32_t address,
        std::uint32_t count, DarwinVersion version,
        std::vector<GuestReadVector>& vectors, std::uint64_t& residual)
    {
        // sys_generic.c:readv; kern_subr.c:copyin_user_iovec_array.
        if (count == 0 || count > darwin::io::maximum_vector_count)
            return 22; // EINVAL
        const auto first = vectors.size();
        if (!read_guest_iovec_array(memory, address, count, vectors))
            return 14; // EFAULT
        residual = 0;
        for (auto i = first; i < vectors.size(); ++i) {
            // Native uio_calculateresid excludes null bases. The vector
            // remains present: a later nonzero residual still faults on it.
            if (vectors[i].address != 0)
                residual += vectors[i].length;
        }
        // xnu-2422+ rejects residuals beyond a native ARM32 signed long.
        if ((version >= DarwinGeneration::Ios7) && residual > 0x7fffffffULL)
            return 22;
        return 0;
    }

    bool copy(AddressSpace& memory, std::span<const std::byte> bytes,
        std::size_t* transferred = nullptr) const
    {
        // Deferred reads resume outside the syscall dispatcher. Their copyout
        // still executes on behalf of the reading task.
        const TaskVmEvents::Scope user_access { memory.task_vm_events() };
        std::size_t copied = 0;
        const auto finish = [&](bool result) {
            if (transferred) *transferred = copied;
            return result;
        };
        const GuestCopyWindow window { memory };
        if (vectors_.empty())
            return window.write(address_, bytes, transferred);
        if (bytes.empty()) return finish(true);
        for (const auto& vector : vectors_) {
            const auto count = std::min<std::size_t>(vector.length, bytes.size() - copied);
            std::size_t written = 0;
            const auto ok = window.write(vector.address,
                bytes.subspan(copied, count), &written);
            copied += written;
            if (!ok) return finish(false);
            if (copied == bytes.size()) return finish(true);
        }
        return finish(false);
    }

private:
    std::uint32_t address_;
    std::span<const GuestReadVector> vectors_;
};
} // namespace ilemu
