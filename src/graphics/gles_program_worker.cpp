// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "graphics/gles_prepared_textures.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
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
    bool result_capacity_blocked { }, preparation_capacity_blocked { };
};

namespace {
    using Credits = GlesWorkResult::Credits;
    constexpr std::size_t command_limit = 64;
    constexpr std::size_t payload_limit = 64U * 1024U * 1024U;

    std::atomic_uint64_t completion_generation { 1 };
    thread_local std::uint64_t executing_work_sequence { };
    std::mutex wake_mutex;
    std::condition_variable host_activity;
    std::size_t host_activity_waiters { };
    std::function<void()> completion_wake;
    void notify_completion()
    {
        // Serialize the generation transition with idle wait's predicate and
        // atomic unlock-and-wait. No queue or backend lock is held here.
        std::lock_guard lock { wake_mutex };
        completion_generation.fetch_add(1, std::memory_order_release);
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
        // A transient is synchronously published before its producer may
        // submit another draw. Only the render thread destroys EGL objects.
        std::optional<GlesRenderTargetKey> transient_release;
        std::unique_ptr<GlesProgramRenderer> renderer;
        // One bounded handoff from the FIFO to the serial producer. Only
        // empty staging vectors are returned, never spans or resource owners.
        std::mutex scratch_mutex;
        decltype(GlesProgramDraw::indices) indices;
        std::array<std::vector<std::byte>, 4> clients;
        void recycle(GlesProgramDraw& draw)
        {
            std::lock_guard lock { scratch_mutex };
            if (draw.indices.capacity() > 32 && draw.indices.capacity() <= 8192) {
                draw.indices.clear();
                indices = std::move(draw.indices);
            }
            for (std::size_t i = 0; i < std::min(draw.attributes.size(), clients.size()); ++i) {
                auto& client = draw.attributes[i].client;
                if (client.capacity() && client.capacity() <= 16384) {
                    client.clear();
                    clients[i] = std::move(client);
                }
            }
        }

        // A failed initial draw or publication cannot be continued or read
        // back. Cleanup runs on the same worker, including on exceptions.
        template<class Operation>
        bool update_target(GlesRenderTargetKey key, Operation&& operation)
        {
            try {
                if (operation())
                    return true;
            } catch (const std::bad_alloc&) {
                renderer->discard_target(key);
                throw;
            } catch (...) {
            }
            renderer->discard_target(key);
            return false;
        }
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
        explicit ProgramExecutor(bool jit)
            : credits_ { std::make_shared<Credits>() }
            , spin_ { jit && std::thread::hardware_concurrency() >= 4 }
            , thread_ { [this] { run(); } }
        {
        }
        ~ProgramExecutor() override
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
        enum class WriteFailure { Quarantine, RestoreWriter, TrackMutation };
        std::shared_ptr<GlesWorkResult> submit_host(std::size_t bytes,
            std::function<bool(DisplayFrame&)> execute,
            std::size_t command_bytes = 0,
            std::shared_ptr<HostSurface> write_target = { },
            Scheduling scheduling = { },
            std::shared_ptr<const GlesWorkCompletion> predecessor = { },
            bool* defer_wake = nullptr,
            WriteFailure failure = WriteFailure::Quarantine,
            const HostSurface::WriteStamp* expected = nullptr, bool full_overwrite = false)
        {
            if (bytes > payload_limit || command_bytes > payload_limit)
                throw std::length_error { "GLES result exceeds 64 MiB" };
            auto result = std::make_shared<GlesWorkResult>();
            Command command { 0, command_bytes,
                [result, bytes, write_target, predecessor, failure,
                    execute = std::move(execute)](auto previous) {
                    bool success = false;
                    try {
                        success = (!predecessor || predecessor->succeeded()) &&
                                  execute(result->frame);
                    } catch (const std::bad_alloc&) {
                        result->out_of_memory = true;
                    } catch (...) {
                    }
                    if (result->frame.pixels.size() >
                        bytes / sizeof(std::uint32_t)) {
                        std::vector<std::uint32_t>().swap(result->frame.pixels);
                        success = false;
                    }
                    // A failed external publication discards the shader
                    // attachment. The canonical renderer independently
                    // validates its image and any accepted GPU generation.
                    if (!success && write_target && failure == WriteFailure::RestoreWriter)
                        write_target->abandon_write(result->completion(), std::move(previous));
                    if (!success && write_target && failure == WriteFailure::TrackMutation)
                        write_target->abandon_unmodified_write(result->completion(), std::move(previous));
                    result->publish(success);
                }, std::move(scheduling), {} };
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
                    result->completion(), previous, predecessor, expected, full_overwrite))
                return { };
            command.sequence = sequence;
            if (failure != WriteFailure::Quarantine)
                command.previous_writer = previous;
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

