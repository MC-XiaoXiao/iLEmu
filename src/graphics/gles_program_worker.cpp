// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/android_thread_affinity.hpp"
#include "graphics/frame_work_counters.hpp"
#include "gles_camera_scanout.hpp"
#include "graphics/program_target_cache.hpp"
#include "graphics/gles_prepared_textures.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#if defined(__ANDROID__)
#include <pthread.h>
#endif
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#include <immintrin.h>
#endif

namespace ilemu {
struct GlesWorkResult::Credits {
    // Failed capacity probes arm the next release under this same mutex.
    // Command completion always signals independently of payload credits.
    std::mutex mutex;
    std::size_t count { }, bytes { }, results { }, result_bytes { };
    std::size_t preparations { }, preparation_bytes { };
    bool command_capacity_blocked {}, result_capacity_blocked { }, preparation_capacity_blocked { };
};

namespace {
    using Credits = GlesWorkResult::Credits;
    constexpr std::size_t command_limit = 64;
    constexpr std::size_t payload_limit = 64U * 1024U * 1024U;

    std::atomic_uint64_t completion_generation { 1 };
    thread_local std::uint64_t executing_work_sequence { };
    thread_local std::weak_ptr<const GlesRenderer> submitted_compositor;
    std::mutex wake_mutex;
    std::condition_variable host_activity;
    std::atomic_size_t host_activity_waiters { };
    std::function<void()> completion_wake;
    void notify_completion(bool force = true)
    {
        // In the SC order either the waiter observes our generation, or we
        // see its registration and serialize with its unlock-and-wait.
        ++completion_generation;
        if (!force && !host_activity_waiters.load())
            return;
        std::lock_guard lock { wake_mutex };
        if (host_activity_waiters)
            host_activity.notify_all();
        // Only host wake primitives are allowed here, never kernel callbacks.
        if (completion_wake)
            completion_wake();
    }

    struct PayloadCredit {
        std::shared_ptr<Credits> credits;
        std::size_t bytes;
        bool armed { };

        ~PayloadCredit()
        {
            if (!armed)
                return;
            {
                std::lock_guard lock { credits->mutex };
                --credits->preparations;
                credits->preparation_bytes -= bytes;
                if (!std::exchange(credits->preparation_capacity_blocked, false))
                    return;
            }
            notify_completion();
        }
    };

    constexpr std::size_t owner_limit = GlesRendererOwner::maximum_namespaces;
    struct RendererOwnerRecord {
        std::shared_ptr<GlesRenderer> renderer;
        std::uint64_t owner { }, through { };
        std::optional<HostSurfaceKey> target;
        bool retiring { }, failed { };
    };

    struct Backend {
        std::atomic_bool retiring { false };
        std::atomic_uint64_t last_failure {};
        std::unique_ptr<GlesProgramRenderer> renderer;
        std::shared_ptr<const CameraScanout> camera;
        GlesRenderTargetKey camera_target { };
        ProgramSampleCache samples;
        struct Resident {
            std::shared_ptr<GlesProgramTarget> shared_target;
            bool inverted_vertical { }, failed { };
        };
        std::map<GlesRenderTargetKey, Resident> resident_targets;
    };

    struct CommandScheduling {
        std::shared_ptr<const void> domain;
        std::uint32_t priority { 1U };
    };

