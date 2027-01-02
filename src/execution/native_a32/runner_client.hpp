/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/arm_state.hpp"
#include "execution/native_memory.hpp"
#include "execution/run.hpp"
#include "protocol.h"

#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <sys/types.h>
#include <vector>

#if defined(__ANDROID__)
#include "exchange_scope.hpp"
#endif

struct iovec;

namespace ilemu::execution::native_a32 {

inline constexpr std::chrono::milliseconds native_quantum { 1 };

// A matched protocol reply from the runner. Transport errors are ordinary
// system errors and cannot authorize low-address software assistance.
class RunnerResponseError final : public std::system_error {
public:
    using std::system_error::system_error;
};

struct RunnerStartupControl {
    std::chrono::steady_clock::time_point deadline;
    std::function<void()> checkpoint;
};

class RunnerReaper;

class RunnerClient {
public:
    struct PulledPage {
        NativePageBytes bytes;
        std::exception_ptr protection_error;
    };

    struct PageRearm {
        std::uint32_t base;
        unsigned permissions;
    };

    static constexpr std::size_t writeback_batch_size = 32;
    using PageCommit = std::function<void(std::uint32_t, const NativePageBytes&)>;

    struct InlineRequest {
        std::array<std::uint32_t, ILEMU_A32_MAX_INLINE_PAGES_V2> previous_pages {};
        std::size_t previous_count = 0;
        bool all_eligible = false;
    };

    struct Repair {
        std::uint32_t operation;
        std::uint32_t base;
        unsigned permissions;
        std::span<const std::byte> data {};
        bool applied = false;
        int canonical_fd = -1;
        std::uint32_t offset = 0;
        std::uint32_t count = 0;
    };

    struct InlinePage {
        std::uint32_t address;
        std::uint32_t rearm_status;
        NativePageBytes bytes;
    };

    // Owned host snapshots only. Neither a shared reply slot nor any
    // unconsumed bytes from the stream may be lent to a different runner.
    struct ReplyBuffers {
        std::unique_ptr<InlinePage[]> pages;
        std::size_t capacity = 0;
        std::vector<std::byte> receive, control;
    };

    void trim_idle() noexcept
    {
        inline_pages_.reset();
        inline_capacity_ = 0;
    }

    void swap_idle_buffers(ReplyBuffers& spare) noexcept
    {
        if (inline_capacity_ || spare.capacity) {
            inline_pages_.swap(spare.pages);
            std::swap(inline_capacity_, spare.capacity);
        }
        if (received_.empty()) {
            received_ = {};
            if (!receive_buffer_.empty() || !spare.receive.empty())
                receive_buffer_.swap(spare.receive);
            if (!control_buffer_.empty() || !spare.control.empty())
                control_buffer_.swap(spare.control);
        }
    }

    struct RunOutcome {
        // All views refer to private host storage until the next RUN or turn end.
        static inline constexpr IlemuA32RunResult empty_result {};
        const IlemuA32RunResult& result = empty_result;
        std::span<const std::uint32_t> dirty_pages {};
        std::size_t dirty_count = 0;
        std::span<const InlinePage> inline_pages {}; // Until the next run or end of the turn.

        [[nodiscard]] std::span<const std::uint32_t> promoted_pages() const noexcept
        {
            return dirty_pages.first(dirty_count);
        }
    };

    struct AsyncChannel {
        unsigned index {}, mach_slot {};
        unsigned slow_replies {};
#if defined(__ANDROID__)
        RunnerAffinity placement;
#endif
        pid_t tid {};
        bool leased {}, direct {}, background {}, host_background {}, last_svc {};
        std::mutex publication;
        std::uint32_t generation {};
        bool cancelled {};
        IlemuA32RunResult result {};
        std::array<std::uint32_t, ILEMU_A32_MAX_DIRTY_PAGES> dirty {};
    };
    bool supports_async_channels() const noexcept { return async_supported_; }
    AsyncChannel& acquire_channel(std::uint32_t mach_slot, bool direct = false, bool background = false,
        const IlemuKernelView* view = nullptr);
    void release_channel(AsyncChannel&) noexcept;
    void interrupt_channel(AsyncChannel&) noexcept;
    bool channel_running(const AsyncChannel&) const noexcept;
    void interrupt_all() noexcept;
    RunOutcome run_async(AsyncChannel&, const CpuThreadState&, std::uint32_t timeout,
        bool background, const IlemuKernelView* view, Repair* repair = nullptr,
        std::chrono::steady_clock::time_point sampled_at = {});

