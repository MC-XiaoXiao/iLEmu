// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace ilemu {

class SurfacePublicationGate {
public:
    struct Key {
        std::uint64_t owner, surface, context;
        friend bool operator==(const Key&, const Key&) = default;
    };
    class Publication {
    public:
        Publication(const Publication&) = delete;
        Publication& operator=(const Publication&) = delete;
        [[nodiscard]] bool belongs_to(const SurfacePublicationGate* gate) const noexcept
        {
            return gate_ == gate;
        }

    private:
        friend class SurfacePublicationGate;
        explicit Publication(const SurfacePublicationGate* gate) : gate_(gate) {}
        const SurfacePublicationGate* gate_;
    };
    using Drain = std::function<bool(const Publication&)>;

    class CpuAccess {
    public:
        CpuAccess(CpuAccess&& other) noexcept : gate_(std::exchange(other.gate_, nullptr)) {}
        CpuAccess(const CpuAccess&) = delete;
        CpuAccess& operator=(const CpuAccess&) = delete;
        ~CpuAccess()
        {
            if (gate_)
                gate_->leave_cpu_access();
        }
        [[nodiscard]] explicit operator bool() const noexcept { return gate_ != nullptr; }
        [[nodiscard]] bool belongs_to(const SurfacePublicationGate* gate) const noexcept
        {
            return gate_ == gate;
        }

    private:
        friend class SurfacePublicationGate;
        explicit CpuAccess(SurfacePublicationGate* gate) : gate_(gate) {}
        SurfacePublicationGate* gate_;
    };

    class Draw {
    public:
        Draw(Draw&& other) noexcept
            : gate_(std::exchange(other.gate_, nullptr)), inherited_(other.inherited_) {}
        Draw(const Draw&) = delete;
        Draw& operator=(const Draw&) = delete;
        ~Draw()
        {
            if (gate_)
                gate_->abort_enqueue(inherited_);
        }

        [[nodiscard]] explicit operator bool() const noexcept { return gate_ != nullptr; }
        [[nodiscard]] bool inherits_pending() const noexcept { return inherited_; }
        // Preallocate the callback before enqueueing externally visible GPU
        // work. Abandon the reservation only if the submission failed.
        void accept(Drain drain, std::optional<Key> replacement = {})
        {
            std::exchange(gate_, nullptr)->accept_enqueue(std::move(drain), replacement);
        }

        // The FIFO now owns a readback of the inherited attachment. Keep
        // its original drain for the first CPU observer, but admit neither
        // a successor draw nor a texture lease on the retiring sequence.
        void seal_for_readback()
        {
            auto* gate = std::exchange(gate_, nullptr);
            {
                const std::lock_guard lock(gate->mutex_);
                gate->state_ = inherited_ ? State::Readback : State::Failed;
            }
            gate->changed_.notify_all();
        }

    private:
        friend class SurfacePublicationGate;
        explicit Draw(SurfacePublicationGate* gate, bool inherited = false)
            : gate_(gate), inherited_(inherited) {}
        SurfacePublicationGate* gate_;
        bool inherited_;
    };

    // Complete any guest-memory work before reserving a draw. Once reserved,
    // the owner can enqueue only host work that needs no observer-held locks.
    // The baseline validator may read the generation atomically; it cannot
    // acquire a page or VM lock while this gate is locked.
    template <typename ValidateBaseline>
    [[nodiscard]] Draw try_begin_draw(Key key, ValidateBaseline&& valid_baseline)
    {
        const std::lock_guard lock(mutex_);
        const bool inherited = state_ == State::Pending;
        if (active_cpu_ || swap_reserved_ || (state_ != State::Clean && !inherited) ||
            (inherited ? key != key_ : !valid_baseline())) {
            return Draw(nullptr);
        }
        state_ = State::Enqueuing;
        key_ = key;
        return Draw(this, inherited);
    }

    // A GPU sampler can retain an immutable attachment without consuming
    // the CPU callback. The caller also validates its exact FIFO sequence.
    [[nodiscard]] bool pending_for(Key key)
    {
        const std::lock_guard lock(mutex_);
        return !swap_reserved_ && state_ == State::Pending && key_ == key;
    }