    // Shared surface operations are ordering barriers. Independent compiler
    // jobs can use GPU priority between barriers while each backend retains
    // submission order. No kernel, guest memory or SurfaceStore lock crosses
    // into the worker.
    class ProgramExecutor final : public HostCompletionSource,
                                  public std::enable_shared_from_this<ProgramExecutor> {
    public:
        using Scheduling = CommandScheduling;
        explicit ProgramExecutor(bool spin)
            : credits_ { std::make_shared<Credits>() }
            , spin_ { spin && std::thread::hardware_concurrency() >= 4 }
            , thread_ { [this] { run(); } }
        {
        }
        ~ProgramExecutor()
        {
            {
                std::lock_guard lock { credits_->mutex };
                stopping_ = true;
                signal_activity_locked();
            }
            available_.notify_all();
            thread_.join();
        }

        // Called on the render worker. The first Guest backend takes ownership
        // of the context prepared before this queue starts serving frames.
        std::unique_ptr<GlesProgramRenderer> create_program_renderer(
            std::string* error)
        {
            if (startup_renderer_)
                return std::move(startup_renderer_);
            return create_gles_program_renderer(error);
        }

        bool capacity(std::size_t bytes, std::size_t command_bytes = 0)
        {
            std::lock_guard lock { credits_->mutex };
            return capacity_locked(bytes, command_bytes);
        }
        bool preparation_capacity(std::size_t bytes)
        {
            std::lock_guard lock { credits_->mutex };
            return preparation_capacity_locked(bytes);
        }
        std::shared_ptr<PayloadCredit> reserve_preparation(std::size_t bytes)
        {
            if (bytes > payload_limit)
                throw std::length_error { "GLES preparation exceeds 64 MiB" };
            auto credit = std::make_shared<PayloadCredit>(credits_, bytes);
            std::lock_guard lock { credits_->mutex };
            if (!preparation_capacity_locked(bytes))
                return { };
            ++credits_->preparations;
            credits_->preparation_bytes += bytes;
            credit->armed = true;
            return credit;
        }
        std::shared_ptr<GlesWorkResult> submit_host(std::size_t bytes,
            std::function<bool(DisplayFrame&)> execute,
            std::size_t command_bytes = 0,
            std::shared_ptr<HostSurface> write_target = { },
            Scheduling scheduling = { },
            std::shared_ptr<const GlesWorkCompletion> predecessor = { },
            bool* defer_wake = nullptr, Backend* error_owner = nullptr)
        {
            if (bytes > payload_limit || command_bytes > payload_limit)
                throw std::length_error { "GLES result exceeds 64 MiB" };
            auto result = std::make_shared<GlesWorkResult>();
            Command command { 0, command_bytes,
                { result, bytes, write_target, predecessor, std::move(execute), error_owner },
                std::move(scheduling) };
            std::unique_lock lock { credits_->mutex };
            if (!capacity_locked(bytes, command_bytes))
                return { };
            if (next_sequence_ == 0)
                throw std::overflow_error { "GLES sequence space exhausted" };
            const auto sequence = next_sequence_;
            result->assign_sequence(sequence, weak_from_this());
            std::shared_ptr<const GlesWorkCompletion> previous;
            if (write_target &&
                !write_target->begin_write(
                    result->completion(), previous, predecessor))
                return { };
            command.sequence = sequence;
            try {
                commands_.push_back(std::move(command));
            } catch (...) {
                if (write_target)
                    write_target->abandon_write(
                        result->completion(), std::move(previous));
                throw;
            }
            ++next_sequence_;
            ++credits_->count;
            credits_->bytes += command_bytes;
            ++credits_->results;
            credits_->result_bytes += bytes;
            result->arm_credit(credits_, bytes);
            if (spin_) {
                const auto now = std::chrono::steady_clock::now();
                burst_ = commands_.size() > 1 || (last_arrival_ &&
                    now - *last_arrival_ <= std::chrono::microseconds { 500 });
                last_arrival_ = now;
            }
            signal_activity_locked();
            // The command stays visible in the FIFO. Another producer, a
            // spurious wake or shutdown can still let the worker win.
            if (defer_wake && waiting_ && !assisting_ && !maintenance_ &&
                credits_->count == 1) {
                *defer_wake = true;
                return result;
            }
            wake_worker_locked(lock);
            return result;
        }

        bool compositor_covers_flush(const GlesRenderer& renderer)
        {
            std::unique_lock lock { credits_->mutex, std::try_to_lock };
            return lock && waiting_ && !assisting_ && !maintenance_ && !stopping_ &&
                   owners_retiring_ == 0 && credits_->count == 0 &&
                   last_compositor_.lock().get() == &renderer;
        }

        void wake_worker()
        {
            std::unique_lock lock { credits_->mutex };
            wake_worker_locked(lock);
        }

        bool assist_copy(std::uint64_t sequence,
            const std::function<bool()>& prepare)
        {
            Command command;
            {
                std::lock_guard lock { credits_->mutex };
                if (!waiting_ || assisting_ || stopping_ || maintenance_ ||
                    credits_->count != 1 || commands_.empty() ||
                    commands_.front().sequence != sequence)
                    return false;
                assisting_ = true;
            }
            // Keep the command at the front until preparation succeeds.
            // The worker cannot claim it, and no driver call holds the queue
            // mutex. Later admissions keep their ordinary sequence numbers.
            bool ready = false;
            try {
                ready = prepare();
            } catch (...) {
                // A failed probe leaves the full job for the worker.
            }
            {
                std::unique_lock lock { credits_->mutex };
                if (!ready) {
                    assisting_ = false;
                    wake_worker_locked(lock);
                    return false;
                }
                command = std::move(commands_.front());
                commands_.pop_front();
                active_command_ = &command;
            }
            execute_command(command, true);
            return true;
        }

        bool watch(std::uint64_t sequence, const std::shared_ptr<HostCompletionWake>& wake) override
        {
            std::lock_guard lock { credits_->mutex };
            // Commands from different domains may execute out of FIFO order.
            // Look up the actual live command, never a high-water mark.
            auto* command = active_command_;
            if (!command || command->sequence != sequence) {
                const auto found = std::find_if(commands_.begin(), commands_.end(),
                    [sequence](const auto& queued) { return queued.sequence == sequence; });
                if (found == commands_.end())
                    return false;
                command = &*found;
            }
            auto& wakes = command->wakes;
            wakes.erase(std::remove_if(wakes.begin(), wakes.end(),
                            [](const auto& entry) { return entry.expired(); }),
                wakes.end());
            wakes.emplace_back(wake);
            return true;
        }

        bool owner_capacity()
        {
            std::lock_guard lock { credits_->mutex };
            return !stopping_ && owners_used_ < owner_limit;
        }
        bool owner_retirement_pending()
        {
            std::lock_guard lock { credits_->mutex };
            return !stopping_ && owners_retiring_ != 0;
        }
        bool retain_owner(const std::shared_ptr<RendererOwnerRecord>& owner)
        {
            std::lock_guard lock { credits_->mutex };
            if (stopping_ || owners_used_ >= owner_limit)
                return false;
            const auto slot = std::ranges::find(owners_, nullptr);
            *slot = owner;
            ++owners_used_;
            return true;
        }
        void request_owner_retirement(
            std::shared_ptr<RendererOwnerRecord> owner)
        {
            std::unique_lock lock { credits_->mutex };
            // completed_sequence_ is a continuous host
            // execution prefix. Native release separately waits its actual
            // GPU submission fence; host execution is not GPU completion.
            owner->through = next_sequence_ - 1U;
            owner->retiring = true;
            ++owners_retiring_;
            owner.reset();
            maintenance_ = true;
            signal_activity_locked();
            wake_worker_locked(lock);
        }

        // Only called on the render thread. Retention guarantees that even
        // allocation failure while publishing retirement cannot move an EGL
        // destructor to the core thread; final shutdown retires the remainder.
        void retain(const std::shared_ptr<Backend>& backend)
        {
            backends_.push_back(backend);
        }
        void request_retirement(std::shared_ptr<Backend> backend)
        {
            std::unique_lock lock { credits_->mutex };
            backend->retiring.store(true, std::memory_order_release);
            // Drop the publisher's final reference before making the
            // maintenance predicate visible. Otherwise a wake could see
            // use_count==2 and miss the final drop with an empty FIFO.
            backend.reset();
            maintenance_ = true;
            signal_activity_locked();
            wake_worker_locked(lock);
        }

    private:
        bool capacity_locked(std::size_t bytes, std::size_t command_bytes)
        {
            if (stopping_)
                return false;
            if (credits_->count < command_limit && credits_->results < command_limit &&
                bytes <= payload_limit - credits_->result_bytes &&
                command_bytes <= payload_limit - credits_->bytes)
                return true;
            if (credits_->count >= command_limit || command_bytes > payload_limit - credits_->bytes)
                credits_->command_capacity_blocked = true;
            if (credits_->results >= command_limit || bytes > payload_limit - credits_->result_bytes)
                credits_->result_capacity_blocked = true;
            return false;
        }
        bool preparation_capacity_locked(std::size_t bytes)
        {
            if (stopping_)
                return false;
            if (credits_->preparations < command_limit &&
                bytes <= payload_limit - credits_->preparation_bytes)
                return true;
            credits_->preparation_capacity_blocked = true;
            return false;
        }
        void signal_activity_locked()
        {
            // All writers hold the queue mutex, so no atomic RMW is needed.
            if (spin_)
                activity_counter_.store(activity_counter_.load(std::memory_order_relaxed) + 1,
                    std::memory_order_release);
        }
        void spin_for_activity(std::uint64_t observed) const
        {
            const auto changed = [&] {
                return activity_counter_.load(std::memory_order_acquire) != observed;
            };
            if (changed())
                return;
            // On Android the render worker shares fast cores with the
            // native guest helpers. Bridge adjacent draws, then park so
            // the producer can finish preparing the next batch.
#if defined(__ANDROID__)
            constexpr auto window = std::chrono::microseconds { 35 };
#else
            constexpr auto window = std::chrono::microseconds { 120 };
#endif
            const auto deadline = std::chrono::steady_clock::now() + window;
#if defined(__ANDROID__)
            constexpr unsigned stride = 2048;
#elif defined(__aarch64__)
            constexpr unsigned stride = 512;
#else
            constexpr unsigned stride = 64;
#endif
            do {
                for (unsigned i = 0; i < stride; ++i) {
#if defined(__aarch64__)
                    asm volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
                    _mm_pause();
#else
                    std::this_thread::yield();
#endif
                    if (changed())
                        return;
                }
            } while (std::chrono::steady_clock::now() < deadline);
        }
        void wake_worker_locked(std::unique_lock<std::mutex>& lock)
        {
            if (!waiting_ || assisting_ || wake_sent_ ||
                (!stopping_ && !maintenance_ && commands_.empty()))
                return;
            wake_sent_ = true;
            lock.unlock();
            available_.notify_one();
        }

        // Store the work envelope inline. Wrapping the callback in another
        // std::function allocated a second closure for every surface draw.
        struct Work {
            std::shared_ptr<GlesWorkResult> result;
            std::size_t result_bytes { };
            std::shared_ptr<HostSurface> write_target;
            std::shared_ptr<const GlesWorkCompletion> predecessor;
            std::function<bool(DisplayFrame&)> execute;
            Backend* error_owner {}; // Retained by the draw/clear closure.

            void run()
            {
                bool success = false;
                try {
                    success = (!predecessor || predecessor->succeeded()) &&
                              execute(result->frame);
                } catch (...) {
                }
                if (result->frame.pixels.size() >
                    result_bytes / sizeof(std::uint32_t)) {
                    std::vector<std::uint32_t>().swap(result->frame.pixels);
                    success = false;
                }
                // Publish the hint before Ready. A concurrent early query may
                // find the head pending, but cannot consume the hint until
                // reap() advances past this sequence.
                if (!success && error_owner)
                    error_owner->last_failure.store(result->sequence(), std::memory_order_release);
                result->publish(success);
            }
        };

        struct Command {
            std::uint64_t sequence;
            std::size_t bytes;
            Work work;
            Scheduling scheduling;
            std::vector<std::weak_ptr<HostCompletionWake>> wakes { };
        };
        void run()
        {
#if defined(__ANDROID__)
            pthread_setname_np(pthread_self(), "ilemu-gles");
            ilemu::prefer_android_fast_cores();
#endif
            // Driver/display initialization can take several display periods.
            // Do it with the first host graphics work, before a Guest shader
            // call has to wait for it. Reuse the same factory and worker.
            startup_renderer_ = create_gles_program_renderer(nullptr);
            for (;;) {
                Command command;
                std::optional<std::uint64_t> activity;
                {
                    std::unique_lock lock { credits_->mutex };
                    while (assisting_ || (!stopping_ && !maintenance_ && commands_.empty())) {
                        waiting_ = true;
                        available_.wait(lock);
                        // A wake during assistance may have to sleep again.
                        // Rearm on every return, including spurious wakes.
                        wake_sent_ = false;
                        waiting_ = false;
                    }
                    maintenance_ = false;
                    if (commands_.empty()) {
                        const auto stop = stopping_;
                        lock.unlock();
                        retire_ready_backends();
                        retire_ready_owners();
                        if (stop)
                            break;
                        continue;
                    }
                    auto selected = commands_.begin();
                    if (selected->scheduling.domain) {
                        for (auto candidate = std::next(selected);
                             candidate != commands_.end() && candidate->scheduling.domain;
                             ++candidate) {
                            if (candidate->scheduling.priority >= selected->scheduling.priority)
                                continue;
                            // A later job cannot pass its own backend's
                            // earlier command, even after a priority change.
                            if (std::none_of(commands_.begin(), candidate,
                                    [&](const auto& earlier) {
                                        return earlier.scheduling.domain == candidate->scheduling.domain;
                                    }))
                                selected = candidate;
                        }
                    }
                    command = std::move(*selected);
                    commands_.erase(selected);
                    active_command_ = &command;
                    if (burst_ && commands_.empty() && !stopping_)
                        activity = activity_counter_.load(std::memory_order_relaxed);
                }
                const bool retiring = execute_command(command, false);
                // A later retirement sets maintenance_ and wakes the worker.
                // Do not acquire the queue lock again on every ordinary draw.
                retire_ready_backends();
                if (retiring)
                    retire_ready_owners();
                // Bridge short gaps only after a burst. The next
                // locked queue check closes the race between timeout and park.
                if (activity)
                    spin_for_activity(*activity);
            }
            backends_.clear();
            owners_.fill(nullptr);
            startup_renderer_.reset();
        }

        bool execute_command(Command& command, bool assisted)
        {
            bool retiring, command_blocked, result_blocked;
            // No queue lock spans driver work or owned payload destruction.
            executing_work_sequence = command.sequence;
            ++frame_work.commands;
            {
                FrameWorkTimer timer { frame_work.worker_ns };
                command.work.run();
            }
            executing_work_sequence = 0;
            command.work = { };
            command.scheduling.domain.reset();
            {
                std::unique_lock lock { credits_->mutex };
                // Replace the record even for unrelated commands. Only the
                // last executed job can vouch for an empty Guest stream.
                last_compositor_ = std::move(submitted_compositor);
                active_command_ = nullptr;
                // Admission appends monotonically. Priority selection only
                // erases an entry, so the oldest gap stays at the front.
                completed_sequence_ = commands_.empty() ? next_sequence_ - 1U
                                                        : commands_.front().sequence - 1U;
                retiring = owners_retiring_ != 0;
                command_blocked = std::exchange(credits_->command_capacity_blocked, false);
                result_blocked = credits_->result_capacity_blocked;
                --credits_->count;
                credits_->bytes -= command.bytes;
                if (assisted) {
                    assisting_ = false;
                    wake_worker_locked(lock);
                }
            }
            for (const auto& weak : command.wakes)
                if (const auto wake = weak.lock())
                    wake->notify();
            notify_completion(command_blocked || result_blocked || !command.wakes.empty());
            return retiring;
        }

        void retire_ready_backends()
        {
            // Only the worker touches this list. Queued/running jobs retain
            // Backend too, so a retired publisher cannot destroy EGL state
            // until every accepted user has really released its ownership.
            std::erase_if(backends_, [](const auto& backend) {
                return backend->retiring.load(std::memory_order_acquire) &&
                       backend.use_count() == 1;
            });
        }

        void retire_ready_owners()
        {
            // Slots stay reserved across the driver call, including failure.
            // No registration/queue lock spans native release or a GPU wait.
            for (std::size_t i = 0; i < owners_.size(); ++i) {
                std::shared_ptr<RendererOwnerRecord> owner;
                {
                    std::lock_guard lock { credits_->mutex };
                    if (owners_retiring_ == 0)
                        return;
                    const auto& entry = owners_[i];
                    if (!entry || !entry->retiring || entry->failed ||
                        completed_sequence_ < entry->through)
                        continue;
                    owner = entry;
                }
                bool released = false;
                try {
                    released =
                        owner->target
                            ? owner->renderer->release(
                                  std::span { &*owner->target, 1U })
                            : owner->renderer->release_owner(owner->owner);
                } catch (...) {
                }
                {
                    std::lock_guard lock { credits_->mutex };
                    if (released) {
                        owners_[i].reset();
                        --owners_used_;
                    } else {
                        // Quarantine failed native namespaces until renderer
                        // shutdown. Their budget cannot fund unbounded retries.
                        owner->failed = true;
                    }
                    --owners_retiring_;
                }
                notify_completion();
            }
        }

        std::unique_ptr<GlesProgramRenderer> startup_renderer_;
        std::array<std::shared_ptr<RendererOwnerRecord>, owner_limit> owners_;
        std::size_t owners_used_ { }, owners_retiring_ { };
        std::shared_ptr<Credits> credits_;
        std::condition_variable available_;
        std::deque<Command> commands_;
        Command* active_command_ { };
        std::weak_ptr<const GlesRenderer> last_compositor_;
        std::uint64_t next_sequence_ { 1 }, completed_sequence_ { };
        bool stopping_ { }, maintenance_ { };
        bool waiting_ { }, assisting_ { }, wake_sent_ { };
        const bool spin_;
        bool burst_ { };
        std::optional<std::chrono::steady_clock::time_point> last_arrival_;
        std::atomic_uint64_t activity_counter_ { 0 };
        std::vector<std::shared_ptr<Backend>> backends_;
        std::thread thread_;
    };