    explicit RunnerClient(const std::filesystem::path&,
        const std::atomic_bool* start_cancelled = nullptr,
        const RunnerStartupControl* startup = nullptr, std::shared_ptr<RunnerReaper> reaper = {});
    ~RunnerClient();
    RunnerClient(const RunnerClient&) = delete;
    RunnerClient& operator=(const RunnerClient&) = delete;

    [[nodiscard]] pid_t process_id() const noexcept
    {
        std::lock_guard lock(control_mutex_);
        return pid_;
    }
    [[nodiscard]] bool waiting_for_first_command() const noexcept;
    // Only used on an unpublished worker. The owner clears it before publish.
    void set_startup_control(const RunnerStartupControl* startup) noexcept { startup_ = startup; }
    [[nodiscard]] bool has_write_guards() const noexcept { return write_guards_; }
    [[nodiscard]] bool has_tracked_write_guards() const noexcept { return tracked_write_guards_; }
    [[nodiscard]] bool supports_read_shadow() const noexcept { return read_shadow_supported_; }
    [[nodiscard]] bool supports_range_repair() const noexcept
    {
        return map_data_supported_ && supports_run_repair();
    }
    [[nodiscard]] bool supports_run_repair() const noexcept { return run_repair_supported_; }
    [[nodiscard]] bool supports_tracked_read_repair() const noexcept
    {
        return tracked_read_repair_ && tracked_write_guards_ && supports_run_repair();
    }
    [[nodiscard]] bool supports_private_write_repair() const noexcept
    {
        return private_write_repair_supported_ && supports_run_repair() && inline_batch_limit_ != 0;
    }
    [[nodiscard]] bool supports_threads() const noexcept { return threads_supported_; }
    void set_thread_slot(std::uint32_t slot, bool background,
        const IlemuKernelView* view = nullptr);
    bool install_read_shadow(std::uint32_t base, const NativePageBytes& bytes);
    void revoke_read_shadow(std::uint32_t base);
    [[nodiscard]] std::size_t inline_batch_limit() const noexcept { return inline_batch_limit_; }

