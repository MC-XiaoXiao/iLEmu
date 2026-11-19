// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "information.hpp"
#include "../transport/kernel_reply.hpp"
#include "mach/thread_act_mig_ids.hpp"

namespace ilemu::thread_mig {
// XNU osfmk/mach/thread_act.defs and kern/thread.c: thread_info.
// Formatting and scheduler ownership remain shared with the existing provider.
class Information {
public:
    static constexpr auto identifier =
        xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_info);
    static bool handles(std::uint32_t id) { return id == identifier; }

    template <typename Query>
    static std::optional<std::uint32_t> dispatch_locked(KernelSharedState& state,
        std::uint32_t object, MachMessage& request, const Query& query)
    {
        const auto result = evaluate_locked(state, object, request.bytes, query);
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, result.payload());
    }

private:
    struct Result {
        std::array<std::uint32_t, 14> words { 0U, 1U };
        std::size_t count { 3U };
        explicit Result(std::uint32_t error = 0U) { words[2] = error; }
        std::span<const std::uint32_t> payload() const
        { return std::span { words }.first(count); }
    };

    template <typename Query>
    static Result evaluate_locked(KernelSharedState& state, std::uint32_t object,
        std::span<const std::byte> bytes, const Query& query,
        std::optional<std::pair<std::uint32_t, std::uint32_t>> owner = std::nullopt)
    {
        using namespace mach_support;
        if (bytes.size() != 40U ||
            (read_little_word(bytes, 0U) & darwin::mig_wire::message_complex_bit) != 0U)
            return Result { darwin::mig::bad_arguments };
        if (!owner)
            owner = find_thread_owner(state, object);
        const auto flavor = read_little_word(bytes, 32U);
        const auto capacity = read_little_word(bytes, 36U);
        const auto count = ThreadInformation::word_count(flavor);
        if (!owner || count == 0U || capacity < count || !query)
            return Result { darwin::mach::invalid_argument };
        const auto statistics = query(owner->first, owner->second);
        if (!statistics)
            return Result { darwin::mach::invalid_argument };
        const ThreadInformation information { *statistics };
        const auto error = information.result(flavor);
        if (error != darwin::mach::success)
            return Result { error };
        Result result;
        result.words[3] = static_cast<std::uint32_t>(count);
        result.count = 4U + count;
        information.write(flavor, std::span { result.words }.subspan(4U, count));
        return result;
    }
};
} // namespace ilemu::thread_mig