    std::mutex executor_mutex;
    struct PendingCopy {
        std::shared_ptr<ProgramExecutor> executor;
        std::uint64_t sequence {};
        std::function<bool()> can_assist;
    };
    thread_local bool assist_enabled {};
    thread_local PendingCopy pending_copy;
    std::shared_ptr<ProgramExecutor> executor_instance;
    bool worker_spin_enabled { };
    std::shared_ptr<ProgramExecutor> shared_executor()
    {
        std::lock_guard lock { executor_mutex };
        if (!executor_instance)
            executor_instance = std::make_shared<ProgramExecutor>(worker_spin_enabled);
        return executor_instance;
    }

    template <typename Value, typename Execute>
    std::shared_ptr<GlesValueResult<Value>> submit_value(
        const std::shared_ptr<ProgramExecutor>& executor, std::size_t bytes,
        Execute execute, ProgramExecutor::Scheduling scheduling = { })
    {
        auto result = std::make_shared<GlesValueResult<Value>>();
        result->completion = executor->submit_host(
            bytes, [result, execute = std::move(execute)](
                       DisplayFrame&) { return execute(result->value); },
            0U, { }, std::move(scheduling));
        return result->completion ? result : nullptr;
    }

    bool bounded_link_result(const GlesProgramRenderer::LinkResult& result)
    {
        std::size_t bytes = sizeof(result);
        const auto add = [&](std::size_t size) {
            if (size > payload_limit - bytes)
                return false;
            bytes += size;
            return true;
        };
        for (const auto& block : result.uniform_blocks)
            if (!add(sizeof(block)) || !add(block.name.size()) ||
                !add(block.indices.size() * sizeof(std::uint32_t)))
                return false;
        for (const auto& entry : result.fragment_locations)
            if (!add(sizeof(entry) + 4 * sizeof(void*)) ||
                !add(entry.first.size()))
                return false;
        if (!add(result.log.size()))
            return false;
        for (const auto& [name, location] : result.attributes) {
            static_cast<void>(location);
            if (!add(sizeof(name) + sizeof(location) + 4 * sizeof(void*)) ||
                !add(name.size()))
                return false;
        }
        for (const auto* variables :
            { &result.active_attributes, &result.active_uniforms })
            for (const auto& variable : *variables)
                if (!add(sizeof(variable)) || !add(variable.name.size()))
                    return false;
        return true;
    }

