// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace ilemu {
// Timings are inclusive. A worker command may itself capture or publish.
struct FrameWorkTimer {
    std::atomic_uint64_t& elapsed;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~FrameWorkTimer()
    {
        const auto duration = std::chrono::steady_clock::now() - start;
        elapsed.fetch_add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count()),
            std::memory_order_relaxed);
    }
};

struct FrameWorkCounters {
    std::atomic_uint64_t touch_samples {}, touch_delay_us {}, sample_pool_hits {};
    std::atomic_uint64_t worker_ns {}, capture_ns {}, publish_ns {};
    std::atomic_uint64_t clear_imports {}, deferred {}, repeated {}, mutated {};
    std::atomic_uint64_t commands {}, captures {}, publishes {}, reused {}, sampled_hits {};
    std::atomic_uint64_t elements {}, client_indices {}, client_attributes {}, uniforms {};
    std::atomic_uint64_t enabled {}, disabled {}, missed_periods {}, client_turns {}, panel_turns {};
    std::string consume()
    {
        std::string result;
        const auto field = [&](const char* name, auto& value) {
            result += name + std::to_string(value.exchange(0, std::memory_order_relaxed));
        };
        field(" touch-samples=", touch_samples);
        field(" touch-delay-us=", touch_delay_us);
        field(" sample-pool-hits=", sample_pool_hits);
        field(" worker-ns=", worker_ns);
        field(" capture-ns=", capture_ns);
        field(" publish-ns=", publish_ns);
        field(" clear-imports=", clear_imports);
        field(" deferred-inputs=", deferred);
        field(" repeated-vertices=", repeated);
        field(" mutated-vertices=", mutated);
        field(" worker-commands=", commands);
        field(" captures=", captures);
        field(" publishes=", publishes);
        field(" target-reuse=", reused);
        field(" sample-reuse=", sampled_hits);
        field(" indexed=", elements);
        field(" client-indices=", client_indices);
        field(" client-attributes=", client_attributes);
        field(" inline-uniforms=", uniforms);
        field(" vsync-enable=", enabled);
        field(" vsync-disable=", disabled);
        field(" late-periods=", missed_periods);
        field(" client-hints=", client_turns);
        field(" panel-hints=", panel_turns);
        return result;
    }
};
inline FrameWorkCounters frame_work;
}
