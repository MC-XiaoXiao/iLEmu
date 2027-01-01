// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "../host/graphics/vulkan_program_transfer.hpp"
#include "foundation/android_thread_affinity.hpp"
#include "graphics/frame_work_counters.hpp"
#include "graphics/gles_clip_position.hpp"
#include "graphics/gles_vertex_format.hpp"
#include "gles_camera_scanout.hpp"
#include "gles_shader_scan.hpp"
#include "graphics/program_target_cache.hpp"
#include "graphics/gles_prepared_textures.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"
#if defined(__ANDROID__)
#include "graphics/surface_store.hpp"
#include <android/trace.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory_resource>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#if defined(__ANDROID__) || defined(__linux__)
#include <pthread.h>
#endif
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#include <immintrin.h>
#endif

namespace ilemu {
#if defined(__ANDROID__)
// Nested draw, capture and import sections share their outer command's
// enable check. Recheck at the next independent command or guest boundary.
struct GlesWorkTrace::State {
    unsigned depth {};
    bool tracing {};
};
GlesWorkTrace::GlesWorkTrace(const char* name)
{
    // Resolve Android's thread-local storage just once per scope.
    static thread_local State state;
    state_ = &state;
    if (!state.depth++)
        state.tracing = ATrace_isEnabled();
    if (state.tracing)
        ATrace_beginSection(name);
}

GlesWorkTrace::~GlesWorkTrace()
{
    if (state_->tracing)
        ATrace_endSection();
    --state_->depth;
}
#endif

struct GlesWorkResult::Credits {
    // Failed capacity probes arm the next release under this same mutex.
    // Command completion always signals independently of payload credits.
    std::mutex mutex;
    // Slots contain only freed allocation storage, never a live packet,
    // surface, callback or receipt. Exchange gives exactly one thread
    // ownership even if submitters race or weak observers retire late.
    struct Blocks {
        std::array<std::atomic<void*>, 128> slots {};
        std::atomic<std::size_t> bytes {}, take {};
        alignas(64) std::atomic<std::size_t> put {};

        ~Blocks()
        {
            for (auto& slot : slots)
                ::operator delete(slot.load(std::memory_order_relaxed));
        }

        void* acquire(std::size_t size)
        {
            auto extent = bytes.load(std::memory_order_relaxed);
            if (!extent)
                bytes.compare_exchange_strong(extent, size, std::memory_order_relaxed);
            if (extent == size) {
                const auto i = take.load(std::memory_order_relaxed);
                if (auto* block = slots[i % slots.size()].exchange(nullptr, std::memory_order_acquire)) {
                    take.store(i + 1, std::memory_order_relaxed);
                    return block;
                }
            }
            return ::operator new(size);
        }

        void release(void* block, std::size_t size) noexcept
        {
            if (bytes.load(std::memory_order_relaxed) == size) {
                const auto i = put.fetch_add(1, std::memory_order_relaxed);
                block = slots[i % slots.size()].exchange(block, std::memory_order_acq_rel);
            }
            if (block)
                ::operator delete(block);
        }
    };
    Blocks prepared, resident, results_storage;
    struct Mesh {
        std::vector<GlesProgramDraw::Attribute> attributes;
        std::vector<std::uint16_t> indices;
        std::vector<std::uint32_t> wide;
        std::vector<std::byte> spill;

        void swap(GlesProgramDraw& draw)
        {
            attributes.swap(draw.attributes);
            indices.swap(draw.indices);
            wide.swap(draw.indices_u32);
            spill.swap(draw.spill);
        }
    };
    // Keep enough empty meshes to cover a burst of queued quads even
    // when a whole pass retires before the next producer slice.
    std::array<Mesh, 128> meshes;
    std::size_t mesh_count {};
    std::size_t count { }, bytes { }, results { }, result_bytes { };
    std::size_t preparations { }, preparation_bytes { };
    bool deferred_readback { }, deferred_discard { };
    bool command_capacity_blocked {}, result_capacity_blocked { }, preparation_capacity_blocked { };
};

namespace {
    using Credits = GlesWorkResult::Credits;
    // allocate_shared rebinds this allocator to its control block type.
    // Keep the pool alive even if a weak observer outlives its executor.
    template<class T>
    struct DrawAllocator {
        using value_type = T;
        std::shared_ptr<Credits> owner;
        Credits::Blocks* blocks;

        DrawAllocator(const std::shared_ptr<Credits>& storage, Credits::Blocks& pool)
            : owner { storage }, blocks { &pool } {}
        template<class U>
        DrawAllocator(const DrawAllocator<U>& other) noexcept
            : owner { other.owner }, blocks { other.blocks } {}