        GlesRenderer::FlushStatus flush_status(const GlesRenderer& renderer)
        {
            // Exclude admission through the backend's nonblocking probe. A
            // spinning idle worker is just as safe as one already asleep.
            std::unique_lock lock { credits_->mutex, std::try_to_lock };
            if (!lock || assisting_ || maintenance_ || stopping_ ||
                owners_retiring_ || credits_->count)
                return GlesRenderer::FlushStatus::Unknown;
            return renderer.try_flush_status();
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
        void release_transient(const std::shared_ptr<Backend>& backend,
            GlesRenderTargetKey key)
        {
            std::unique_lock lock { credits_->mutex };
            backend->transient_release = key;
            maintenance_ = true;
            signal_activity_locked();
            wake_worker_locked(lock);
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
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds { 120 };
#if defined(__aarch64__)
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

        struct Command {
            std::uint64_t sequence;
            std::size_t bytes;
            std::function<void(std::shared_ptr<const GlesWorkCompletion>)> execute;
            Scheduling scheduling;
            std::shared_ptr<const GlesWorkCompletion> previous_writer;
            // Most commands have at most one observer. Keep its registration
            // inline so the queue mutex need not span a heap allocation.
            boost::container::small_vector<std::weak_ptr<HostCompletionWake>, 1> wakes { };
        };
        void run()
        {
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
                    if (maintenance_) {
                        maintenance_ = false;
                        for (const auto& backend : backends_) {
                            if (auto key = std::exchange(backend->transient_release, {})) {
                                lock.unlock();
                                backend->renderer->discard_target(*key);
                                lock.lock();
                            }
                        }
                        // A producer may have requested another retirement
                        // while the queue lock was released.
                        if (maintenance_)
                            continue;
                    }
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
                execute_command(command, false);
                // Wake completed command observers before native retirement
                // can wait for unrelated GPU submissions.
                retire_ready_backends();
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

        void execute_command(Command& command, bool assisted)
        {
            // No queue lock spans driver work or owned payload destruction.
            executing_work_sequence = command.sequence;
            command.execute(std::move(command.previous_writer));
            executing_work_sequence = 0;
            command.execute = { };
            command.scheduling.domain.reset();
            {
                std::unique_lock lock { credits_->mutex };
                active_command_ = nullptr;
                completed_sequence_ = commands_.empty() ? next_sequence_ - 1U
                    : std::min_element(commands_.begin(), commands_.end(),
                          [](const auto& left, const auto& right) {
                              return left.sequence < right.sequence;
                          })->sequence - 1U;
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
            notify_completion();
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
        // The worker and copy assist are mutually exclusive under credits_.
        Command* active_command_ { };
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
    bool jit_worker_enabled { };
    std::shared_ptr<ProgramExecutor> shared_executor()
    {
        std::lock_guard lock { executor_mutex };
        if (!executor_instance)
            executor_instance = std::make_shared<ProgramExecutor>(jit_worker_enabled);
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
        GlesRasterState raster;
        GlesPreparedTextures textures;
        std::shared_ptr<const GlesPreparedTextures> cached_textures;
        SurfaceCpuReadback target_capture;
        std::shared_ptr<GlesProgramTarget> shared_target;
        std::shared_ptr<GlesRenderer> clear_renderer;
        std::uint32_t mode;
    };

    struct UniformCharge {
        std::weak_ptr<const GlesProgramState::Program::Uniforms> snapshot;
        std::uint64_t revision { };
        std::size_t bytes { };
    };

    // Logical payload bytes, including container entries. Check before any
    // snapshot allocation. One producer preparation packet can coexist with
    // the bounded queued/running set; neither can grow without a fixed limit.
    std::size_t payload_bytes(const DisplayFrame& frame,
        const GlesProgramDraw& draw, const GlesRasterState& raster,
        AttachmentInitMode init, UniformCharge& uniforms)
    {
        std::size_t bytes = sizeof(DrawPacket);
        const auto add = [&](std::size_t size, std::size_t count = 1) {
            if (count > (payload_limit - bytes) / size)
                throw std::length_error { "GLES draw snapshot exceeds 64 MiB" };
            bytes += size * count;
        };
        if (init == AttachmentInitMode::Load) {
            // Load owns at most one CPU frame. Surface capture replaces the
            // input, and both reference and Vulkan synchronize in place
            // (including narrow damage). GPU transfers have their own budget.
            const auto pixels =
                static_cast<std::uint64_t>(frame.width) * frame.height;
            if (pixels > payload_limit / sizeof(std::uint32_t))
                throw std::length_error {
                    "GLES target readback exceeds 64 MiB"
                };
            add(sizeof(std::uint32_t), std::max(frame.pixels.size(),
                                           static_cast<std::size_t>(pixels)));
        } else {
            add(sizeof(std::uint32_t), frame.pixels.size());
        }
        if (raster.depth.attachment)
            add(1, raster.depth.attachment->snapshot_bytes.load());
        if (raster.depth.clears)
            add(1, raster.depth.clears->bytes());
        if (draw.stencil_clears)
            add(1, draw.stencil_clears->bytes());
        add(sizeof(GlesProgramDraw::ResidentSample), draw.resident_samples.capacity());
        add(sizeof(std::uint16_t), draw.indices.capacity());
        add(sizeof(GlesProgramDraw::Attribute), draw.attributes.capacity());
        for (const auto& attribute : draw.attributes) {
            add(1, std::max(attribute.client.capacity(), attribute.buffer.size()));
        }
        // Charge the full retained snapshot even if several packets share it.
        if (uniforms.revision == draw.state->uniform_revision &&
            uniforms.snapshot.lock() == draw.state->uniforms) {
            add(1, uniforms.bytes);
        } else {
            const auto before = bytes;
            add(sizeof(GlesProgramState::Program::Uniforms) + 4U * sizeof(void*));
            for (const auto& [location, uniform] : *draw.state->uniforms) {
                static_cast<void>(location);
                add(sizeof(uniform) + 4 * sizeof(void*));
                add(1, uniform.name.capacity());
                add(sizeof(float), uniform.values.capacity());
                add(sizeof(std::int32_t), uniform.integers.capacity());
            }
            uniforms = { draw.state->uniforms, draw.state->uniform_revision, bytes - before };
        }
        if (raster.resources && std::ranges::any_of(draw.textures,
                [](auto name) { return name != 0; }))
            add(1, GlesPreparedTextures::payload_bytes(
                       *raster.resources, draw.textures, payload_limit));
        return bytes;
    }

    std::shared_ptr<DrawPacket> snapshot(const DisplayFrame& frame,
        GlesRenderTargetKey target, GlesProgramDraw&& draw,
        std::uint32_t mode, const GlesRasterState& raster,
        std::shared_ptr<PayloadCredit> credit, const SurfaceStore& surfaces,
        bool native_display_input, std::shared_ptr<const GlesPreparedTextures> cached)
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
        if (!native_display_input)
            packet->frame.pixels = frame.pixels;
        packet->target = target;
        packet->mode = mode;
        packet->draw = std::move(draw);
        for (auto& attribute : packet->draw.attributes) {
            if (!attribute.buffer.empty()) {
                attribute.client.assign(
                    attribute.buffer.begin(), attribute.buffer.end());
                // Preserve the VBO stride; the executor distinguishes packed
                // guest client arrays from strided VBO snapshots by this view.
                attribute.buffer = attribute.client;
            }
        }
        // Preparation has consumed attributes/link metadata. Execution uses
        // only uniform values; never copy declarations or guest object stores.
        packet->draw.uniform_revision = packet->draw.state->uniform_revision;
        packet->draw.frozen_uniforms = packet->draw.state->uniforms;
        packet->draw.state = nullptr;
        packet->raster = raster;
        if (cached) {
            packet->cached_textures = std::move(cached);
            packet->raster.resources = &packet->cached_textures->resources();
        } else {
            if (raster.resources && std::ranges::any_of(packet->draw.textures,
                    [](auto name) { return name != 0; }))
                packet->textures = GlesPreparedTextures { *raster.resources,
                    packet->draw.textures, surfaces };
            packet->raster.resources = &packet->textures.resources();
        }
        return packet;
    }
} // namespace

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
    return completion_generation.load(std::memory_order_acquire);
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
void enable_jit_gles_worker()
{
    std::lock_guard lock { executor_mutex };
    jit_worker_enabled = true;
}
void shutdown_gles_program_worker()
{
    std::shared_ptr<ProgramExecutor> retiring;
    {
        std::lock_guard lock { executor_mutex };
        jit_worker_enabled = false;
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

bool GlesCopyAssist::compositor_covers_flush(const GlesRenderer& renderer)
{
    return available() &&
           shared_executor()->flush_status(renderer) == GlesRenderer::FlushStatus::Covered;
}

bool GlesCopyAssist::flush_redundant(const GlesRenderer& renderer)
{
    if (pending())
        return false;
    const auto status = shared_executor()->flush_status(renderer);
    if (status == GlesRenderer::FlushStatus::Unknown)
        return false;
    performance_counters().record_gles_sync(
        status == GlesRenderer::FlushStatus::Covered
            ? PerfGlesSync::CoveredElided : PerfGlesSync::CleanElided);
    return true;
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
    std::function<bool()> can_assist, const HostSurface::WriteStamp* expected,
    bool full_overwrite, bool track_mutation)
{
    if (!surface)
        throw std::invalid_argument { "missing surface write target" };
    auto executor = shared_executor();
    bool deferred = false;
    auto result = executor->submit_host(0, std::move(execute), 0,
        std::move(surface), {}, std::move(predecessor),
        can_assist && GlesCopyAssist::available() ? &deferred : nullptr,
        track_mutation ? ProgramExecutor::WriteFailure::TrackMutation
                       : ProgramExecutor::WriteFailure::Quarantine, expected, full_overwrite);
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
    HostSurface::WriteStamp input_stamp;
    std::shared_ptr<GlesWorkResult> input_readback;
    bool inputs_ready { };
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
    UniformCharge uniforms;
    decltype(GlesProgramDraw::textures) texture_names { };
    std::uint64_t texture_revision { }, texture_owner { };
    std::weak_ptr<const GlesPreparedTextures> texture_snapshot;
    struct Pending {
        std::uint64_t sequence;
        std::size_t issuer;
        std::uint64_t epoch;
        std::shared_ptr<GlesWorkResult> result;
        std::uint32_t following_error { };
    };
    std::deque<Pending> pending;
    std::map<std::size_t, std::uint32_t> errors;
    // The initial draw establishes an unpublished attachment. Later
    // draws run in FIFO order, but a rejected continuation does not undo
    // that capture. Keep its completion independent of draw result credits.
    std::map<GlesRenderTargetKey, std::shared_ptr<const GlesWorkCompletion>> captures;
    // If validation rejects an owner before publication can be queued,
    // release its pin on the next initial draw, after all older jobs.
    struct Release {
        GlesRenderTargetKey key;
        bool committed;
    };
    boost::container::small_vector<Release, gles_target_count> releases;
    std::map<std::size_t, std::uint64_t> epochs;
    std::uint64_t next_epoch { 1 };

    bool current(std::size_t issuer, std::uint64_t epoch) const
    {
        const auto it = epochs.find(issuer);
        return it != epochs.end() && it->second == epoch;
    }

    void reap()
    {
        while (!pending.empty()) {
            auto& entry = pending.front();
            if (!entry.result->ready())
                break;
            const auto error = entry.result->succeeded()
                ? entry.following_error
                : entry.result->out_of_memory ? gles_abi::out_of_memory : gles_abi::invalid_operation;
            if (error && current(entry.issuer, entry.epoch))
                errors.try_emplace(entry.issuer, error);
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
                info = { { }, "GLES initialization metadata exceeds budget", { } };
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
void GlesProgramWorker::acquire_scratch(GlesProgramDraw& draw)
{
    auto& backend = *state_->backend;
    std::lock_guard lock { backend.scratch_mutex };
    if (backend.indices.capacity() > 32)
        draw.indices = std::move(backend.indices);
    for (auto& client : backend.clients)
        draw.attributes.emplace_back().client = std::move(client);
}

std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::prepare_draw(const DisplayFrame& frame,
    GlesRenderTargetKey target, GlesProgramDraw&& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, std::size_t& bytes,
    AttachmentInitMode init, bool native_target, const SurfaceStore& surfaces,
    std::shared_ptr<GlesRenderer> renderer)
{
    if (!draw.state)
        throw std::invalid_argument { "GLES draw has no uniform state" };
    draw.init = init;
    bytes = payload_bytes(frame, draw, raster, init, state_->uniforms);
    auto credit = state_->executor->reserve_preparation(bytes);
    if (!credit)
        return { };
    auto prepared = std::make_shared<PreparedDraw>();
    prepared->backend = state_->backend;
    if (native_target && frame.host_surface)
        prepared->input_stamp = frame.host_surface->write_stamp();
    prepared->issuer = issuer;
    if (!state_->next_epoch)
        throw std::overflow_error { "GLES issuer incarnation exhausted" };
    const auto [epoch, inserted] = state_->epochs.try_emplace(issuer, state_->next_epoch);
    if (inserted)
        ++state_->next_epoch;
    prepared->epoch = epoch->second;
    prepared->bytes = bytes;
    std::shared_ptr<const GlesPreparedTextures> cached;
    if (raster.resources && raster.resource_owner &&
        std::ranges::any_of(draw.textures, [](auto name) { return name != 0; })) {
        const auto revision = raster.resources->texture_revision();
        if (state_->texture_owner == raster.resource_owner &&
            state_->texture_revision == revision && state_->texture_names == draw.textures)
            cached = state_->texture_snapshot.lock();
        if (!cached) {
            // Mutable host images always require live generation checks.
            const auto immutable = [&](auto name) {
                const auto* texture = name ? raster.resources->texture(name) : nullptr;
                return !texture || std::ranges::none_of(texture->levels,
                    [](const auto& item) { return item.second.host_surface || item.second.surface_id; });
            };
            if (std::ranges::all_of(draw.textures, immutable)) {
                cached = std::make_shared<GlesPreparedTextures>(*raster.resources,
                    draw.textures, surfaces);
                state_->texture_snapshot = cached;
                state_->texture_revision = revision;
                state_->texture_names = draw.textures;
                state_->texture_owner = raster.resource_owner;
            }
        }
    }
    prepared->packet = snapshot(frame, target, std::move(draw), mode, raster,
        std::move(credit), surfaces,
        init == AttachmentInitMode::Load && !native_target && frame.host_surface,
        std::move(cached));
    if (init == AttachmentInitMode::Clear && renderer && frame.host_surface &&
        shares_target_with(*renderer)) {
        prepared->packet->clear_renderer = std::move(renderer);
        prepared->packet->frame_input = frame.host_surface;
    }
    prepared->inputs_ready = init != AttachmentInitMode::Load &&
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
    const auto input = draw->packet->clear_renderer ? nullptr : draw->packet->frame_input;
    auto result = state_->executor->submit_host(
        0,
        [backend = state_->backend, packet = draw->packet,
            renderer = std::move(renderer),
            surface = std::move(surface)](DisplayFrame&) {
            if (!packet->textures.capture(renderer))
                return false;
            if (packet->draw.init != AttachmentInitMode::Load)
                return true;
            const auto width = packet->frame.width;
            const auto height = packet->frame.height;
            if (surface) {
                std::vector<std::uint32_t>().swap(packet->frame.pixels);
                const auto api = renderer->program_target_api();
                if (api != GlesProgramTarget::Api::None &&
                    renderer->program_target_identity() ==
                        backend->renderer->program_target_identity()) {
                    if (backend->renderer->reuse_shared_target(*renderer, surface,
                            packet->raster.render_target_inverted_vertical,
                            packet->draw.stencil_attachment)) {
                        performance_counters().record_gles_sync(PerfGlesSync::TargetReused);
                        return true;
                    }
                    packet->shared_target =
                        renderer->capture_program_target(surface,
                            packet->raster.render_target_inverted_vertical);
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
    draw->input_readback = result;
    return result;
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
    if (!draw->packet->clear_renderer)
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
    const std::shared_ptr<PreparedDraw>& draw, std::shared_ptr<HostSurface> publish,
    std::shared_ptr<void> lifetime, std::shared_ptr<GlesRenderer> renderer)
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
    const auto key = draw->packet->target;
    const auto [entry, inserted] = state_->captures.try_emplace(key);
    const auto capture = draw->packet->draw.init == AttachmentInitMode::Continue
                             ? entry->second : nullptr;
    const auto size = state_->pending.size();
    const auto rollback = [&] {
        if (state_->pending.size() != size)
            state_->pending.pop_back();
        if (inserted)
            state_->captures.erase(entry);
    };
    try {
        if (publish && (!lifetime || !renderer || publish->key() != key || capture))
            throw std::invalid_argument { "invalid shared program destination" };
        state_->pending.emplace_back();
        auto result = state_->executor->submit_host(
            0,
            [backend = state_->backend, packet = draw->packet, publish,
                lifetime = std::move(lifetime), renderer = std::move(renderer),
                continuing = bool(capture), releases = state_->releases](DisplayFrame&) {
                for (const auto& release : releases) {
                    if (release.committed)
                        backend->renderer->acknowledge_target(release.key);
                    else
                        backend->renderer->discard_target(release.key);
                }
                const auto render = [&] {
                    if (packet->clear_renderer) {
                        const auto inverted = packet->raster.render_target_inverted_vertical;
                        if (!backend->renderer->reuse_shared_target(
                                *packet->clear_renderer, packet->frame_input, inverted,
                                packet->draw.stencil_attachment, AttachmentInitMode::Clear)) {
                            packet->shared_target = packet->clear_renderer->capture_program_target(
                                packet->frame_input, inverted, AttachmentInitMode::Clear);
                            if (!packet->shared_target)
                                return false;
                        }
                    }
                    if (packet->shared_target)
                        return backend->renderer->draw_shared_target(packet->frame,
                            packet->target, packet->draw, packet->mode,
                            packet->raster, packet->shared_target);
                    return backend->renderer->draw(packet->frame, packet->target,
                        packet->draw, packet->mode, packet->raster);
                };
                // A continuation never replaces color storage. Preserve it
                // on validation/setup failure. A failed publication still
                // discards an attachment that cannot be read back.
                const bool success = continuing ? render() :
                    backend->update_target(packet->target, [&] {
                        if (!render())
                            return false;
                        if (!publish)
                            return true;
                        // Reuse the input frame's credit for CPU publication.
                        std::vector<std::uint32_t>().swap(packet->frame.pixels);
                        // A transport-visible target has one writer ticket
                        // covering both the draw and its canonical publication.
                        DisplayFrame output;
                        if (!backend->renderer->readback(output, packet->target))
                            return false;
                        if (output.host_surface)
                            return output.host_surface == publish && output.pixels.empty();
                        const auto dimensions = publish->descriptor();
                        if (output.width != dimensions.width || output.height != dimensions.height ||
                            output.pixels.size() != static_cast<std::size_t>(dimensions.width) * dimensions.height)
                            return false;
                        publish->begin_mutation();
                        renderer->invalidate(packet->target);
                        publish->replace_cpu(output.pixels);
                        // EGL produced this generation, and its CPU shadow is
                        // already current. CoreSurface still owes guest copyout.
                        publish->mark_gpu_synchronized(publish->cpu_generation());
                        backend->renderer->acknowledge_target(packet->target);
                        return true;
                    });
                if (success && publish &&
                    gles_target_bytes(packet->frame.width, packet->frame.height) > gles_target_budget)
                    backend->renderer->discard_target(packet->target);
                backend->recycle(packet->draw);
                return success;
            },
            draw->bytes, publish, {}, capture, nullptr,
            ProgramExecutor::WriteFailure::TrackMutation,
            publish ? &draw->input_stamp : nullptr);
        if (!result) {
            rollback();
            return { };
        }
        state_->pending.back() = { result->sequence(), draw->issuer, draw->epoch,
            result };
        state_->releases.clear();
        if (publish)
            state_->captures.erase(entry);
        else if (!capture)
            entry->second = result->completion();
        draw->accepted = result;
        return result;
    } catch (...) {
        rollback();
        throw;
    }
}

std::size_t GlesProgramWorker::issuer_count() const
{
    return state_->epochs.size();
}

std::size_t GlesProgramWorker::capture_count() const
{
    return state_->captures.size();
}

bool GlesProgramWorker::has_pending_work() const noexcept
{
    return state_ && (!state_->pending.empty() || !state_->errors.empty());
}
bool GlesProgramWorker::target_failed(GlesRenderTargetKey target) const
{
    const auto found = state_->captures.find(target);
    return found != state_->captures.end() && found->second &&
           found->second->ready() && !found->second->succeeded();
}
void GlesProgramWorker::forget_target(GlesRenderTargetKey target, bool committed,
    bool transient)
{
    const auto found = state_->captures.find(target);
    if (found != state_->captures.end()) {
        if (transient && committed)
            state_->executor->release_transient(state_->backend, target);
        else if (found->second && !target_failed(target))
            state_->releases.push_back({ target, committed });
        state_->captures.erase(found);
    }
}
bool GlesProgramWorker::defer_error(std::size_t issuer, std::uint32_t error)
{
    if (state_->errors.contains(issuer))
        return true;
    for (auto it = state_->pending.rbegin(); it != state_->pending.rend(); ++it) {
        if (it->issuer != issuer || !state_->current(issuer, it->epoch))
            continue;
        // Preserve FIFO order even if the worker has just finished and the
        // core has not consumed the corresponding result yet.
        if (!it->following_error)
            it->following_error = error;
        return true;
    }
    return false;
}
std::map<std::size_t, std::uint32_t> GlesProgramWorker::collect_errors()
{
    state_->reap();
    return std::exchange(state_->errors, {});
}
void GlesProgramWorker::retire_issuer(std::size_t issuer)
{
    state_->epochs.erase(issuer);
    state_->errors.erase(issuer);
}
HostCompletionTicket GlesProgramWorker::issuer_boundary(std::size_t issuer) const
{
    for (auto it = state_->pending.rbegin(); it != state_->pending.rend(); ++it)
        if (it->issuer == issuer && state_->current(issuer, it->epoch))
            return it->result->ticket();
    return { };
}
bool GlesProgramWorker::issuer_ready(
    std::size_t issuer, std::uint64_t through) const
{
    for (const auto& entry : state_->pending)
        if (entry.issuer == issuer && entry.sequence <= through &&
            state_->current(issuer, entry.epoch) && !entry.result->ready())
            return false;
    return true;
}
std::function<bool(DisplayFrame&)> GlesProgramWorker::flush_work() const
{
    return [backend = state_->backend](DisplayFrame&) {
        return backend->renderer->flush();
    };
}
std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_readback(
    GlesRenderTargetKey target, std::size_t bytes,
    std::shared_ptr<GlesRenderer> invalidate_renderer,
    std::shared_ptr<HostSurface> surface, std::shared_ptr<void> target_lifetime,
    std::optional<std::uint32_t> clear, const HostSurface::WriteStamp* expected,
    std::optional<std::uint32_t> fallback)
{
    const bool shared = surface && invalidate_renderer &&
                        (clear || shares_target_with(*invalidate_renderer));
    const auto initial = state_->captures.find(target);
    auto result = state_->executor->submit_host(
        bytes,
        [backend = state_->backend, target, surface, shared, clear, fallback,
            draw = initial == state_->captures.end() ? nullptr : initial->second,
            target_lifetime = std::move(target_lifetime),
            renderer = std::move(invalidate_renderer)](DisplayFrame& frame) mutable {
            // Release before publishing completion so a resumed writable
            // lookup does not mistake this transient owner for a COW alias.
            const auto lifetime = std::move(target_lifetime);
            if (draw && !draw->succeeded() && fallback && surface) {
                if (!shared) {
                    const auto size = surface->descriptor();
                    frame.width = size.width;
                    frame.height = size.height;
                    frame.pixels.assign(static_cast<std::size_t>(size.width) * size.height, *fallback);
                    renderer->invalidate(target);
                    return true;
                }
                clear = fallback;
            }
            if (clear) {
                // A later clear supersedes even a failed or still queued
                // draw. Drop its EGL pin on this same ordered worker.
                if (draw && draw->succeeded())
                    backend->renderer->acknowledge_target(target);
                const auto encoder = renderer->create_command_encoder();
                const auto size = surface->descriptor();
                frame.host_surface = surface;
                return encoder && encoder->fill(surface,
                    { 0, 0, size.width, size.height }, *clear);
            }
            // Admission can precede an import failure. Never publish a
            // previous attachment in place of that failed draw.
            if (!draw || !draw->succeeded())
                return false;
            return backend->update_target(target, [&] {
                if (!backend->renderer->readback(frame, target))
                    return false;
                if (shared || frame.host_surface)
                    return shared && frame.host_surface == surface && frame.pixels.empty();
                if (renderer)
                    renderer->invalidate(target);
                return true;
            });
        },
        0, shared ? surface : nullptr, {}, {}, nullptr,
        ProgramExecutor::WriteFailure::RestoreWriter, expected);
    // The core may cancel the observer after execution. Keep the capture
    // until it has committed CPU pixels or acknowledged native publication.
    return result;
}
} // namespace ilemu