    // A swap spans producer completion, CPU publication and the Mach
    // signal. CPU observers can still claim the original drain throughout.
    [[nodiscard]] bool reserve_swap(Key key)
    {
        const std::lock_guard lock(mutex_);
        if (swap_reserved_ || key != key_ ||
            (state_ != State::Pending && state_ != State::Draining && state_ != State::Clean))
            return false;
        swap_reserved_.store(true, std::memory_order_release);
        return true;
    }

    [[nodiscard]] Draw try_begin_swap_readback(Key key)
    {
        const std::lock_guard lock(mutex_);
        if (!swap_reserved_ || state_ != State::Pending || key != key_)
            return Draw(nullptr);
        state_ = State::Enqueuing;
        return Draw(this, true);
    }

    [[nodiscard]] bool swap_blocks_writer()
    {
        if (!swap_reserved_.load(std::memory_order_acquire))
            return false;
        const std::lock_guard lock(mutex_);
        if (swap_reserved_)
            swap_contended_ = true;
        return swap_contended_;
    }

    [[nodiscard]] bool release_swap()
    {
        const std::lock_guard lock(mutex_);
        swap_reserved_.store(false, std::memory_order_release);
        return std::exchange(swap_contended_, false);
    }

    [[nodiscard]] bool failed()
    {
        const std::lock_guard lock(mutex_);
        return state_ == State::Failed;
    }

    [[nodiscard]] bool draining()
    {
        const std::lock_guard lock(mutex_);
        return state_ == State::Draining;
    }

    // A CPU observer must hold no physical page locks. It holds its access pin
    // through the actual bytes/seed/backing operation. One observer drains
    // the latest accepted publication while the others wait for the result.
    [[nodiscard]] CpuAccess cpu_access()
    {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return state_ != State::Enqueuing && state_ != State::Draining; });
        if (state_ == State::Failed)
            return CpuAccess(nullptr);
        if (state_ == State::Clean) {
            ++active_cpu_;
            return CpuAccess(this);
        }

        auto drain = std::move(pending_);
        state_ = State::Draining;
        lock.unlock();
        bool published = false;
        try {
            published = drain(Publication(this));
        } catch (...) {
            // The caller must treat a failed access as a publication failure.
        }
        lock.lock();
        state_ = published ? State::Clean : State::Failed;
        if (published)
            ++active_cpu_;
        lock.unlock();
        changed_.notify_all();
        return CpuAccess(published ? this : nullptr);
    }

private:
    enum class State { Clean, Enqueuing, Pending, Readback, Draining, Failed };

    void accept_enqueue(Drain drain, std::optional<Key> replacement)
    {
        Drain retired;
        {
            const std::lock_guard lock(mutex_);
            // A full overwrite may transfer ownership while the previous
            // key is reserved. Aborted submissions keep the old key and drain.
            if (replacement)
                key_ = *replacement;
            retired = std::move(pending_);
            if (drain) {
                pending_ = std::move(drain);
                state_ = State::Pending;
            } else {
                state_ = State::Failed;
            }
        }
        changed_.notify_all();
    }

    void abort_enqueue(bool inherited)
    {
        {
            const std::lock_guard lock(mutex_);
            state_ = inherited ? State::Pending : State::Clean;
        }
        changed_.notify_all();
    }

    void leave_cpu_access()
    {
        const std::lock_guard lock(mutex_);
        --active_cpu_;
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    State state_ { State::Clean };
    std::atomic<bool> swap_reserved_ {};
    bool swap_contended_ {};
    std::size_t active_cpu_ {};
    Key key_ {};
    Drain pending_;
};

class SurfaceCpuAccessSet {
public:
    [[nodiscard]] bool acquire(SurfacePublicationGate* gate)
    {
        if (!gate || (first_ && first_->belongs_to(gate)))
            return true;
        for (const auto& pin : additional_) {
            if (pin.belongs_to(gate))
                return true;
        }
        auto pin = gate->cpu_access();
        if (!pin)
            return false;
        if (first_)
            additional_.push_back(std::move(pin));
        else
            first_.emplace(std::move(pin));
        return true;
    }

private:
    std::optional<SurfacePublicationGate::CpuAccess> first_;
    std::vector<SurfacePublicationGate::CpuAccess> additional_;
};

} // namespace ilemu