    struct DrawPacket {
        std::shared_ptr<PayloadCredit> credit;
        DisplayFrame frame;
        std::shared_ptr<HostSurface> frame_input;
        std::shared_ptr<HostSurfacePresentationLease> frame_lease;
        GlesRenderTargetKey target;
        GlesProgramDraw draw;
        std::shared_ptr<const CameraScanout> camera;
        GlesProgramState::Program program;
        GlesRasterState raster;
        GlesPreparedTextures textures;
        SurfaceCpuReadback target_capture;
        std::shared_ptr<GlesProgramTarget> shared_target;
        GlesRenderer::ProgramTargetLoad load { GlesRenderer::ProgramTargetLoad::Preserve };
        std::uint32_t mode;
    };

    // Logical payload bytes, including container entries. Check before any
    // snapshot allocation. One producer preparation packet can coexist with
    // the bounded queued/running set; neither can grow without a fixed limit.
    std::size_t payload_bytes(const DisplayFrame& frame,
        const GlesProgramDraw& draw, const GlesRasterState& raster,
        bool read_target)
    {
        std::size_t bytes = sizeof(DrawPacket);
        const auto add = [&](std::size_t size, std::size_t count = 1) {
            if (count > (payload_limit - bytes) / size)
                throw std::length_error { "GLES draw snapshot exceeds 64 MiB" };
            bytes += size * count;
        };
        if (read_target) {
            // Retained output plus the worker's temporary readback frame. An
            // accelerated input frame can carry dimensions with no CPU pixels.
            const auto pixels =
                static_cast<std::uint64_t>(frame.width) * frame.height;
            if (pixels > payload_limit / (2U * sizeof(std::uint32_t)))
                throw std::length_error {
                    "GLES target readback exceeds 64 MiB"
                };
            add(sizeof(std::uint32_t), std::max(frame.pixels.size(),
                                           static_cast<std::size_t>(pixels)));
            add(sizeof(std::uint32_t), static_cast<std::size_t>(pixels));
        } else {
            add(sizeof(std::uint32_t), frame.pixels.size());
        }
        for (const auto& output : draw.color_outputs) {
            add(sizeof(output) + sizeof(DisplayFrame));
            add(sizeof(std::uint32_t),
                static_cast<std::size_t>(frame.width) * frame.height);
        }
        add(sizeof(std::uint16_t), draw.indices.size());
        add(sizeof(std::uint32_t), draw.indices_u32.size());
        for (const auto& attribute : draw.attributes) {
            add(sizeof(attribute));
            const auto size = attribute.buffer.empty() ? attribute.byte_count : attribute.buffer.size();
            add(1, size);
            add(1, (4U - (size & 3U)) & 3U);
        }
        for (const auto& buffer : draw.uniform_buffers) {
            add(sizeof(buffer));
            add(1, buffer.data.size());
            add(1, buffer.block.size());
        }
        for (const auto& [location, uniform] : draw.state->uniforms) {
            static_cast<void>(location);
            add(sizeof(uniform) + 4 * sizeof(void*));
            add(1, uniform.name.size());
            add(sizeof(float), uniform.values.size());
            add(sizeof(std::int32_t), uniform.integers.size());
            add(sizeof(std::uint32_t), uniform.unsigned_values.size());
        }
        if (raster.resources)
            add(1, GlesPreparedTextures::payload_bytes(
                       *raster.resources, draw.textures, payload_limit, &draw));
        return bytes;
    }