    [[nodiscard]] bool supports_data_alias() const noexcept { return alias_channel_ >= 0; }
    bool supports_immutable() const noexcept { return immutable_supported_ && supports_data_alias(); }
    std::uint32_t immutable_limit() const noexcept
    {
        return vm_ranges_ ? ILEMU_A32_MAX_IMMUTABLE_RUN : ILEMU_A32_MAX_RANGE;
    }
    bool map_immutable(const NativeMemoryLease::ImmutableExtent& extent);
    void map_data_alias(std::uint32_t base, int alias_backing);
    [[nodiscard]] bool supports_canonical_pages() const noexcept
    {
        return canonical_page_supported_ && alias_channel_ >= 0;
    }
    [[nodiscard]] bool supports_canonical_ranges() const noexcept
    {
        return canonical_range_supported_ && supports_canonical_pages();
    }
    [[nodiscard]] bool supports_canonical_run() const noexcept
    {
        return canonical_run_supported_ && supports_canonical_ranges() && supports_run_repair();
    }
    enum class CanonicalTarget { Empty, PrivateMirror };
    // Stopped runner, under the lease that pins the authorized canonical slot.
    void map_canonical_page(std::uint32_t base, int backing_fd, std::size_t byte_offset,
        CanonicalTarget target = CanonicalTarget::Empty, std::uint32_t count = 1);
    // Synchronously retire, including when a protocol exchange is ambiguous.
    void retire() noexcept { reaper_.reset(); stop(); }
    void finish(std::shared_ptr<void> pins) noexcept
    {
        retired_pins_ = std::move(pins);
        stop();
    }
    void map(std::uint32_t base, unsigned permissions);
    void map_and_push(std::uint32_t base, unsigned permissions, const NativePageBytes& bytes)
    {
        try_map_and_push(base, permissions, bytes);
    }
    bool try_map_and_push(std::uint32_t base, unsigned permissions, std::span<const std::byte>);
    std::uint64_t layout_generation() const noexcept { return layout_generation_; }
    void protect(std::uint32_t base, unsigned permissions);
    void unmap(std::uint32_t base, std::uint32_t size = ILEMU_A32_PAGE_SIZE);
    static constexpr std::size_t vm_batch_size = 32;
    void unmap_ranges(std::span<const IlemuA32Range> ranges);
    void protect_ranges(std::span<const IlemuA32Range> ranges);
    bool reset_image();
    bool supports_fast_trampolines() const noexcept { return fast_trampolines_; }
    std::optional<IlemuA32TrampolineTable> set_fast_traps(std::span<const IlemuA32FastTrapSpec> sites);
    bool keeps_immutable() const noexcept { return keep_immutable_; }
    void restore_immutable(IlemuA32Range range)
    {
        std::lock_guard lock(control_mutex_);
        if (!restores_.empty()) {
            auto& last = restores_.back();
            if (last.protection == range.protection && last.address + last.size == range.address &&
                range.size <= immutable_limit() - last.size) {
                last.size += range.size;
                return;
            }
        }
        restores_.push_back(range);
    }
    void flush_restores()
    {
        std::lock_guard lock(control_mutex_);
        if (!restores_.empty())
            command(ILEMU_A32_QUIESCE, {}, {}, {});
    }
    [[nodiscard]] bool has_host_load_layout() const noexcept { return host_load_layout_supported_; }
    IlemuA32HostLoadLayout query_host_load_layout();
    [[nodiscard]] bool supports_anywhere_probe() const noexcept { return anywhere_probe_supported_; }
    bool permits_anywhere_range(std::uint32_t base, std::uint32_t size);
    [[nodiscard]] bool supports_anywhere_search() const noexcept { return anywhere_search_supported_; }
    std::optional<std::uint32_t> find_anywhere_range(
        std::uint32_t base, std::uint32_t size, std::uint32_t limit);
    void push(std::uint32_t base, const NativePageBytes&);
    void push_range(std::uint32_t base, std::span<const std::byte> bytes);
    NativePageBytes pull(std::uint32_t base);
    PulledPage pull_and_protect(std::uint32_t base, unsigned permissions);
    // Return the first matched error after draining the batch. Commit every
    // complete pull, including when its protection reply has a transport error.
    std::exception_ptr pull_and_protect_pages(std::span<const PageRearm> pages,
        const PageCommit& commit);
    RunOutcome run(const CpuThreadState&, std::uint32_t timeout_ms,
        const std::optional<InlineRequest>& = std::nullopt, Repair* = nullptr,
        SvcBatch* svc_batch = nullptr, RegisterCallBatch* batch = nullptr,
        std::chrono::steady_clock::time_point sampled_at = {});
    // A declined request has not entered any thread. One promotion journal
    // covers the whole address space, including writes by the leader.
    struct ThreadRun {
        const CpuThreadState* state;
        const IlemuKernelView* view;
        std::uint32_t slot;
        bool background;
    };
    std::optional<RunOutcome> run_threads(std::span<const ThreadRun> threads,
        std::uint32_t timeout_ms, std::span<IlemuA32RunResult> results);

private:
    using Clock = std::chrono::steady_clock;

    void stop() noexcept;
    void set_leader_background(bool background) noexcept;
    void install_kernel_view(const IlemuKernelView& view);
    void prepare_run_exchange();
    std::uint32_t next_alias_token() noexcept;
    void send_alias_fd(std::uint32_t token, int backing_fd);
    void check_startup() const;
    [[nodiscard]] Clock::time_point transport_deadline() const;
    void change_ranges(std::uint32_t opcode, std::span<const IlemuA32Range> ranges);
    void range_command(std::uint32_t opcode, const IlemuA32Range& range);
    [[nodiscard]] int receive_channel() const noexcept;
    void wait_ready(int fd, short events, Clock::time_point deadline);
    enum class StreamFallback { Allow, Separate, StreamReply };
    // Separate returns false without sending if the batch cannot use the
    // shared exchange. The caller then issues individual stream commands.
    bool send_frames(std::span<iovec>, Clock::time_point deadline,
        std::size_t expected_replies = 1, StreamFallback = StreamFallback::Allow,
        const SvcBatch::Sample* sample = nullptr);
    ssize_t read_response(std::span<std::byte>, Clock::time_point deadline);
    void receive_bytes(std::span<std::byte>, Clock::time_point deadline);
    void receive_stream(std::span<std::byte>& remaining, Clock::time_point deadline);
    IlemuA32Header receive_header(std::uint32_t opcode, Clock::time_point deadline,
        Repair* repair = nullptr);
    IlemuA32CanonicalPage canonical_request(std::uint32_t base, int backing_fd,
        std::size_t byte_offset, CanonicalTarget target, std::uint32_t count);
    void receive_reply(std::uint32_t opcode, std::span<std::byte>,
        Clock::time_point deadline);
    void receive_range_reply(std::uint32_t opcode, std::uint32_t base,
        Clock::time_point deadline);
    PulledPage pull_and_protect_before(std::uint32_t base, unsigned permissions,
        Clock::time_point deadline);
    std::exception_ptr pull_and_protect_batch(std::span<const PageRearm> pages,
        const PageCommit& commit, Clock::time_point deadline);
    void receive_pulled_page(std::uint32_t base, PulledPage&, Clock::time_point deadline);
    // Returns true if a matched range PULL failure requires a per-page retry.
    bool receive_writeback_range(std::span<const PageRearm>, const PageCommit& publish,
        std::exception_ptr& first_error, Clock::time_point deadline);
    Clock::time_point send_command(std::uint32_t opcode, std::span<const std::byte> body,
        std::span<const std::byte> data, const SvcBatch::Sample* sample = nullptr,
        Clock::time_point sampled_at = {});
    void command(std::uint32_t opcode, std::span<const std::byte> body,
        std::span<const std::byte> data, std::span<std::byte> reply);

