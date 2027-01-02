// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <memory>
#include <vector>

namespace ilemu {
// Unlike the reusable texture cache, this is a retirement list. Every
// allocation read since the last fence must remain owned until submission.
template<class Sample>
class EglPendingSamples {
public:
    void retain(const std::shared_ptr<Sample>& sample)
    {
        if (std::ranges::find(samples_, sample) == samples_.end())
            samples_.push_back(sample);
    }

    [[nodiscard]] bool empty() const { return samples_.empty(); }

    template<class Fence>
    void retire(const std::shared_ptr<Fence>& completion)
    {
        if (!completion)
            return;
        for (const auto& sample : samples_)
            sample->sampled_until(completion);
        samples_.clear();
    }

private:
    std::vector<std::shared_ptr<Sample>> samples_;
};
} // namespace ilemu