    std::shared_ptr<DrawPacket> snapshot(const DisplayFrame& frame,
        GlesRenderTargetKey target, GlesProgramDraw&& draw,
        std::uint32_t mode, const GlesRasterState& raster,
        std::shared_ptr<PayloadCredit> credit, const SurfaceStore& surfaces,
        bool native_display_input)
    {
        auto packet = std::make_shared<DrawPacket>();
        packet->credit = std::move(credit);
        // EGL consumes owned CPU pixels. Its input preparation reads a native
        // display source or target before draw admission, without guest readers.
        if (native_display_input) {
            if (!frame.presentation_lease)
                throw std::invalid_argument { "unowned GLES display input" };
            packet->frame_input = frame.host_surface;
            packet->frame_lease = frame.presentation_lease;
        }
        packet->frame.width = frame.width;
        packet->frame.height = frame.height;
        packet->frame.pixels = frame.pixels;
        packet->target = target;
        packet->mode = mode;
        draw.freeze_attributes();
        packet->draw = std::move(draw);
        // Preparation has consumed attributes/link metadata. Execution uses
        // only the shared copy-on-write Uniforms snapshot.
        packet->program.uniforms = packet->draw.state->uniforms;
        packet->draw.state = &packet->program;
        packet->raster = raster;
        if (raster.resources)
            packet->textures = GlesPreparedTextures { *raster.resources,
                packet->draw.textures, surfaces, &packet->draw };
        packet->raster.resources = &packet->textures.resources();
        return packet;
    }
} // namespace

bool GlesProgramDraw::overwrites_color(const DisplayFrame& frame,
    std::uint32_t mode, const GlesRasterState& raster) const
{
    const bool triangles = mode == gles_abi::triangles;
    const bool strip = mode == gles_abi::triangle_strip;
    if (!state || !state->interface_profile.unconditional_color_write ||
        !frame.width || !frame.height ||
        (!triangles && !strip && mode != gles_abi::triangle_fan) ||
        instance_count != 1 || vertex_count != (triangles ? 6U : 4U) ||
        (!indices.empty() && !indices_u32.empty()) || primary_slot ||
        !color_outputs.empty() || depth_test || raster.depth.test ||
        raster.stencil_test || raster.blend_enabled || raster.cull_enabled ||
        raster.alpha_test.function != gles_abi::always || raster.viewport_x ||
        raster.viewport_y || raster.viewport_width != frame.width ||
        raster.viewport_height != frame.height ||
        std::ranges::find(raster.color_mask, false) != raster.color_mask.end())
        return false;
    const auto& box = raster.scissor_box;
    if (raster.scissor_enabled && (box[0] > 0 || box[1] > 0 ||
            std::int64_t { box[0] } + box[2] < frame.width ||
            std::int64_t { box[1] } + box[3] < frame.height))
        return false;
    const auto* uniform = state->uniform_at(state->draw_uniforms.vertex_matrix);
    if (!uniform || uniform->name != "vertex_matrix" || uniform->type != 0x8b5cU ||
        uniform->values.size() != 16 || !state->draw_attributes.position ||
        state->interface_profile.position_attribute != "vertex_position")
        return false;
    // Some GPUs flush subnormal operands to zero. A large operand on the
    // other side of the multiply can make this a coverage-sized error.
    const auto supported = [](float v) {
        return std::isfinite(v) && std::fpclassify(v) != FP_SUBNORMAL;
    };
    const auto& m = uniform->values;
    for (unsigned i = 0; i < 16; ++i) {
        if (!supported(m[i]) ||
            (i != 0 && i != 5 && i != 12 && i != 13 && m[i] != (i == 15 ? 1.F : 0.F)))
            return false;
    }
    const auto a = std::ranges::find(attributes, *state->draw_attributes.position,
        &Attribute::location);
    if (a == attributes.end() || a->size < 2 || a->size > 4 ||
        a->type != gles_abi::float_type || a->integer || a->divisor)
        return false;
    const auto width = a->size * sizeof(float);
    const auto stride = a->stride ? a->stride : width;
    const auto bytes = bytes_for(*a);
    const bool indexed = !indices.empty() || !indices_u32.empty();
    const auto points = indexed ? 4U : vertex_count;
    if (stride < width || bytes.size() < width ||
        (bytes.size() - width) / stride < points - 1)
        return false;

    using Order = std::array<unsigned, 6>;
    Order order =
        strip ? Order { 0, 1, 2, 2, 1, 3 } : Order { 0, 1, 2, 0, 2, 3 };
    if (indexed) {
        const auto valid = [&](const auto& elements) {
            if (!triangles)
                return std::ranges::equal(
                    elements, std::array { 0U, 1U, 2U, 3U });
            if (elements.size() != order.size())
                return false;
            std::ranges::copy(elements, order.begin());
            return order == Order { 0, 1, 2, 2, 3, 0 } ||
                   order == Order { 0, 1, 2, 1, 3, 2 } ||
                   order == Order { 0, 1, 2, 0, 2, 3 } ||
                   order == Order { 0, 1, 2, 3, 2, 1 };
        };
        if (!(indices.empty() ? valid(indices_u32) : valid(indices)))
            return false;
    } else if (triangles) {
        order = { 0, 1, 2, 3, 4, 5 };
    }

    std::array<std::array<float, 4>, 6> p { };
    for (unsigned i = 0; i < points; ++i) {
        p[i][3] = 1;
        std::memcpy(p[i].data(), bytes.data() + i * stride, width);
        if (p[i][3] != 1 || !std::ranges::all_of(p[i], supported))
            return false;
    }
    for (unsigned axis = 0; axis < 2; ++axis) {
        const auto [lo, hi] = std::ranges::minmax(std::span { p }.first(points),
            { }, [axis](const auto& v) { return v[axis]; });
        const double scale = m[axis * 5], offset = m[12 + axis];
        const auto [a0, a1] =
            std::minmax({ lo[axis] * scale, hi[axis] * scale });
        // Highp multiply/add error including cancellation. Multiplying by
        // +/-1 with zero translation is exact, even at large viewports.
        const double margin = std::abs(scale) == 1 && offset == 0
                                  ? 0
                                  : (1 + std::max(std::abs(a0), std::abs(a1)) +
                                        std::abs(offset)) /
                                        4096;
        const double inset = 0.25 / (axis ? frame.height : frame.width);
        if (margin >= 1 || a0 + offset + margin > -1 + inset ||
            a1 + offset - margin < 1 - inset)
            return false;
        for (unsigned i = 0; i < points; ++i)
            if (p[i][axis] != lo[axis] && p[i][axis] != hi[axis])
                return false;
    }
    // Each triangle must contain three different corners, and their
    // common edge must be a diagonal (opposite corners 00/11 or 01/10).
    unsigned masks[2] { };
    for (unsigned i = 0; i < order.size(); ++i) {
        const auto& v = p[order[i]];
        const unsigned corner =
            (v[0] != p[0][0] ? 1U : 0U) | (v[1] != p[0][1] ? 2U : 0U);
        masks[i / 3] |= 1U << corner;
    }
    const auto shared = masks[0] & masks[1];
    return (masks[0] | masks[1]) == 15 && (shared == 9 || shared == 6);
}

GlesWorkResult::~GlesWorkResult()
{
    if (!credits_)
        return;
    {
        std::lock_guard lock { credits_->mutex };
        --credits_->results;
        credits_->result_bytes -= credit_bytes_;
        if (!std::exchange(credits_->result_capacity_blocked, false))
            return;
    }
    notify_completion();
}

struct GlesRendererOwner::State {
    std::shared_ptr<RendererOwnerRecord> record;
    std::shared_ptr<ProgramExecutor> executor;
    bool active { };
};

GlesRendererOwner::GlesRendererOwner(
    std::shared_ptr<GlesRenderer> renderer, std::uint64_t owner)
    : state_ { std::make_unique<State>() }
{
    state_->record = std::make_shared<RendererOwnerRecord>();
    state_->record->renderer = std::move(renderer);
    state_->record->owner = owner;
}

GlesRendererOwner::GlesRendererOwner(
    std::shared_ptr<GlesRenderer> renderer, HostSurfaceKey target)
    : state_ { std::make_unique<State>() }
{
    state_->record = std::make_shared<RendererOwnerRecord>();
    state_->record->renderer = std::move(renderer);
    state_->record->target = target;
}

GlesRendererOwner::~GlesRendererOwner()
{
    if (state_->active)
        state_->executor->request_owner_retirement(std::move(state_->record));
}

bool GlesRendererOwner::activate()
{
    if (state_->active)
        return true;
    if (!state_->executor)
        state_->executor = shared_executor();
    state_->active = state_->executor->retain_owner(state_->record);
    return state_->active;
}

bool GlesRendererOwner::active() const { return state_->active; }
bool GlesRendererOwner::capacity()
{
    return shared_executor()->owner_capacity();
}

bool GlesRendererOwner::retirement_pending()
{
    return shared_executor()->owner_retirement_pending();
}

std::uint64_t gles_completion_generation()
{
    return completion_generation.load();
}
void set_gles_completion_wake(std::function<void()> wake)
{
    std::lock_guard lock { wake_mutex };
    completion_wake = std::move(wake);
}
void interrupt_gles_host_wait()
{
    std::lock_guard lock { wake_mutex };
    if (host_activity_waiters)
        host_activity.notify_all();
}
void wait_gles_host_activity(std::uint64_t observed,
    std::chrono::nanoseconds timeout, bool (*interrupted)())
{
    std::unique_lock lock { wake_mutex };
    struct Waiter {
        Waiter() { ++host_activity_waiters; }
        ~Waiter() { --host_activity_waiters; }
    } waiter;
    const auto changed = [observed, interrupted] {
        return gles_completion_generation() != observed || (interrupted && interrupted());
    };
    if (timeout == std::chrono::nanoseconds::max())
        host_activity.wait(lock, changed);
    else
        host_activity.wait_for(lock, timeout, changed);
}
void enable_gles_worker_spin(bool prewarm)
{
    {
        std::lock_guard lock { executor_mutex };
        worker_spin_enabled = true;
    }
    if (prewarm)
        static_cast<void>(shared_executor());
}
void shutdown_gles_program_worker()
{
    std::shared_ptr<ProgramExecutor> retiring;
    {
        std::lock_guard lock { executor_mutex };
        worker_spin_enabled = false;
        retiring = std::move(executor_instance);
    }
    retiring.reset();
}
bool gles_host_work_capacity(std::size_t bytes, std::size_t command_bytes)
{
    return shared_executor()->capacity(bytes, command_bytes);
}
bool gles_host_preparation_capacity(std::size_t bytes)
{
    return shared_executor()->preparation_capacity(bytes);
}
bool gles_draw_preparation_capacity(std::size_t bytes)
{
    return gles_host_preparation_capacity(bytes);
}
std::shared_ptr<void> reserve_gles_host_preparation(std::size_t bytes)
{
    return shared_executor()->reserve_preparation(bytes);
}
std::shared_ptr<GlesWorkResult> enqueue_gles_host_work(std::size_t bytes,
    std::function<bool(DisplayFrame&)> execute, std::size_t command_bytes)
{
    return shared_executor()->submit_host(
        bytes, std::move(execute), command_bytes);
}

GlesCopyAssist::GlesCopyAssist(bool enable)
    : enabled_ { enable && !assist_enabled }
{
    if (enabled_)
        assist_enabled = true;
}

GlesCopyAssist::~GlesCopyAssist()
{
    if (enabled_) {
        assist_enabled = false;
        if (pending())
            run(0);
    }
}

bool GlesCopyAssist::available()
{
    return assist_enabled && !pending_copy.executor;
}

void GlesCopyAssist::compositor_submitted(const GlesRenderer& renderer)
{
    if (executing_work_sequence)
        submitted_compositor = renderer.weak_from_this();
}

bool GlesCopyAssist::compositor_covers_flush(const GlesRenderer& renderer)
{
    return available() && shared_executor()->compositor_covers_flush(renderer);
}

bool GlesCopyAssist::pending()
{
    return pending_copy.executor != nullptr;
}

void GlesCopyAssist::run(std::uint64_t sequence)
{
    auto copy = std::exchange(pending_copy, {});
    if (!copy.executor)
        return;
    if (sequence == copy.sequence) {
        try {
            if (copy.executor->assist_copy(sequence, copy.can_assist))
                return;
        } catch (...) {
            // A scheduling probe failure must not strand the admitted copy.
        }
    }
    copy.executor->wake_worker();
}

std::shared_ptr<GlesWorkResult> enqueue_gles_host_work(std::size_t bytes,
    std::function<bool(DisplayFrame&)> execute, std::size_t command_bytes,
    std::function<bool()> prepare_assist)
{
    if (!prepare_assist || !GlesCopyAssist::available())
        return enqueue_gles_host_work(bytes, std::move(execute), command_bytes);
    auto executor = shared_executor();
    bool deferred = false;
    auto result = executor->submit_host(bytes, std::move(execute),
        command_bytes, {}, {}, {}, &deferred);
    if (deferred)
        pending_copy = { std::move(executor), result->sequence(),
            std::move(prepare_assist) };
    return result;
}

std::shared_ptr<GlesWorkResult> enqueue_gles_surface_write(
    std::shared_ptr<HostSurface> surface,
    std::function<bool(DisplayFrame&)> execute,
    std::shared_ptr<const GlesWorkCompletion> predecessor,
    std::function<bool()> can_assist)
{
    if (!surface)
        throw std::invalid_argument { "missing surface write target" };
    auto executor = shared_executor();
    bool deferred = false;
    auto result = executor->submit_host(0, std::move(execute), 0,
        std::move(surface), {}, std::move(predecessor),
        can_assist && GlesCopyAssist::available() ? &deferred : nullptr);
    if (deferred)
        pending_copy = { std::move(executor), result->sequence(), std::move(can_assist) };
    return result;
}

std::uint64_t gles_executing_work_sequence()
{
    return executing_work_sequence;
}

class GlesProgramWorker::PreparedDraw {
    friend class GlesProgramWorker;
    std::weak_ptr<Backend> backend;
    std::shared_ptr<DrawPacket> packet;
    std::shared_ptr<GlesWorkResult> input_readback;
    bool inputs_ready { };
    std::shared_ptr<GlesRenderer> deferred_renderer;
    std::shared_ptr<HostSurface> deferred_surface;
    bool read_target { };
    std::size_t bytes { }, issuer { };
    std::uint64_t epoch { };
    std::shared_ptr<GlesWorkResult> accepted;
};

struct GlesProgramWorker::State {
    std::shared_ptr<ProgramExecutor> executor { shared_executor() };
    std::shared_ptr<Backend> backend { std::make_shared<Backend>() };
    std::string name;
    GlesProgramTarget::Identity target;
    bool published { }, initialized { };
    std::set<std::uint32_t> linked;
    struct Pending {
        std::uint64_t sequence;
        std::size_t issuer;
        std::uint64_t epoch;
        std::shared_ptr<GlesWorkResult> result;
    };
    std::deque<Pending> pending;
    std::set<std::size_t> errors;
    std::map<std::size_t, std::uint64_t> epochs;

