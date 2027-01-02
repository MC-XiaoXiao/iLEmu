// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>

namespace ilemu {
inline std::atomic_bool frame_work_active {};

struct FrameWorkCount {
    std::atomic_uint64_t value {};
    void operator+=(std::uint64_t n)
    {
        if (frame_work_active.load(std::memory_order_relaxed))
            value.fetch_add(n, std::memory_order_relaxed);
    }
    void operator++() { *this += 1; }
};

// Timings are inclusive. A worker command may itself capture or publish.
struct FrameWorkTimer {
    FrameWorkCount& elapsed;
    std::chrono::steady_clock::time_point start = frame_work_active.load(std::memory_order_relaxed)
        ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
    ~FrameWorkTimer()
    {
        if (start == std::chrono::steady_clock::time_point {})
            return;
        const auto duration = std::chrono::steady_clock::now() - start;
        elapsed.value.fetch_add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count()),
            std::memory_order_relaxed);
    }
};

enum class PublishSource {
    Flush, Set38e, Set399, Clear, Texture, Delete, Present, Global, Evict,
    Inverted, Format, Filter, Level, Target, Swizzle, Stale, Self,
    InversionMismatch, Cpu, NonProgramDestination, NonProgramSource, Mrt, Other, Count
};

struct FrameWorkCounters {
    std::array<FrameWorkCount, static_cast<unsigned>(PublishSource::Count)> publish_sources {};
    void published(PublishSource source) { ++publish_sources[static_cast<unsigned>(source)]; }
    FrameWorkCount touch_samples {}, touch_delay_us {}, sample_pool_hits {};
    FrameWorkCount worker_ns {}, draw_ns {}, capture_ns {}, publish_ns {};
    FrameWorkCount clear_imports {}, overwrite_exports {}, deferred {};
    FrameWorkCount commands {}, captures {}, publishes {}, reused {}, sampled_hits {};
    FrameWorkCount vertex_reuses {}, elements {}, client_indices {}, client_attributes {}, uniforms {};
    FrameWorkCount enabled {}, disabled {}, missed_periods {}, client_turns {}, panel_turns {};
    std::string consume()
    {
        std::string result;
        const auto field = [&](const char* name, auto& value) {
            result += name + std::to_string(value.value.exchange(0, std::memory_order_relaxed));
        };
        field(" touch-samples=", touch_samples);
        field(" touch-delay-us=", touch_delay_us);
        field(" sample-pool-hits=", sample_pool_hits);
        field(" worker-ns=", worker_ns);
        field(" renderer-draw-ns=", draw_ns);
        field(" capture-ns=", capture_ns);
        field(" publish-ns=", publish_ns);
        field(" clear-imports=", clear_imports);
        field(" overwrite-blits-elided=", overwrite_exports);
        field(" deferred-inputs=", deferred);
        field(" worker-commands=", commands);
        field(" captures=", captures);
        field(" publishes=", publishes);
        constexpr std::array names { "flush", "set38e", "set399", "clr", "tex", "del",
            "pres", "glob", "evict", "ds-inv", "ds-fmt", "ds-filt", "ds-lvl", "ds-tgt",
            "ds-swiz", "ds-cpu", "self", "inv-mm", "cpu", "np-dst", "np-src", "mrt", "other" };
        static_assert(names.size() == std::tuple_size_v<decltype(publish_sources)>);
        result += " pub-src=";
        bool first = true;
        for (std::size_t i = 0; i < names.size(); ++i) {
            const auto n = publish_sources[i].value.exchange(0, std::memory_order_relaxed);
            if (n) {
                if (!first)
                    result += ',';
                result += names[i];
                result += ':' + std::to_string(n);
                first = false;
            }
        }
        if (first)
            result += "none";
        field(" target-reuse=", reused);
        field(" sample-reuse=", sampled_hits);
        field(" vertex-reuse=", vertex_reuses);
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
