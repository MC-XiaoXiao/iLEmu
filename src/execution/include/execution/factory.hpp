/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/run.hpp"
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>

namespace ilemu::execution {
// Cache storage is a selected-backend property, independent of host architecture.
struct NativeCacheLayout {
    enum class Storage { None, Shared, Local };
    Storage storage = Storage::None;
    std::size_t minimum_bytes = 0;

    std::size_t mapping_count(std::size_t slots) const noexcept
    {
        return storage == Storage::None ? 0
            : storage == Storage::Shared ? 1 : slots;
    }
};
// Optional factory-wide cache, accounted once by the session. Pressure revokes
// retention without touching a backend's active execution or guest state.
class SharedCacheResource {
public:
    virtual ~SharedCacheResource() = default;
    virtual std::uint64_t retained_bytes() const noexcept = 0;
    virtual void set_pressure_limited(bool) = 0;
};
// Runtime slots request bounded backends; the host owns code allocation policy.
class ExecutorFactory {
public:
    // Optional backend state confined to the session's control thread.
    struct ControlScope {
        virtual ~ControlScope() = default;
        // No guest work is in flight. Release any speculative waits before
        // the control thread sleeps for the next host event or timer.
        virtual void on_idle() noexcept { }
        virtual void set_background_isolated(bool) noexcept { }
        virtual void set_prime_reserved(bool) noexcept { }
    };
    enum class ControlMode { Interactive, Headless, InteractiveUniprocessor };
    using EnterControl = std::unique_ptr<ControlScope> (*)(std::size_t channels, ControlMode mode);
    using Create = std::function<std::unique_ptr<Executor>(std::size_t)>;
    ExecutorFactory() = default;
    ExecutorFactory(Create create, NativeCacheLayout layout,
        std::shared_ptr<SharedCacheResource> shared_cache = {}, EnterControl enter = nullptr)
        : create_(std::move(create)), layout_(layout),
          shared_cache_(std::move(shared_cache)), enter_(enter) { }
    std::unique_ptr<ControlScope> enter_control(std::size_t channels, ControlMode mode) const
    {
        return enter_ ? enter_(channels, mode) : nullptr;
    }
    explicit operator bool() const noexcept { return bool(create_); }
    std::unique_ptr<Executor> operator()(std::size_t bytes) const
    {
        return create_(bytes);
    }
    NativeCacheLayout cache_layout() const noexcept { return layout_; }
    const std::shared_ptr<SharedCacheResource>& shared_cache() const noexcept
    { return shared_cache_; }

private:
    Create create_;
    NativeCacheLayout layout_;
    std::shared_ptr<SharedCacheResource> shared_cache_;
    EnterControl enter_ = nullptr;
};
}
