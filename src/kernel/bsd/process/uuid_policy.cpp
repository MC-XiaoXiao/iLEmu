// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Validate the optional executable-UUID network policy control ABI.
// https://github.com/apple-oss-distributions/xnu/blob/xnu-2422.1.72/bsd/kern/proc_uuid_policy.c

#include "uuid_policy.hpp"

#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <array>

namespace ilemu::kernel_bsd::uuid_policy {
namespace {

    template <typename Space, typename Address>
    std::uint32_t control_empty_policy(const Space& memory,
        std::uint32_t effective_uid, std::uint32_t operation,
        Address uuid_address, std::uint64_t uuid_length)
    {
        if (effective_uid != 0U)
            return darwin::error::operation_not_permitted;
        // CLEAR applies a flag mask to the empty cellular/flow-divert table.
        // N51 ignores the UUID and its length for this operation.
        if (operation == 0U)
            return 0;
        if (operation != 1U && operation != 2U)
            return darwin::error::invalid_argument;
        std::array<std::byte, 16> uuid { };
        if (uuid_length != uuid.size())
            return darwin::error::result_too_large;
        if (uuid_address == 0U || !memory.copy_out(uuid_address, uuid))
            return darwin::error::bad_address;
        if (std::ranges::all_of(uuid,
                [](std::byte value) { return value == std::byte { 0 }; }))
            return darwin::error::invalid_argument;
        // Policy installation requires a cellular or flow-divert provider.
        return operation == 1U ? darwin::error::not_supported
                               : darwin::error::no_entry;
    }
} // namespace

std::uint32_t control(AddressSpace& memory, const ProcessContext& caller,
    std::uint32_t operation, std::uint32_t uuid_address, std::uint32_t uuid_length)
{
    return control_empty_policy(memory, caller.effective_uid, operation,
        uuid_address, uuid_length);
}

std::uint32_t control(const AddressSpace64& memory, std::uint32_t effective_uid,
    std::uint32_t operation, std::uint64_t uuid_address, std::uint64_t uuid_length)
{
    return control_empty_policy(memory, effective_uid, operation,
        uuid_address, uuid_length);
}

} // namespace ilemu::kernel_bsd::uuid_policy
