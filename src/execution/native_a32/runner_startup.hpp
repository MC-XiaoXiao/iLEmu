/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "runner_pool.hpp"

#include <chrono>
#include <sstream>
#include <string>

namespace ilemu::execution::native_a32 {

inline constexpr auto initial_runner_timeout = std::chrono::seconds(2);
inline constexpr unsigned max_initial_runner_workers = 3;

struct InitialRunnerInterrupted {
    StopReason reason;
};

struct InitialRunner {
    std::unique_ptr<RunnerSession> session;
    unsigned workers;
};

inline InitialRunner open_initial_runner(const std::filesystem::path& path,
    std::optional<std::uint32_t> primary_image, bool retry_image_collision,
    const RunnerStartupControl& startup, RunnerPool* pool = nullptr,
    const NativeMemoryLease* memory = nullptr)
{
    const bool retry = retry_image_collision && primary_image &&
        *primary_image != 0 && page_base(*primary_image) == *primary_image;
    unsigned workers = 0;
    for (;;) {
        startup.checkpoint();
        if (std::chrono::steady_clock::now() >= startup.deadline)
            throw std::runtime_error("native-a32 initial runner startup timed out");
        auto candidate = pool ? pool->take() : nullptr;
        if (!candidate) {
            if (RunnerReaper::at_capacity())
                return {};
            try {
                candidate = std::make_unique<RunnerSession>(path, nullptr, &startup,
                    pool ? pool->reaper : nullptr);
            } catch (const RunnerReaper::CapacityReached&) {
                return {}; // Another preparation or warmer took the last slot.
            }
        }
        ++workers;
        candidate->runner.set_startup_control(&startup);
        try {
            if (memory) {
                if (candidate->host_image_loads().empty())
                    candidate->load_private_layout();
                if (const auto conflict = memory->host_image_overlap(candidate->host_image_loads())) {
                    std::ostringstream message;
                    message << "native-a32 initial worker private image overlaps live guest VM at 0x"
                            << std::hex << *conflict;
                    throw InitialImageCollision(message.str());
                }
            }
            candidate->probe_image(primary_image, retry);
        } catch (const InitialImageCollision& error) {
            startup.checkpoint();
            if (workers == max_initial_runner_workers)
                throw std::runtime_error(std::string(error.what()) +
                    " after " + std::to_string(workers) + " worker starts");
            continue;
        }
        startup.checkpoint();
        candidate->runner.set_startup_control(nullptr);
        if (pool)
            candidate->pool = pool->weak_from_this();
        return { std::move(candidate), workers };
    }
}

} // namespace ilemu::execution::native_a32
