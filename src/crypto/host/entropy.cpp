// SPDX-License-Identifier: GPL-3.0-or-later

#include "crypto/host_entropy.hpp"

#include <limits>
#include <openssl/rand.h>

namespace ilemu {

bool fill_host_entropy(std::span<std::byte> bytes)
{
    if (bytes.empty())
        return true;
    if (bytes.size() > static_cast<std::size_t>(
                           std::numeric_limits<int>::max()))
        return false;
    return RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()),
               static_cast<int>(bytes.size())) == 1;
}

} // namespace ilemu
