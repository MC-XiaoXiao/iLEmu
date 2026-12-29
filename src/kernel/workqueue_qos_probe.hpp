// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/mach_message_qos.hpp"
#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace ilemu {

// Probe eligible buckets together while retaining their registration order.
// This state lasts for one workqueue request; delivery still uses one bucket.
class WorkqueueQosProbe {
public:
    WorkqueueQosProbe(std::vector<std::uint32_t>& buckets,
        boost::container::small_vector<std::size_t, 16>& indices)
        : candidates(indices), buckets_(buckets)
    {
        buckets_.clear();
        candidates.clear();
    }
    // Request-local snapshots are only used for the zero-capacity QoS
    // decision. Actual delivery always checks the live queue under mach_mutex.
    struct ReadyPort {
        std::size_t index;
        std::uint32_t name;
        MachMessageQos qos;
    };
    boost::container::small_vector<ReadyPort, 4> ports;
    // Request-local indices only. Zero-capacity probes never erase knotes.
    bool indexed = false;
    bool mach_sources_empty = false;
    boost::container::small_vector<std::size_t, 16>& candidates;
    void add_bucket(std::uint32_t bucket) { buckets_.push_back(bucket); }
    [[nodiscard]] bool empty() const { return buckets_.empty(); }

    [[nodiscard]] std::optional<std::size_t> candidate_rank(std::uint32_t qos) const
    {
        const auto bucket = darwin::kqueue::workqueue_qos_bucket(qos);
        const auto found = std::find(buckets_.begin(), buckets_.end(), bucket);
        if (found == buckets_.end())
            return std::nullopt;
        const auto rank = static_cast<std::size_t>(found - buckets_.begin());
        if (ready_rank_ && rank == *ready_rank_)
            return std::nullopt;
        return rank;
    }

    // The first eligible bucket is final; other ready buckets remain provisional.
    bool record_ready(std::size_t rank)
    {
        if (ready_rank_)
            another_ready_ = true;
        if (!ready_rank_ || rank < *ready_rank_)
            ready_rank_ = rank;
        return rank == 0U;
    }

    [[nodiscard]] std::optional<std::uint32_t> selected_bucket() const
    {
        return ready_rank_ ? std::optional { buckets_[*ready_rank_] } : std::nullopt;
    }

    bool needs_redrive() const noexcept
    {
        return another_ready_ || (ready_rank_ == 0 && buckets_.size() > 1);
    }

private:
    bool another_ready_ { };
    std::vector<std::uint32_t>& buckets_;
    std::optional<std::size_t> ready_rank_;
};

} // namespace ilemu