    // Nested control transactions (e.g. UNMAP + alias FD + MAP) must
    // stay contiguous, including their stream fallback.
    mutable std::recursive_mutex control_mutex_;
    bool async_supported_ {};
    std::unique_ptr<AsyncChannel[]> channels_;
    class RunExchange;
    std::shared_ptr<RunExchange> exchange_;
    bool exchange_active_ = false;
    bool reply_futex_ = false;
    bool stream_run_reply_supported_ = false;
    bool stream_push_reply_supported_ = false;
    int channel_ = -1;
    int alias_channel_ = -1;
    int reply_pipe_ = -1;
    bool canonical_page_supported_ = false;
    bool canonical_range_supported_ = false;
    bool immutable_supported_ = false;
    bool vm_ranges_ = false;
    bool map_data_supported_ = false;
    bool private_write_repair_supported_ = false;
    bool tracked_read_repair_ = false;
    bool canonical_run_supported_ = false;
    std::uint32_t alias_token_ = 0;
    pid_t pid_ = -1;
    std::shared_ptr<RunnerReaper> reaper_;
    std::shared_ptr<void> retired_pins_;
    const std::atomic_bool* start_cancelled_ = nullptr;
    const RunnerStartupControl* startup_ = nullptr;
    bool write_guards_ = false;
    bool tracked_write_guards_ = false;
    bool threads_supported_ = false;
    std::uint64_t layout_generation_ = 0;
    std::bitset<ILEMU_A32_MAX_THREAD_SLOTS> active_slots_ { 1 };
    bool thread_slots_supported_ = false;
    bool thread_view_supported_ = false;
    IlemuA32ThreadView thread_view_ {};
    bool kernel_entry_supported_ = false;
    bool fast_trampolines_ = false;
    bool copyout_trampoline_ = false;
    bool timeofday_copyout_supported_ = false;
    std::optional<IlemuKernelView> kernel_view_;
    bool call_inline_supported_ = false;
    std::uint32_t run_slot_flags_ = 0;
    std::vector<IlemuA32RunRequest> thread_requests_;
#if defined(__ANDROID__)
    void place_runner(RunnerPlacement placement, bool needs_manager) noexcept;
    void place_synchronous(bool background) noexcept;
    RunnerAffinity leader_placement_, helper_placement_;
    bool slot_configured_ {};
    bool helper_may_own_commands_ {};
#endif
    std::optional<bool> requested_background_;
    bool register_calls_supported_ = false;
    std::uint8_t svc_copyout_opcode_ = 0;
    bool svc_results_supported_ = false;
    bool svc_sample_supported_ = false;
    bool mach_sample_supported_ = false;
    bool svc_clock_supported_ = false;
    bool read_shadow_supported_ = false;
    std::vector<IlemuA32Range> restores_;
    bool keep_immutable_ = false;
    bool reset_image_supported_ = false;
    bool host_load_layout_supported_ {};
    bool anywhere_probe_supported_ = false;
    bool anywhere_search_supported_ = false;
    bool run_repair_supported_ = false;
    bool inline_page_supported_ = false;
    std::size_t inline_batch_limit_ = 0;
    // Allocate only the high-water mark actually returned. The executor
    // releases the loan after consuming the last RunOutcome of a turn.
    std::unique_ptr<InlinePage[]> inline_pages_;
    std::size_t inline_capacity_ = 0;
    // Control commands during writeback must not invalidate RUN views.
    std::vector<std::byte> receive_buffer_, control_buffer_;
    IlemuA32RunResult stream_result_;
    std::array<std::uint32_t, ILEMU_A32_MAX_DIRTY_PAGES> stream_dirty_;
    std::span<const std::byte> received_;
};

}