        T* allocate(std::size_t n)
        {
            if (n != 1 || alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
                return std::allocator<T> {}.allocate(n);
            return static_cast<T*>(blocks->acquire(sizeof(T)));
        }
        void deallocate(T* ptr, std::size_t n) noexcept
        {
            if (n != 1 || alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
                return std::allocator<T> {}.deallocate(ptr, n);
            blocks->release(ptr, sizeof(T));
        }
        bool operator==(const DrawAllocator&) const = default;
    };

    constexpr std::size_t command_limit = 256;
    constexpr std::size_t payload_limit = 64U * 1024U * 1024U;

    std::atomic_uint64_t completion_generation { 1 };
    thread_local bool on_program_executor {};
    thread_local std::uint64_t executing_work_sequence { };
    thread_local std::weak_ptr<const GlesRenderer> submitted_compositor;
    std::mutex wake_mutex;
    std::condition_variable host_activity;
    std::atomic_size_t host_activity_waiters { };
    std::function<void()> completion_wake;
    std::atomic_bool completion_wake_registered {};
    void notify_completion(bool force = true)
    {
        // In the SC order either the waiter observes our generation, or we
        // see its registration and serialize with its unlock-and-wait.
        ++completion_generation;
        // ARM64 also arms an external display, control or file wait. It
        // checks the generation after registration just like a local waiter.
        if (!force && !host_activity_waiters.load() && !completion_wake_registered.load())
            return;
        std::lock_guard lock { wake_mutex };
        if (host_activity_waiters)
            host_activity.notify_all();
        // Only host wake primitives are allowed here, never kernel callbacks.
        if (completion_wake)
            completion_wake();
    }

    // Draw teardown commonly releases both the immutable packet and its
    // result. Return those credits with the command under a single lock.
    // This scope exists only during destruction, never during execution.
    // A retained packet or observer destroyed elsewhere takes the normal
    // locked path, as does any object from a different executor.
    struct CreditReturns {
        Credits* owner;
        std::size_t preparations {}, preparation_bytes {}, results {}, result_bytes {};
        Credits::Mesh mesh {};

        bool apply_locked()
        {
            owner->preparations -= preparations;
            owner->preparation_bytes -= preparation_bytes;
            owner->results -= results;
            owner->result_bytes -= result_bytes;
            if (mesh.attributes.capacity() && owner->mesh_count < owner->meshes.size())
                owner->meshes[owner->mesh_count++] = std::move(mesh);
            const bool prep = preparations && std::exchange(owner->preparation_capacity_blocked, false);
            const bool result = results && std::exchange(owner->result_capacity_blocked, false);
            return prep || result;
        }
    };
    thread_local CreditReturns* returning_credits {};

    struct PayloadCredit {
        std::shared_ptr<Credits> credits;
        std::size_t bytes {};
        Credits::Mesh recycled;

        PayloadCredit() = default;
        PayloadCredit(PayloadCredit&&) noexcept = default;
        ~PayloadCredit()
        {
            if (!credits)
                return;
            if (auto* batch = returning_credits; batch && batch->owner == credits.get()) {
                ++batch->preparations;
                batch->preparation_bytes += bytes;
                if (!batch->mesh.attributes.capacity())
                    batch->mesh = std::move(recycled);
                return;
            }
            {
                std::lock_guard lock { credits->mutex };
                if (recycled.attributes.capacity() && credits->mesh_count < credits->meshes.size())
                    credits->meshes[credits->mesh_count++] = std::move(recycled);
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
        GlesDeferredCpuRenderer* deferred_cpu { };
        GlesPrivateTargetReuse* reuse {};
        bool feedback {}, multiple_feedback {}, uniform_snapshots {}, resident_parameters {};

        // Resolve the optional fixed-renderer interfaces only when the
        // renderer changes. Compare ownership too, since addresses recycle.
        std::weak_ptr<GlesRenderer> fixed_owner;
        GlesRenderer* fixed_identity {};
        GlesProgramDestinationCapture* destination_capture {};
        GlesProgramBatchPublisher* batch_publisher {};
        void select_fixed(const std::shared_ptr<GlesRenderer>& fixed)
        {
            if (fixed_identity == fixed.get() && !fixed_owner.owner_before(fixed) &&
                !fixed.owner_before(fixed_owner))
                return;
            fixed_owner = fixed;
            fixed_identity = fixed.get();
            destination_capture = dynamic_cast<GlesProgramDestinationCapture*>(fixed.get());
            batch_publisher = dynamic_cast<GlesProgramBatchPublisher*>(fixed.get());
        }
        // FIFO-only. A pre-mutation rejection leaves the native attachment
        // at the predecessor of the rejected chain.
        struct Rejection {
            GlesRenderTargetKey target;
            std::uint64_t admitted, predecessor;
            bool bootstrap;
        };
        std::optional<Rejection> rejection;
        // The serial core can queue a clear chain before reaping any receipt.
        // Only a completed native predecessor authorizes dependent plane writes.
        std::uint64_t native_sequence {};
        // An ordinary retry has no native lease. Keep its complete image
        // under the same FIFO sequence until publication or replacement.
        struct CpuImage {
            GlesRenderTargetKey target;
            std::uint64_t sequence;
            DisplayFrame frame;
        };
        std::optional<CpuImage> fallback;
        std::shared_ptr<const CameraScanout> camera;
        GlesRenderTargetKey camera_target { };
        ProgramSampleCache samples;
#if defined(__ANDROID__)
        ProgramTargetPool<GlesProgramScratch, 2U * 1024U * 1024U> scratch_pool;
#endif
        struct Resident {
            std::shared_ptr<GlesProgramTarget> shared_target;
#if defined(__ANDROID__)
            std::shared_ptr<GlesProgramScratch> scratch;
            // Borrowed from shared_target for the lifetime of this entry.
            GlesProgramImageState* image_state {};
#endif
            bool failed { };
        };
        std::map<GlesRenderTargetKey, Resident> resident_targets;
        // Map nodes stay stable on insertion. All removals go through take().
        GlesRenderTargetKey recent_key {};
        Resident* recent {};
        Resident& destination(GlesRenderTargetKey key)
        {
            if (!recent || key != recent_key) {
                recent = &resident_targets[key];
                recent_key = key;
            }
            return *recent;
        }
        GlesRenderTargetKey sample_key {};
        const Resident* sample {};
        bool can_sample(GlesRenderTargetKey key)
        {
            if (!sample || sample_key != key) {
                const auto found = resident_targets.find(key);
                if (found == resident_targets.end())
                    return false;
                sample_key = key;
                sample = &found->second;
            }
            return !sample->failed;
        }
        auto take(GlesRenderTargetKey key)
        {
            if (key == sample_key)
                sample = nullptr;
            if (key == recent_key)
                recent = nullptr;
            return resident_targets.extract(key);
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
        enum class Emergency { None, DeferredReadback, DeferredDiscard, Flush };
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
        bool reserve_preparation(PayloadCredit& credit, std::size_t bytes,
            Credits::Mesh* next = nullptr)
        {
            if (bytes > payload_limit)
                throw std::length_error { "GLES preparation exceeds 64 MiB" };
            std::lock_guard lock { credits_->mutex };
            if (!preparation_capacity_locked(bytes))
                return false;
            ++credits_->preparations;
            credits_->preparation_bytes += bytes;
            credit.credits = credits_;
            credit.bytes = bytes;
            if (next && credits_->mesh_count && !next->attributes.capacity())
                *next = std::move(credits_->meshes[--credits_->mesh_count]);
            return true;
        }
        // Render captures live in the result allocation. Use a typed thunk
        // instead of creating and destroying a std::function on every draw.
        // Reset after publication to break the packet -> receipt cycle.
        struct RenderOps {
            bool (*run)(GlesWorkResult&);
            void (*release)(GlesWorkResult&);
        };
        template<class Execute>
        std::shared_ptr<GlesWorkResult> submit_render(std::size_t bytes,
            Execute execute, std::size_t command_bytes, Backend* error_owner)
        {
            struct RenderResult final : GlesWorkResult {
                std::optional<Execute> callback;
            };
            static constexpr RenderOps ops {
                [](GlesWorkResult& work) {
                    return (*static_cast<RenderResult&>(work).callback)(work.frame);
                },
                [](GlesWorkResult& work) { static_cast<RenderResult&>(work).callback.reset(); }
            };
            auto result = std::allocate_shared<RenderResult>(
                DrawAllocator<RenderResult> { credits_, credits_->results_storage });
            result->callback.emplace(std::move(execute));
            return submit_host(bytes, {}, command_bytes, {}, {}, {}, nullptr,
                Emergency::None, error_owner, {}, std::move(result), &ops);
        }

        std::shared_ptr<GlesWorkResult> submit_host(std::size_t bytes,
            std::function<bool(DisplayFrame&)> execute,
            std::size_t command_bytes = 0,
            std::shared_ptr<HostSurface> write_target = { },
            Scheduling scheduling = { },
            std::shared_ptr<const GlesWorkCompletion> predecessor = { },
            bool* defer_wake = nullptr, Emergency emergency = Emergency::None,
            Backend* error_owner = nullptr,
            std::span<const ProgramPublication> publications = {},
            std::shared_ptr<GlesWorkResult> result = {},
            const RenderOps* render = nullptr)
        {
            const bool flush = emergency == Emergency::Flush;
            const bool deferred_readback = emergency == Emergency::DeferredReadback;
            const bool deferred_discard = emergency == Emergency::DeferredDiscard;
            if ((emergency != Emergency::None && (command_bytes || write_target || scheduling.domain)) ||
                ((deferred_discard || flush) && bytes) || bytes > payload_limit || command_bytes > payload_limit)
                throw std::length_error { "GLES result exceeds 64 MiB" };
            if (!result)
                result = std::make_shared<GlesWorkResult>();
            std::function<void()> release_readback;
            if (deferred_readback) {
                release_readback = [credits = credits_] {
                    {
                        std::lock_guard lock { credits->mutex };
                        credits->deferred_readback = false;
                    }
                    notify_completion();
                };
            }
            // A lone native publication has the command's exact status
            // and ticket. Reuse its completion and normal write rollback.
            const bool single_publication = !bytes && !write_target && publications.size() == 1 &&
                publications.front().lifetime && publications.front().surface;
            if (single_publication) {
                write_target = publications.front().surface;
                publications = {};
            }
            Command command { 0, command_bytes,
                { result, bytes, write_target, predecessor, std::move(execute), error_owner,
                    deferred_discard ? credits_.get() : nullptr, render, single_publication },
                std::move(scheduling) };
            std::unique_lock lock { credits_->mutex };
            if (stopping_)
                return { };
            if (deferred_readback) {
                // The ARM64 deferred batch registry owns this single FIFO
                // barrier. It remains available when normal credits are full.
                if (credits_->deferred_readback)
                    throw std::logic_error { "overlapping deferred GLES readbacks" };
            } else if (deferred_discard) {
                if (credits_->deferred_discard)
                    throw std::logic_error { "overlapping deferred GLES discards" };
            } else if (!flush && !capacity_locked(bytes, command_bytes)) {
                return { };
            }
            if (next_sequence_ == 0)
                throw std::overflow_error { "GLES sequence space exhausted" };
            const auto sequence = next_sequence_;
            result->assign_sequence(sequence, weak_from_this());
            // Share the FIFO ticket, but never a sibling's terminal status.
            // The execute closure retains the batch through Work::run.
            auto& writers = command.work.writers;
            writers.reserve(publications.size());
            for (const auto& item : publications) {
                if (!item.lifetime)
                    continue;
                auto writer = std::make_unique<GlesWorkResult>();
                writer->assign_sequence(sequence, weak_from_this());
                writers.push_back({ item, std::move(writer) });
            }
            std::shared_ptr<const GlesWorkCompletion> previous;
            std::size_t claimed = 0;
            const auto rollback = [&] {
                while (claimed) {
                    auto& writer = writers[--claimed];
                    writer.item.surface->abandon_write(writer.result->completion(), std::move(writer.prior));
                }
                if (write_target)
                    write_target->abandon_write(result->completion(), std::move(previous));
            };
            if (write_target && !write_target->begin_write(result->completion(), previous, predecessor))
                return {};
            command.sequence = sequence;
            try {
                for (; claimed < writers.size(); ++claimed) {
                    auto& writer = writers[claimed];
                    if (!writer.item.surface->begin_write(writer.result->completion(), writer.prior)) {
                        rollback();
                        return {};
                    }
                }
                commands_.push_back(std::move(command));
            } catch (...) {
                rollback();
                throw;
            }
            ++next_sequence_;
            ++credits_->count;
            credits_->bytes += command_bytes;
            if (deferred_readback) {
                credits_->deferred_readback = true;
                result->release_credit = std::move(release_readback);
            } else if (deferred_discard) {
                credits_->deferred_discard = true;
            } else if (!flush) {
                ++credits_->results;
                credits_->result_bytes += bytes;
                result->arm_credit(credits_, bytes);
            }
            // Only draws and clears report asynchronous backend errors.
            // Flush, readback, compositor and maintenance work end a burst.
            if (spin_ && error_owner) {
                const auto now = std::chrono::steady_clock::now();
                burst_ = last_draw_ && now - *last_draw_ <= std::chrono::microseconds { 100 };
                last_draw_ = now;
            } else {
                burst_ = false;
                last_draw_.reset();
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
        bool awaiting_reclamation()
        {
            // This is only a scheduling hint. retain_owner still reserves
            // the slot under the queue lock before any resource is created.
            return owners_used_.load(std::memory_order_relaxed) >= owner_limit &&
                   owner_retirement_pending();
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
            ++backends_retiring_;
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
                // This is only a wake hint. run() always takes the queue
                // mutex before reading a command or deciding to sleep.
                return activity_counter_.load(std::memory_order_relaxed) != observed;
            };
            if (changed())
                return;
            // Bridge adjacent draws, then let the condition variable handle
            // longer gaps. Check the activity counter on every pause.
            constexpr auto window = std::chrono::microseconds { 35 };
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

            Credits* discard_credit { };
            const RenderOps* render {};
            bool single_publication {};
            struct PublicationWriter {
                const ProgramPublication& item;
                std::unique_ptr<GlesWorkResult> result;
                std::shared_ptr<const GlesWorkCompletion> prior {};
            };
            std::vector<PublicationWriter> writers {};

            void run()
            {
                bool success = false;
                try {
                    success = render ? render->run(*result)
                        : (!predecessor || predecessor->succeeded()) && execute(result->frame);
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
                // A waiter may immediately enqueue the next discard.
                if (discard_credit) {
                    std::lock_guard lock { discard_credit->mutex };
                    discard_credit->deferred_discard = false;
                }
                // Snapshot before the next FIFO command can overwrite it.
                for (const auto& writer : writers) {
                    const auto& item = writer.item;
                    writer.result->publish(item.succeeded,
                        item.succeeded ? item.surface->pixel_generation() : 0);
                }
                const auto& surface = single_publication ? write_target : result->frame.host_surface;
                result->publish(success, success && surface ? surface->pixel_generation() : 0);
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
#if defined(__ANDROID__) || defined(__linux__)
            pthread_setname_np(pthread_self(), "ilemu-gles");
            ilemu::prefer_android_fast_cores();
#endif
            // Driver/display initialization can take several display periods.
            // Do it with the first host graphics work, before a Guest shader
            // call has to wait for it. Reuse the same factory and worker.
            on_program_executor = true;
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
                    if (selected == commands_.begin())
                        commands_.pop_front();
                    else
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
                const GlesWorkTrace trace { command.work.error_owner ? "GLES render command" :
                    command.work.single_publication || !command.work.writers.empty() ? "GLES publication" :
                    command.work.write_target ? "Graphics surface write" : "Graphics host work" };
                command.work.run();
            }
            executing_work_sequence = 0;
            CreditReturns returned { credits_.get() };
            if (command.work.render) {
                auto* previous = std::exchange(returning_credits, &returned);
                command.work.render->release(*command.work.result);
                command.work = {};
                returning_credits = previous;
            } else
                command.work = {};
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
                result_blocked = returned.apply_locked() || credits_->result_capacity_blocked;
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
            if (!backends_retiring_.load(std::memory_order_acquire))
                return;
            const auto retired = std::erase_if(backends_, [](const auto& backend) {
                return backend->retiring.load(std::memory_order_acquire) &&
                       backend.use_count() == 1;
            });
            if (retired)
                backends_retiring_.fetch_sub(retired, std::memory_order_relaxed);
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
                    // Scan empty and ineligible slots under one acquisition.
                    for (; i < owners_.size(); ++i) {
                        const auto& entry = owners_[i];
                        if (entry && entry->retiring && !entry->failed &&
                            completed_sequence_ >= entry->through) {
                            owner = entry;
                            break;
                        }
                    }
                    if (!owner)
                        return;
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
        std::atomic_size_t owners_used_ {};
        std::size_t owners_retiring_ {};
        std::shared_ptr<Credits> credits_;
        std::condition_variable available_;
        // All FIFO mutations are serialized by the credit lock. Recycle
        // deque blocks locally instead of freeing them on the worker and
        // allocating them again on the submitting thread.
        std::pmr::unsynchronized_pool_resource command_storage_;
        std::pmr::deque<Command> commands_ { &command_storage_ };
        Command* active_command_ { };
        std::weak_ptr<const GlesRenderer> last_compositor_;
        std::uint64_t next_sequence_ { 1 }, completed_sequence_ { };
        bool stopping_ { }, maintenance_ { };
        bool waiting_ { }, assisting_ { }, wake_sent_ { };
        const bool spin_;
        bool burst_ { };
        std::optional<std::chrono::steady_clock::time_point> last_draw_;
        std::atomic_uint64_t activity_counter_ { 0 };
        std::atomic_size_t backends_retiring_ {};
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
        Execute execute, ProgramExecutor::Scheduling scheduling = { },
        std::size_t command_bytes = 0)
    {
        auto result = std::make_shared<GlesValueResult<Value>>();
        result->completion = executor->submit_host(
            bytes, [result, execute = std::move(execute)](
                       DisplayFrame&) { return execute(result->value); },
            command_bytes, { }, std::move(scheduling));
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

    constexpr std::size_t uniform_cache_limit = 64 * 1024;
    struct UniformSnapshot {
        std::uint32_t name {};
        std::size_t bytes {};
        // A strong COW handle here would force a full uniform-vector clone
        // on the next setter even after every queued draw had retired.
        std::weak_ptr<const GlesProgramState::Uniforms> values;

        bool matches(const GlesProgramDraw& draw) const
        {
            if (!bytes || name != draw.program || !draw.state)
                return false;
            const auto snapshot = values.lock();
            return snapshot && snapshot->same_snapshot(draw.state->uniforms);
        }
    };

    struct DrawPacket {
        PayloadCredit credit;
        DisplayFrame frame;
        std::shared_ptr<const DisplayFrame> retained_frame;
        bool owned_cpu_input { };
        std::uint64_t previous_sequence { };
        std::optional<HostRectangle> readback_region;
        std::shared_ptr<HostSurface> frame_input;
        std::shared_ptr<HostSurfacePresentationLease> frame_lease;
        GlesRenderTargetKey target;
        GlesProgramDraw draw;
        std::shared_ptr<const CameraScanout> camera;
        GlesRasterState raster;
        GlesPreparedTextures textures;
        SurfaceCpuReadback target_capture;
        std::shared_ptr<GlesProgramTarget> shared_target;
        GlesRenderer::ProgramTargetLoad load { GlesRenderer::ProgramTargetLoad::Preserve };
        std::uint32_t mode;

        template<class Draw>
        DrawPacket(PayloadCredit&& reservation, Draw&& input, const GlesRasterState& state)
            : credit { std::move(reservation) }, draw { std::forward<Draw>(input) }, raster { state }
        {
        }

        ~DrawPacket()
        {
            // Recycle only bounded, empty storage. No spans, guest data or
            // resource references remain live in the executor's free list.
            if (!draw.cache_uniforms || draw.attributes.capacity() > gles_abi::maximum_vertex_attributes ||
                draw.indices.capacity() > 512 || draw.indices_u32.capacity() > 512 ||
                draw.spill.capacity() > 4096)
                return;
            draw.attributes.clear();
            draw.indices.clear();
            draw.indices_u32.clear();
            draw.spill.clear();
            credit.recycled.swap(draw);
        }

        // Only accepted private producers can supply a late generation.
        // Reject before mutating an attachment, including on CPU fallback.
        bool resolve_samples()
        {
            for (auto& sample : draw.resident_samples) {
                if (sample.producer)
                    sample.generation = sample.producer->surface_generation();
                if (!sample.generation || !sample.surface ||
                    !sample.surface->work_succeeded(gles_executing_work_sequence()) ||
                    sample.surface->pixel_generation() != sample.generation)
                    return false;
            }
            return true;
        }

        const DisplayFrame& input_frame() const
        {
            return retained_frame ? *retained_frame : frame;
        }
    };

} // namespace

class GlesProgramWorker::PreparedDraw {
public:
    template<class Draw>
    PreparedDraw(PayloadCredit&& reservation, Draw&& input, const GlesRasterState& state)
        : packet { std::move(reservation), std::forward<Draw>(input), state }
    {
    }
    static ProgramPublications& pending_commits(GlesProgramWorker& worker);
    static std::shared_ptr<GlesWorkResult> publish(GlesProgramWorker& worker,
        std::shared_ptr<GlesRenderer> renderer, std::shared_ptr<ProgramPublications> batch,
        std::size_t bytes);
    std::weak_ptr<Backend> backend;
    // The FIFO keeps an alias to the packet subobject. Admission metadata
    // stays producer-only even if the worker starts before submit returns.
    DrawPacket packet;
    std::shared_ptr<GlesWorkResult> input_readback;
    bool inputs_ready { };
    std::shared_ptr<GlesRenderer> deferred_renderer;
    std::shared_ptr<HostSurface> deferred_surface;
    bool read_target { };
    TargetCapture capture { TargetCapture::Retained };
    std::size_t bytes { }, issuer { };
    std::uint64_t epoch { };
    std::shared_ptr<GlesWorkResult> accepted;
    std::shared_ptr<GlesValueResult<GlesDeferredDrawStatus>> deferred;

    static std::shared_ptr<DrawPacket> retain_packet(const std::shared_ptr<PreparedDraw>& owner)
    {
        return { owner, &owner->packet };
    }
};

namespace {
    using PreparedDraw = GlesProgramWorker::PreparedDraw;

    // Keep uncached draws in one allocation. Clear packets and cached
    // programs do not need to construct a second, empty program object.
    struct DrawWithProgram final : PreparedDraw {
        using PreparedDraw::PreparedDraw;
        GlesProgramState::Program program;
    };

    // Keep the resident-only descriptors out of ordinary draw/clear packets.
    struct DrawWithResident final : PreparedDraw {
        using PreparedDraw::PreparedDraw;
        std::array<GlesResourceStore::Texture, 2> parameters;
    };

    std::shared_ptr<GlesProgramTarget> capture_shared_program_target(
        Backend& backend, const std::shared_ptr<GlesRenderer>& fixed, DisplayFrame& baseline,
        const std::shared_ptr<HostSurface>& surface, bool inverted, GlesRenderer::ProgramTargetLoad load,
        bool allow_reuse, Backend::Resident* fused = nullptr)
    {
        auto& fixed_renderer = *fixed;
        // Texture capture precedes destination capture. Drop only the cache's
        // immutable reference. Actual readers (including feedback aliases)
        // and GPU submissions still pin the allocation in the Vulkan pool.
        if (fixed_renderer.program_target_api() == GlesProgramTarget::Api::AndroidHardwareBuffer) {
            backend.samples.erase(surface.get());
#if defined(__ANDROID__)
            backend.select_fixed(fixed);
            if (auto* capture = backend.destination_capture) {
                const auto size = surface->descriptor();
                const bool scratch = fused && size.kind == PerfSurfaceKind::GlesRenderTarget &&
                    std::uint64_t { size.width } * size.height <= 2U * 1024U * 1024U;
                // A preserve load with a canonical GPU image first tries
                // its exact AHB. Don't evict an unrelated scratch receipt
                // just to throw it away when that handback succeeds.
                const bool fresh = scratch && surface->initial_zero_fill();
                if (scratch && (load == GlesRenderer::ProgramTargetLoad::Overwrite || fresh)) {
                    fused->scratch = backend.scratch_pool.take(size.width, size.height);
                    // A fresh private attachment can die on this FIFO without
                    // ever crossing into Vulkan. Keep exact AHB pool hits and
                    // all nonzero preserve loads on the normal path.
                    if (!fused->scratch && fresh && allow_reuse && backend.reuse && inverted) {
                        if (auto local = backend.reuse->recycle_private_target(fixed_renderer,
                                surface, inverted, load == GlesRenderer::ProgramTargetLoad::Overwrite))
                            return local;
                    }
                }
                return capture->capture_destination(surface, inverted, load, baseline,
                    scratch ? &fused->scratch : nullptr);
            }
#else
            static_cast<void>(baseline);
#endif
            // Without the Android destination interface, never enter the
            // FD recycling path below with an unclassified preserve load.
            return fixed_renderer.capture_program_target(surface, inverted, load);
        }
        if (auto* reuse = allow_reuse ? backend.reuse : nullptr) {
            auto reused = reuse->reusable_private_target(fixed_renderer, *surface, inverted);
            if (!reused && fused && surface->descriptor().kind == PerfSurfaceKind::GlesRenderTarget)
                reused = reuse->recycle_private_target(fixed_renderer, surface, inverted,
                    load == GlesRenderer::ProgramTargetLoad::Overwrite);
            if (reused) {
                ++frame_work.reused;
                performance_counters().record_gles_sync(PerfGlesSync::TargetReused);
                return reused;
            }
        }
        return fixed_renderer.capture_program_target(surface, inverted, load);
    }

    // Logical payload bytes, including container entries. Check before any
    // snapshot allocation. One producer preparation packet can coexist with
    // the bounded queued/running set; neither can grow without a fixed limit.
    std::size_t payload_bytes(const DisplayFrame& frame,
        const GlesProgramDraw& draw, const GlesRasterState& raster,
        bool read_target, GlesProgramWorker::TargetCapture capture, const UniformSnapshot* cached,
        std::size_t& uniform_bytes, std::size_t& borrowed_bytes,
        std::span<const std::uint32_t> textures, bool resident_only)
    {
        std::size_t bytes = resident_only ? sizeof(DrawWithResident) : sizeof(PreparedDraw);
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
            // Private FIFO targets retain zero output pixels on CPU (result_bytes=0)
            // and execute serially on the worker, so only charge actual input pixels.
            if (capture == GlesProgramWorker::TargetCapture::PrivateFifo) {
                add(sizeof(std::uint32_t), frame.pixels.size());
            } else {
                add(sizeof(std::uint32_t), std::max(frame.pixels.size(),
                                               static_cast<std::size_t>(pixels)));
                add(sizeof(std::uint32_t), static_cast<std::size_t>(pixels));
            }
        } else {
            add(sizeof(std::uint32_t), frame.pixels.size());
        }
        add(sizeof(GlesProgramDraw::FeedbackSample), draw.feedback_samples.size());
        add(sizeof(GlesProgramDraw::DeferredSample), draw.deferred_samples.size());
        add(sizeof(GlesProgramDraw::ResidentSample), draw.resident_samples.size());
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
            const auto padding = (4U - (size & 3U)) & 3U;
            add(1, size);
            add(1, padding);
            if (!attribute.buffer.empty())
                borrowed_bytes += size + padding;
        }
        for (const auto& buffer : draw.uniform_buffers) {
            add(sizeof(buffer));
            add(1, buffer.data.size());
            add(1, buffer.block.size());
        }
        if (cached && cached->matches(draw)) {
            uniform_bytes = cached->bytes;
            add(1, uniform_bytes);
        } else if (draw.state && !draw.state->uniforms.empty()) {
            const auto before = bytes;
            if (!cached)
                add(sizeof(GlesProgramState::Program) + 2 * sizeof(void*));
            for (const auto& [location, uniform] : draw.state->uniforms) {
                static_cast<void>(location);
                add(sizeof(uniform) + 4 * sizeof(void*));
                add(1, uniform.name.size());
                add(sizeof(float), uniform.values.size());
                add(sizeof(std::int32_t), uniform.integers.size());
                add(sizeof(std::uint32_t), uniform.unsigned_values.size());
            }
            uniform_bytes = bytes - before;
        }
        if (!resident_only && raster.resources && !textures.empty())
            add(1, GlesPreparedTextures::payload_bytes(
                       *raster.resources, textures, payload_limit, &draw));
        return bytes;
    }

    template<class Draw>
    std::shared_ptr<PreparedDraw> snapshot(ProgramExecutor& executor, std::size_t bytes,
        Credits::Mesh* next, const DisplayFrame& frame, GlesRenderTargetKey target,
        Draw&& draw, std::uint32_t mode, const GlesRasterState& raster, const SurfaceStore& surfaces,
        bool native_display_input, bool copy_pixels,
        UniformSnapshot* cached, std::size_t uniform_bytes, std::size_t borrowed_bytes,
        std::size_t texture_count, bool resident_only)
    {
        // Reserve before allocation or moving the caller's mesh. Construct
        // the draw and raster directly in their final storage. In particular
        // do not zero an empty inline vertex block just to overwrite it.
        PayloadCredit reservation;
        if (!executor.reserve_preparation(reservation, bytes, next))
            return {};
        static const GlesProgramState::Program empty;
        const auto* uniforms = &empty;
        std::shared_ptr<PreparedDraw> prepared;
        std::span<GlesResourceStore::Texture> params;
        if (resident_only) {
            auto owned = std::allocate_shared<DrawWithResident>(
                DrawAllocator<DrawWithResident> { reservation.credits, reservation.credits->resident },
                std::move(reservation), std::forward<Draw>(draw), raster);
            params = std::span { owned->parameters }.first(texture_count);
            prepared = std::move(owned);
        } else if (uniform_bytes && !cached) {
            auto owned = std::make_shared<DrawWithProgram>(
                std::move(reservation), std::forward<Draw>(draw), raster);
            owned->program.uniforms = owned->packet.draw.state->uniforms;
            uniforms = &owned->program;
            prepared = std::move(owned);
        } else {
            prepared = std::allocate_shared<PreparedDraw>(
                DrawAllocator<PreparedDraw> { reservation.credits, reservation.credits->prepared },
                std::move(reservation), std::forward<Draw>(draw), raster);
        }
        auto* packet = &prepared->packet;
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
        if (copy_pixels)
            packet->frame.pixels = frame.pixels;
        packet->target = target;
        packet->mode = mode;
        packet->draw.freeze_attributes(borrowed_bytes);
        if (cached && uniform_bytes) {
            packet->draw.uniform_snapshot = packet->draw.state->uniforms;
            if (uniform_bytes <= uniform_cache_limit) {
                const std::shared_ptr<const GlesProgramState::Uniforms> snapshot {
                    prepared, &*packet->draw.uniform_snapshot };
                *cached = { packet->draw.program, uniform_bytes, snapshot };
            }
        } else
            packet->draw.uniform_snapshot.reset();
        packet->draw.state = uniforms;
        packet->draw.frozen_texture_count = static_cast<std::uint8_t>(texture_count);
        packet->draw.resident_parameters = {};
        if (resident_only) {
            // Only EGL consumes these descriptors. Never pin the source
            // storage or copy guest levels for an ordered resident read.
            for (std::size_t i = 0; i < texture_count; ++i) {
                const auto name = packet->draw.textures[i];
                if (!name)
                    continue;
                const auto* source = raster.resources->texture(name);
                if (!source)
                    continue;
                static_cast<GlesResourceStore::TextureParameters&>(params[i]) = *source;
                params[i].name = name;
                params[i].target = source->target;
            }
            packet->draw.resident_parameters = params;
        } else if (raster.resources && texture_count) {
            packet->textures = GlesPreparedTextures { *raster.resources,
                std::span { packet->draw.textures }.first(texture_count), surfaces, &packet->draw };
        }
        packet->raster.resources = &packet->textures.resources();
#if defined(__ANDROID__)
        auto& frozen = packet->draw;
        frozen.generation_cached_units = 0;
        for (std::size_t unit = 0; unit < std::min(texture_count, frozen.sampled_images.size()); ++unit) {
            if (!frozen.textures[unit] || frozen.resident_sample_targets[unit] != GlesRenderTargetKey{})
                continue;
            const auto* texture = packet->textures.resources().texture(frozen.textures[unit]);
            if (!texture || texture->levels.size() != 1)
                continue;
            const auto& image = texture->levels.begin()->second;
            if (!image.host_surface || !image.argb_generation || image.argb_generation != image.host_generation)
                continue;
            if (image.surface_id) {
                const auto backing = surfaces.provenance(*image.surface_id);
                if (!backing || backing->client_memory)
                    continue;
            }
            frozen.generation_cached_units |= 1U << unit;
        }
#endif
        return prepared;
    }

    // Accept straight-line local initializers before the sole ES2 output.
    // No helper bodies, macros, comments, other built-ins or extra outputs.
    // A comparison in place of the assignment must not pass this check.
    std::string_view single_fragment_assignment(std::string_view source)
    {
        const auto body = source.find('{');
        if (body == source.npos || source.find_first_of("#/\\\r") != source.npos ||
            source.find('\0') != source.npos || source.find("gl_") < body ||
            source.find("discard") != source.npos)
            return {};
        shader::Cursor cursor { source.substr(body + 1) };
        for (;;) {
            auto local = cursor;
            local.spaces();
            local.precision();
            const auto type = local.word();
            if (type != "vec4" && type != "vec3" && type != "vec2" && type != "float")
                break;
            if (!local.spaces() || local.word().empty() || !local.token("="))
                return {};
            const auto end = local.rest.find_first_of(";{}");
            if (end == local.rest.npos || local.rest[end] != ';' ||
                local.rest.substr(0, end).find("gl_") != source.npos)
                return {};
            local.rest.remove_prefix(end + 1);
            cursor = local;
        }
        if (!cursor.token("gl_FragColor") && !(cursor.token("gl_FragData") &&
                cursor.token("[") && cursor.token("0") && cursor.token("]")))
            return {};
        if (!cursor.token("=") || cursor.take("=") || cursor.rest.find("gl_") != source.npos)
            return {};
        const auto end = cursor.rest.find_first_of(";{}");
        if (end == cursor.rest.npos || cursor.rest[end] != ';')
            return {};
        const auto expression = cursor.rest.substr(0, end);
        cursor.rest.remove_prefix(end + 1);
        if (!cursor.token("}"))
            return {};
        cursor.spaces();
        return cursor.rest.empty() ? expression : std::string_view {};
    }

    // For a linked vec4 constructor, a final scalar literal supplies alpha.
    // Require the entire RHS, so a later multiply or swizzle cannot undo it.
    bool literal_opaque_alpha(std::string_view expression)
    {
        shader::Cursor cursor { expression };
        if (!cursor.token("vec4") || !cursor.token("("))
            return false;
        std::size_t argument = 0;
        unsigned depth = 0;
        for (std::size_t i = 0; i < cursor.rest.size(); ++i) {
            const auto c = cursor.rest[i];
            if (c == '(')
                ++depth;
            else if (c == ',' && !depth)
                argument = i + 1;
            else if (c == ')') {
                if (depth) {
                    --depth;
                    continue;
                }
                shader::Cursor alpha { cursor.rest.substr(argument) };
                if (!alpha.number("1") || !alpha.token(")"))
                    return false;
                alpha.spaces();
                return alpha.rest.empty();
            }
        }
        return false;
    }
} // namespace

bool GlesProgramDraw::overwrites_color(const DisplayFrame& frame,
    std::uint32_t mode, const GlesRasterState& raster) const
{
    if (!frame.width || !frame.height || primary_slot || !color_outputs.empty() ||
        !feedback_samples.empty() || std::ranges::find(raster.color_mask, false) != raster.color_mask.end())
        return false;
    const auto& box = raster.scissor_box;
    if (raster.scissor_enabled && (box[0] > 0 || box[1] > 0 ||
            std::int64_t { box[0] } + box[2] < frame.width ||
            std::int64_t { box[1] } + box[3] < frame.height))
        return false;
    if (clear_argb)
        return true; // glClear ignores viewport and fragment tests.
    const bool triangles = mode == gles_abi::triangles;
    const bool strip = mode == gles_abi::triangle_strip;
    const auto quad_vertices = triangles ? 6U : 4U;
    // Some CA passes leave blending enabled with copy factors. Both
    // channels must be independent of the destination, including alpha.
    const auto copy_blend = [&](bool opaque) {
        const auto replaces = [opaque](std::uint32_t source, std::uint32_t destination, bool alpha) {
            // Source-only modulation still replaces the old pixels. Never
            // admit DST_* or SRC_ALPHA_SATURATE as a source factor.
            const bool independent = source == gles_abi::one || source == gles_abi::source_alpha ||
                source == gles_abi::one_minus_source_alpha || source == gles_abi::source_color ||
                source == gles_abi::one_minus_source_color;
            return independent && (destination == gles_abi::zero ||
                (opaque && (destination == gles_abi::one_minus_source_alpha ||
                    (alpha && destination == gles_abi::one_minus_source_color))));
        };
        const auto arithmetic = [](std::uint32_t equation) {
            return equation == gles_abi::func_add || equation == gles_abi::func_subtract ||
                equation == gles_abi::func_reverse_subtract;
        };
        return replaces(raster.blend_source, raster.blend_destination, false) &&
            (!raster.blend_alpha || replaces((*raster.blend_alpha)[0], (*raster.blend_alpha)[1], true)) &&
            arithmetic(raster.blend_equation_rgb) && arithmetic(raster.blend_equation_alpha);
    };
    // A stencil-writing pass can still paint every pixel. Require consistent
    // draw/raster state and no rejecting comparison on either face.
    const bool stencil_rejects = stencil_test != raster.stencil_test ||
        (stencil_test && stencil_attachment &&
            (raster.stencil_func_front != gles_abi::always || raster.stencil_func_back != gles_abi::always));
    if (!state || state->interface_profile.framebuffer_fetch ||
        (!triangles && !strip && mode != gles_abi::triangle_fan) ||
        instance_count != 1 || vertex_count < quad_vertices ||
        (!indices.empty() && !indices_u32.empty()) || (depth_test && depth_function != gles_abi::always) ||
        (raster.depth.test && raster.depth.function != gles_abi::always) ||
        stencil_rejects || (raster.blend_enabled && !copy_blend(true)) || raster.cull_enabled ||
        raster.alpha_test.function != gles_abi::always || raster.viewport_x ||
        raster.viewport_y || raster.viewport_width != frame.width ||
        raster.viewport_height != frame.height)
        return false;
    auto position = state->draw_attributes.position;
    bool direct_position = false;
    const bool need_opaque = raster.blend_enabled && !copy_blend(state->interface_profile.opaque_texture_copy);
    if (!state->interface_profile.unconditional_color_write || need_opaque) {
        // ES2 has two spellings for the sole output. Reuse the strict shader
        // proof (including highp position, directives and discard exclusions)
        // for filtered gl_FragColor expressions. Never infer coverage from
        // a sampler name, filter profile or the texture's alpha.
        constexpr std::string_view output = "gl_FragColor";
        const auto& source = state->fragment_source;
        if (source.size() + state->vertex_source.size() > shader::max_source_bytes)
            return false;
        // Repeated passes normally share a program. Key by exact sources
        // so a relink or recycled guest name cannot inherit an old proof.
        struct Proof {
            std::string vertex, fragment;
            bool writes {};
            std::string clip_attribute;
            bool matrix {}, opaque {};
        };
        static thread_local Proof last;
        if (last.fragment != source || last.vertex != state->vertex_source) {
            last = { state->vertex_source, source, false, {}, false, false };
            const auto expression = single_fragment_assignment(source);
            last.opaque = literal_opaque_alpha(expression);
            const auto pos = source.find(output);
            if (pos != source.npos && source.find(output, pos + output.size()) == source.npos &&
                source.find("gl_FragData") == source.npos) {
                auto normalized = source;
                normalized.replace(pos, output.size(), "gl_FragData[0]");
                last.writes = shader::cached_profile(last.vertex, normalized)->unconditional_color_write;
            }
            // Color-only and alternate textured quads need not declare the
            // compositor's exact texcoord0_0 expression.
            // Reject preprocessing, comments, helpers and all extra statements.
            // The position verifier checks declarations, control flow, scope
            // and writes independently of attribute names or binding indices.
            if (!last.writes && !expression.empty()) {
                if (const auto clip = gles_clip_position_attribute(last.vertex)) {
                    last.clip_attribute = clip->name;
                    last.matrix = clip->matrix_position;
                }
            }
        }
        if (need_opaque && !last.opaque)
            return false;
        if (!state->interface_profile.unconditional_color_write && !last.writes) {
            const auto found = state->attributes.find(last.clip_attribute);
            if (last.clip_attribute.empty() || found == state->attributes.end())
                return false;
            position = found->second;
            direct_position = !last.matrix;
        }
    }
    const auto* uniform = state->uniform_at(state->draw_uniforms.vertex_matrix);
    if (!position || (!direct_position && (!uniform || uniform->name != "vertex_matrix" ||
            uniform->type != 0x8b5cU || uniform->values.size() != 16 ||
            state->interface_profile.position_attribute != "vertex_position")))
        return false;
    // Some GPUs flush subnormal operands to zero. A large operand on the
    // other side of the multiply can make this a coverage-sized error.
    const auto supported = [](float v) {
        return std::isfinite(v) && std::fpclassify(v) != FP_SUBNORMAL;
    };
    static constexpr std::array<float, 16> identity { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const auto m = direct_position ? std::span<const float> { identity } : std::span<const float> { uniform->values };
    // Affine XY only. A constant orthographic Z translation must stay
    // inside the clip volume. Perspective and Z-dependent XY are excluded.
    const bool exchanged = std::abs(static_cast<double>(m[1]) * m[4]) >
        std::abs(static_cast<double>(m[0]) * m[5]);
    for (unsigned i = 0; i < 16; ++i) {
        const bool xy = i == 0 || i == 1 || i == 4 || i == 5;
        if (!supported(m[i]) || (i == 14 && std::abs(m[i]) > 1) ||
            (!xy && i != 10 && i != 12 && i != 13 && i != 14 && m[i] != (i == 15 ? 1.F : 0.F)))
            return false;
    }
    const auto a = std::ranges::find(attributes, *position,
        &Attribute::location);
    if (a == attributes.end() || a->size < 2 || a->size > 4 ||
        a->integer || a->divisor ||
        (a->type != gles_abi::float_type && a->type != gles_abi::half_float &&
            a->type != gles_abi::unsigned_short && a->type != gles_abi::unsigned_byte &&
            (a->normalized || (a->type != gles_abi::short_type && a->type != gles_abi::byte))) ||
        std::any_of(std::next(a), attributes.end(),
            [&](const auto& other) { return other.location == a->location; }))
        return false;
    const auto width = gles_vertex_width(a->type, a->size);
    const auto stride = a->stride ? a->stride : width;
    const auto bytes = bytes_for(*a);
    if (!width || stride < width || bytes.size() < width ||
        (!indices.empty() && indices.size() != vertex_count) ||
        (!indices_u32.empty() && indices_u32.size() != vertex_count))
        return false;

    // Test the first two triangles, including reordered indices and seam
    // vertices. Once they replace every pixel, subsequent primitives in
    // the same batch cannot reintroduce the original destination.
    using Order = std::array<unsigned, 6>;
    const Order order = triangles ? Order { 0, 1, 2, 3, 4, 5 }
        : strip ? Order { 0, 1, 2, 2, 1, 3 } : Order { 0, 1, 2, 0, 2, 3 };
    std::array<std::array<float, 4>, 6> p {};
    const auto quad = std::span { p }.first(quad_vertices);
    for (unsigned i = 0; i < quad_vertices; ++i) {
        const auto index = !indices.empty() ? indices[i] : !indices_u32.empty() ? indices_u32[i] : i;
        if (index > (bytes.size() - width) / stride)
            return false;
        p[i][3] = 1;
        const auto vertex = bytes.subspan(std::size_t { index } * stride, width);
        if (a->type == gles_abi::float_type)
            std::memcpy(p[i].data(), vertex.data(), width);
        else if (!decode_gles_vertex(vertex, std::span { p[i] }.first(a->size), a->type, a->normalized))
            return false;
        // Only exact UNORM endpoints and normal half values are portable
        // across vertex fetch implementations.
        if (a->type == gles_abi::half_float) {
            if (std::ranges::any_of(p[i], [](float v) { return v != 0 && std::abs(v) < 0x1p-14F; }))
                return false;
        } else if (a->normalized && a->type != gles_abi::float_type &&
            std::ranges::any_of(p[i], [](float v) { return v != 0 && v != 1; }))
            return false;
        if (p[i][3] != 1 || !std::ranges::all_of(p[i], supported))
            return false;
        // Screen-space layers may carry a depth. With no Z contribution
        // to XY or W, clipping is the only way it can affect coverage.
        if (m[10] != 0 && p[i][2] != 0) {
            const double z = static_cast<double>(m[10]) * p[i][2];
            const double margin = std::abs(m[10]) == 1 && m[14] == 0
                ? 0 : (1 + std::abs(z) + std::abs(m[14])) / 4096;
            if (std::abs(z + m[14]) + margin > 1)
                return false;
        }
    }
    for (unsigned axis = 0; axis < 2; ++axis) {
        const auto input = exchanged ? 1U - axis : axis;
        const auto [lo, hi] = std::ranges::minmax(quad,
            { }, [input](const auto& v) { return v[input]; });
        const double scale = m[input * 4 + axis], offset = m[12 + axis];
        const auto [a0, a1] =
            std::minmax({ lo[input] * scale, hi[input] * scale });
        // Bound both endpoints of each opposite edge, not just the
        // projected bounding box. A rotated box can leave corners uncovered.
        const auto other = 1U - input;
        const double cross = m[other * 4 + axis];
        double shift = 0;
        if (cross != 0)
            for (const auto& v : quad)
                shift = std::max(shift, std::abs(cross * v[other]));
        // Unit scale without translation is exact. For bounded pixel-space
        // projections budget highp rounding in the multiply and add. Keep
        // the wider error bound for arbitrary scales and cancellation.
        const double magnitude = std::max(std::abs(a0), std::abs(a1));
        const bool unit_square = std::abs(scale) == 2 && std::abs(offset) == 1 &&
            lo[input] == 0 && hi[input] == 1;
        const bool centered = offset == 0 && a0 == -a1;
        const bool orthographic = shift == 0 && magnitude <= 2.01 &&
            (centered || (std::abs(offset) == 1 && (a0 == 0 || a1 == 0))) && std::abs(scale) <= 2 &&
            std::max(std::abs(lo[input]), std::abs(hi[input])) <= 16384;
        const double margin = shift == 0 && (unit_square || (std::abs(scale) == 1 && offset == 0))
            ? 0 : shift + (1 + magnitude + shift + std::abs(offset)) / (orthographic ? 32768 : 4096);
        const double inset = 0.25 / (axis ? frame.height : frame.width);
        if (magnitude > 65536 || std::abs(offset) > 65536 || a0 + offset + margin > -1 + inset ||
            a1 + offset - margin < 1 - inset)
            return false;
        for (unsigned i = 0; i < quad_vertices; ++i)
            if (p[i][input] != lo[input] && p[i][input] != hi[input])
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
    if (release_credit)
        release_credit();
    if (!credits_)
        return;
    if (auto* batch = returning_credits; batch && batch->owner == credits_.get()) {
        ++batch->results;
        batch->result_bytes += credit_bytes_;
        return;
    }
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

bool GlesRendererOwner::awaiting_reclamation() const
{
    return state_->executor && state_->executor->awaiting_reclamation();
}

bool GlesRendererOwner::retirement_pending()
{
    return shared_executor()->owner_retirement_pending();
}

std::uint64_t gles_completion_generation()
{
    return completion_generation.load();
}
void notify_gles_capacity_available()
{
    notify_completion();
}
void set_gles_completion_wake(std::function<void()> wake)
{
    std::lock_guard lock { wake_mutex };
    completion_wake = std::move(wake);
    completion_wake_registered.store(static_cast<bool>(completion_wake));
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
    auto credit = std::make_shared<PayloadCredit>();
    return shared_executor()->reserve_preparation(*credit, bytes) ? credit : nullptr;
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

bool gles_on_program_executor() noexcept
{
    return on_program_executor;
}

std::uint64_t gles_executing_work_sequence()
{
    return executing_work_sequence;
}

struct GlesProgramWorker::PrivateTarget {
    std::shared_ptr<GlesRenderer> renderer;
    std::shared_ptr<HostSurface> surface;
    std::shared_ptr<void> lifetime;
    bool allow_cpu_fallback {};
    bool capture_native {};
};

struct GlesProgramWorker::State {
    std::shared_ptr<ProgramExecutor> executor { shared_executor() };
    std::shared_ptr<Backend> backend { std::make_shared<Backend>() };
    std::string name;
    GlesProgramTarget::Identity target;
    bool published { }, initialized { }, dirty { };
    // The same compact name range as the GLI producer. This tracks host
    // executables independently of the guest's link/delete state.
    std::array<std::uint32_t, 32> linked_mask {};
    std::set<std::uint32_t> large_linked;
    // Direct-mapped and bounded independently of the number of programs.
    // Every packet is still charged its full logical uniform payload.
    std::array<UniformSnapshot, 8> uniform_cache {};
    Credits::Mesh next_mesh;
    struct Pending {
        std::uint64_t sequence;
        std::size_t issuer;
        std::uint64_t epoch;
        std::shared_ptr<const GlesWorkCompletion> completion;
        GlesRenderTargetKey captured_target {};
        // Keep a producer-side COW reference until reap acquires Ready.
        // use_count() alone does not synchronize a setter with the last
        // renderer read when the worker drops its packet concurrently.
        GlesProgramState::Uniforms uniforms {};
    };
    std::pmr::unsynchronized_pool_resource pending_storage;
    std::pmr::deque<Pending> pending { &pending_storage };
    // Core-only. At most one readback batch can await a store commit.
    ProgramPublications pending_commits;
    std::set<std::size_t> errors;
    std::map<std::size_t, std::uint64_t> epochs;

    template <typename Draw>
    std::shared_ptr<PreparedDraw> prepare(const DisplayFrame&, GlesRenderTargetKey,
        Draw&&, std::uint32_t, const GlesRasterState&, std::size_t, std::size_t&,
        bool, bool, TargetCapture, const SurfaceStore&, std::vector<std::uint32_t>*,
        std::uint64_t, std::shared_ptr<const DisplayFrame>);

    void reap()
    {
        while (!pending.empty()) {
            auto& entry = pending.front();
            // A successful acquire also proves readiness. If the worker
            // completes between probes, recheck success after observing Ready.
            if (!entry.completion->succeeded()) {
                if (!entry.completion->ready())
                    break;
                if (!entry.completion->succeeded() && entry.epoch == epochs.at(entry.issuer))
                    errors.insert(entry.issuer);
            }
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
            backend->deferred_cpu = dynamic_cast<GlesDeferredCpuRenderer*>(backend->renderer.get());
            backend->reuse = dynamic_cast<GlesPrivateTargetReuse*>(backend->renderer.get());
            if (backend->renderer) {
                backend->renderer->use_dedicated_thread();
                backend->uniform_snapshots = backend->renderer->supports_uniform_snapshots();
                backend->resident_parameters = backend->renderer->supports_resident_parameters();
                backend->feedback = backend->renderer->supports_feedback_samples(false);
                backend->multiple_feedback = backend->renderer->supports_feedback_samples(true);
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

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_completion(
    const GlesProgramWorker* worker, std::shared_ptr<GlesRenderer> fixed,
    std::vector<std::shared_ptr<const GlesWorkCompletion>> dependencies, bool prior_failure)
{
    auto backend = worker ? worker->state_->backend : nullptr;
    auto executor = worker ? worker->state_->executor : shared_executor();
    auto result = executor->submit_host(0, [backend = std::move(backend), fixed = std::move(fixed),
        dependencies = std::move(dependencies), prior_failure](DisplayFrame&) {
        // A host draw ticket means commands were issued. Only the native
        // boundaries prove completion, including a still-resident EGL batch.
        const bool program_ok = !backend || !backend->renderer || backend->renderer->finish_commands();
        auto encoder = fixed->create_command_encoder();
        const bool fixed_ok = encoder && encoder->finish(PerfSubmitReason::GlesSync);
        return program_ok && fixed_ok && !prior_failure &&
            std::ranges::all_of(dependencies, &GlesWorkCompletion::succeeded);
    });
    if (result && worker)
        worker->state_->dirty = false;
    return result;
}

bool GlesProgramWorker::needs_flush() const { return state_->dirty; }

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_flush()
{
    // A zero-payload boundary must still fit after the final ordinary credit.
    // At most one per admitted draw, and it counts against future admissions.
    if (!state_->dirty)
        return {};
    auto result = state_->executor->submit_host(0, [backend = state_->backend](DisplayFrame&) {
        const GlesWorkTrace trace { "EGL flush" };
        return backend->renderer->flush_commands();
    }, 0, {}, {}, {}, nullptr, ProgramExecutor::Emergency::Flush);
    if (result)
        state_->dirty = false;
    return result;
}

bool GlesProgramWorker::supports_feedback_samples(bool multiple) const noexcept
{
    return state_->initialized && (multiple ? state_->backend->multiple_feedback : state_->backend->feedback);
}

bool GlesProgramWorker::supports_deferred_cpu_draws() const noexcept
{
    // Initialization publishes the backend once before the serial core calls
    // complete_initialization. Different backend types keep their old path.
    return state_->initialized && state_->backend->deferred_cpu;
}

bool GlesProgramWorker::sampled_by(const GlesProgramDraw& draw) const
{
    return std::ranges::any_of(draw.deferred_samples,
        [&](const auto& sample) { return sample.producer == state_->backend; });
}

bool GlesProgramWorker::sample_deferred(GlesProgramDraw& draw, std::size_t unit,
    GlesSamplerState sampler, const GlesProgramWorker& producer, GlesRenderTargetKey key,
    std::uint64_t sequence, std::uint32_t width, std::uint32_t height, bool inverted) const
{
    if (unit >= draw.samplers.size() || !sequence || !supports_deferred_cpu_draws() ||
        !producer.supports_deferred_cpu_draws() || state_->executor != producer.state_->executor ||
        (sampler.min_filter != gles_abi::nearest && sampler.min_filter != gles_abi::linear) ||
        sampler.max_anisotropy != 1.0F)
        return false;
    const auto& backend = producer.state_->backend;
    auto lease = backend->deferred_cpu->lease_texture(*state_->backend->deferred_cpu,
        key, sequence, width, height, inverted, draw);
    if (!lease)
        return false;
    draw.deferred_samples.push_back({ unit, sampler, backend, std::move(lease) });
    return true;
}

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

std::shared_ptr<GlesValueResult<GlesProgramWorker::CompileResult>>
GlesProgramWorker::enqueue_compile(std::uint32_t shader_type, std::string_view source,
    std::uint32_t priority)
{
    if (!initialized())
        return { };
    if (source.size() > gles_abi::maximum_shader_source_bytes)
        throw std::length_error { "GLES shader source exceeds its storage limit" };
    constexpr auto result_bytes = sizeof(CompileResult) +
        GlesProgramRenderer::maximum_compile_log_bytes;
    return submit_value<CompileResult>(state_->executor, result_bytes,
        [backend = state_->backend, shader_type, source = std::string { source }](
            CompileResult& value) {
            if (!backend->renderer)
                return false;
            auto compiled = backend->renderer->compile(shader_type, source);
            if (!compiled || compiled->log.size() > GlesProgramRenderer::maximum_compile_log_bytes)
                return false;
            value = std::move(*compiled);
            return true;
        }, { state_->backend, priority }, source.size());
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
    invalidate_uniforms(program);
    if (program / 32 < state_->linked_mask.size()) {
        auto& word = state_->linked_mask[program / 32];
        const auto bit = 1U << (program % 32);
        word = present ? word | bit : word & ~bit;
    } else if (present)
        state_->large_linked.insert(program);
    else
        state_->large_linked.erase(program);
}

void GlesProgramWorker::invalidate_uniforms(std::uint32_t program)
{
    auto& slot = state_->uniform_cache[program % state_->uniform_cache.size()];
    if (slot.name == program)
        slot = {};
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
void GlesProgramWorker::reuse_mesh(GlesProgramDraw& draw)
{
    state_->next_mesh.swap(draw);
}

bool GlesProgramWorker::contains(std::uint32_t program) const
{
    if (program / 32 < state_->linked_mask.size())
        return (state_->linked_mask[program / 32] & (1U << (program % 32))) != 0;
    return state_->large_linked.contains(program);
}
std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::prepare_draw(const DisplayFrame& frame,
    GlesRenderTargetKey target, GlesProgramDraw&& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, std::size_t& bytes,
    bool read_target, bool native_target, const SurfaceStore& surfaces, TargetCapture capture)
{
    if (capture == TargetCapture::Retained)
        return state_->prepare(frame, target, std::move(draw), mode, raster, issuer,
            bytes, read_target, native_target, capture, surfaces, nullptr, 0, {});
    return prepare_draw(frame, target, std::as_const(draw), mode, raster, issuer,
        bytes, read_target, native_target, surfaces, capture);
}

std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::prepare_draw(const DisplayFrame& frame,
    GlesRenderTargetKey target, const GlesProgramDraw& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, std::size_t& bytes,
    bool read_target, bool native_target, const SurfaceStore& surfaces, TargetCapture capture)
{
    if (capture == TargetCapture::PrivateFifo && !(read_target && native_target))
        throw std::invalid_argument { "private FIFO requires a native read target" };
    auto prepared = prepare_draw_impl(frame, target, draw, mode, raster, issuer,
        bytes, read_target, native_target, capture, surfaces, nullptr);
    // Texture capture requirements are known only after freezing inputs.
    // A split readback must hold full credit before the packet escapes.
    if (capture == TargetCapture::PrivateFifo && prepared && !can_capture_private_target(*prepared)) {
        prepared.reset();
        return prepare_draw_impl(frame, target, draw, mode, raster, issuer,
            bytes, read_target, native_target, TargetCapture::Retained, surfaces, nullptr);
    }
    return prepared;
}

std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::prepare_cpu_draw(DisplayFrame& frame,
    GlesRenderTargetKey target, const GlesProgramDraw& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, const SurfaceStore& surfaces,
    std::uint64_t previous_sequence)
{
    std::size_t bytes {};
    return prepare_draw_impl(frame, target, draw, mode, raster, issuer,
        bytes, false, false, TargetCapture::Retained, surfaces, &frame.pixels, previous_sequence);
}

std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::prepare_cpu_draw(const std::shared_ptr<const DisplayFrame>& frame,
    GlesRenderTargetKey target, const GlesProgramDraw& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, const SurfaceStore& surfaces,
    std::uint64_t previous_sequence, std::size_t* payload_size)
{
    if (!frame || frame->host_surface || frame->read_pixels || frame->presentation_lease)
        throw std::invalid_argument { "invalid retained GLES image" };
    std::size_t bytes {};
    return prepare_draw_impl(*frame, target, draw, mode, raster, issuer,
        payload_size ? *payload_size : bytes, false, false, TargetCapture::Retained, surfaces, nullptr, previous_sequence, frame);
}

std::span<const std::uint32_t> GlesProgramWorker::cpu_draw_baseline(
    const PreparedDraw& draw)
{
    return draw.packet.input_frame().pixels;
}

std::optional<HostRectangle> GlesProgramWorker::cpu_draw_readback_region(
    const PreparedDraw& draw)
{
    return draw.packet.readback_region;
}

std::vector<std::uint32_t> GlesProgramWorker::take_cpu_draw_baseline(
    PreparedDraw& draw)
{
    if (draw.packet.retained_frame)
        return draw.packet.retained_frame->pixels;
    return std::move(draw.packet.frame.pixels);
}

std::shared_ptr<const DisplayFrame> GlesProgramWorker::take_retained_cpu_draw_baseline(
    PreparedDraw& draw)
{
    return std::move(draw.packet.retained_frame);
}

std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::prepare_draw_impl(const DisplayFrame& frame,
    GlesRenderTargetKey target, const GlesProgramDraw& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, std::size_t& bytes,
    bool read_target, bool native_target, TargetCapture capture, const SurfaceStore& surfaces,
    std::vector<std::uint32_t>* owned_pixels, std::uint64_t previous_sequence,
    std::shared_ptr<const DisplayFrame> retained_frame)
{
    return state_->prepare(frame, target, draw, mode, raster, issuer, bytes,
        read_target, native_target, capture, surfaces, owned_pixels,
        previous_sequence, std::move(retained_frame));
}

template <typename Draw>
std::shared_ptr<GlesProgramWorker::PreparedDraw>
GlesProgramWorker::State::prepare(const DisplayFrame& frame,
    GlesRenderTargetKey key, Draw&& draw, std::uint32_t mode,
    const GlesRasterState& raster, std::size_t issuer, std::size_t& bytes,
    bool read_target, bool native_target, TargetCapture capture, const SurfaceStore& surfaces,
    std::vector<std::uint32_t>* owned_pixels, std::uint64_t previous_sequence,
    std::shared_ptr<const DisplayFrame> retained_frame)
{
    const GlesWorkTrace trace { "GLES prepare draw" };
    if (!draw.state && !draw.clear_argb)
        throw std::invalid_argument { "GLES draw has no uniform state" };
    auto* cached = draw.cache_uniforms && draw.state && initialized && backend->uniform_snapshots
        ? &uniform_cache[draw.program % uniform_cache.size()] : nullptr;
    std::size_t uniform_bytes {}, borrowed_bytes {};
    const auto textures = draw.texture_bindings();
    bool resident_only = cached && raster.resources && backend->resident_parameters &&
        !textures.empty() && textures.size() <= 2;
    for (std::size_t i = 0; resident_only && i < textures.size(); ++i)
        if (textures[i] && draw.resident_sample_targets[i] == GlesRenderTargetKey {})
            resident_only = false;
    bytes = payload_bytes(frame, draw, raster, read_target, capture, cached,
        uniform_bytes, borrowed_bytes, textures, resident_only);
#if defined(__ANDROID__)
    std::shared_ptr<const CameraScanout> camera;
    if (native_target && !draw.clear_argb)
        camera = camera_quad(frame, draw, mode, raster, surfaces);
#endif
    const bool overwrite = native_target && read_target && draw.overwrites_color(frame, mode, raster);
    auto prepared = snapshot(*executor, bytes, draw.cache_uniforms ? &next_mesh : nullptr,
        frame, key, std::forward<Draw>(draw), mode, raster, surfaces,
        read_target && !native_target && frame.host_surface,
        !owned_pixels && !retained_frame, cached, uniform_bytes, borrowed_bytes, textures.size(), resident_only);
    if (!prepared)
        return {};
    prepared->backend = backend;
    prepared->issuer = issuer;
    prepared->epoch = epochs[issuer];
    prepared->bytes = bytes;
    prepared->read_target = read_target;
    prepared->capture = capture;
    prepared->packet.owned_cpu_input = owned_pixels || retained_frame;
    prepared->packet.previous_sequence = previous_sequence;
    if (owned_pixels)
        prepared->packet.frame.pixels = std::move(*owned_pixels);
    prepared->packet.retained_frame = std::move(retained_frame);
    const auto& frozen = prepared->packet.draw;
    if (overwrite)
        prepared->packet.load = GlesRenderer::ProgramTargetLoad::Overwrite;
#if defined(__ANDROID__)
    prepared->packet.camera = std::move(camera);
#endif
    prepared->inputs_ready = !read_target && frozen.color_outputs.empty() &&
                             !prepared->packet.textures.needs_capture();
    return prepared;
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_input_readback(
    const std::shared_ptr<PreparedDraw>& draw,
    std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<HostSurface> surface)
{
    return enqueue_input_readback(draw, std::move(renderer), std::move(surface), false);
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_input_readback(
    const std::shared_ptr<PreparedDraw>& draw,
    std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<HostSurface> surface, bool reuse_private_target)
{
    if (draw->capture == TargetCapture::PrivateFifo)
        throw std::invalid_argument { "private FIFO packet cannot retain a readback" };
    if (draw->input_readback)
        return draw->input_readback;
    const auto epoch = state_->epochs.find(draw->issuer);
    if (draw->inputs_ready || !renderer ||
        (surface && surface->key() != draw->packet.target) ||
        draw->backend.lock() != state_->backend ||
        epoch == state_->epochs.end() || epoch->second != draw->epoch)
        throw std::invalid_argument { "stale GLES target preparation" };
    const auto input = draw->packet.frame_input;
    auto result = state_->executor->submit_host(
        0,
        [backend = state_->backend, packet = PreparedDraw::retain_packet(draw),
            read_target = draw->read_target, renderer = std::move(renderer),
            surface = std::move(surface), reuse_private_target](DisplayFrame&) {
            const GlesWorkTrace trace { "GLES split input capture" };
            const bool share_images = renderer->program_target_api() !=
                    GlesProgramTarget::Api::None &&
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
                recycle_pixel_buffer(std::exchange(packet->frame.pixels, {}));
                const auto api = renderer->program_target_api();
                if (api != GlesProgramTarget::Api::None &&
                    renderer->program_target_identity() ==
                        backend->renderer->program_target_identity()) {
                    packet->shared_target = capture_shared_program_target(
                        *backend, renderer, packet->frame, surface,
                        packet->raster.render_target_inverted_vertical, packet->load, reuse_private_target);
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
        for (const auto& output : draw->packet.draw.color_outputs)
            output.surface->record_read(result->completion());
    draw->input_readback = result;
    return result;
}

bool GlesProgramWorker::defer_shared_inputs(const std::shared_ptr<PreparedDraw>& draw,
    const std::shared_ptr<GlesRenderer>& renderer, const std::shared_ptr<HostSurface>& surface)
{
    // Only combine capture and draw when neither needs CPU publication.
    // The core still reserves one packet, and later writers see its ticket.
    if (!renderer || draw->inputs_ready || draw->input_readback || draw->packet.frame_input ||
        (draw->read_target && (!surface || draw->packet.target != surface->key())) ||
        !draw->packet.draw.color_outputs.empty() ||
        !shares_target_with(*renderer) || !draw->packet.textures.gpu_inputs_only(draw->packet.draw))
        return false;
    ++frame_work.deferred;
    draw->deferred_renderer = renderer;
    if (draw->read_target)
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
    draw->packet.textures.complete(revisions);
    auto& target = draw->packet.target_capture;
    if (target.surface) {
        if (target.surface->commit_cpu_readback(target.snapshot))
            target.renderer->acknowledge_readback(
                target.surface->key(), target.stamp);
        draw->packet.frame = std::move(target.snapshot.frame);
        target = { };
    }
    draw->packet.frame_input.reset();
    draw->packet.frame_lease.reset();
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
    const std::shared_ptr<PreparedDraw>& draw, DrawOutput output)
{
    return enqueue_draw_impl(draw, output, {});
}

std::shared_ptr<GlesValueResult<GlesDeferredDrawStatus>>
GlesProgramWorker::enqueue_deferred_cpu_draw(const std::shared_ptr<PreparedDraw>& draw,
    bool require_drawn, const ReplacedAttachment* replacement, bool bootstrap)
{
    if (draw->deferred)
        return draw->deferred;
    const auto epoch = state_->epochs.find(draw->issuer);
    if (draw->accepted || draw->backend.lock() != state_->backend ||
        epoch == state_->epochs.end() || epoch->second != draw->epoch ||
        !draw->inputs_ready || !draw->packet.owned_cpu_input || draw->packet.shared_target)
        throw std::invalid_argument { "invalid deferred GLES draw" };
    if (replacement && (!replacement->sequence || !draw->packet.draw.clear_argb ||
            replacement->producer.state_->executor != state_->executor ||
            replacement->producer.state_->backend == state_->backend))
        throw std::invalid_argument { "invalid deferred GLES replacement" };
    const auto result = std::make_shared<GlesValueResult<GlesDeferredDrawStatus>>();
    result->completion = state_->executor->submit_host(0,
        [backend = state_->backend, packet = PreparedDraw::retain_packet(draw), result, require_drawn, bootstrap,
            previous = replacement ? replacement->producer.state_->backend : nullptr,
            key = replacement ? replacement->key : GlesRenderTargetKey {},
            sequence = replacement ? replacement->sequence : 0](DisplayFrame&) {
            const auto current = gles_executing_work_sequence();
            // Consume the hint before invoking the renderer. Failure or an
            // exception must never let a later clear skip a poisoned write.
            const auto rejected = std::exchange(backend->rejection, std::nullopt);
            const bool follows_rejection = rejected && rejected->target == packet->target &&
                rejected->admitted == packet->previous_sequence;
            const auto predecessor = follows_rejection ? rejected->predecessor : packet->previous_sequence;
            const bool first_image = bootstrap || (follows_rejection && rejected->bootstrap);
            const auto reject = [&] {
                backend->rejection = Backend::Rejection { packet->target, current, predecessor, first_image };
                result->value = GlesDeferredDrawStatus::Rejected;
            };
            const bool overwrite = packet->draw.clear_argb && !packet->raster.scissor_enabled &&
                std::ranges::all_of(packet->raster.color_mask, [](bool enabled) { return enabled; });
            if ((packet->draw.clear_argb && !overwrite && packet->previous_sequence &&
                    packet->previous_sequence != backend->native_sequence) || !packet->resolve_samples()) {
                reject();
                return false;
            }
            if (packet->draw.clear_attachments) {
                // No EGL mutation has occurred if a standalone plane fails.
                result->value = GlesDeferredDrawStatus::Rejected;
                if (!packet->draw.clear_attachments->execute()) {
                    reject();
                    return false;
                }
                result->value = GlesDeferredDrawStatus::Failed;
            }
            auto* renderer = backend->deferred_cpu;
            auto& fallback = backend->fallback;
            const bool inherited = fallback && fallback->target == packet->target &&
                fallback->sequence == predecessor;
            const auto& input = inherited ? fallback->frame : packet->input_frame();
            const auto prior = overwrite || first_image ? predecessor : packet->previous_sequence;
            result->value = renderer && (!inherited || overwrite)
                ? renderer->draw_deferred_cpu(input, packet->target, packet->draw,
                      packet->mode, packet->raster, prior, current)
                : GlesDeferredDrawStatus::Rejected;
            if (result->value == GlesDeferredDrawStatus::Rejected) {
                // Only a complete first image can be retried without draining.
                // Never replay a mutation or a rejected native successor.
                if (require_drawn && (first_image || inherited) &&
                    !packet->draw.clear_argb && !input.pixels.empty()) {
                    DisplayFrame output;
                    if (backend->renderer->draw(input, packet->target, packet->draw,
                            packet->mode, packet->raster) &&
                        backend->renderer->readback(output, packet->target) && !output.host_surface &&
                        output.width == input.width && output.height == input.height &&
                        output.pixels.size() == input.pixels.size()) {
                        fallback.emplace(Backend::CpuImage { packet->target, current, std::move(output) });
                        result->value = GlesDeferredDrawStatus::CpuDrawn;
                        return true;
                    }
                }
                reject();
            } else if (inherited) {
                fallback.reset();
            }
            if (result->value == GlesDeferredDrawStatus::Drawn)
                backend->native_sequence = current;
            // Only a committed overwrite retires the rollback image. Cleanup
            // cannot change which renderer owns the authoritative pixels.
            if (previous && result->value == GlesDeferredDrawStatus::Drawn && previous->deferred_cpu) {
                try {
                    if (previous->fallback && previous->fallback->target == key &&
                        previous->fallback->sequence == sequence)
                        previous->fallback.reset();
                    else
                        static_cast<void>(previous->deferred_cpu->discard_deferred_cpu(key, sequence));
                } catch (...) {
                    // The stale attachment is no longer eligible for sampling.
                }
            }
            return result->value == GlesDeferredDrawStatus::Drawn ||
                (!require_drawn && result->value == GlesDeferredDrawStatus::Rejected);
        }, draw->bytes);
    if (!result->completion)
        return { };
    state_->dirty = true;
    draw->accepted = result->completion;
    draw->deferred = result;
    return result;
}

std::shared_ptr<GlesValueResult<HostRectangle>>
GlesProgramWorker::enqueue_deferred_cpu_readback(GlesRenderTargetKey target,
    std::uint64_t sequence, std::uint32_t width, std::uint32_t height, ReadbackCredit credit)
{
    const auto pixels = std::uint64_t { width } * height;
    if (!sequence || !pixels || pixels > payload_limit / sizeof(std::uint32_t))
        throw std::invalid_argument { "invalid deferred GLES readback" };
    const auto result = std::make_shared<GlesValueResult<HostRectangle>>();
    result->completion = state_->executor->submit_host(
        static_cast<std::size_t>(pixels) * sizeof(std::uint32_t),
        [backend = state_->backend, target, sequence, result](DisplayFrame& frame) {
            if (backend->fallback && backend->fallback->target == target &&
                backend->fallback->sequence == sequence) {
                frame = std::move(backend->fallback->frame);
                backend->fallback.reset();
                result->value = { 0, 0, frame.width, frame.height };
                return true;
            }
            auto* renderer = backend->deferred_cpu;
            return renderer && renderer->readback_deferred_cpu(frame, target, sequence, result->value);
        }, 0, { }, { }, { }, nullptr, credit == ReadbackCredit::Emergency
            ? ProgramExecutor::Emergency::DeferredReadback : ProgramExecutor::Emergency::None);
    if (!result->completion)
        return { };
    return result;
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_discard_deferred_cpu(
    GlesRenderTargetKey target, std::uint64_t sequence)
{
    if (!sequence)
        throw std::invalid_argument { "invalid deferred GLES discard" };
    return state_->executor->submit_host(0,
        [backend = state_->backend, target, sequence](DisplayFrame&) {
            return backend->deferred_cpu && backend->deferred_cpu->discard_deferred_cpu(target, sequence);
        }, 0, { }, { }, { }, nullptr, ProgramExecutor::Emergency::DeferredDiscard);
}

bool GlesProgramWorker::can_capture_private_target(const PreparedDraw& draw)
{
    return draw.read_target && draw.packet.draw.color_outputs.empty() &&
        !draw.inputs_ready && !draw.input_readback &&
        !draw.packet.frame_input && draw.packet.frame.pixels.empty() &&
        !draw.packet.textures.needs_capture();
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_private_draw(
    const std::shared_ptr<PreparedDraw>& draw, std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<HostSurface> surface, std::shared_ptr<void> target_lifetime,
    bool allow_cpu_fallback)
{
    const bool capture_native = renderer && shares_target_with(*renderer);
    if (!can_capture_private_target(*draw) || !renderer || !surface || !target_lifetime ||
        surface->key() != draw->packet.target || (!capture_native && !allow_cpu_fallback))
        throw std::invalid_argument { "invalid private GLES target preparation" };
    return enqueue_draw_impl(draw, DrawOutput::CpuFrame,
        { std::move(renderer), std::move(surface), std::move(target_lifetime), allow_cpu_fallback, capture_native });
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::enqueue_draw_impl(
    const std::shared_ptr<PreparedDraw>& draw, DrawOutput output, PrivateTarget target)
{
    const GlesWorkTrace submit_trace { "GLES submit draw" };
    if (draw->accepted)
        return draw->accepted;
    const auto epoch = state_->epochs.find(draw->issuer);
    if (draw->backend.lock() != state_->backend ||
        epoch == state_->epochs.end() || epoch->second != draw->epoch)
        throw std::invalid_argument { "stale GLES prepared draw" };
    if (!draw->inputs_ready && !target.surface)
        throw std::invalid_argument { "GLES target preparation incomplete" };
    const bool readback = output == DrawOutput::CpuFrame;
    const auto& frame = draw->packet.input_frame();
    const auto pixels = std::uint64_t { frame.width } * frame.height;
    if (readback && pixels > payload_limit / sizeof(std::uint32_t))
        throw std::length_error { "GLES draw result exceeds 64 MiB" };
    const auto result_bytes = readback && !target.surface
        ? static_cast<std::size_t>(pixels) * sizeof(std::uint32_t) : 0;
    state_->reap();
    // Allocate observer storage before publication, including the null-capacity
    // case. Nothing after successful admission allocates or can lose the job.
    state_->pending.emplace_back();
    try {
        auto result = state_->executor->submit_render(
            result_bytes,
            [backend = state_->backend, packet = PreparedDraw::retain_packet(draw), readback,
                fixed = draw->deferred_renderer, surface = draw->deferred_surface,
                first = draw->read_target, target = std::move(target)](DisplayFrame& result_frame) {
                // Immediate ARM64 readbacks do not leave a pending target.
                Backend::Resident transient;
                auto& resident = readback ? transient : backend->destination(packet->target);
                if (first)
                    resident = {};
                if (resident.failed)
                    return false;
                resident.failed = true;
                for (const auto& key : packet->draw.resident_sample_targets) {
                    if (key == GlesRenderTargetKey{})
                        continue;
                    if (!backend->can_sample(key))
                        return false;
                }
                if (fixed) {
                    if (packet->textures.needs_capture()) {
                        const GlesWorkTrace trace { "GLES sampled input capture" };
                        if (!packet->textures.capture(fixed, &packet->draw, &backend->samples,
                                backend->reuse, packet->target))
                            return false;
                        packet->textures.complete_worker_fallback();
                    }
                    if (first) {
                        const GlesWorkTrace capture_trace { "GLES destination capture" };
                        packet->frame.pixels.clear();
                        packet->shared_target = capture_shared_program_target(
                            *backend, fixed, packet->frame, surface,
                            packet->raster.render_target_inverted_vertical, packet->load, true, &resident);
                        if (!packet->shared_target)
                            return false;
                    }
                }
                if (!packet->resolve_samples())
                    return false;
                for (auto& sample : packet->draw.deferred_samples) {
                    if (const auto& pending = sample.pending) {
                        auto* source = backend->deferred_cpu;
                        if (!target.surface || !source || !pending->completion->succeeded())
                            return false;
                        sample.producer = backend;
                        sample.texture = source->lease_texture(*source, pending->key,
                            pending->completion->sequence(), pending->width, pending->height,
                            pending->inverted, packet->draw);
                        if (!sample.texture)
                            return false;
                    }
                }
                for (const auto& sample : packet->draw.feedback_samples) {
                    if (!sample.producer)
                        continue;
                    // Ordinary retries already own the captured CPU baseline.
                    // For live attachments verify the exact writer before import.
                    const auto generation = sample.producer->surface_generation();
                    if (!generation || (target.surface && target.surface->pixel_generation() != generation))
                        return false;
                }
                if (backend->camera_target == packet->target)
                    backend->camera.reset();
                FrameWorkTimer timer { frame_work.draw_ns };
                const GlesWorkTrace trace { packet->draw.clear_argb ? "EGL initial clear" : "EGL draw" };
                auto& renderer = *backend->renderer;
                // A PrivateFifo command has no retained baseline credit.
                // Keep its temporary CPU input local, including on rejection.
                std::optional<DisplayFrame> private_input;
                if (target.surface) {
                    // Keep the fixed renderer's storage alive even if the
                    // guest retires while this command is queued or running.
                    static_cast<void>(target.lifetime);
                    if (target.capture_native) {
                        private_input.emplace();
                        private_input->width = packet->frame.width;
                        private_input->height = packet->frame.height;
                        if (target.renderer->program_target_api() != GlesProgramTarget::Api::AndroidHardwareBuffer)
                            backend->samples.erase(target.surface.get());
                        try {
                            packet->shared_target = capture_shared_program_target(
                                *backend, target.renderer, *private_input, target.surface,
                                packet->raster.render_target_inverted_vertical, packet->load, true);
                        } catch (...) {
                            // No shader draw ran. The CPU path can still run.
                        }
                    }
                    if (!packet->shared_target) {
                        if (!target.allow_cpu_fallback)
                            return true;
                        // No later command may see the target between capture
                        // failure and publication of the replacement pixels.
                        DisplayFrame input, fallback;
                        const auto width = packet->frame.width;
                        const auto height = packet->frame.height;
                        const auto count = std::size_t { width } * height;
                        if (!target.renderer->read_surface(*target.surface, input) ||
                            input.width != width || input.height != height || input.pixels.size() != count ||
                            !renderer.draw(input, packet->target, packet->draw, packet->mode, packet->raster) ||
                            !renderer.readback(fallback, packet->target) || fallback.host_surface ||
                            fallback.width != width || fallback.height != height || fallback.pixels.size() != count)
                            return false;
                        target.surface->replace_cpu(std::move(fallback.pixels));
                        result_frame.host_surface = target.surface;
                        return true;
                    }
                }
                const auto& input = private_input && !private_input->pixels.empty()
                    ? *private_input : packet->input_frame();
#if defined(__ANDROID__)
                // A failed EGL wait consumes its fd. Drop the cached lease
                // even if import threw, so the next draw can capture a new
                // synchronized image. Already queued readers keep their refs.
                struct SampleGuard {
                    ProgramSampleCache& cache;
                    const GlesProgramDraw& draw;
                    bool succeeded {};
                    ~SampleGuard()
                    {
                        if (!succeeded)
                            for (const auto& image : draw.sampled_images)
                                if (image)
                                    cache.erase(image->surface().get());
                    }
                } samples { backend->samples, packet->draw };
#endif
                bool drawn;
                if (packet->shared_target) {
                    drawn = renderer.draw_shared_target(input, packet->target,
                        packet->draw, packet->mode, packet->raster, packet->shared_target);
                    if (drawn) {
                        // A split draw can repopulate the cache between
                        // capture and write. A fused AHB capture above has
                        // already erased this entry on the same serial FIFO.
                        const bool just_erased = first && fixed &&
                            fixed->program_target_api() == GlesProgramTarget::Api::AndroidHardwareBuffer;
                        if (!just_erased && (packet->draw.clear_argb || (packet->draw.vertex_count &&
                                packet->draw.instance_count && std::ranges::any_of(
                                    packet->raster.color_mask, [](bool enabled) { return enabled; }))))
                            backend->samples.erase(packet->shared_target->surface().get());
                        resident.shared_target = std::move(packet->shared_target);
#if defined(__ANDROID__)
                        resident.image_state = renderer.image_state(*resident.shared_target);
#endif
                    }
                    if (drawn && packet->camera) {
                        backend->camera = packet->camera;
                        backend->camera_target = packet->target;
                    }
                } else if (packet->owned_cpu_input) {
                    drawn = renderer.draw_cpu_frame(input, packet->target,
                        packet->draw, packet->mode, packet->raster,
                        packet->previous_sequence, gles_executing_work_sequence());
                } else {
                    drawn = renderer.draw(input, packet->target,
                        packet->draw, packet->mode, packet->raster);
                }
                resident.failed = !drawn;
#if defined(__ANDROID__)
                samples.succeeded = drawn;
                if (drawn && resident.image_state) {
                    // A continuation draw invalidates the clear proof even
                    // though it does not capture a new shared_target.
                    resident.image_state->solid_color = packet->load == GlesRenderer::ProgramTargetLoad::Overwrite
                        ? packet->draw.clear_argb : std::nullopt;
                }
#endif
                // Capture this draw before another command can reuse its target.
                if (!drawn || !readback)
                    return drawn;
                if (target.surface)
                    return renderer.readback(result_frame, packet->target) &&
                        result_frame.host_surface == target.surface && result_frame.pixels.empty();
                if (packet->owned_cpu_input && !resident.shared_target &&
                    input.pixels.size() == std::size_t { input.width } * input.height) {
                    // A complete CPU baseline also permits geometry-derived
                    // bounds when the guest did not enable a scissor.
                    const auto box = packet->raster.scissor_enabled
                        ? packet->raster.scissor_box
                        : std::array<std::int32_t, 4> { 0, 0,
                            static_cast<std::int32_t>(input.width),
                            static_cast<std::int32_t>(input.height) };
                    return renderer.readback_scissored(result_frame, packet->target,
                        box, packet->readback_region);
                }
                return renderer.readback(result_frame, packet->target);
            },
            draw->bytes, state_->backend.get());
        if (!result) {
            state_->pending.pop_back();
            return { };
        }
        state_->pending.back() = { result->sequence(), draw->issuer, draw->epoch,
            result->completion(), draw->deferred_surface ? draw->deferred_surface->key() : GlesRenderTargetKey {},
            draw->packet.draw.uniform_snapshot ? *draw->packet.draw.uniform_snapshot
                                               : draw->packet.draw.state->uniforms };
        state_->dirty = true;
        if (draw->deferred_surface)
            draw->deferred_surface->record_read(result->completion());
        if (draw->deferred_renderer)
            draw->packet.textures.record_reads(result->completion());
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
        auto result = state_->executor->submit_render(0,
            [backend = state_->backend, key, color, mask, scissor_enabled, box](DisplayFrame&) {
                FrameWorkTimer timer { frame_work.draw_ns };
                const GlesWorkTrace trace { "EGL resident clear" };
                auto it = backend->resident_targets.find(key);
                if (it == backend->resident_targets.end() || it->second.failed)
                    return false;
                if (backend->camera_target == key)
                    backend->camera.reset();
                auto& resident = it->second;
                resident.failed = true;
                resident.failed = !backend->renderer->clear(key, color, mask, scissor_enabled, box);
#if defined(__ANDROID__)
                if (!resident.failed && resident.image_state) {
                    auto& solid = resident.image_state->solid_color;
                    solid.reset();
                    const auto size = resident.shared_target->surface()->descriptor();
                    const bool full = !scissor_enabled || (box[0] <= 0 && box[1] <= 0 &&
                        std::int64_t { box[0] } + box[2] >= size.width &&
                        std::int64_t { box[1] } + box[3] >= size.height);
                    if (full && std::ranges::all_of(mask, [](bool bit) { return bit; })) {
                        // The HLE supplies already rounded, optionally
                        // premultiplied bytes. Reject any other float input.
                        std::uint32_t argb = 0;
                        for (const auto channel : { 3U, 0U, 1U, 2U }) {
                            const float value = color[channel];
                            if (!(value >= 0 && value <= 1))
                                return true;
                            const auto byte = static_cast<std::uint32_t>(value * 255.F + 0.5F);
                            if (static_cast<float>(byte) / 255.F != value)
                                return true;
                            argb = (argb << 8U) | byte;
                        }
                        solid = argb;
                    }
                }
#endif
                return !resident.failed;
            }, 0, state_->backend.get());
        if (!result) {
            state_->pending.pop_back();
            return {};
        }
        state_->pending.back() = { result->sequence(), issuer, epoch, result->completion() };
        state_->dirty = true;
        return result;
    } catch (...) {
        state_->pending.pop_back();
        throw;
    }
}

std::span<const GlesProgramDraw::ColorOutput> GlesProgramWorker::color_outputs(
    const std::shared_ptr<PreparedDraw>& draw)
{
    return draw->packet.draw.color_outputs;
}

bool GlesProgramWorker::owns_target_read(GlesRenderTargetKey key,
    const GlesWorkCompletion& reader) const
{
    // A long blur chain can queue many draws before the first capture
    // retires. Admissions append in sequence order, even across issuers.
    const auto& pending = state_->pending;
    if (pending.empty() || reader.sequence() < pending.front().sequence ||
        reader.sequence() > pending.back().sequence)
        return false;
    const auto it = reader.sequence() == pending.front().sequence ? pending.begin() :
        std::ranges::lower_bound(pending, reader.sequence(), {}, &State::Pending::sequence);
    return it != pending.end() && it->completion.get() == &reader && it->captured_target == key;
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
            entry.epoch == state_->epochs.at(issuer) && !entry.completion->ready())
            return false;
    return true;
}
bool GlesProgramWorker::enqueue_discard(GlesRenderTargetKey key)
{
    return state_->executor->submit_host(0, [backend = state_->backend, key](DisplayFrame&) {
        const GlesWorkTrace trace { "EGL discard" };
#if defined(__ANDROID__)
        auto entry = backend->take(key);
#else
        backend->take(key);
#endif
        if (backend->camera_target == key)
            backend->camera.reset();
        backend->renderer->discard_target(key);
#if defined(__ANDROID__)
        // All resident reads precede this discard on the very same GL
        // stream. Published, failed and immutable sample images never enter.
        if (!entry.empty() && !entry.mapped().failed && entry.mapped().scratch &&
            entry.mapped().shared_target) {
            const auto size = entry.mapped().shared_target->surface()->descriptor();
            backend->scratch_pool.retain(entry.mapped().scratch, size.width, size.height);
        }
#endif
        return true;
    }) != nullptr;
}

static bool publish_target(const std::shared_ptr<Backend>& backend,
    const std::shared_ptr<GlesRenderer>& renderer, GlesRenderTargetKey target,
    const std::shared_ptr<HostSurface>& surface, DisplayFrame& frame,
    std::optional<bool> submitted = {})
{
    auto entry = backend->take(target);
    if (entry.empty() || entry.mapped().failed ||
        !(submitted ? *submitted : backend->renderer->readback(frame, target))) {
        backend->renderer->discard_target(target);
        if (backend->camera_target == target)
            backend->camera.reset();
        return false;
    }
    auto camera = backend->camera_target == target ? std::move(backend->camera) : nullptr;
    if (frame.host_surface) {
        if (frame.host_surface != surface)
            return false;
        // Even an immediately submitted publication is not a completed
        // FOREIGN release. Cache only the immutable acquisition returned by
        // capture_program_samples(), never the producer's spent ready fd.
        if (camera && backend->camera_target == target)
            surface->set_camera_scanout(std::move(camera));
        return true;
    }
    if (renderer)
        renderer->invalidate(target);
    return true;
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
            return publish_target(backend, renderer, target, surface, frame);
        },
        0, shared ? surface : nullptr);
}

ProgramPublications& GlesProgramWorker::PreparedDraw::pending_commits(GlesProgramWorker& worker)
{
    return worker.state_->pending_commits;
}

ProgramPublications& pending_program_commits(GlesProgramWorker& worker)
{
    return GlesProgramWorker::PreparedDraw::pending_commits(worker);
}

std::shared_ptr<GlesWorkResult> GlesProgramWorker::PreparedDraw::publish(
    GlesProgramWorker& worker, std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<ProgramPublications> batch, std::size_t bytes)
{
    return worker.state_->executor->submit_host(bytes,
        [backend = worker.state_->backend, renderer = std::move(renderer), batch, bytes](DisplayFrame& output) {
            bool success = true;
            auto remaining = bytes / sizeof(std::uint32_t);
            // Collect only live, matching AHBs. CPU and external-memory
            // readbacks keep their existing per-target paths.
            std::array<ProgramPublication*, 8> local;
            std::vector<ProgramPublication*> multiple;
            std::span<ProgramPublication*> imports;
            bool defer = false;
            backend->select_fixed(renderer);
            if (auto* publisher = backend->batch_publisher) {
                try {
                    auto slots = std::span<ProgramPublication*> { local };
                    if (batch->size() > local.size()) {
                        multiple.resize(batch->size());
                        slots = multiple;
                    }
                    std::size_t count = 0;
                    for (auto& item : *batch) {
                        const auto it = backend->resident_targets.find(item.key);
                        if (it == backend->resident_targets.end() || it->second.failed)
                            continue;
                        const auto& image = it->second.shared_target;
                        if (image && image->api() == GlesProgramTarget::Api::AndroidHardwareBuffer &&
                            image->surface() == item.surface)
                            slots[count++] = &item;
                    }
                    imports = slots.first(count);
                    // Only pure IOSurface publications can join the next
                    // compositor recording. Mixed/CPU results, private FBOs
                    // and standalone readbacks keep the submission boundary.
                    defer = !bytes && imports.size() == batch->size() &&
                        std::ranges::all_of(imports, [](const auto* item) {
                            return item->lifetime && item->surface &&
                                item->surface->descriptor().kind == PerfSurfaceKind::CoreSurface;
                        });
                    if (!imports.empty() && (defer || imports.size() > 1))
                        publisher->publish_targets(*backend->renderer, imports, defer);
                    else
                        imports = {};
                } catch (...) {
                    // An accepted fence cannot be exported again. Uncommitted
                    // entries fail closed, while CPU siblings can still run.
                }
            }
            auto next = imports.begin();
            for (auto& item : *batch) {
                std::optional<bool> submitted;
                if (next != imports.end() && *next == &item) {
                    submitted = item.succeeded;
                    ++next;
                }
                try {
                    item.succeeded = publish_target(backend, renderer, item.key, item.surface,
                        item.frame, submitted);
                } catch (...) {
                    item.succeeded = false;
                    // Every accepted entry must leave both residency tables,
                    // even when a sibling fails publication.
                    backend->take(item.key);
                    if (backend->camera_target == item.key)
                        backend->camera.reset();
                    try { backend->renderer->discard_target(item.key); } catch (...) { }
                }
                // These frames live outside Work::run's single-frame budget check.
                if (item.frame.pixels.size() > remaining) {
                    std::vector<std::uint32_t>().swap(item.frame.pixels);
                    item.succeeded = false;
                }
                remaining -= item.frame.pixels.size();
                success &= item.succeeded;
            }
            if (batch->size() == 1)
                output.host_surface = batch->front().frame.host_surface;
            return success;
        }, 0, {}, {}, {}, nullptr, ProgramExecutor::Emergency::None, nullptr, *batch);
}

std::shared_ptr<GlesWorkResult> enqueue_program_publications(
    GlesProgramWorker& worker, std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<ProgramPublications> batch, std::size_t bytes)
{
    return GlesProgramWorker::PreparedDraw::publish(worker, std::move(renderer), std::move(batch), bytes);
}
} // namespace ilemu