    void reap()
    {
        while (!pending.empty()) {
            auto& entry = pending.front();
            if (!entry.result->ready())
                break;
            const auto success = entry.result->succeeded();
            if (!success && entry.epoch == epochs.at(entry.issuer))
                errors.insert(entry.issuer);
            pending.pop_front();
        }
    }
};

GlesProgramWorker::GlesProgramWorker(std::unique_ptr<State> state)
    : state_ { std::move(state) }
{
}

std::unique_ptr<GlesProgramWorker> GlesProgramWorker::begin_create(
    std::shared_ptr<GlesValueResult<Initialization>>& result)
{
    auto worker = std::unique_ptr<GlesProgramWorker> { new GlesProgramWorker {
        std::make_unique<State>() } };
    auto& state = *worker->state_;
    result = submit_value<Initialization>(state.executor, initialization_bytes,
        [backend = state.backend, executor = state.executor.get()](
            Initialization& info) {
            // Publish retention before anything can create a driver object.
            executor->retain(backend);
            backend->renderer = executor->create_program_renderer(&info.error);
            if (backend->renderer) {
                backend->renderer->use_dedicated_thread();
                info.name = std::string { backend->renderer->name() };
                info.target = backend->renderer->program_target_identity();
            }
            if (info.name.size() > initialization_bytes - sizeof(info) ||
                info.error.size() >
                    initialization_bytes - sizeof(info) - info.name.size()) {
                info = { { }, "GLES initialization metadata exceeds budget",
                    { } };
                return false;
            }
            return backend->renderer != nullptr;
        });
    if (!result)
        return { };
    state.published = true;
    return worker;
}

void GlesProgramWorker::complete_initialization(Initialization result)
{
    state_->target = result.target;
    state_->name = std::move(result.name) + " [render-worker]";
    state_->initialized = true;
}

bool GlesProgramWorker::initialized() const { return state_->initialized; }

bool GlesProgramWorker::shares_target_with(const GlesRenderer& renderer) const
{
    return state_->target.api != GlesProgramTarget::Api::None &&
           state_->target == renderer.program_target_identity();
}

std::shared_ptr<GlesValueResult<std::optional<GlesProgramWorker::Limits>>>
GlesProgramWorker::enqueue_limits(std::uint32_t priority)
{
    return submit_value<std::optional<Limits>>(state_->executor,
        sizeof(std::optional<Limits>),
        [backend = state_->backend](std::optional<Limits>& result) {
            result = backend->renderer->limits();
            return result.has_value();
        }, { state_->backend, priority });
}

std::shared_ptr<GlesValueResult<GlesProgramWorker::LinkedProgram>>
GlesProgramWorker::enqueue_link(std::uint32_t program, std::string_view vertex,
    std::string_view fragment,
    const std::map<std::string, std::uint32_t, std::less<>>& bindings,
    std::uint32_t priority)
{
    if (vertex.size() > payload_limit ||
        fragment.size() > payload_limit - vertex.size())
        throw std::length_error { "GLES shader sources exceed 64 MiB" };
    auto bytes = vertex.size() + fragment.size();
    for (const auto& [name, location] : bindings) {
        static_cast<void>(location);
        constexpr auto entry =
            sizeof(std::string) + sizeof(std::uint32_t) + 4 * sizeof(void*);
        if (entry > payload_limit - bytes ||
            name.size() > payload_limit - bytes - entry)
            throw std::length_error { "GLES link input exceeds 64 MiB" };
        bytes += entry + name.size();
    }
    // The input snapshot and at most one full-budget metadata result coexist.
    // This conservative credit also bounds captures outside the pixel payload.
    return submit_value<LinkedProgram>(state_->executor, link_result_bytes,
        [backend = state_->backend, program, vertex = std::string { vertex },
            fragment = std::string { fragment },
            bindings](LinkedProgram& value) {
            value.result =
                backend->renderer->link(program, vertex, fragment, bindings);
            value.present = backend->renderer->contains(program);
            if (!bounded_link_result(value.result)) {
                value.result = { };
                value.result.log = "GLES link metadata exceeds 64 MiB";
                return false;
            }
            // A failed guest link is a completed operation with its real log.
            return true;
        }, { state_->backend, priority });
}

std::shared_ptr<GlesValueResult<GlesProgramWorker::ErasedProgram>>
GlesProgramWorker::enqueue_erase(std::uint32_t program, std::uint32_t priority)
{
    return submit_value<ErasedProgram>(state_->executor, sizeof(ErasedProgram),
        [backend = state_->backend, program](ErasedProgram& value) {
            value.erased = backend->renderer->erase(program);
            value.present = backend->renderer->contains(program);
            return true;
        }, { state_->backend, priority });
}

std::shared_ptr<GlesValueResult<std::optional<std::array<std::int32_t, 3>>>>
GlesProgramWorker::enqueue_precision(
    std::uint32_t shader, std::uint32_t precision, std::uint32_t priority)
{
    using Value = std::optional<std::array<std::int32_t, 3>>;
    return submit_value<Value>(state_->executor, sizeof(Value),
        [backend = state_->backend, shader, precision](Value& value) {
            value = backend->renderer->precision(shader, precision);
            return value.has_value();
        }, { state_->backend, priority });
}

void GlesProgramWorker::record_program(std::uint32_t program, bool present)
{
    if (present)
        state_->linked.insert(program);
    else
        state_->linked.erase(program);
}

GlesProgramWorker::~GlesProgramWorker()
{
    // Discard publisher-owned result references before posting maintenance.
    // Accepted commands keep their own storage until real execution.
    state_->pending.clear();
    if (state_->published)
        state_->executor->request_retirement(std::move(state_->backend));
}

std::string_view GlesProgramWorker::name() const { return state_->name; }
bool GlesProgramWorker::contains(std::uint32_t program) const
{
    return state_->linked.contains(program);
}
std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::prepare_draw(const DisplayFrame& frame,
    GlesRenderTargetKey target, GlesProgramDraw&& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, std::size_t& bytes,
    bool read_target, bool native_target, const SurfaceStore& surfaces)
{
    if (!draw.state)
        throw std::invalid_argument { "GLES draw has no uniform state" };
    bytes = payload_bytes(frame, draw, raster, read_target);
    auto credit = state_->executor->reserve_preparation(bytes);
    if (!credit)
        return { };
    auto prepared = std::make_shared<PreparedDraw>();
    prepared->backend = state_->backend;
    prepared->issuer = issuer;
    prepared->epoch = state_->epochs[issuer];
    prepared->bytes = bytes;
    prepared->read_target = read_target;
#if defined(__ANDROID__)
    std::shared_ptr<const CameraScanout> camera;
    if (native_target)
        camera = camera_quad(frame, draw, mode, raster, surfaces);
#endif
    const bool overwrite = native_target && read_target && draw.overwrites_color(frame, mode, raster);
    prepared->packet = snapshot(
        frame, target, std::move(draw), mode, raster, std::move(credit), surfaces,
        read_target && !native_target && frame.host_surface);
    const auto& frozen = prepared->packet->draw;
    if (overwrite)
        prepared->packet->load = GlesRenderer::ProgramTargetLoad::Overwrite;
#if defined(__ANDROID__)
    prepared->packet->camera = std::move(camera);
#endif
    prepared->inputs_ready = !read_target && frozen.color_outputs.empty() &&
                             !prepared->packet->textures.needs_capture();
    return prepared;
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_input_readback(
    const std::shared_ptr<PreparedDraw>& draw,
    std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<HostSurface> surface)
{
    if (draw->input_readback)
        return draw->input_readback;
    const auto epoch = state_->epochs.find(draw->issuer);
    if (draw->inputs_ready || !renderer ||
        (surface && surface->key() != draw->packet->target) ||
        draw->backend.lock() != state_->backend ||
        epoch == state_->epochs.end() || epoch->second != draw->epoch)
        throw std::invalid_argument { "stale GLES target preparation" };
    const auto input = draw->packet->frame_input;
    auto result = state_->executor->submit_host(
        0,
        [backend = state_->backend, packet = draw->packet,
            read_target = draw->read_target, renderer = std::move(renderer),
            surface = std::move(surface)](DisplayFrame&) {
            const bool share_images = renderer->program_target_api() ==
                    GlesProgramTarget::Api::AndroidHardwareBuffer &&
                renderer->program_target_identity() ==
                    backend->renderer->program_target_identity();
            if (!packet->textures.capture(renderer, share_images ? &packet->draw : nullptr, &backend->samples))
                return false;
            for (const auto& output : packet->draw.color_outputs) {
                if (!renderer->read_surface(*output.surface, *output.frame) ||
                    output.frame->width != packet->frame.width ||
                    output.frame->height != packet->frame.height)
                    return false;
                renderer->invalidate(output.surface->key());
            }
            if (!read_target)
                return true;
            const auto width = packet->frame.width;
            const auto height = packet->frame.height;
            if (surface) {
                std::vector<std::uint32_t>().swap(packet->frame.pixels);
                const auto api = renderer->program_target_api();
                if (api != GlesProgramTarget::Api::None &&
                    renderer->program_target_identity() ==
                        backend->renderer->program_target_identity()) {
                    packet->shared_target =
                        renderer->capture_program_target(surface,
                            packet->raster.render_target_inverted_vertical, packet->load);
                    return packet->shared_target != nullptr;
                }
                packet->target_capture.renderer = renderer;
                packet->target_capture.surface = surface;
                if (!packet->target_capture.capture())
                    return false;
                const auto& frame = packet->target_capture.snapshot.frame;
                return frame.width == width && frame.height == height &&
                       frame.pixels.size() ==
                           static_cast<std::size_t>(width) * height;
            }
            DisplayFrame frame;
            if (packet->frame_input) {
                if (!renderer->read_surface(*packet->frame_input, frame))
                    return false;
            } else {
                frame = std::move(packet->frame);
            }
            const auto read = renderer->synchronize(frame, packet->target);
            if (!read || frame.width != width || frame.height != height ||
                frame.pixels.size() != static_cast<std::size_t>(width) * height)
                return false;
            packet->frame = std::move(frame);
            return true;
        },
        draw->bytes);
    if (result && input)
        input->record_read(result->completion());
    if (result)
        for (const auto& output : draw->packet->draw.color_outputs)
            output.surface->record_read(result->completion());
    draw->input_readback = result;
    return result;
}

bool GlesProgramWorker::defer_shared_inputs(const std::shared_ptr<PreparedDraw>& draw,
    const std::shared_ptr<GlesRenderer>& renderer, const std::shared_ptr<HostSurface>& surface)
{
    // Only combine capture and draw when neither needs CPU publication.
    // The core still reserves one packet, and later writers see its ticket.
    if (!surface || !renderer || !draw->read_target || draw->input_readback ||
        draw->packet->target != surface->key() || !draw->packet->draw.color_outputs.empty() ||
        state_->target.api != GlesProgramTarget::Api::AndroidHardwareBuffer ||
        !shares_target_with(*renderer) || !draw->packet->textures.gpu_inputs_only(draw->packet->draw))
        return false;
    ++frame_work.deferred;
    draw->deferred_renderer = renderer;
    draw->deferred_surface = surface;
    draw->inputs_ready = true;
    return true;
}

bool GlesProgramWorker::inputs_ready(
    const std::shared_ptr<PreparedDraw>& draw) const
{
    return draw->inputs_ready;
}

void GlesProgramWorker::complete_inputs(
    const std::shared_ptr<PreparedDraw>& draw, GlesResourceStore& revisions)
{
    const auto epoch = state_->epochs.find(draw->issuer);
    if (draw->backend.lock() != state_->backend ||
        epoch == state_->epochs.end() || epoch->second != draw->epoch)
        throw std::invalid_argument { "stale GLES input completion" };
    if (draw->inputs_ready)
        return;
    if (!draw->input_readback || !draw->input_readback->ready() ||
        !draw->input_readback->succeeded())
        throw std::invalid_argument { "GLES input preparation incomplete" };
    draw->packet->textures.complete(revisions);
    auto& target = draw->packet->target_capture;
    if (target.surface) {
        if (target.surface->commit_cpu_readback(target.snapshot))
            target.renderer->acknowledge_readback(
                target.surface->key(), target.stamp);
        draw->packet->frame = std::move(target.snapshot.frame);
        target = { };
    }
    draw->packet->frame_input.reset();
    draw->packet->frame_lease.reset();
    draw->inputs_ready = true;
    // A ready input ticket must not occupy a result slot while the same draw
    // is waiting to allocate its output ticket. Its success is now explicit.
    draw->input_readback.reset();
}

bool GlesProgramWorker::draw_capacity(
    const std::shared_ptr<PreparedDraw>& draw) const
{
    if (draw->accepted)
        return true;
    const auto epoch = state_->epochs.find(draw->issuer);
    // A stale request must be serviced as a failure, not wait for capacity
    // forever. Admission performs the same identity/epoch check before enqueue.
    if (draw->backend.lock() != state_->backend ||
        epoch == state_->epochs.end() || epoch->second != draw->epoch)
        return true;
    return state_->executor->capacity(0, draw->bytes);
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_draw(
    const std::shared_ptr<PreparedDraw>& draw)
{
    if (draw->accepted)
        return draw->accepted;
    const auto epoch = state_->epochs.find(draw->issuer);
    if (draw->backend.lock() != state_->backend ||
        epoch == state_->epochs.end() || epoch->second != draw->epoch)
        throw std::invalid_argument { "stale GLES prepared draw" };
    if (!draw->inputs_ready)
        throw std::invalid_argument { "GLES target preparation incomplete" };
    state_->reap();
    // Allocate observer storage before publication, including the null-capacity
    // case. Nothing after successful admission allocates or can lose the job.
    state_->pending.emplace_back();
    try {
        auto result = state_->executor->submit_host(
            0,
            [backend = state_->backend, packet = draw->packet,
                renderer = draw->deferred_renderer, surface = draw->deferred_surface,
                first = draw->read_target](DisplayFrame&) {
                auto& resident = backend->resident_targets[packet->target];
                if (first)
                    resident = {};
                if (resident.failed)
                    return false;
                resident.failed = true;
                for (const auto key : packet->draw.resident_sample_targets) {
                    if (key == GlesRenderTargetKey{})
                        continue;
                    const auto source = backend->resident_targets.find(key);
                    if (source == backend->resident_targets.end() || source->second.failed)
                        return false;
                }
                if (renderer) {
                    if (!packet->textures.capture(renderer, &packet->draw, &backend->samples))
                        return false;
                    packet->frame.pixels.clear();
                    packet->shared_target = renderer->capture_program_target(
                        surface, packet->raster.render_target_inverted_vertical, packet->load);
                    if (!packet->shared_target)
                        return false;
                }
                if (backend->camera_target == packet->target)
                    backend->camera.reset();
                FrameWorkTimer timer { frame_work.draw_ns };
                if (packet->shared_target) {
                    const auto ok = backend->renderer->draw_shared_target(
                        packet->frame, packet->target, packet->draw,
                        packet->mode, packet->raster, packet->shared_target);
                    resident.failed = !ok;
                    if (ok) {
                        // Capture alone never modifies the source. Keep aliases
                        // alive through feedback draws and failed submissions.
                        if (packet->draw.vertex_count && packet->draw.instance_count &&
                            std::ranges::any_of(packet->raster.color_mask, [](bool enabled) { return enabled; }))
                            backend->samples.erase(packet->shared_target->surface().get());
                        resident.shared_target = packet->shared_target;
                        resident.inverted_vertical = packet->raster.render_target_inverted_vertical;
                        if (packet->camera) {
                            backend->camera = packet->camera;
                            backend->camera_target = packet->target;
                        }
                    }
                    return ok;
                }
                resident.failed = !backend->renderer->draw(packet->frame, packet->target,
                    packet->draw, packet->mode, packet->raster);
                return !resident.failed;
            },
            draw->bytes, {}, {}, {}, nullptr, state_->backend.get());
        if (!result) {
            state_->pending.pop_back();
            return { };
        }
        state_->pending.back() = { result->sequence(), draw->issuer, draw->epoch,
            result };
        if (draw->deferred_surface) {
            draw->deferred_surface->record_read(result->completion());
            draw->packet->textures.record_reads(result->completion());
        }
        draw->accepted = result;
        return result;
    } catch (...) {
        state_->pending.pop_back();
        throw;
    }
}
std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_clear(
    GlesRenderTargetKey key, std::array<float, 4> color,
    std::array<bool, 4> mask, bool scissor_enabled,
    std::array<std::int32_t, 4> box, std::size_t issuer)
{
    const auto epoch = state_->epochs[issuer];
    state_->reap();
    state_->pending.emplace_back();
    try {
        auto result = state_->executor->submit_host(0,
            [backend = state_->backend, key, color, mask, scissor_enabled, box](DisplayFrame&) {
                auto it = backend->resident_targets.find(key);
                if (it == backend->resident_targets.end() || it->second.failed)
                    return false;
                if (backend->camera_target == key)
                    backend->camera.reset();
                auto& resident = it->second;
                resident.failed = true;
                resident.failed = !backend->renderer->clear(key, color, mask, scissor_enabled, box);
                return !resident.failed;
            }, 0, {}, {}, {}, nullptr, state_->backend.get());
        if (!result) {
            state_->pending.pop_back();
            return {};
        }
        state_->pending.back() = { result->sequence(), issuer, epoch, result };
        return result;
    } catch (...) {
        state_->pending.pop_back();
        throw;
    }
}

std::span<const GlesProgramDraw::ColorOutput> GlesProgramWorker::color_outputs(
    const std::shared_ptr<PreparedDraw>& draw)
{
    return draw->packet->draw.color_outputs;
}

bool GlesProgramWorker::has_pending_work() const noexcept
{
    return state_ && (!state_->pending.empty() || !state_->errors.empty());
}
bool GlesProgramWorker::errors_ready() const noexcept
{
    // Successful draws need no collection on glGetError. Normal admission
    // and core polling still reclaim their credits.
    return state_ && (!state_->errors.empty() ||
        (!state_->pending.empty() && state_->pending.front().sequence <=
            state_->backend->last_failure.load(std::memory_order_acquire)));
}

std::vector<std::size_t> GlesProgramWorker::collect_errors()
{
    state_->reap();
    std::vector<std::size_t> errors(
        state_->errors.begin(), state_->errors.end());
    state_->errors.clear();
    return errors;
}
void GlesProgramWorker::retire_issuer(std::size_t issuer)
{
    if (auto epoch = state_->epochs.find(issuer); epoch != state_->epochs.end())
        ++epoch->second;
    state_->errors.erase(issuer);
}
std::uint64_t GlesProgramWorker::issuer_boundary(std::size_t issuer) const
{
    std::uint64_t boundary = 0;
    for (const auto& entry : state_->pending)
        if (entry.issuer == issuer && entry.epoch == state_->epochs.at(issuer))
            boundary = entry.sequence;
    return boundary;
}
bool GlesProgramWorker::issuer_ready(
    std::size_t issuer, std::uint64_t through) const
{
    for (const auto& entry : state_->pending)
        if (entry.issuer == issuer && entry.sequence <= through &&
            entry.epoch == state_->epochs.at(issuer) && !entry.result->ready())
            return false;
    return true;
}
bool GlesProgramWorker::enqueue_discard(GlesRenderTargetKey key)
{
    return state_->executor->submit_host(0, [backend = state_->backend, key](DisplayFrame&) {
        backend->resident_targets.erase(key);
        if (backend->camera_target == key)
            backend->camera.reset();
        backend->renderer->discard_target(key);
        return true;
    }) != nullptr;
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_readback(
    GlesRenderTargetKey target, std::size_t bytes,
    std::shared_ptr<GlesRenderer> invalidate_renderer,
    std::shared_ptr<HostSurface> surface, std::shared_ptr<void> target_lifetime)
{
    const bool shared = surface && invalidate_renderer &&
                        shares_target_with(*invalidate_renderer);
    return state_->executor->submit_host(
        bytes,
        [backend = state_->backend, target, surface,
            target_lifetime = std::move(target_lifetime),
            renderer = std::move(invalidate_renderer)](DisplayFrame& frame) {
            // Retain the core transport/native owner through GPU publication.
            static_cast<void>(target_lifetime);
            auto entry = backend->resident_targets.extract(target);
            if (entry.empty() || entry.mapped().failed || !backend->renderer->readback(frame, target)) {
                backend->renderer->discard_target(target);
                if (backend->camera_target == target)
                    backend->camera.reset();
                return false;
            }
            auto& published = entry.mapped().shared_target;
            auto camera = backend->camera_target == target ? std::move(backend->camera) : nullptr;
            if (frame.host_surface) {
                if (frame.host_surface != surface)
                    return false;
                if (published &&
                    published->api() == GlesProgramTarget::Api::AndroidHardwareBuffer &&
                    published->surface() == surface) {
                    const auto gens = surface->generations();
                    backend->samples.put(std::move(published), gens.cpu, gens.gpu,
                        entry.mapped().inverted_vertical);
                }
                if (camera && backend->camera_target == target)
                    surface->set_camera_scanout(std::move(camera));
                return true;
            }
            if (renderer)
                renderer->invalidate(target);
            return true;
        },
        0, shared ? surface : nullptr);
}
} // namespace ilemu
