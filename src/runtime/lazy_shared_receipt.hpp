// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace ilemu::runtime_detail {

// A memory observer can arrive before the GL continuation has consumed the
// worker result. Either may publish the seed, once, using the same result.
template <typename Status, typename Ticket>
struct LazySharedDrawReceipt {
    std::shared_ptr<Ticket> ticket;
    std::shared_ptr<std::atomic<std::uint32_t>> seed;
    std::uint64_t prior_sequence {};

    [[nodiscard]] Status settle()
    {
        const auto& completion = *ticket->completion;
        // A final rejection leaves the last committed image intact. A FIFO
        // retry that succeeded has its own CPU image and earns one seed.
        if (!completion.succeeded())
            return ticket->value == Status::Rejected ? Status::Rejected : Status::Failed;
        const auto status = ticket->value;
        if (status == Status::Drawn || status == Status::CpuDrawn)
            std::call_once(seed_published_, [&] { ++*seed; });
        return status;
    }

    [[nodiscard]] std::uint64_t sequence(Status status) const
    {
        return (status == Status::Drawn || status == Status::CpuDrawn) ? ticket->completion->sequence() : prior_sequence;
    }

private:
    std::once_flag seed_published_;
};

} // namespace ilemu::runtime_detail
