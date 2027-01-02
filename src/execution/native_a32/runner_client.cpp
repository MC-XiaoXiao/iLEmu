/* SPDX-License-Identifier: GPL-3.0-or-later */
#if defined(__linux__)
#include "runner_client.hpp"
#include "runner_reaper.hpp"
#include "runner/run_exchange.h"
#include "exchange_scope.hpp"
#include "execution/native_dispatch.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/memfd.h>
#include <poll.h>
#include <sched.h>
#include <spawn.h>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utility>

#if defined(__aarch64__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

namespace ilemu::execution::native_a32 {
namespace {

using namespace std::chrono_literals;
constexpr auto transport_timeout = 2s;
constexpr auto reply_padding = (alignof(IlemuA32RunResult) -
    sizeof(IlemuA32Header) % alignof(IlemuA32RunResult)) % alignof(IlemuA32RunResult);
constexpr auto receive_wait = 20ms;
constexpr unsigned required_capabilities = ILEMU_A32_CAP_VFP |
    ILEMU_A32_CAP_TLS | ILEMU_A32_CAP_SVC | ILEMU_A32_CAP_TIMEOUT;

bool shared_monotonic_epoch()
{
    // The C++ steady-clock epoch is implementation-defined. Only use the
    // runner's Linux counter if it agrees with the pacer's clock.
    timespec stamp {};
    const auto before = std::chrono::steady_clock::now().time_since_epoch();
    if (::clock_gettime(CLOCK_MONOTONIC, &stamp))
        return false;
    const auto after = std::chrono::steady_clock::now().time_since_epoch();
    const auto point = std::chrono::seconds { stamp.tv_sec } +
        std::chrono::nanoseconds { stamp.tv_nsec };
    return before <= point && point <= after;
}

[[noreturn]] void system_error(std::string operation, int error)
{
    throw std::system_error(error, std::generic_category(),
        "native-a32 " + operation);
}

[[noreturn]] void protocol_error(const char* operation)
{
    throw std::runtime_error(std::string("native-a32 runner ") + operation);
}

void check_deadline(std::chrono::steady_clock::time_point deadline)
{
    if (std::chrono::steady_clock::now() >= deadline)
        protocol_error("did not respond within the transport timeout");
}

struct RangeFrame {
    IlemuA32Header header;
    IlemuA32Range range;
};
static_assert(sizeof(RangeFrame) == sizeof(IlemuA32Header) + sizeof(IlemuA32Range));

RangeFrame range_frame(std::uint32_t opcode, std::uint32_t base,
    unsigned permissions, std::uint32_t extra = 0)
{
    return { { ILEMU_A32_MAGIC, ILEMU_A32_VERSION, opcode,
                 static_cast<std::uint32_t>(sizeof(IlemuA32Range)) + extra, 0 },
        { base, ILEMU_A32_PAGE_SIZE, permissions } };
}

[[noreturn]] void range_error(std::uint32_t opcode, std::uint32_t base,
    const RunnerResponseError& error)
{
    std::ostringstream where;
    where << "native-a32 runner "
          << (opcode == ILEMU_A32_MAP ? "map" :
                 opcode == ILEMU_A32_PROTECT ? "protect" : "unmap")
          << " guest page 0x" << std::hex << base;
    throw RunnerResponseError(error.code(), where.str());
}

void retain_matched_error(std::exception_ptr error, std::exception_ptr& first_error)
{
    if (!error)
        return;
    try {
        std::rethrow_exception(error);
    } catch (const RunnerResponseError&) {
        if (!first_error)
            first_error = std::move(error);
    }
}

class Descriptor {
public:
    explicit Descriptor(int fd = -1) noexcept : fd_(fd) {}
    ~Descriptor() { reset(); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const noexcept { return fd_; }
    int release() noexcept { return std::exchange(fd_, -1); }
    void reset(int fd = -1) noexcept
    {
        if (fd_ != -1)
            close(fd_);
        fd_ = fd;
    }

private:
    int fd_;
};

struct SpawnActions {
    posix_spawn_file_actions_t actions;

    SpawnActions()
    {
        const auto error = posix_spawn_file_actions_init(&actions);
        if (error != 0)
            system_error("create runner spawn actions", error);
    }
    ~SpawnActions() { posix_spawn_file_actions_destroy(&actions); }

    int launch(pid_t& child, const char* path, char* const args[], char* const environment[])
    {
#if defined(__ANDROID__) && defined(POSIX_SPAWN_USEVFORK)
        // With file actions Bionic otherwise forks the entire emulator,
        // including the page tables of every resident guest. Keep all
        // child-side work inside posix_spawn's file actions and exec.
        posix_spawnattr_t attributes;
        if (posix_spawnattr_init(&attributes) == 0) {
            const auto configured = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_USEVFORK);
            const auto error = posix_spawn(&child, path, &actions,
                configured == 0 ? &attributes : nullptr, args, environment);
            posix_spawnattr_destroy(&attributes);
            return error;
        }
#endif
        return posix_spawn(&child, path, &actions, nullptr, args, environment);
    }
};

template<typename T>
auto bytes_of(const T& value)
{
    return std::as_bytes(std::span { &value, 1 });
}

template<typename T>
auto writable_bytes_of(T& value)
{
    return std::as_writable_bytes(std::span { &value, 1 });
}

bool host_background(bool background) noexcept
{
#if defined(__ANDROID__)
    return background && ExchangeScope::background_throttled();
#else
    return background;
#endif
}

bool single_cpu_handoff([[maybe_unused]] bool reply_futex) noexcept
{
#if defined(__ANDROID__)
    return reply_futex && ExchangeScope::single_cpu_direct();
#else
    return false;
#endif
}

std::uint32_t slot_flags(std::uint32_t slot, bool background)
{
    // Non-leader workers select SCHED_BATCH themselves from this bit.
    return (slot << 1U) | (background ? 1U : 0U);
}

IlemuA32ThreadView thread_view(const IlemuKernelView& view)
{
    return { view.thread_self_id, view.signal_mask, view.has_signal_mask, 0 };
}

// The async wire body after a 20-byte header can be only word-aligned.
// Write the fields in place without forming an unaligned request object.
void export_run(void* destination, const CpuThreadState& thread,
    std::uint32_t timeout_ms, std::uint32_t flags, IlemuA32ThreadView view)
{
    const auto put = [out = static_cast<std::byte*>(destination)](std::size_t offset, const auto& value) {
        std::memcpy(out + offset, &value, sizeof(value));
    };
    static_assert(offsetof(IlemuA32RunRequest, state) == 0);
    static_assert(sizeof(IlemuA32State::regs) == sizeof(thread.registers));
    static_assert(sizeof(IlemuA32State::d) == sizeof(thread.extension_registers));
    put(offsetof(IlemuA32State, regs), thread.registers);
    put(offsetof(IlemuA32State, cpsr), thread.cpsr);
    put(offsetof(IlemuA32State, fpscr), thread.fpscr);
    put(offsetof(IlemuA32State, d), thread.extension_registers);
    put(offsetof(IlemuA32State, thread_pointer_read_only), thread.cthread_self.value_or(0));
    put(offsetof(IlemuA32State, thread_pointer_user_rw), thread.thread_pointer_user_rw);
    put(offsetof(IlemuA32RunRequest, timeout_ms), timeout_ms);
    put(offsetof(IlemuA32RunRequest, reserved), flags);
    put(offsetof(IlemuA32RunRequest, thread), view);
}

// CNTFRQ is a 32-bit frequency. A 32-bit relative nanosecond window
// keeps even the largest product in 64 bits. Never scale an absolute clock.
struct SpinTimer {
    std::uint64_t start, budget;

    static constexpr std::uint64_t ticks(std::uint32_t frequency, std::uint32_t ns)
    {
        return std::uint64_t { frequency } * ns / 1'000'000'000U;
    }

    constexpr bool expired(std::uint64_t now) const { return now - start >= budget; }
};

#if defined(__aarch64__)
struct SpinClock {
    std::uint32_t frequency;
    bool events;
};

const SpinClock& spin_clock()
{
    static const auto clock = [] {
        std::uint64_t frequency;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
        return SpinClock { static_cast<std::uint32_t>(frequency),
            frequency && (getauxval(AT_HWCAP) & HWCAP_EVTSTRM) != 0 };
    }();
    return clock;
}

std::uint64_t counter_ticks()
{
    std::uint64_t ticks;
    asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}
#endif

// AArch64 probe budgets in microseconds.
enum class ReplySpin : unsigned {
    Park = 0, Background = 4, Short = 10, Recovery = 20, WakeForeground = 24,
    WakeOwner = 40, Foreground = 36, Owner = 56
};

ReplySpin reply_spin(bool owner, bool background, unsigned slow, bool woke_runner)
{
    if (background)
        return slow >= 2 ? ReplySpin::Park : ReplySpin::Background;
    if (slow >= 2)
        return ReplySpin::Short;
    if (slow)
        return owner ? ReplySpin::WakeOwner : ReplySpin::Recovery;
    // A wake that found a sleeper includes host scheduling latency. Keep
    // the full probe for back-to-back exchanges and raced request parks.
    if (woke_runner)
        return owner ? ReplySpin::WakeOwner : ReplySpin::WakeForeground;
    return owner ? ReplySpin::Owner : ReplySpin::Foreground;
}

bool spin_for_reply([[maybe_unused]] IlemuA32FrameSlot& reply, ReplySpin mode)
{
    if (mode == ReplySpin::Park)
        return false;
#if defined(__aarch64__)
    const auto ready = [&] {
        return __atomic_load_n(&reply.state, __ATOMIC_RELAXED) != ILEMU_A32_LISTENING;
    };
    const auto& budgets = spin_clock();
    const auto budget = SpinTimer::ticks(budgets.frequency, static_cast<unsigned>(mode) * 1000U);
    if (!budget)
        return ready();
    if (budgets.events) {
        // take_frame acquires the payload. LDXR here only arms the monitor.
        // Check publication before reading the timer, including on the first
        // wake. The event stream bounds a WFE with no publisher.
        const auto listening = [&] {
            std::uint32_t state;
            asm volatile("ldxr %w0, [%1]" : "=&r"(state) : "r"(&reply.state) : "memory");
            return state == ILEMU_A32_LISTENING;
        };
        constexpr unsigned max_wakes = 4096U;
        bool pending = listening();
        if (pending) {
            // A single event-stream sleep can span the entire probe. Only
            // the non-sleeping YIELD path can amortize counter reads.
            const SpinTimer timer { counter_ticks(), budget };
            for (unsigned i = 0; i < max_wakes; ++i) {
                asm volatile("wfe" ::: "memory");
                pending = listening();
                if (!pending || timer.expired(counter_ticks()))
                    break;
            }
        }
        asm volatile("clrex" ::: "memory");
        return !pending;
    }
    if (ready())
        return true;
    const SpinTimer timer { counter_ticks(), budget };
    constexpr unsigned max_probes = 4096U;
    for (unsigned i = 1; i <= max_probes; ++i) {
        asm volatile("yield");
        if (ready())
            return true;
        if (i % 32 == 0 && timer.expired(counter_ticks()))
            break;
    }
    return false;
#elif defined(__x86_64__) || defined(__i386__)
    const unsigned probes = mode <= ReplySpin::Short ? 64U :
        mode == ReplySpin::Foreground || mode == ReplySpin::Owner ? 512U : 256U;
    for (unsigned i = 0; i < probes; ++i) {
        if (__atomic_load_n(&reply.state, __ATOMIC_RELAXED) != ILEMU_A32_LISTENING)
            return true;
        __builtin_ia32_pause();
    }
#endif
    return false;
}

// Both carriers offer the next request immediately before publishing the
// reply. In that narrow gap let the sender finish without forcing a WAKE.
// This is only a hint. The reply CAS still arbitrates every park and
// take_frame still acquires the payload, including a late stream fallback.
bool arm_reply_wait(IlemuA32FrameSlot& reply, const IlemuA32FrameSlot& request, bool no_spin)
{
    if (!no_spin && __atomic_load_n(&request.state, __ATOMIC_RELAXED) == ILEMU_A32_LISTENING) {
        for (unsigned i = 0; i < 16U; ++i) {
            if (__atomic_load_n(&reply.state, __ATOMIC_RELAXED) != ILEMU_A32_LISTENING)
                return false;
#if defined(__aarch64__) || defined(__arm__)
            asm volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
    }
    std::uint32_t expected = ILEMU_A32_LISTENING;
    return __atomic_compare_exchange_n(&reply.state, &expected, ILEMU_A32_WAITING,
        false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

} // namespace

// Both sides retain the original stream parser, including repair receipts.
// A complete batch can use the shared slots, and a streamed RUN can use
// an offered reply slot after waking the helper.
class RunnerClient::RunExchange {
public:
    static std::shared_ptr<RunExchange> prepare(Descriptor& inherited, bool v4)
    {
        const auto size = v4 ? sizeof(IlemuA32ExchangeV4) : sizeof(IlemuA32RunExchange);
        Descriptor file { static_cast<int>(syscall(SYS_memfd_create, "ilemu-a32-run",
            MFD_CLOEXEC | MFD_ALLOW_SEALING)) };
        if (file.get() < 0 || ftruncate(file.get(), static_cast<off_t>(size)) != 0 ||
            fcntl(file.get(), F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0)
            return {};
        inherited.reset(fcntl(file.get(), F_DUPFD_CLOEXEC, ILEMU_A32_EXCHANGE_FD + 1));
        if (inherited.get() < 0)
            return {};
        auto exchange = std::make_shared<RunExchange>();
        auto* mapping = mmap(nullptr, size,
            PROT_READ | PROT_WRITE, MAP_SHARED, file.get(), 0);
        if (mapping == MAP_FAILED)
            return {};
        exchange->mapping_size_ = size;
        exchange->frames_ = static_cast<IlemuA32RunExchange*>(mapping);
        return exchange;
    }

    ~RunExchange()
    {
        if (frames_)
            munmap(frames_, mapping_size_);
    }

    std::size_t mapping_size_ {};
    RunExchange() = default;
    RunExchange(const RunExchange&) = delete;
    RunExchange& operator=(const RunExchange&) = delete;

    IlemuA32AsyncChannel& async(unsigned index)
    {
        return reinterpret_cast<IlemuA32ExchangeV4*>(frames_)->async_channels[index];
    }

    IlemuA32FrameSlot* request_slot() noexcept { return &frames_->request; }

    void reset_sample() noexcept
    {
        __atomic_store_n(sample_slot(frames_), 0, __ATOMIC_RELAXED);
    }

    // The receiver can park between our initial state check and publication.
    // Once either CAS commits the batch, never resend it on the socket. Even
    // a missed wake leaves the receiver's bounded wait and final take intact.
    bool publish_request(std::uint32_t size) noexcept
    {
        auto* slot = request_slot();
        woke_runner_ = false;
        if (publish_frame(slot, size))
            return true;
        std::uint32_t expected = ILEMU_A32_WAITING;
        if (!__atomic_compare_exchange_n(&slot->state, &expected, size, false,
                __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return false;
        woke_runner_ = syscall(SYS_futex, &slot->state, FUTEX_WAKE, 1, nullptr, nullptr, 0) > 0;
        return true;
    }

    bool commit_request(std::uint32_t size) noexcept
    {
        offer_frame(&frames_->reply);
        if (publish_request(size))
            return true;
        take_frame(&frames_->reply);
        return false;
    }

    // Both ordinary and repair RUNs put their register file directly in
    // the offered slot. Only restore ranges are outside header.payload_size.
    bool try_run(const IlemuA32Header& header, const CpuThreadState& thread,
        std::uint32_t timeout_ms, std::uint32_t flags, IlemuA32ThreadView view,
        std::span<const std::byte> trailer, std::span<const IlemuA32Range> restores,
        std::span<const std::byte> prefix, std::span<const std::byte> data)
    {
        if (!reply_offered(request_slot()))
            return false;
        const auto body_size = sizeof(header) + header.payload_size;
        if (body_size > sizeof(frames_->request_bytes) ||
            restores.size_bytes() > sizeof(frames_->request_bytes) - body_size)
            return false;
        const auto size = static_cast<std::uint32_t>(body_size + restores.size_bytes());
        auto* out = request_payload(frames_, size);
        if (restores.empty()) {
            std::memcpy(out, &header, sizeof(header));
        } else {
            auto prefixed = header;
            prefixed.status = static_cast<std::uint32_t>(restores.size());
            std::memcpy(out, &prefixed, sizeof(prefixed));
            std::memcpy(out + sizeof(header), restores.data(), restores.size_bytes());
            out += restores.size_bytes();
        }
        out += sizeof(header);
        if (!prefix.empty()) {
            std::memcpy(out, prefix.data(), prefix.size());
            out += prefix.size();
        }
        export_run(out, thread, timeout_ms, flags, view);
        out += sizeof(IlemuA32RunRequest);
        if (!trailer.empty())
            std::memcpy(out, trailer.data(), trailer.size());
        if (!data.empty())
            std::memcpy(out + trailer.size(), data.data(), data.size());
        return commit_request(size);
    }

    // Single VM commands have a header-only success receipt. Write the
    // range and optional page bytes directly into the slot and avoid a
    // vector snapshot on success. Errors still use receive_header().
    bool try_command(RunnerClient& owner, std::uint32_t opcode, std::span<const std::byte> body,
        std::span<const std::byte> data, Clock::time_point deadline)
    {
        const auto size = sizeof(IlemuA32Header) + body.size() + data.size();
        if (size > sizeof(frames_->request_bytes) || !reply_offered(request_slot()))
            return false;
        IlemuA32Header header { ILEMU_A32_MAGIC, ILEMU_A32_VERSION, opcode,
            static_cast<std::uint32_t>(body.size() + data.size()), 0 };
        auto* out = request_payload(frames_, size);
        std::memcpy(out, &header, sizeof(header));
        if (body.size() == sizeof(IlemuA32Range))
            std::memcpy(out + sizeof(header), body.data(), sizeof(IlemuA32Range));
        else if (!body.empty())
            std::memcpy(out + sizeof(header), body.data(), body.size());
        if (!data.empty())
            std::memcpy(out + sizeof(header) + body.size(), data.data(), data.size());
        if (!commit_request(static_cast<std::uint32_t>(size)))
            return false;
#if defined(__ANDROID__)
        if (auto* scope = ExchangeScope::current())
            scope->track();
#endif
        const auto length = take_reply(owner, false, false, deadline, nullptr);
        header.payload_size = 0;
        if (length == sizeof(header) && !std::memcmp(frames_->reply_bytes, &header, sizeof(header)))
            return true;
        if (length)
            snapshot_batch(length, owner.control_buffer_, owner.received_, 1);
        owner.receive_reply(opcode, {}, deadline);
        return true;
    }

    bool try_send(std::span<const iovec> segments)
    {
        if (!reply_offered(request_slot()))
            return false;
        std::size_t size;
        // Ordinary RUNs already include the header in their wire image.
        if (segments.size() == 1 && segments.front().iov_len <= sizeof(frames_->request_bytes)) {
            size = segments.front().iov_len;
            auto* cursor = request_payload(frames_, size);
            constexpr auto clean = sizeof(IlemuA32Header) + sizeof(IlemuA32RunRequest);
            if (size == clean)
                std::memcpy(cursor, segments.front().iov_base, clean);
            else
                std::memcpy(cursor, segments.front().iov_base, size);
        } else if (segments.size() == 2 && segments[0].iov_len == sizeof(IlemuA32Header) &&
            segments[1].iov_len <= sizeof(frames_->request_bytes) - sizeof(IlemuA32Header)) {
            size = sizeof(IlemuA32Header) + segments[1].iov_len;
            auto* cursor = request_payload(frames_, size);
            std::memcpy(cursor, segments[0].iov_base, sizeof(IlemuA32Header));
            std::memcpy(cursor + sizeof(IlemuA32Header), segments[1].iov_base, segments[1].iov_len);
        } else {
            size = 0;
            for (const auto& part : segments) {
                if (part.iov_len > sizeof(frames_->request_bytes) - size) {
                    publish_request(ILEMU_A32_STREAM);
                    return false;
                }
                size += part.iov_len;
            }
            auto* cursor = request_payload(frames_, size);
            for (const auto& part : segments) {
                if (part.iov_len)
                    std::memcpy(cursor, part.iov_base, part.iov_len);
                cursor += part.iov_len;
            }
        }
        return commit_request(static_cast<std::uint32_t>(size));
    }

    void offer_reply() noexcept { offer_frame(&frames_->reply); }

    std::uint32_t take_reply(RunnerClient& owner, bool skip_spin, bool run,
        Clock::time_point deadline, const SvcBatch::Sample* sample, bool watchdog = false)
    {
        auto& reply = frames_->reply;
        auto& slow = run ? slow_runs_ : slow_commands_;
        const auto* dispatch = NativeDispatchScope::current();
        const bool background = dispatch && dispatch->background;
#if defined(__ANDROID__)
        const bool control_owner = run && ExchangeScope::current() != nullptr;
        const bool no_spin = (run || owner.leader_placement_.target == RunnerPlacement::Direct) &&
            single_cpu_handoff(owner.reply_futex_ && owner.vm_ranges_);
#else
        constexpr bool control_owner = false, no_spin = false;
#endif
        if (run) {
            const auto turn = 2U * ilemu_a32_run_slot(owner.run_slot_flags_) + unsigned(control_owner);
            const bool hot_svc = last_svc_ && turn == last_turn_ && !background && !woke_runner_;
            if (watchdog && !hot_svc)
                skip_spin = true;
            last_turn_ = turn;
            last_svc_ = false;
        }
        const bool measure_sleep = !no_spin && !skip_spin && !sample;
        bool late = false;
        if (__atomic_load_n(&reply.state, __ATOMIC_RELAXED) == ILEMU_A32_LISTENING) {
            if (!no_spin && (sample || !owner.reply_futex_))
                wait_for_reply(reply, deadline, sample ? 140us : 24us, sample);
            // After the sampling window closes the runner already declines
            // further samples. Keep its reply slot open instead of forcing
            // a writev and pipe read for the final result.
            if (owner.reply_futex_ && (!sample ||
                    __atomic_load_n(&reply.state, __ATOMIC_RELAXED) == ILEMU_A32_LISTENING)) {
                const auto mode = measure_sleep ?
                    reply_spin(control_owner, background, slow, woke_runner_) : ReplySpin::Park;
                if (mode == ReplySpin::Park || !spin_for_reply(reply, mode))
                    late = park_for_reply(owner, reply, deadline, measure_sleep, no_spin);
            }
        }
        const auto length = take_frame(&reply);
        if (measure_sleep)
            slow = next_slow_waits(slow, late);
        if (!length || length == ILEMU_A32_WAITING)
            return 0;
        if (length < sizeof(IlemuA32Header) || length > sizeof(frames_->reply_bytes))
            protocol_error("returned an invalid shared batch length");
        return length;
    }

    // A successful, trailer-free RUN echoes the entire request header.
    // Copy the result once to private storage. Other replies (including
    // errors) still go through the common snapshot and stream parser.
    bool receive_run(RunnerClient& owner, const IlemuA32Header& request,
        Clock::time_point deadline, const SvcBatch::Sample* sample, bool watchdog)
    {
        const auto length = take_reply(owner, false, true, deadline, sample, watchdog);
        if (!length)
            return false;
        static_assert(sizeof(IlemuA32RunResult) == sizeof(IlemuA32RunRequest));
        if (length == sizeof(request) + sizeof(IlemuA32RunResult) &&
            request.payload_size == sizeof(IlemuA32RunRequest) &&
            !std::memcmp(frames_->reply_bytes, &request, sizeof(request))) {
            std::memcpy(&owner.stream_result_, frames_->reply_bytes + sizeof(request), sizeof(owner.stream_result_));
            last_svc_ = owner.stream_result_.reason == ILEMU_A32_SVC;
            return true;
        }
        snapshot_batch(length, owner.receive_buffer_, owner.received_, 1);
        return false;
    }

    void receive_batch(RunnerClient& owner, bool skip_spin, bool run,
        Clock::time_point deadline, std::size_t expected_replies, const SvcBatch::Sample* sample)
    {
        if (const auto length = take_reply(owner, skip_spin, run, deadline, sample))
            snapshot_batch(length, run ? owner.receive_buffer_ : owner.control_buffer_,
                owner.received_, expected_replies);
    }

private:
    void snapshot_batch(std::uint32_t length, std::vector<std::byte>& buffer,
        std::span<const std::byte>& received, std::size_t expected_replies)
    {
        // The 20-byte header precedes an eight-byte-aligned RUN result.
        const auto* source = reinterpret_cast<const std::byte*>(frames_->reply_bytes);
        if (buffer.size() < length + reply_padding) {
            // Within capacity only the new suffix needs initialization.
            if (buffer.capacity() < length + reply_padding) {
                buffer.clear();
                buffer.reserve(std::min(std::bit_ceil(length + reply_padding),
                    sizeof(frames_->reply_bytes) + reply_padding));
            }
            buffer.resize(length + reply_padding);
        }
        auto* snapshot = buffer.data() + reply_padding;
        // memcpy starts the lifetime of the typed objects in the snapshot.
        // A clean call batch adds one count word to an ordinary RUN reply.
        constexpr auto clean = sizeof(IlemuA32Header) + sizeof(IlemuA32RunResult);
        if (length == clean)
            std::memcpy(snapshot, source, clean);
        else if (length == clean + sizeof(std::uint32_t))
            std::memcpy(snapshot, source, clean + sizeof(std::uint32_t));
        else if (length == sizeof(IlemuA32Header))
            std::memcpy(snapshot, source, sizeof(IlemuA32Header));
        else
            std::memcpy(snapshot, source, length);
        if (expected_replies == 1) {
            IlemuA32Header header;
            std::memcpy(&header, snapshot, sizeof(header));
            if (header.payload_size != length - sizeof(header))
                protocol_error("returned an invalid shared reply length");
            received = { snapshot, length };
            return;
        }
        for (std::size_t offset = 0; offset != length;) {
            IlemuA32Header header;
            if (length - offset < sizeof(header))
                protocol_error("returned an incomplete shared header");
            std::memcpy(&header, snapshot + offset, sizeof(header));
            offset += sizeof(header);
            if (header.payload_size > length - offset)
                protocol_error("returned an incomplete shared reply");
            offset += header.payload_size;
            if (!expected_replies)
                protocol_error("returned extra shared replies");
            --expected_replies;
        }
        if (expected_replies)
            protocol_error("returned an incomplete shared batch");
        received = { snapshot, length };
    }

    bool park_for_reply(RunnerClient& owner, IlemuA32FrameSlot& reply,
        Clock::time_point deadline, bool measure_sleep, bool no_spin)
    {
        // Leave LISTENING published during the clock read. A reply in
        // this interval needs neither a wake nor a kernel wait.
        const auto started = Clock::now();
        if (!arm_reply_wait(reply, frames_->request, no_spin))
            return false;
        auto now = started;
        bool slept = false;
        // take_frame performs the acquire, including after a raced park.
        while (__atomic_load_n(&reply.state, __ATOMIC_RELAXED) == ILEMU_A32_WAITING) {
            owner.check_startup();
            const auto remaining = deadline - now;
            if (remaining <= Clock::duration::zero())
                protocol_error("did not respond within the transport timeout");
            const auto slice = std::min<Clock::duration>(remaining, owner.startup_ ? 1ms : 20ms);
            const timespec timeout { 0, static_cast<long>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(slice).count()) };
            const auto status = syscall(SYS_futex, &reply.state, FUTEX_WAIT, ILEMU_A32_WAITING,
                &timeout, nullptr, 0);
            slept |= status == 0;
            if (status == 0 || errno == EINTR || errno == EAGAIN) {
                if ((!slept || !measure_sleep) &&
                    __atomic_load_n(&reply.state, __ATOMIC_RELAXED) != ILEMU_A32_WAITING)
                    break;
                now = Clock::now();
                continue;
            }
            if (errno != ETIMEDOUT)
                system_error("wait for runner reply", errno);
            owner.check_startup();
            check_deadline(deadline);
            pollfd pipe { owner.reply_pipe_, POLLIN, 0 };
            if (poll(&pipe, 1, 0) < 0 && errno != EINTR)
                system_error("check runner reply pipe", errno);
            if (pipe.revents & (POLLHUP | POLLERR | POLLNVAL))
                protocol_error("closed its reply pipe");
            if (pipe.revents & POLLIN)
                break;
            now = Clock::now();
        }
        return measure_sleep && slept && now - started >= 32us;
    }

    void wait_for_reply(const IlemuA32FrameSlot& reply,
        Clock::time_point deadline, Clock::duration window, const SvcBatch::Sample* sample)
    {
        // Check the shared slot every iteration, but amortize monotonic
        // clock reads over short bursts. The stream fallback uses the same
        // absolute deadline even when this speculative wait runs out.
#if defined(__aarch64__)
        const auto frequency = spin_clock().frequency;
        const auto start = frequency ? counter_ticks() : 0;
#endif
        const auto now = Clock::now();
        if (deadline <= now)
            return;
        const auto until = std::min(deadline, now + window);
        auto* slot = sample ? sample_slot(frames_) : nullptr;
        unsigned remaining = ILEMU_A32_MAX_SVC_COMPLETIONS;
        // take_frame acquires the payload. During the probe only the
        // sample handshake needs ordering, independent of the reply slot.
#if defined(__aarch64__)
        // Sample the transport deadline once. The counter and the host
        // clock need not share an epoch. Both caller windows fit in 140 us.
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(until - now).count();
        const SpinTimer timer { start, SpinTimer::ticks(frequency, static_cast<std::uint32_t>(ns)) };
        constexpr unsigned clock_stride = 64;
        const auto expired = [&] { return frequency ? timer.expired(counter_ticks()) : Clock::now() >= until; };
#else
        constexpr unsigned clock_stride = 32;
        const auto expired = [&] { return Clock::now() >= until; };
#endif
        for (unsigned iteration = 1;
             __atomic_load_n(&reply.state, __ATOMIC_RELAXED) == ILEMU_A32_LISTENING;
             ++iteration) {
            if (slot && __atomic_load_n(slot, __ATOMIC_ACQUIRE) == 1) {
                const auto values = sample->read();
                std::memcpy(slot + 4, values.data(), 2 * sizeof(std::uint32_t));
                __atomic_store_n(slot, 0, __ATOMIC_RELEASE);
                if (!--remaining)
                    slot = nullptr;
            }
#if defined(__i386__) || defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__arm__) || defined(__aarch64__)
            __asm__ volatile("yield");
#endif
            if (iteration % clock_stride == 0 && expired())
                break;
        }
    }

    unsigned slow_runs_ = 0, slow_commands_ = 0;
    unsigned last_turn_ {};
    bool woke_runner_ = false, last_svc_ = false;
    IlemuA32RunExchange* frames_ = nullptr;
};

RunnerClient::RunnerClient(const std::filesystem::path& path,
    const std::atomic_bool* start_cancelled, const RunnerStartupControl* startup,
    std::shared_ptr<RunnerReaper> reaper)
    : reaper_(std::move(reaper))
    , start_cancelled_(start_cancelled)
    , startup_(startup)
{
    check_startup();
#if defined(__ANDROID__)
    // Only pool warmers supply a cancellation flag. Demand starts may run
    // on an already placed lane or on the control owner itself.
    if (start_cancelled)
        prefer_android_helper_cores();
#endif

    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) < 0)
        system_error("create runner socket", errno);
    Descriptor peer { fds[1] };
    Descriptor channel { fds[0] };
    Descriptor reply_pipe;
    Descriptor reply_peer;
#if defined(__ANDROID__) || defined(ILEMU_A32_TEST_EXCHANGE)
    // Keep MSG_NOSIGNAL for commands. A dedicated reply pipe avoids the
    // extra socket wakeups observed on Android during synchronous RUNs.
    int reply_fds[2];
    if (pipe2(reply_fds, O_CLOEXEC) == 0) {
        reply_pipe.reset(reply_fds[0]);
        reply_peer.reset(reply_fds[1]);
        if (fcntl(reply_pipe.get(), F_SETFL, O_NONBLOCK) < 0)
            system_error("set runner reply pipe nonblocking", errno);
        if (shutdown(channel.get(), SHUT_RD) < 0)
            system_error("disable reads from runner command socket", errno);
    }
#endif
    const bool use_reply_pipe = reply_pipe.get() >= 0;
    const timeval timeout { 0, std::chrono::duration_cast<std::chrono::microseconds>(
                                   receive_wait).count() };
    if (!use_reply_pipe &&
        setsockopt(channel.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
        system_error("set runner receive timeout", errno);

    int alias_fds[2] { -1, -1 };
    static_cast<void>(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, alias_fds));
    Descriptor alias_channel { alias_fds[0] };
    Descriptor alias_peer { alias_fds[1] };
    // Move child sources away from the fixed destinations before any dup2.
    // Parent-only endpoints remain CLOEXEC.
    const auto prepare_source = [](Descriptor& descriptor) {
        const int fd = descriptor.get();
        if (fd > ILEMU_A32_EXCHANGE_FD)
            return true;
        if (fd < 0)
            return false;
        const auto copy = fcntl(fd, F_DUPFD_CLOEXEC, ILEMU_A32_EXCHANGE_FD + 1);
        if (copy < 0)
            return false;
        descriptor.reset(copy);
        return true;
    };
    if (!prepare_source(peer))
        system_error("duplicate runner socket", errno);
    if (use_reply_pipe && !prepare_source(reply_peer))
        system_error("duplicate runner reply pipe", errno);
    if (!prepare_source(alias_peer))
        alias_channel.reset(-1);

    Descriptor exchange_peer;
    // A V3-only launch explicitly requests the legacy backing size.
    const bool v4 = !std::getenv(ILEMU_A32_EXCHANGE_ENV) || std::getenv(ILEMU_A32_EXCHANGE_V4_ENV);
#if defined(__ANDROID__) || defined(ILEMU_A32_TEST_EXCHANGE)
    if (use_reply_pipe)
        exchange_ = RunExchange::prepare(exchange_peer, v4);
#endif
    SpawnActions spawn;
    auto error = posix_spawn_file_actions_addclose(&spawn.actions, channel.get());
    if (error == 0)
        error = posix_spawn_file_actions_adddup2(
            &spawn.actions, peer.get(), ILEMU_A32_SOCKET_FD);
    if (error == 0)
        error = posix_spawn_file_actions_addclose(&spawn.actions, peer.get());
    if (error == 0 && alias_channel.get() >= 0)
        error = posix_spawn_file_actions_adddup2(&spawn.actions, alias_peer.get(),
            ILEMU_A32_ALIAS_CHANNEL_FD);
    if (error == 0 && use_reply_pipe)
        error = posix_spawn_file_actions_adddup2(&spawn.actions, reply_peer.get(),
            ILEMU_A32_REPLY_PIPE_FD);
    if (error == 0 && exchange_)
        error = posix_spawn_file_actions_adddup2(&spawn.actions, exchange_peer.get(),
            ILEMU_A32_EXCHANGE_FD);
    if (error != 0)
        system_error("configure runner socket", error);
    auto executable = path.native();
    char* args[] = { executable.data(), nullptr };
    char alias_environment[] = "ILEMU_DATA_ALIAS_CHANNEL=1";
    char reply_pipe_environment[] = ILEMU_A32_REPLY_PIPE_ENV "=1";
    char control_environment[] = ILEMU_A32_EXCHANGE_V5_CONTROL_ENV "=" ILEMU_A32_EXCHANGE_WAIT_MODE;
    char exchange_environment[] = ILEMU_A32_EXCHANGE_V5_ENV "=" ILEMU_A32_EXCHANGE_WAIT_MODE;
    char hello_environment[] = ILEMU_A32_HELLO_V2_ENV "=1";
    char* environment[5] { hello_environment };
    std::size_t environment_count = 1;
    if (alias_channel.get() >= 0)
        environment[environment_count++] = alias_environment;
    if (use_reply_pipe)
        environment[environment_count++] = reply_pipe_environment;
    if (exchange_)
        environment[environment_count] = v4 ? exchange_environment : control_environment;
    pid_t child = -1;
    if (!RunnerReaper::reserve())
        throw RunnerReaper::CapacityReached {};
    error = spawn.launch(child, executable.c_str(), args, environment);
    if (error != 0) {
        RunnerReaper::release();
        system_error("launch runner " + executable, error);
    }
    channel_ = channel.release();
    reply_pipe_ = reply_pipe.release();
    pid_ = child;
    peer.reset();
    reply_peer.reset();

    try {
        IlemuA32HelloV2 greeting {};
        const auto deadline = transport_deadline();
        const auto size = receive_header(ILEMU_A32_HELLO, deadline).payload_size;
        if (size != sizeof(IlemuA32Hello) && size != sizeof(greeting))
            protocol_error("returned an invalid HELLO size");
        receive_bytes(writable_bytes_of(greeting).first(size), deadline);
        const auto& hello = greeting.hello;
        reply_futex_ = (greeting.extensions & ILEMU_A32_EXT_REPLY_FUTEX) != 0;
        keep_immutable_ = (greeting.extensions & ILEMU_A32_EXT_KEEP_IMMUTABLE) != 0;
        vm_ranges_ = (greeting.extensions & ILEMU_A32_EXT_VM_RANGES) != 0;
        immutable_supported_ = (greeting.extensions & ILEMU_A32_EXT_IMMUTABLE) != 0;
        map_data_supported_ = (greeting.extensions & ILEMU_A32_EXT_MAP_DATA) != 0;
        private_write_repair_supported_ = (greeting.extensions & ILEMU_A32_EXT_PRIVATE_WRITE_REPAIR) != 0;
        tracked_read_repair_ = (greeting.extensions & ILEMU_A32_EXT_TRACKED_READ_REPAIR) != 0;
        start_cancelled_ = nullptr;
        if (hello.page_size != ILEMU_A32_PAGE_SIZE ||
            (hello.capabilities & required_capabilities) != required_capabilities)
            protocol_error("does not provide the required AArch32 host capabilities");
#if defined(__ANDROID__)
        ExchangeScope::place_new_runner(pid_);
#endif
        if (!(hello.capabilities & ILEMU_A32_CAP_RUN_EXCHANGE))
            exchange_.reset();
        async_supported_ = v4 && exchange_ && (greeting.extensions & ILEMU_A32_EXT_ASYNC_CHANNELS);
        stream_run_reply_supported_ = (hello.capabilities & ILEMU_A32_CAP_STREAM_RUN_REPLY) != 0;
        stream_push_reply_supported_ = (hello.capabilities & ILEMU_A32_CAP_STREAM_PUSH_REPLY) != 0;
        write_guards_ = (hello.capabilities & ILEMU_A32_CAP_WRITE_GUARDS) != 0;
        thread_slots_supported_ = (hello.capabilities & ILEMU_A32_CAP_THREAD_SLOTS) != 0;
        thread_view_supported_ = (greeting.extensions & ILEMU_A32_EXT_THREAD_VIEW) != 0;
        kernel_entry_supported_ = (greeting.extensions & ILEMU_A32_EXT_KERNEL_ENTRY) != 0;
        fast_trampolines_ = (greeting.extensions & ILEMU_A32_EXT_FAST_TRAMPOLINES) != 0;
        copyout_trampoline_ = (greeting.extensions & ILEMU_A32_EXT_COPYOUT_TRAMPOLINE) != 0;
        timeofday_copyout_supported_ =
            (greeting.extensions & ILEMU_A32_EXT_TIMEOFDAY_COPYOUT) != 0;
        call_inline_supported_ = (greeting.extensions & ILEMU_A32_EXT_CALL_INLINE) != 0;
        threads_supported_ = thread_slots_supported_ ||
            (hello.capabilities & ILEMU_A32_CAP_RUN_THREADS) != 0;
        register_calls_supported_ = (greeting.extensions & ILEMU_A32_EXT_COMPACT_CALLS) != 0;
        if (hello.capabilities & ILEMU_A32_CAP_RUN_SVC_COPYOUT_EXTENDED)
            svc_copyout_opcode_ = ILEMU_A32_RUN_SVC_COPYOUT_EXTENDED;
        else if (hello.capabilities & ILEMU_A32_CAP_RUN_SVC_COPYOUT)
            svc_copyout_opcode_ = ILEMU_A32_RUN_SVC_COPYOUT;
        svc_results_supported_ = (hello.capabilities & ILEMU_A32_CAP_RUN_SVC_RESULTS) != 0;
        svc_sample_supported_ = (hello.capabilities & ILEMU_A32_CAP_RUN_SVC_SAMPLE) != 0;
        mach_sample_supported_ = svc_sample_supported_ &&
            (hello.capabilities & ILEMU_A32_CAP_RUN_MACH_SAMPLE) != 0;
        svc_clock_supported_ = mach_sample_supported_ &&
            (hello.capabilities & ILEMU_A32_CAP_RUN_SVC_CLOCK) != 0 && shared_monotonic_epoch();
        read_shadow_supported_ = (hello.capabilities & ILEMU_A32_CAP_READ_SHADOW) != 0;
        reset_image_supported_ = (hello.capabilities & ILEMU_A32_CAP_RESET_IMAGE) != 0;
        host_load_layout_supported_ = (hello.capabilities & ILEMU_A32_CAP_HOST_LOAD_LAYOUT) != 0;
        anywhere_probe_supported_ =
            (hello.capabilities & ILEMU_A32_CAP_PROBE_ANYWHERE_RANGE) != 0;
        anywhere_search_supported_ = anywhere_probe_supported_ &&
            (hello.capabilities & ILEMU_A32_CAP_FIND_ANYWHERE_RANGE) != 0;
        run_repair_supported_ = write_guards_ &&
            (hello.capabilities & ILEMU_A32_CAP_RUN_AFTER_REPAIR) != 0;
        inline_page_supported_ = write_guards_ &&
            (hello.capabilities & ILEMU_A32_CAP_INLINE_DIRTY_PAGE) != 0;
        if (write_guards_) {
            if (hello.capabilities & ILEMU_A32_CAP_INLINE_DIRTY_BATCH_V2)
                inline_batch_limit_ = ILEMU_A32_MAX_INLINE_PAGES_V2;
            else if (hello.capabilities & ILEMU_A32_CAP_INLINE_DIRTY_BATCH)
                inline_batch_limit_ = ILEMU_A32_MAX_INLINE_PAGES;
        }
        tracked_write_guards_ = inline_batch_limit_ != 0 &&
            (hello.capabilities & ILEMU_A32_CAP_TRACKED_WRITE_GUARD) != 0;
        if ((hello.capabilities & ILEMU_A32_CAP_DATA_ALIAS) != 0)
            alias_channel_ = alias_channel.release();
        canonical_range_supported_ = (hello.capabilities & ILEMU_A32_CAP_CANONICAL_RANGE) != 0;
        canonical_run_supported_ = (hello.capabilities & ILEMU_A32_CAP_RUN_AFTER_CANONICAL) != 0;
        canonical_page_supported_ =
            (hello.capabilities & ILEMU_A32_CAP_CANONICAL_PAGE) != 0;
    } catch (...) {
        stop();
        throw;
    }
}

RunnerClient::~RunnerClient() { stop(); }

RunnerClient::AsyncChannel& RunnerClient::acquire_channel(std::uint32_t slot, bool direct,
    bool background, const IlemuKernelView* view)
{
    std::lock_guard lock(control_mutex_);
    if (!async_supported_)
        protocol_error("does not support async channels");
    if (!channels_)
        channels_ = std::make_unique<AsyncChannel[]>(ILEMU_A32_MAX_ASYNC_CHANNELS);
    AsyncChannel* best = nullptr;
#if defined(__ANDROID__)
    const auto policy = ExchangeScope::dispatch_policy(background, direct);
    auto leader = policy.placement;
#endif
    for (unsigned i = 0; i < ILEMU_A32_MAX_ASYNC_CHANNELS; ++i) {
        auto& ch = channels_[i];
        if (ch.leased) {
#if defined(__ANDROID__)
            leader = std::max(leader, ch.placement.target);
#endif
            continue;
        }
        ch.index = i;
        if (!best || (!best->tid && ch.tid))
            best = &ch;
        if (ch.tid && ch.mach_slot == slot) {
            best = &ch;
#if defined(__ANDROID__)
            if (leader != RunnerPlacement::Direct)
                continue;
#endif
            break;
        }
    }
    if (!best)
        system_error("async channel capacity exceeded", EBUSY);
#if defined(__ANDROID__)
    slot_configured_ = false;
    place_runner(leader, !best->tid);
#endif
    prepare_run_exchange();
    if (!best->tid) {
        IlemuA32OpenAsyncChannelReply reply {};
        command(ILEMU_A32_OPEN_ASYNC_CHANNEL, bytes_of(IlemuA32OpenAsyncChannelRequest { best->index }),
            {}, writable_bytes_of(reply));
        auto& frames = exchange_->async(best->index);
        if (!reply.tid || reply.tid > INT_MAX ||
            __atomic_load_n(&frames.carrier_tid, __ATOMIC_ACQUIRE) != reply.tid)
            protocol_error("invalid async carrier identity");
        best->tid = static_cast<pid_t>(reply.tid);
        ++layout_generation_; // pthread stack and alternate signal stack.
    }
#if defined(__ANDROID__)
    best->host_background = policy.host_background;
    ExchangeScope::place_carrier(best->tid, policy.placement, best->placement);
    set_leader_background(slot == 0 && best->host_background && leader != RunnerPlacement::Direct);
#else
    best->host_background = background;
    set_leader_background(slot == 0 && background);
#endif
    if (view && thread_slots_supported_ && kernel_entry_supported_)
        install_kernel_view(*view);
    // A cancelled singleton may have queued restores without sending RUN.
    if (!restores_.empty())
        command(ILEMU_A32_QUIESCE, {}, {}, {});
    if (best->mach_slot != slot || best->direct != direct || best->background != background) {
        best->slow_replies = 0;
        best->last_svc = false;
    }
    best->direct = direct;
    best->background = background;
    best->mach_slot = slot;
    {
        std::lock_guard publication(best->publication);
        best->cancelled = false;
        __atomic_store_n(&exchange_->async(best->index).interrupt_gen, 0, __ATOMIC_RELEASE);
        best->leased = true;
    }
    return *best;
}

void RunnerClient::release_channel(AsyncChannel& channel) noexcept
{
    std::lock_guard lock(control_mutex_);
    {
        std::lock_guard publication(channel.publication);
        channel.leased = false;
    }
#if defined(__ANDROID__)
    // A direct turn may finish while a sibling still owns an async lease.
    if (channel.placement.target == leader_placement_.target) {
        std::optional<RunnerPlacement> next;
        for (const auto& peer : std::span(channels_.get(), ILEMU_A32_MAX_ASYNC_CHANNELS)) {
            if (peer.leased && (!next || peer.placement.target > *next))
                next = peer.placement.target;
        }
        if (next && *next != leader_placement_.target)
            place_runner(*next, false);
    }
#endif
}

bool RunnerClient::channel_running(const AsyncChannel& channel) const noexcept
{
    return __atomic_load_n(&exchange_->async(channel.index).active, __ATOMIC_ACQUIRE) != 0;
}

void RunnerClient::interrupt_channel(AsyncChannel& channel) noexcept
{
    {
        std::lock_guard publication(channel.publication);
        if (!channel.leased)
            return;
        channel.cancelled = true;
        if (!channel.generation)
            return;
        __atomic_store_n(&exchange_->async(channel.index).interrupt_gen,
            channel.generation, __ATOMIC_RELEASE);
    }
    // Never wait for a control exchange under a gate or coordinator callback.
    // The cancellation is already visible even if the watchdog must wake RUN.
    std::unique_lock lock(control_mutex_, std::try_to_lock);
    if (!lock || pid_ <= 0 || !channel.leased)
        return;
    if (syscall(SYS_tgkill, pid_, channel.tid, SIGUSR2) < 0 && errno == EPERM) {
        try {
            command(ILEMU_A32_INTERRUPT_CHANNEL,
                bytes_of(IlemuA32InterruptChannelRequest { channel.index }), {}, {});
        } catch (...) {
            // The bounded watchdog still releases this carrier.
        }
    }
}

void RunnerClient::interrupt_all() noexcept
{
    std::lock_guard control_lock(control_mutex_);
    if (channels_)
        for (unsigned i = 0; i < ILEMU_A32_MAX_ASYNC_CHANNELS; ++i)
            if (channels_[i].leased)
                interrupt_channel(channels_[i]);
}

RunnerClient::RunOutcome RunnerClient::run_async(AsyncChannel& channel, const CpuThreadState& thread,
    std::uint32_t timeout, bool background, const IlemuKernelView* view, Repair* repair, Clock::time_point)
{
    auto& frames = exchange_->async(channel.index);
    constexpr IlemuA32Header guarded { ILEMU_A32_MAGIC, ILEMU_A32_VERSION,
        ILEMU_A32_RUN_GUARDED, sizeof(IlemuA32RunRequest), 0 };
    auto header = guarded;
    auto* request = frames.request_bytes + sizeof(header);
    if (repair) {
        const bool range = repair->operation == ILEMU_A32_REPAIR_MAP_RANGE;
        const auto pages = range ? repair->count : repair->operation == ILEMU_A32_REPAIR_MAP_DATA ? 1U : 0U;
        if (repair->operation < ILEMU_A32_REPAIR_MAP_ZERO || repair->operation > ILEMU_A32_REPAIR_MAP_RANGE ||
            (range && (pages < 2 || pages > ILEMU_A32_MAX_READ_AHEAD)) ||
            repair->data.size() != pages * native_page_size)
            throw std::invalid_argument("invalid native-a32 async repair");
        repair->applied = false;
        const IlemuA32RunRepair prefix { guarded.opcode, repair->operation, repair->base, repair->permissions };
        std::memcpy(request, &prefix, sizeof(prefix));
        request += sizeof(prefix);
        if (range) {
            std::memcpy(request, &repair->count, sizeof(repair->count));
            request += sizeof(repair->count);
        }
        if (pages)
            std::memcpy(request + sizeof(IlemuA32RunRequest), repair->data.data(), repair->data.size());
        header.opcode = ILEMU_A32_RUN_AFTER_REPAIR;
        header.payload_size += static_cast<std::uint32_t>(sizeof(prefix) +
            (range ? sizeof(repair->count) : 0) + repair->data.size());
    }
    std::memcpy(frames.request_bytes, &header, sizeof(header));
    const bool no_spin = channel.direct && !background && single_cpu_handoff(reply_futex_ && vm_ranges_);
    export_run(request, thread, timeout, slot_flags(channel.mach_slot, channel.host_background) |
        (no_spin ? ILEMU_A32_RUN_NO_SPIN : 0U) | (view ? ILEMU_A32_KERNEL_ENTRY : 0U),
        view ? thread_view(*view) : IlemuA32ThreadView {});
    const auto size = static_cast<std::uint32_t>(sizeof(header) + header.payload_size);
    // The request release publishes both the hint and the generation.
    frames.flags = channel.direct ? 0U : unsigned(ILEMU_A32_ASYNC_WORKER);
    {
        std::lock_guard publication(channel.publication);
        if (!++channel.generation)
            ++channel.generation;
        __atomic_store_n(&frames.run_gen, channel.generation, __ATOMIC_RELAXED);
        if (channel.cancelled)
            __atomic_store_n(&frames.interrupt_gen, channel.generation, __ATOMIC_RELEASE);
    }
    offer_frame(&frames.reply);
    bool woke_runner = false;
    if (!publish_frame(&frames.request, size)) {
        std::uint32_t expected = ILEMU_A32_WAITING;
        if (!__atomic_compare_exchange_n(&frames.request.state, &expected, size, false,
                __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            protocol_error("async channel was not offered");
        woke_runner = syscall(SYS_futex, &frames.request.state, FUTEX_WAKE, 1, nullptr, nullptr, 0) > 0;
    }
#if defined(__ANDROID__)
    if (channel.direct) {
        if (auto* scope = ExchangeScope::current()) {
            scope->track();
            // A narrower mask can be published in the middle of this
            // lease. Update the active TID without waiting on a sibling's
            // control transaction. A missed lock retries on the next RUN.
            if (channel.placement.generation != AndroidWorkerAffinity::generation()) {
                std::unique_lock lock(control_mutex_, std::try_to_lock);
                if (lock)
                    ExchangeScope::place_carrier(channel.tid, channel.placement.target, channel.placement);
            }
        }
    }
#endif
    // A full watchdog is a ceiling, not a prediction. An already awake
    // foreground carrier returning consecutive SVCs can still be hot.
    const bool compute = !repair && timeout >= NativeDispatch::max_watchdog.count();
    const bool hot_svc = channel.last_svc && !background && !woke_runner;
    const bool measure_sleep = !no_spin && (!compute || hot_svc) && !repair;
    const auto mode = no_spin || (compute && !hot_svc) ? ReplySpin::Park :
        reply_spin(channel.direct, background, repair ? 0U : channel.slow_replies, woke_runner);
    bool late = false;
    if (__atomic_load_n(&frames.reply.state, __ATOMIC_RELAXED) == ILEMU_A32_LISTENING &&
        (mode == ReplySpin::Park || !spin_for_reply(frames.reply, mode))) {
        const auto start = Clock::now();
        if (arm_reply_wait(frames.reply, frames.request, no_spin)) {
            const auto deadline = start + transport_timeout;
            bool slept = false;
            auto now = start;
            while (__atomic_load_n(&frames.reply.state, __ATOMIC_RELAXED) == ILEMU_A32_WAITING) {
                if (now >= deadline)
                    system_error("async carrier timed out", ETIMEDOUT);
                const auto slice = std::min<Clock::duration>(deadline - now, receive_wait);
                const timespec interval { 0, static_cast<long>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(slice).count()) };
                if (syscall(SYS_futex, &frames.reply.state, FUTEX_WAIT, ILEMU_A32_WAITING,
                        &interval, nullptr, 0) == 0)
                    slept = true;
                else if (errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT)
                    system_error("wait for async carrier", errno);
                if ((!slept || !measure_sleep) &&
                    __atomic_load_n(&frames.reply.state, __ATOMIC_RELAXED) != ILEMU_A32_WAITING)
                    break;
                now = Clock::now();
            }
            late = slept && now - start >= 32us;
        }
    }
    const auto length = take_frame(&frames.reply);
    if (measure_sleep)
        channel.slow_replies = next_slow_waits(channel.slow_replies, late);
    std::memcpy(&header, frames.reply_bytes, sizeof(header));
    const auto bytes = length - sizeof(header) - sizeof(channel.result);
    if (header.magic != guarded.magic || header.version != guarded.version ||
        length != sizeof(header) + header.payload_size)
        protocol_error("invalid async reply");
    if (header.opcode != guarded.opcode || header.status) {
        if (repair && header.opcode == ILEMU_A32_RUN_AFTER_REPAIR && header.status &&
            header.status <= 4095 && !header.payload_size)
            throw RunnerResponseError(static_cast<int>(header.status), std::generic_category(), "async repair");
        protocol_error("invalid async journal");
    }
    if (bytes > sizeof(channel.dirty) || bytes % sizeof(std::uint32_t))
        protocol_error("invalid async journal");
    if (repair)
        repair->applied = true;
    const auto* data = frames.reply_bytes + sizeof(header);
    std::memcpy(&channel.result, data, sizeof(channel.result));
    channel.last_svc = channel.result.reason == ILEMU_A32_SVC;
    if (bytes)
        std::memcpy(channel.dirty.data(), data + sizeof(channel.result), bytes);
    return { channel.result, channel.dirty, bytes / 4, {} };
}

bool RunnerClient::waiting_for_first_command() const noexcept
{
    pollfd descriptor { receive_channel(), POLLIN, 0 };
    return received_.empty() && poll(&descriptor, 1, 0) == 0;
}

std::optional<IlemuA32TrampolineTable> RunnerClient::set_fast_traps(
    std::span<const IlemuA32FastTrapSpec> sites)
{
    std::lock_guard control_lock(control_mutex_);
    if (!fast_trampolines_)
        return {};
    IlemuA32TrampolineTable table;
    command(ILEMU_A32_SET_FAST_TRAPS, std::as_bytes(sites), {}, writable_bytes_of(table));
    // Older helpers only know the register-return stub. Never branch
    // into their legacy fallback with copyout arguments.
    if (!copyout_trampoline_)
        for (const auto& site : sites)
            if (site.kind == ILEMU_A32_TRAMP_GETTIMEOFDAY_REG && !site.tail_offset)
                table.entry_pc[site.kind] = 0;
    return table;
}

bool RunnerClient::reset_image()
{
    std::lock_guard control_lock(control_mutex_);
    if (!reset_image_supported_)
        return false;
    ++layout_generation_;
    command(keep_immutable_ ? ILEMU_A32_RESET_KEEP_IMMUTABLE : ILEMU_A32_RESET_IMAGE, {}, {}, {});
    kernel_view_.reset();
    thread_view_ = {};
    run_slot_flags_ = 0;
    thread_requests_.clear();
#if defined(__ANDROID__)
    // Both pooled reuse and in-place exec keep the same Linux threads.
    leader_placement_ = helper_placement_ = {};
    slot_configured_ = false;
    requested_background_.reset();
    if (channels_)
        for (auto& channel : std::span(channels_.get(), ILEMU_A32_MAX_ASYNC_CHANNELS))
            channel.placement = {};
    set_leader_background(false);
    ExchangeScope::place_new_runner(pid_);
#endif
    return true;
}

IlemuA32HostLoadLayout RunnerClient::query_host_load_layout()
{
    if (!has_host_load_layout())
        throw std::runtime_error("native-a32 runner cannot report its private load layout; install a matching runner");
    IlemuA32HostLoadLayout layout {};
    command(ILEMU_A32_HOST_LOAD_LAYOUT, {}, {}, writable_bytes_of(layout));
    if (!layout.count || layout.count > ILEMU_A32_MAX_HOST_LOADS)
        protocol_error("returned an invalid private load layout count");
    std::uint32_t end = 0;
    bool executable = false;
    for (std::size_t i = 0; i < layout.count; ++i) {
        const auto& load = layout.loads[i];
        if (load.first_page < end || load.first_page >= load.end_page ||
            load.end_page > (UINT32_C(1) << 20U) || (load.flags & ~7U))
            protocol_error("returned invalid private load bounds");
        executable |= (load.flags & 1U) != 0; // ELF PF_X.
        end = load.end_page;
    }
    if (!executable)
        protocol_error("returned no executable private load");
    return layout;
}

bool RunnerClient::permits_anywhere_range(std::uint32_t base, std::uint32_t size)
{
    if (!anywhere_probe_supported_)
        return true;
    // Retain the existing low-page software assistance policy.
    if (base < ILEMU_A32_ALIAS_MIN_ADDRESS) {
        const auto skip = ILEMU_A32_ALIAS_MIN_ADDRESS - base;
        if (size <= skip)
            return true;
        base += skip;
        size -= skip;
    }
    const IlemuA32Range range { base, size, 0 };
    try {
        command(ILEMU_A32_PROBE_ANYWHERE_RANGE, bytes_of(range), {}, {});
        return true;
    } catch (const RunnerResponseError& error) {
        const auto code = error.code().value();
        if (code == EEXIST || code == EALREADY || code == EADDRNOTAVAIL ||
            code == ENOMEM || code == EACCES || code == EPERM || code == EINVAL)
            return false;
        throw;
    }
}

std::optional<std::uint32_t> RunnerClient::find_anywhere_range(
    std::uint32_t base, std::uint32_t size, std::uint32_t limit)
{
    // A search must return directly mappable pages. The low-address
    // compatibility layer is reserved for fixed guest mappings.
    base = std::max(base, ILEMU_A32_ALIAS_MIN_ADDRESS);
    if (std::uint64_t { base } + size > limit)
        return {};
    const IlemuA32FindRange request { base, size, limit };
    std::uint32_t address;
    command(ILEMU_A32_FIND_ANYWHERE_RANGE, bytes_of(request), {}, writable_bytes_of(address));
    if (!address)
        return {};
    if (address < base || address % ILEMU_A32_PAGE_SIZE ||
        std::uint64_t { address } + size > limit)
        protocol_error("returned a guest address outside the free search range");
    return address;
}

bool RunnerClient::install_read_shadow(std::uint32_t base, const NativePageBytes& bytes)
{
    const IlemuA32ReadShadow request { base };
    try {
        command(ILEMU_A32_READ_SHADOW_INSTALL, bytes_of(request), bytes, {});
        return true;
    } catch (const RunnerResponseError&) {
        // A matched refusal leaves the worker synchronized. The regular
        // interpreter can handle the instruction without a shadow.
        return false;
    }
}

void RunnerClient::revoke_read_shadow(std::uint32_t base)
{
    const IlemuA32ReadShadow request { base };
    command(ILEMU_A32_READ_SHADOW_REVOKE, bytes_of(request), {}, {});
}

std::uint32_t RunnerClient::next_alias_token() noexcept
{
    if (++alias_token_ == 0)
        ++alias_token_;
    return alias_token_;
}

void RunnerClient::send_alias_fd(std::uint32_t value, int backing_fd)
{
    // Every caller holds control_mutex_ through the consuming command.
    iovec token { &value, sizeof(value) };
    alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(int))> control {};
    msghdr message {};
    message.msg_iov = &token;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    auto* rights = CMSG_FIRSTHDR(&message);
    rights->cmsg_level = SOL_SOCKET;
    rights->cmsg_type = SCM_RIGHTS;
    rights->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(rights), &backing_fd, sizeof(backing_fd));

    // Only called while the guest is stopped. Keep descriptor enqueue and
    // the one consuming exchange serialized with every subsequent RUN.
    ssize_t count;
    do {
        count = sendmsg(alias_channel_, &message, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (count < 0 && errno == EINTR);
    if (count != sizeof(value))
        system_error("send native-a32 alias backing", count < 0 ? errno : EIO);
}

bool RunnerClient::map_immutable(const NativeMemoryLease::ImmutableExtent& extent)
{
    std::lock_guard control_lock(control_mutex_);
    const IlemuA32Immutable request { { extent.base, extent.size, extent.permissions },
        next_alias_token(), extent.offset_pages };
    send_alias_fd(request.token, extent.descriptor);
    try {
        command(ILEMU_A32_MAP_IMMUTABLE, bytes_of(request), {}, {});
        return true;
    } catch (const RunnerResponseError&) {
        // Exact-address collisions and noexec filesystems use ordinary mirrors.
        return false;
    } catch (...) {
        retire();
        throw;
    }
}

void RunnerClient::map_data_alias(std::uint32_t base, int alias_backing)
{
    std::lock_guard control_lock(control_mutex_);
    if (!supports_data_alias() || alias_backing < 0 ||
        base < ILEMU_A32_ALIAS_MIN_ADDRESS || base % ILEMU_A32_PAGE_SIZE)
        throw std::invalid_argument("invalid native-a32 data alias mapping");
    const IlemuA32DataAlias request { base, next_alias_token() };
    send_alias_fd(request.token, alias_backing);
    try {
        command(ILEMU_A32_MAP_DATA_ALIAS, bytes_of(request), {}, {});
    } catch (const RunnerResponseError&) {
        // The runner consumed and closed the descriptor before its reply.
        throw;
    } catch (...) {
        // An ambiguous exchange can leave an unconsumed capability queued.
        retire();
        throw;
    }
}

IlemuA32CanonicalPage RunnerClient::canonical_request(std::uint32_t base, int backing_fd,
    std::size_t byte_offset, CanonicalTarget target, std::uint32_t count)
{
    if (!count || count > ILEMU_A32_MAX_CANONICAL_RANGE ||
        (count > 1 && (!supports_canonical_ranges() || target != CanonicalTarget::Empty)))
        throw std::invalid_argument("invalid native-a32 canonical range");
    const auto size = count * ILEMU_A32_PAGE_SIZE;
    if (!supports_canonical_pages() || backing_fd < 0 ||
        base < ILEMU_A32_ALIAS_MIN_ADDRESS || base % ILEMU_A32_PAGE_SIZE ||
        base > UINT32_MAX - size ||
        byte_offset > ILEMU_A32_CANONICAL_BYTES - size || byte_offset % ILEMU_A32_PAGE_SIZE)
        throw std::invalid_argument("invalid native-a32 canonical page mapping");

    return { base, next_alias_token(), static_cast<std::uint32_t>(byte_offset), count };
}

void RunnerClient::map_canonical_page(std::uint32_t base, int backing_fd,
    std::size_t byte_offset, CanonicalTarget target, std::uint32_t count)
{
    std::lock_guard control_lock(control_mutex_);
    auto request = canonical_request(base, backing_fd, byte_offset, target, count);
    if (count == 1)
        request.page_count = 0; // Only legacy MAP_CANONICAL_PAGE encodes one as zero.
    try {
        send_alias_fd(request.token, backing_fd);
        if (target == CanonicalTarget::PrivateMirror) {
            // Shared requests carry an explicit batch boundary. A stream runner
            // waits for a new request after UNMAP, so keep those sends separate.
            auto release = range_frame(ILEMU_A32_UNMAP, base, 0);
            IlemuA32Header header { ILEMU_A32_MAGIC, ILEMU_A32_VERSION,
                ILEMU_A32_MAP_CANONICAL_PAGE, sizeof(request), 0 };
            iovec segments[] {
                { &release, sizeof(release) }, { &header, sizeof(header) },
                { &request, sizeof(request) }
            };
            const auto deadline = transport_deadline();
            const bool shared =
                send_frames(segments, deadline, 2, StreamFallback::Separate);
            try {
                if (shared)
                    receive_range_reply(ILEMU_A32_UNMAP, base, deadline);
                else
                    unmap(base);
            } catch (const RunnerResponseError& error) {
                // MAP may have run. Only a matched MAP rejection after a successful
                // UNMAP permits the caller to rebuild a private mirror.
                throw std::runtime_error(error.what());
            }
            if (shared) {
                receive_reply(ILEMU_A32_MAP_CANONICAL_PAGE, {}, deadline);
                return;
            }
        }
        command(count > 1 ? ILEMU_A32_MAP_CANONICAL_RANGE : ILEMU_A32_MAP_CANONICAL_PAGE,
            bytes_of(request), {}, {});
    } catch (const RunnerResponseError&) {
        // A matched helper reply proves that the transfer FD was closed.
        throw;
    } catch (...) {
        // The helper must not keep a queued descriptor or a mapping of the
        // borrowed canonical slot after a transport error.
        retire();
        throw;
    }
}

void RunnerClient::map(std::uint32_t base, unsigned permissions)
{
    range_command(ILEMU_A32_MAP, { base, ILEMU_A32_PAGE_SIZE, permissions });
}

bool RunnerClient::try_map_and_push(std::uint32_t base, unsigned permissions,
    std::span<const std::byte> bytes)
{
    if (bytes.empty() || bytes.size() > ILEMU_A32_MAX_RANGE || bytes.size() % native_page_size)
        throw std::invalid_argument("invalid native mirror range");
    const auto size = static_cast<std::uint32_t>(bytes.size());
    const IlemuA32Range range { base, size, permissions };
    if (map_data_supported_) {
        try {
            command(ILEMU_A32_MAP_DATA, bytes_of(range), bytes, {});
            return true;
        } catch (const RunnerResponseError& error) {
            if (size > native_page_size)
                return false;
            range_error(ILEMU_A32_MAP, base, error);
        }
    }
    // A legacy PUSH could overwrite existing pages if MAP refused the range.
    try {
        range_command(ILEMU_A32_MAP, range);
    } catch (const RunnerResponseError&) {
        if (size > native_page_size)
            return false;
        throw;
    }
    const IlemuA32Range push_range { base, size, 0 };
    command(ILEMU_A32_PUSH, bytes_of(push_range), bytes, {});
    return true;
}

void RunnerClient::protect(std::uint32_t base, unsigned permissions)
{
    range_command(ILEMU_A32_PROTECT, { base, ILEMU_A32_PAGE_SIZE, permissions });
}

void RunnerClient::unmap(std::uint32_t base, std::uint32_t size)
{
    range_command(ILEMU_A32_UNMAP, { base, size, 0 });
}

void RunnerClient::unmap_ranges(std::span<const IlemuA32Range> ranges)
{
    change_ranges(ILEMU_A32_UNMAP, ranges);
}

void RunnerClient::protect_ranges(std::span<const IlemuA32Range> ranges)
{
    change_ranges(ILEMU_A32_PROTECT, ranges);
}

void RunnerClient::change_ranges(std::uint32_t opcode, std::span<const IlemuA32Range> ranges)
{
    if (ranges.empty())
        return;
    if (ranges.size() == 1)
        return range_command(opcode, ranges.front());
    if (ranges.size() > vm_batch_size)
        throw std::length_error("native-a32 VM batch exceeds capacity");
    std::array<RangeFrame, vm_batch_size> frames;
    static_assert(sizeof(frames) <= 2048);
    const auto limit = opcode == ILEMU_A32_UNMAP ? immutable_limit() : ILEMU_A32_MAX_RANGE;
    std::size_t count = 0;
    for (const auto& range : ranges) {
        if (count) {
            auto& last = frames[count - 1].range;
            if (last.address + last.size == range.address && last.protection == range.protection &&
                range.size <= limit - last.size) {
                last.size += range.size;
                continue;
            }
        }
        frames[count] = range_frame(opcode, range.address, range.protection);
        frames[count++].range.size = range.size;
    }
    if (count == 1)
        return range_command(opcode, frames[0].range);

    std::lock_guard lock(control_mutex_);
    // Multi-command frames have no restore prefix. Never replay a pending
    // restore against an extent after its UNMAP has committed.
    flush_restores();
    const auto deadline = transport_deadline();
    iovec segment { frames.data(), count * sizeof(RangeFrame) };
    try {
        // A streamed UNMAP offers the *next* request slot before its reply.
        // Pipelining another stream header there would strand it behind
        // the request futex. Only a shared frame has an explicit batch end.
        const auto fallback = exchange_active_ && opcode == ILEMU_A32_UNMAP
            ? StreamFallback::Separate : StreamFallback::Allow;
        const auto batch = std::span(frames).first(count);
        if (vm_ranges_ && send_frames({ &segment, 1 }, deadline, count, fallback)) {
            for (const auto& frame : batch)
                receive_range_reply(opcode, frame.range.address, deadline);
        } else {
            for (const auto& frame : batch)
                range_command(opcode, frame.range);
        }
    } catch (...) {
        // Some commands may have committed. A partial batch must never
        // resume a guest or be mistaken for a clean, rejected idle trim.
        retire();
        std::throw_with_nested(std::runtime_error("native-a32 incomplete VM batch"));
    }
}

void RunnerClient::push(std::uint32_t base, const NativePageBytes& bytes)
{
    push_range(base, bytes);
}

void RunnerClient::push_range(std::uint32_t base, std::span<const std::byte> bytes)
{
    if (bytes.empty() || bytes.size() > ILEMU_A32_MAX_RANGE || bytes.size() % native_page_size)
        throw std::invalid_argument("invalid native refresh range");
    const IlemuA32Range range { base, static_cast<std::uint32_t>(bytes.size()), 0 };
    command(ILEMU_A32_PUSH, bytes_of(range), bytes, {});
}

NativePageBytes RunnerClient::pull(std::uint32_t base)
{
    const IlemuA32Range range { base, ILEMU_A32_PAGE_SIZE, 0 };
    NativePageBytes bytes;
    command(ILEMU_A32_PULL, bytes_of(range), {}, bytes);
    return bytes;
}

RunnerClient::PulledPage RunnerClient::pull_and_protect(std::uint32_t base,
    unsigned permissions)
{
    std::lock_guard control_lock(control_mutex_);
    return pull_and_protect_before(base, permissions, Clock::now() + transport_timeout);
}

RunnerClient::PulledPage RunnerClient::pull_and_protect_before(
    std::uint32_t base, unsigned permissions, Clock::time_point deadline)
{
    std::array frames {
        range_frame(ILEMU_A32_PULL, base, 0),
        range_frame(ILEMU_A32_PROTECT, base, permissions)
    };
    iovec segments[] { { frames.data(), sizeof(frames) } };
    send_frames(segments, deadline, 2);
    PulledPage page;
    receive_pulled_page(base, page, deadline);
    return page;
}

std::exception_ptr RunnerClient::pull_and_protect_pages(std::span<const PageRearm> pages,
    const PageCommit& commit)
{
    std::lock_guard control_lock(control_mutex_);
    if (pages.empty())
        return {};
    if (pages.size() > writeback_batch_size)
        throw std::length_error("native-a32 dirty writeback batch exceeds capacity");

    // Account for the response, not just the small request. The ninth
    // PULL used to spill every preceding receipt and page to the pipe.
    // Keep one transport deadline and drain even after a matched error.
    constexpr auto shared_limit = sizeof(IlemuA32RunExchange::reply_bytes) /
        (native_page_size + 2 * sizeof(IlemuA32Header));
    static_assert(shared_limit == ILEMU_A32_MAX_READ_AHEAD);
    const auto deadline = transport_deadline();
    if (pages.size() <= shared_limit || !exchange_active_ ||
        !reply_offered(exchange_->request_slot()))
        return pull_and_protect_batch(pages, commit, deadline);
    std::exception_ptr first_error;
    while (!pages.empty()) {
        const auto chunk = pages.first(std::min(pages.size(), shared_limit));
        if (auto error = pull_and_protect_batch(chunk, commit, deadline); error && !first_error)
            first_error = std::move(error);
        pages = pages.subspan(chunk.size());
    }
    return first_error;
}

std::exception_ptr RunnerClient::pull_and_protect_batch(std::span<const PageRearm> pages,
    const PageCommit& commit, Clock::time_point deadline)
{
    // Queue at most 2 KiB of requests before reading any page data, so the
    // helper can send large responses while the parent finishes the request.
    struct WritebackRange {
        std::span<const PageRearm> pages;
        bool retry = false;
    };
    std::array<WritebackRange, writeback_batch_size> ranges;
    std::array<RangeFrame, 2 * writeback_batch_size> frames;
    static_assert(sizeof(frames) <= 2048);
    static_assert(writeback_batch_size * ILEMU_A32_PAGE_SIZE <= ILEMU_A32_MAX_RANGE);
    std::size_t range_count = 0;
    for (std::size_t first = 0; first < pages.size();) {
        const auto& page = pages[first];
        std::size_t end = first + 1;
        while (end < pages.size() && pages[end].permissions == page.permissions &&
            pages[end].base == std::uint64_t { pages[end - 1].base } + ILEMU_A32_PAGE_SIZE)
            ++end;
        const auto range = pages.subspan(first, end - first);
        const auto size = static_cast<std::uint32_t>(range.size() * ILEMU_A32_PAGE_SIZE);
        auto& pull = frames[2 * range_count];
        auto& rearm = frames[2 * range_count + 1];
        pull = range_frame(ILEMU_A32_PULL, page.base, 0);
        rearm = range_frame(ILEMU_A32_PROTECT, page.base, page.permissions);
        pull.range.size = rearm.range.size = size;
        ranges[range_count++].pages = range;
        first = end;
    }

    std::exception_ptr first_error;
    const PageCommit publish = [&](std::uint32_t base, const NativePageBytes& bytes) {
        try {
            commit(base, bytes);
        } catch (...) {
            // A failed canonical write does not desynchronize the channel.
            // Drain queued replies and salvage other complete pages.
            if (!first_error)
                first_error = std::current_exception();
        }
    };
    iovec segments[] { { frames.data(), 2 * range_count * sizeof(RangeFrame) } };
    send_frames(segments, deadline, 2 * range_count);
    auto queued = std::span(ranges).first(range_count);
    for (auto& range : queued)
        range.retry = receive_writeback_range(range.pages, publish, first_error, deadline);

    // A matched range failure has no payload. Retry each page only after all
    // original replies are drained, so incoming frames still match requests.
    for (const auto& range : queued) {
        if (!range.retry)
            continue;
        for (const auto& request : range.pages) {
            try {
                auto page = pull_and_protect_before(request.base, request.permissions, deadline);
                publish(request.base, page.bytes);
                retain_matched_error(std::move(page.protection_error), first_error);
            } catch (const RunnerResponseError&) {
                if (!first_error)
                    first_error = std::current_exception();
            }
        }
    }
    return first_error;
}

bool RunnerClient::receive_writeback_range(std::span<const PageRearm> pages,
    const PageCommit& publish, std::exception_ptr& first_error, Clock::time_point deadline)
{
    std::array<NativePageBytes, writeback_batch_size> buffer;
    const auto bytes = std::as_writable_bytes(std::span(buffer).first(pages.size()));
    auto remaining = bytes;
    const auto publish_complete = [&] {
        const auto complete = (bytes.size() - remaining.size()) / ILEMU_A32_PAGE_SIZE;
        for (std::size_t index = 0; index < complete; ++index)
            publish(pages[index].base, buffer[index]);
    };
    try {
        if (receive_header(ILEMU_A32_PULL, deadline).payload_size != bytes.size())
            protocol_error("returned an invalid dirty writeback range size");
        receive_stream(remaining, deadline);
    } catch (const RunnerResponseError&) {
        if (pages.size() == 1 && !first_error)
            first_error = std::current_exception();
        try {
            receive_range_reply(ILEMU_A32_PROTECT, pages.front().base, deadline);
        } catch (...) {
            retain_matched_error(std::current_exception(), first_error);
        }
        return pages.size() > 1;
    } catch (...) {
        publish_complete();
        throw;
    }

    std::exception_ptr protection_error;
    try {
        receive_range_reply(ILEMU_A32_PROTECT, pages.front().base, deadline);
    } catch (...) {
        protection_error = std::current_exception();
    }
    // Byte publication is independent of rearm. If a range protection failed
    // after changing a prefix, its error prevents the session from running.
    publish_complete();
    retain_matched_error(std::move(protection_error), first_error);
    return false;
}

void RunnerClient::receive_pulled_page(std::uint32_t base, PulledPage& page,
    Clock::time_point deadline)
{
    try {
        receive_reply(ILEMU_A32_PULL, page.bytes, deadline);
    } catch (const RunnerResponseError&) {
        try {
            receive_reply(ILEMU_A32_PROTECT, {}, deadline);
        } catch (const RunnerResponseError&) {
        }
        throw;
    }
    try {
        receive_range_reply(ILEMU_A32_PROTECT, base, deadline);
    } catch (...) {
        // The bytes were already pulled. Publish them before retiring a
        // helper whose write guard could not be restored.
        page.protection_error = std::current_exception();
    }
}

#if defined(__ANDROID__)
void RunnerClient::place_runner(RunnerPlacement placement, bool needs_manager) noexcept
{
    if (pid_ <= 0)
        return;
    // The leader is addressable even on stream-only runners and when
    // /proc is unavailable. Never fold its result into a process-wide cache.
    ExchangeScope::place_carrier(pid_, placement, leader_placement_);
    // Reusing an async carrier wakes neither the manager nor parked slots.
    // Keep placing a possible non-leader command owner even on async leases.
    if (!needs_manager && !helper_may_own_commands_)
        return;
    ExchangeScope::place_helper_runner(pid_, placement, helper_placement_, [&](pid_t tid) {
        const std::span carriers { channels_.get(), channels_ ? ILEMU_A32_MAX_ASYNC_CHANNELS : 0U };
        return std::ranges::any_of(carriers, [tid](const auto& channel) { return channel.tid == tid; });
    });
}

void RunnerClient::place_synchronous(bool background) noexcept
{
    const bool direct = !background && ExchangeScope::owns_control();
    place_runner(ExchangeScope::dispatch_policy(background, direct).placement, true);
}
#endif

void RunnerClient::set_thread_slot(std::uint32_t slot, bool background,
    const IlemuKernelView* view)
{
    std::lock_guard control_lock(control_mutex_);
#if defined(__ANDROID__)
    place_synchronous(background);
    slot_configured_ = true;
    background = host_background(background);
#endif
    if (!thread_slots_supported_ || slot >= ILEMU_A32_MAX_THREAD_SLOTS)
        slot = 0;
    run_slot_flags_ = thread_slots_supported_ ? slot_flags(slot, background) : 0;
    set_leader_background(slot == 0 && background);
    // The first kernel view and VM refresh precede the first RUN.
    prepare_run_exchange();
    if (view && thread_slots_supported_ && kernel_entry_supported_) {
        thread_view_ = thread_view(*view);
        install_kernel_view(*view);
        run_slot_flags_ |= ILEMU_A32_KERNEL_ENTRY;
    }
}

void RunnerClient::install_kernel_view(const IlemuKernelView& view)
{
    auto snapshot = view;
    // Older runners interpret any nonzero mode as the register ABI.
    if (!timeofday_copyout_supported_ && snapshot.register_timeofday == ILEMU_TIMEOFDAY_COPYOUT)
        snapshot.register_timeofday = ILEMU_TIMEOFDAY_HOST;
    if (!svc_clock_supported_)
        snapshot.boot_host_ns = UINT64_MAX;
    // Only task-wide state needs a separate SET_KERNEL_VIEW exchange.
    snapshot.thread_self_id = snapshot.signal_mask = snapshot.has_signal_mask = 0;
    if (!kernel_view_ || std::memcmp(&*kernel_view_, &snapshot, sizeof(snapshot))) {
        const auto length = thread_view_supported_ ? sizeof(snapshot) : offsetof(IlemuKernelView, thread_self_id);
        command(ILEMU_A32_SET_KERNEL_VIEW, bytes_of(snapshot).first(length), {}, {});
        kernel_view_ = snapshot;
    }
}

void RunnerClient::set_leader_background(bool background) noexcept
{
    if (pid_ <= 0 || requested_background_ == background)
        return;
    // Worker threads set their own policy. The leader's scheduling hint is
    // reversible without CAP_SYS_NICE. Retry a denial on a policy change.
    requested_background_ = background;
    const sched_param parameters {};
    const auto policy = background ? SCHED_BATCH : SCHED_OTHER;
    while (sched_setscheduler(pid_, policy, &parameters) < 0 && errno == EINTR) {}
}

void RunnerClient::prepare_run_exchange()
{
    // The caller already owns control_mutex_.
    if (!exchange_ || exchange_active_)
        return;
#if defined(__ANDROID__)
    if (!ExchangeScope::current() && !reply_futex_)
        return;
#else
    if (!reply_futex_)
        return;
#endif
    command(ILEMU_A32_BEGIN_EXCHANGE, {}, {}, {});
    exchange_active_ = true;
}

std::optional<RunnerClient::RunOutcome> RunnerClient::run_threads(
    std::span<const ThreadRun> threads, std::uint32_t timeout_ms,
    std::span<IlemuA32RunResult> results)
{
    std::lock_guard control_lock(control_mutex_);
    const auto limit = thread_slots_supported_ ? ILEMU_A32_MAX_THREAD_SLOTS : ILEMU_A32_MAX_THREADS;
    if (!supports_threads() || threads.size() > limit)
        return std::nullopt;
    if (threads.size() < 2 || threads.size() != results.size() ||
        !timeout_ms || timeout_ms > ILEMU_A32_MAX_TIMEOUT_MS)
        throw std::invalid_argument("native-a32 invalid thread group");

#if defined(__ANDROID__)
    if (!slot_configured_)
        place_synchronous(threads.front().background);
#endif
    if (thread_requests_.size() < threads.size())
        thread_requests_.resize(threads.size());
    const auto requests = std::span(thread_requests_).first(threads.size());
    std::bitset<ILEMU_A32_MAX_THREAD_SLOTS> occupied;
    const bool throttle_background = host_background(true);
    const bool no_spin = single_cpu_handoff(reply_futex_ && vm_ranges_);
    for (std::size_t i = 0; i < threads.size(); ++i) {
        const auto& thread = threads[i];
        const auto slot = thread_slots_supported_ ? thread.slot : 0U;
        if (thread_slots_supported_) {
            if (slot >= occupied.size() || occupied[slot])
                return std::nullopt;
            occupied.set(slot);
        } else {
            occupied.set(i);
        }
        const bool background = thread.background && throttle_background;
        if (thread_slots_supported_ ? slot == 0 : i == 0)
            set_leader_background(background);
        const auto entry = thread.view ? run_slot_flags_ & ILEMU_A32_KERNEL_ENTRY : 0U;
        const auto wait_flag = no_spin && !thread.background ? ILEMU_A32_RUN_NO_SPIN : 0U;
        export_run(&requests[i], *thread.state, timeout_ms, slot_flags(slot, background) | entry | wait_flag,
            entry ? thread_view(*thread.view) : IlemuA32ThreadView {});
    }
    prepare_run_exchange();
    // Worker creation can install private VMAs even on partial failure.
    // Only a successful group reply proves all requested slots exist.
    if ((occupied & ~active_slots_).any())
        ++layout_generation_;
    const auto opcode = thread_slots_supported_ ? ILEMU_A32_RUN_SLOTS : ILEMU_A32_RUN_THREADS;
    const auto deadline = send_command(opcode, std::as_bytes(requests), {});
    IlemuA32Header header;
    try {
        header = receive_header(opcode, deadline);
    } catch (const RunnerResponseError& error) {
        // Only an explicit refusal before entry allows replay as a singleton.
        if (opcode == ILEMU_A32_RUN_SLOTS && error.code().value() == EAGAIN)
            return std::nullopt;
        if (error.code().value() != ENOTSUP)
            throw;
        threads_supported_ = false;
        return std::nullopt;
    }

    RunOutcome outcome { results.front(), stream_dirty_ };
    if (header.payload_size < results.size_bytes())
        protocol_error("returned an incomplete thread group");
    const auto dirty_bytes = header.payload_size - results.size_bytes();
    if (dirty_bytes > sizeof(stream_dirty_) || dirty_bytes % sizeof(std::uint32_t))
        protocol_error("returned an invalid thread group journal");
    receive_bytes(std::as_writable_bytes(results), deadline);
    receive_bytes(writable_bytes_of(stream_dirty_).first(dirty_bytes), deadline);
    outcome.dirty_count = dirty_bytes / sizeof(std::uint32_t);
    active_slots_ |= occupied;
    return outcome;
}

RunnerClient::RunOutcome RunnerClient::run(const CpuThreadState& thread, std::uint32_t timeout_ms,
    const std::optional<InlineRequest>& inline_request, Repair* repair, SvcBatch* svc_batch, RegisterCallBatch* batch,
    Clock::time_point sampled_at)
{
    std::lock_guard control_lock(control_mutex_);
#if defined(__ANDROID__)
    if (!slot_configured_) {
        const auto* dispatch = NativeDispatchScope::current();
        place_synchronous(dispatch && dispatch->background);
    }
#endif
    prepare_run_exchange();
    if (repair && !run_repair_supported_)
        throw std::logic_error("native-a32 runner repair capability was not negotiated");

    struct RunBody {
        IlemuA32RunRequest run;
        std::uint32_t previous_pages[2 * ILEMU_A32_MAX_REGISTER_CALLS];
    };
    // Keep the request aligned and the 20-byte header immediately before
    // it. The leading alignment word is never part of the wire image.
    struct RunFrame {
        std::uint32_t padding;
        IlemuA32Header header;
        RunBody body;
    } run_frame;
    static_assert(offsetof(RunFrame, body) == offsetof(RunFrame, header) + sizeof(IlemuA32Header));
    auto& command_body = run_frame.body;
    auto& request = command_body.run;
    auto flags = run_slot_flags_;
    const auto slot = ilemu_a32_run_slot(flags);
#if defined(__ANDROID__)
    // Direct preserves the original foreground decision even when the
    // background scheduling bit is suppressed during boot.
    if (leader_placement_.target == RunnerPlacement::Direct && single_cpu_handoff(reply_futex_ && vm_ranges_))
        flags |= ILEMU_A32_RUN_NO_SPIN;
    // Only a singleton can transfer the command loop. The reply doesn't
    // identify its owner, and even an image reset leaves that thread in place.
    if (slot)
        helper_may_own_commands_ = true;
#endif
    // A singleton can silently fall back to the owner if creation fails.
    if (!active_slots_[slot])
        ++layout_generation_;
    if (batch)
        batch->completed = 0;
    if (svc_batch)
        svc_batch->completed = 0;
    if (!write_guards_) {
        export_run(&request, thread, timeout_ms, flags, thread_view_);
        command(ILEMU_A32_RUN, bytes_of(request), {}, writable_bytes_of(stream_result_));
        return { stream_result_ };
    }

    const std::size_t previous_count = inline_request ? inline_request->previous_count : 0;
    const bool allow_svc = svc_batch && !repair && !previous_count;
    const auto* copyout = allow_svc && svc_copyout_opcode_
        ? std::get_if<SvcBatch::Copyout>(&svc_batch->request) : nullptr;
    const auto* results = allow_svc && svc_results_supported_
        ? std::get_if<SvcBatch::Results>(&svc_batch->request) : nullptr;
    // Older sampling helpers always clear carry, including on a Mach trap.
    if (results && results->sample.number > INT32_MAX &&
        (!mach_sample_supported_ || !exchange_active_))
        results = nullptr;
    const auto* sample = results && svc_sample_supported_ && exchange_active_ &&
            results->sample.number && results->sample.read
        ? &results->sample : nullptr;
    const bool repeat = results || (copyout &&
        thread.registers[15] == copyout->next_pc && thread.registers[12] == copyout->number &&
        thread.registers[1] == 0 && thread.registers[2] == copyout->destination &&
        ((thread.cpsr & 0x20U) != 0) == copyout->thumb);
    const bool journal = batch && register_calls_supported_ && !repair && !previous_count && !repeat &&
        std::any_of(batch->entries.begin(), batch->entries.end(), [](auto entry) { return entry.address != 0; });
    const bool batch_inline = !repeat && !journal && inline_batch_limit_ != 0 && inline_request.has_value();
    if (previous_count > ILEMU_A32_MAX_INLINE_PAGES_V2 ||
        (batch_inline && previous_count > inline_batch_limit_))
        throw std::length_error("native-a32 inline pending pages exceed capacity");
    const bool single_inline = !repeat && !journal && !batch_inline && inline_page_supported_ && inline_request &&
        inline_request->all_eligible && previous_count <= 1;
    const bool call_inline = (journal || repeat) && call_inline_supported_ && inline_request;
    if (call_inline)
        flags |= ILEMU_A32_INLINE_PROMOTIONS;
    std::uint32_t opcode = ILEMU_A32_RUN_GUARDED;
    auto body = bytes_of(request);
    if (journal) {
        opcode = ILEMU_A32_RUN_REGISTER_CALLS;
        static_assert(RegisterCallBatch::capacity == ILEMU_A32_MAX_REGISTER_CALLS);
        static_assert(sizeof(batch->entries) == sizeof(command_body.previous_pages));
        std::memcpy(command_body.previous_pages, batch->entries.data(), sizeof(batch->entries));
        for (unsigned i = 0; i < batch->entries.size(); ++i) {
            if (batch->stack_words[i] > 15)
                throw std::invalid_argument("invalid register bridge capture code");
            command_body.previous_pages[2 * i + 1] ^= std::uint32_t(batch->stack_words[i]) << 28;
        }
        if (batch->required_r0)
            ilemu_a32_require_r0(command_body.previous_pages, *batch->required_r0);
        command_body.previous_pages[0] |= ILEMU_A32_STOP_WHEN_FULL;
        body = bytes_of(command_body);
    } else if (results) {
        constexpr auto size = sizeof(results->fixed);
        static_assert(size == 2 * sizeof(std::uint32_t) * ILEMU_A32_MAX_SVC_RESULTS);
        static_assert(size + sizeof(std::uint32_t) + sizeof(IlemuA32ClockOrigin) <=
            sizeof(command_body.previous_pages));
        std::memcpy(command_body.previous_pages, results->fixed.data(), size);
        opcode = ILEMU_A32_RUN_SVC_RESULTS;
        auto length = sizeof(request) + size;
        const bool local_clock = sample && svc_clock_supported_ && sample->clock &&
            (sample->number == 0U - 3U || sample->number == 116U);
        // A parked owner cannot service live samples. Keep local clocks
        // and fixed results, and let other sampled traps return to dispatch.
        if (!local_clock && (flags & ILEMU_A32_RUN_NO_SPIN))
            sample = nullptr;
        if (sample) {
            auto* tail = command_body.previous_pages + 2 * ILEMU_A32_MAX_SVC_RESULTS;
            *tail++ = sample->number;
            length += sizeof(std::uint32_t);
            if (local_clock) {
                opcode = ILEMU_A32_RUN_SVC_CLOCK;
                IlemuA32ClockOrigin origin;
                std::memcpy(origin.host, &sample->clock->host_ns, sizeof(origin.host));
                std::memcpy(origin.value, &sample->clock->value_ns, sizeof(origin.value));
                std::memcpy(tail, &origin, sizeof(origin));
                length += sizeof(origin);
                sample = nullptr;
            } else {
                opcode = ILEMU_A32_RUN_SVC_SAMPLE;
                exchange_->reset_sample();
            }
        }
        body = bytes_of(command_body).first(length);
    } else if (repeat) {
        opcode = svc_copyout_opcode_;
        command_body.previous_pages[0] = copyout->value;
        body = bytes_of(command_body).first(sizeof(request) + sizeof(copyout->value));
    } else if (batch_inline) {
        opcode = inline_batch_limit_ == ILEMU_A32_MAX_INLINE_PAGES_V2
            ? ILEMU_A32_RUN_INLINE_BATCH_V2 : ILEMU_A32_RUN_INLINE_BATCH;
        if (previous_count)
            std::copy_n(inline_request->previous_pages.begin(), previous_count, command_body.previous_pages);
        body = bytes_of(command_body).first(sizeof(request) + previous_count * sizeof(std::uint32_t));
    } else if (single_inline) {
        opcode = ILEMU_A32_RUN_INLINE;
        command_body.previous_pages[0] = previous_count == 0 ? ILEMU_A32_INLINE_NEW_DIRTY_PAGE
                                                             : ILEMU_A32_INLINE_PREVIOUS_DIRTY_PAGE;
        command_body.previous_pages[1] = inline_request->previous_pages[0];
        body = bytes_of(command_body).first(sizeof(IlemuA32InlineRunRequest));
    }

    struct CanonicalCleanup {
        RunnerClient& client;
        bool armed = false;
        ~CanonicalCleanup()
        {
            if (armed)
                client.retire();
        }
    } canonical_cleanup { *this };
    const bool canonical_repair = repair && repair->operation == ILEMU_A32_RUN_AFTER_CANONICAL;
    IlemuA32Header header {};
    Clock::time_point deadline {};
    const auto publish = [&](const IlemuA32Header& frame, std::span<const std::byte> prefix = {},
                             std::span<const std::byte> data = {}) {
        if (!exchange_active_ || !received_.empty() || startup_ || (sample && !restores_.empty()) ||
            !exchange_->try_run(frame, thread, timeout_ms, flags, thread_view_,
                body.subspan(sizeof(request)), restores_, prefix, data))
            return false;
        if (!restores_.empty())
            restores_.clear();
#if defined(__ANDROID__)
        if (auto* scope = ExchangeScope::current())
            scope->track();
#endif
        return true;
    };
    try {
        if (!repair) {
            run_frame.header = { ILEMU_A32_MAGIC, ILEMU_A32_VERSION, opcode,
                static_cast<std::uint32_t>(body.size()), 0 };
            deadline = sampled_at == Clock::time_point {} || startup_
                ? transport_deadline() : sampled_at + transport_timeout;
            static_assert(sizeof(RunFrame) <= ILEMU_A32_FRAME_CAPACITY);
            if (publish(run_frame.header)) {
                if (exchange_->receive_run(*this, run_frame.header, deadline, sample,
                        timeout_ms >= NativeDispatch::max_watchdog.count() && !repeat && !journal))
                    return { stream_result_ };
            } else {
                export_run(&request, thread, timeout_ms, flags, thread_view_);
                auto wire = writable_bytes_of(run_frame).subspan(offsetof(RunFrame, header),
                    sizeof(run_frame.header) + body.size());
                iovec segment { wire.data(), wire.size() };
                send_frames({ &segment, 1 }, deadline, 1, StreamFallback::Allow, sample);
            }
        } else if (canonical_repair) {
            export_run(&request, thread, timeout_ms, flags, thread_view_);
            if (!supports_canonical_run() || !repair->data.empty())
                throw std::invalid_argument("invalid native-a32 canonical RUN");
            const IlemuA32CanonicalRun range { opcode, canonical_request(repair->base,
                repair->canonical_fd, repair->offset, CanonicalTarget::Empty, repair->count) };
            canonical_cleanup.armed = true;
            send_alias_fd(range.mapping.token, repair->canonical_fd);
            deadline = send_command(ILEMU_A32_RUN_AFTER_CANONICAL, bytes_of(range), body, nullptr, sampled_at);
        } else {
            struct RepairPrefix {
                IlemuA32RunRepair repair;
                std::uint32_t count;
            } prefix { { opcode, repair->operation, repair->base, repair->permissions }, repair->count };
            static_assert(offsetof(RepairPrefix, count) == sizeof(IlemuA32RunRepair));
            const bool range = repair->operation == ILEMU_A32_REPAIR_MAP_RANGE;
            const auto data_size = repair->data.size();
            if (range ? !supports_range_repair() || repair->count < 2 ||
                    repair->count > ILEMU_A32_MAX_READ_AHEAD ||
                    data_size != repair->count * native_page_size
                : data_size != (repair->operation == ILEMU_A32_REPAIR_MAP_DATA ? native_page_size : 0))
                throw std::invalid_argument("invalid native-a32 repair data");
            // One contiguous prefix, with the count on range repairs only.
            const auto prefix_size = sizeof(prefix.repair) + (range ? sizeof(prefix.count) : 0);
            IlemuA32Header frame { ILEMU_A32_MAGIC, ILEMU_A32_VERSION,
                ILEMU_A32_RUN_AFTER_REPAIR,
                static_cast<std::uint32_t>(prefix_size + body.size() + data_size), 0 };
            deadline = (sampled_at == Clock::time_point {} ? Clock::now() : sampled_at) + transport_timeout;
            if (publish(frame, bytes_of(prefix).first(prefix_size), repair->data)) {
                // The inner RUN can fail after a committed repair. Always
                // let receive_header distinguish that from outer rejection.
                exchange_->receive_batch(*this, false, true, deadline, 1, nullptr);
            } else {
                export_run(&request, thread, timeout_ms, flags, thread_view_);
                iovec segments[] {
                    { &frame, sizeof(frame) },
                    { &prefix, prefix_size },
                    { const_cast<std::byte*>(body.data()), body.size() },
                    { const_cast<std::byte*>(repair->data.data()), data_size },
                };
                // A cold range repair may still require the stream.
                send_frames(std::span(segments).first(data_size ? 4 : 3), deadline, 1,
                    range ? StreamFallback::StreamReply : StreamFallback::Allow);
            }
        }
        header = receive_header(opcode, deadline, repair);
    } catch (const RunnerResponseError&) {
        // A matched helper reply proves that any canonical transfer FD was closed
        // and the reply stream remains synchronized.
        canonical_cleanup.armed = false;
        throw;
    }
    constexpr auto result_size = sizeof(IlemuA32RunResult);
    static_assert(sizeof(InlinePage) == sizeof(IlemuA32InlineDirtyPage));
    static_assert(offsetof(InlinePage, bytes) == offsetof(IlemuA32InlineDirtyPage, bytes));
    if (header.payload_size < result_size)
        protocol_error("missing guarded run result");
    // Only lend a complete, aligned, host-private snapshot. Stream reads
    // can be partial and must retain their own storage across refills.
    const bool direct = received_.size() == header.payload_size && !receive_buffer_.empty() &&
        received_.data() == receive_buffer_.data() + sizeof(IlemuA32Header) + reply_padding;
    const auto* snapshot = direct ? received_.data() : nullptr;
    const auto complete_svc = [&](std::size_t address_bytes) {
        std::uint32_t count;
        if (direct)
            std::memcpy(&count, snapshot + result_size + address_bytes, sizeof(count));
        else
            receive_bytes(writable_bytes_of(count), deadline);
        const auto max_calls = opcode == ILEMU_A32_RUN_SVC_COPYOUT_EXTENDED
            ? ILEMU_A32_MAX_COPYOUT_COMPLETIONS : ILEMU_A32_MAX_SVC_COMPLETIONS;
        if (count > max_calls)
            protocol_error("returned an invalid SVC completion count");
        svc_batch->completed = count;
    };
    // A clean SVC batch adds only the count word. Neither clean reply
    // needs the dirty journal or inline page decoder.
    const auto count_bytes = repeat ? sizeof(std::uint32_t) : 0U;
    if (!journal && header.payload_size == result_size + count_bytes) {
        if (direct)
            received_ = {};
        else
            receive_bytes(writable_bytes_of(stream_result_), deadline);
        if (repeat)
            complete_svc(0);
        canonical_cleanup.armed = false;
        return { direct ? *reinterpret_cast<const IlemuA32RunResult*>(snapshot) : stream_result_ };
    }
    // The largest address + call trailer is shorter than one inline record.
    // Decode the pages independently of the opcode-specific trailer.
    const auto limit = batch_inline ? inline_batch_limit_ : single_inline ? 1U :
        call_inline ? ILEMU_A32_MAX_READ_AHEAD : 0U;
    const auto tail_size = header.payload_size - result_size;
    const auto inline_count = limit && tail_size >= sizeof(InlinePage) ? tail_size / sizeof(InlinePage) : 0;
    if (inline_count > limit)
        protocol_error("too many inline dirty pages");
    const auto bytes = tail_size - inline_count * sizeof(InlinePage);
    if (direct)
        received_ = {};
    else
        receive_bytes(writable_bytes_of(stream_result_), deadline);
    RunOutcome outcome { direct ? *reinterpret_cast<const IlemuA32RunResult*>(snapshot) : stream_result_,
        stream_dirty_ };
    if (direct)
        outcome.dirty_pages = { reinterpret_cast<const std::uint32_t*>(snapshot + result_size), bytes / 4 };
    if (journal) {
        using Call = RegisterCallBatch::Call;
        static_assert(sizeof(Call) == ILEMU_A32_RECORD_WORDS * sizeof(std::uint32_t));
        std::array<std::uint32_t, ILEMU_A32_MAX_DIRTY_PAGES + ILEMU_A32_RECORD_WORDS * ILEMU_A32_MAX_REGISTER_CALLS + 1> storage;
        if (bytes < 4 || bytes > sizeof(storage) || bytes % 4)
            protocol_error("invalid register call length");
        if (!direct)
            receive_bytes(writable_bytes_of(storage).first(bytes), deadline);
        const auto tail = direct ? outcome.dirty_pages : std::span<const std::uint32_t>(storage).first(bytes / 4);
        const auto count = tail[bytes / 4 - 1];
        const auto n = count & 0xffffU;
        const auto words = count >> 16;
        if (n > batch->calls.size() || words + 1 > bytes / 4)
            protocol_error("invalid register call count");
        outcome.dirty_count = bytes / 4 - words - 1;
        if (outcome.dirty_count > stream_dirty_.size())
            protocol_error("invalid register call promotions");
        if (!direct)
            std::copy_n(tail.begin(), outcome.dirty_count, stream_dirty_.begin());
        auto records = std::span { tail }.subspan(outcome.dirty_count, words);
        for (unsigned i = 0; i < n; ++i) {
            if (records.size() < 5)
                protocol_error("truncated register call");
            const auto index = records[0];
            if (index >= batch->entries.size() || !batch->entries[index].address ||
                (batch->required_r0 && (index + 1 == batch->entries.size() ||
                    records[1] != *batch->required_r0)))
                protocol_error("unknown register call");
            const auto code = batch->stack_words[index];
            const auto payload = ilemu_a32_payload_words(code, records[batch->required_r0 ? 3 : 2]);
            if ((code >= 9 && !payload) || ((code == 8 || code == 13 || code == 14) &&
                    (records[batch->required_r0 ? 3 : 2] != 1 || records[batch->required_r0 ? 4 : 3])))
                protocol_error("invalid uniform vector count");
            const auto stride = 5U + payload;
            if (records.size() < stride)
                protocol_error("truncated register arguments");
            batch->calls[i].index = index;
            std::copy_n(records.data() + 1, stride - 1, batch->calls[i].arguments);
            records = records.subspan(stride);
        }
        if (!records.empty())
            protocol_error("excess register arguments");
        if (outcome.result.reason == ILEMU_A32_JOURNAL_FULL && n != batch->calls.size())
            protocol_error("short full register journal");
        batch->completed = n;
    } else {
        if (bytes < count_bytes || bytes - count_bytes > sizeof(stream_dirty_) ||
            bytes % sizeof(std::uint32_t))
            protocol_error("returned an invalid guarded run reply size");
        const auto address_bytes = bytes - count_bytes;
        if (!direct)
            receive_bytes(writable_bytes_of(stream_dirty_).first(address_bytes), deadline);
        outcome.dirty_count = address_bytes / sizeof(std::uint32_t);
        if (repeat)
            complete_svc(address_bytes);
    }
    if (inline_count) {
        if (outcome.result.reason != ILEMU_A32_SVC && outcome.result.reason != ILEMU_A32_TIMEOUT)
            protocol_error("returned inline dirty pages on a nonterminal stop");
        if (inline_count != previous_count + outcome.dirty_count)
            protocol_error("returned an invalid inline dirty page count");

        if (!direct && inline_count > inline_capacity_) {
            inline_pages_ = std::make_unique_for_overwrite<InlinePage[]>(inline_count);
            inline_capacity_ = inline_count;
        }
        if (!direct)
            receive_bytes(std::as_writable_bytes(std::span(inline_pages_.get(), inline_count)), deadline);
        const std::span<const InlinePage> pages { direct
            ? reinterpret_cast<const InlinePage*>(snapshot + result_size + bytes)
            : inline_pages_.get(), inline_count };
        for (std::size_t i = 0; i < inline_count; ++i) {
            const auto expected = i < previous_count ? inline_request->previous_pages[i]
                                                     : outcome.dirty_pages[i - previous_count];
            if (pages[i].rearm_status > 4095 || pages[i].address != expected ||
                (pages[i].address & (ILEMU_A32_PAGE_SIZE - 1U)) != 0)
                protocol_error("returned invalid inline dirty page metadata");
        }
        outcome.inline_pages = pages;
    }
    canonical_cleanup.armed = false;
    return outcome;
}

void RunnerClient::range_command(std::uint32_t opcode, const IlemuA32Range& range)
{
    try {
        command(opcode, bytes_of(range), {}, {});
    } catch (const RunnerResponseError& error) {
        range_error(opcode, range.address, error);
    }
}

void RunnerClient::stop() noexcept
{
    std::lock_guard control_lock(control_mutex_);
    if (alias_channel_ != -1)
        close(std::exchange(alias_channel_, -1));
    if (channel_ != -1)
        close(std::exchange(channel_, -1));
    if (reply_pipe_ != -1)
        close(std::exchange(reply_pipe_, -1));
    const auto pid = std::exchange(pid_, -1);
    if (pid <= 0)
        return;
    int status = 0;
    pid_t exited;
    do {
        exited = waitpid(pid, &status, WNOHANG);
    } while (exited < 0 && errno == EINTR);
    if (exited < 0 && errno != ECHILD)
        std::terminate();
    if (!exited || (exited == pid && !WIFEXITED(status) && !WIFSIGNALED(status))) {
        kill(pid, SIGKILL);
        if (reaper_ && reaper_->enqueue(pid, retired_pins_))
            return;
        RunnerReaper::wait(pid);
    }
    RunnerReaper::release();
}

void RunnerClient::check_startup() const
{
    if (start_cancelled_ && start_cancelled_->load(std::memory_order_relaxed))
        system_error("cancelled runner startup", ECANCELED);
    if (startup_)
        startup_->checkpoint();
}

RunnerClient::Clock::time_point RunnerClient::transport_deadline() const
{
    auto deadline = Clock::now() + transport_timeout;
    return startup_ ? std::min(deadline, startup_->deadline) : deadline;
}

int RunnerClient::receive_channel() const noexcept
{
    return reply_pipe_ >= 0 ? reply_pipe_ : channel_;
}

void RunnerClient::wait_ready(int fd, short events, Clock::time_point deadline)
{
    pollfd descriptor { fd, events, 0 };
    for (;;) {
        check_startup();
        const auto remaining = deadline - Clock::now();
        if (remaining <= Clock::duration::zero())
            protocol_error("did not respond within the transport timeout");
        auto timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
        if (startup_)
            timeout = std::min(timeout, 1ms);
        else if (start_cancelled_)
            timeout = std::min(timeout, receive_wait);
        const auto status = poll(&descriptor, 1, static_cast<int>(timeout.count()));
        if (status > 0)
            return;
        if (status < 0 && errno != EINTR)
            system_error("wait for runner", errno);
    }
}

void RunnerClient::receive_bytes(std::span<std::byte> bytes, Clock::time_point deadline)
{
    receive_stream(bytes, deadline);
}

ssize_t RunnerClient::read_response(std::span<std::byte> buffer, Clock::time_point deadline)
{
    if (reply_pipe_ >= 0) {
        const auto count = read(reply_pipe_, buffer.data(), buffer.size());
        if (count >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            return count;
        wait_ready(reply_pipe_, POLLIN, deadline);
        return read(reply_pipe_, buffer.data(), buffer.size());
    }
    check_startup();
    const auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero())
        protocol_error("did not respond within the transport timeout");
    if (!startup_ && remaining >= receive_wait)
        return recv(channel_, buffer.data(), buffer.size(), 0);
    // A short deadline rules out the socket's normal 20 ms blocking read.
    // An already queued reply still needs neither poll nor another sample.
    const auto count = recv(channel_, buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (count >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
        return count;
    wait_ready(channel_, POLLIN, deadline);
    return recv(channel_, buffer.data(), buffer.size(), MSG_DONTWAIT);
}

void RunnerClient::receive_stream(std::span<std::byte>& bytes, Clock::time_point deadline)
{
    while (!bytes.empty()) {
        if (!received_.empty()) {
            const auto count = std::min(bytes.size(), received_.size());
            std::memcpy(bytes.data(), received_.data(), count);
            bytes = bytes.subspan(count);
            received_ = received_.subspan(count);
            continue;
        }
        // Most replies arrive in one writev while the host waits. Read the
        // header and payload together and retain any pipelined reply.
        // Once the frame length is known, read larger remaining bodies
        // straight into the caller's buffer. Keep read-ahead for short
        // headers/bodies and for multiple small pipelined replies.
        constexpr std::size_t stream_window = ILEMU_A32_PAGE_SIZE + sizeof(IlemuA32Header);
        const bool direct = bytes.size() >= stream_window;
        if (!direct && control_buffer_.size() < stream_window)
            control_buffer_.resize(stream_window);
        const auto destination = direct ? bytes : std::span(control_buffer_);
        const auto count = read_response(destination, deadline);
        if (count > 0) {
            const auto received = static_cast<std::size_t>(count);
            if (direct)
                bytes = bytes.subspan(received);
            else
                received_ = destination.first(received);
        } else if (count == 0) {
            protocol_error("exited or closed its reply channel");
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            system_error("receive response from runner", errno);
        }
    }
}

IlemuA32Header RunnerClient::receive_header(std::uint32_t opcode, Clock::time_point deadline,
    Repair* repair)
{
    IlemuA32Header header;
    if (received_.size() >= sizeof(header)) {
        std::memcpy(&header, received_.data(), sizeof(header));
        received_ = received_.subspan(sizeof(header));
    } else {
        receive_bytes(writable_bytes_of(header), deadline);
    }
    const auto outer = repair && repair->operation == ILEMU_A32_RUN_AFTER_CANONICAL
        ? ILEMU_A32_RUN_AFTER_CANONICAL : ILEMU_A32_RUN_AFTER_REPAIR;
    const bool repair_failed = repair && header.opcode == outer && header.status != 0;
    if (header.magic != ILEMU_A32_MAGIC || header.version != ILEMU_A32_VERSION ||
        (header.opcode != opcode && !repair_failed) ||
        (header.status != 0 && header.payload_size != 0) ||
        header.status > 4095)
        protocol_error("returned an invalid protocol reply");
    if (repair)
        repair->applied = !repair_failed;
    if (header.status != 0) {
        if (header.status == EEXIST || header.status == EADDRNOTAVAIL)
            ++layout_generation_;
        const auto operation = opcode == ILEMU_A32_HELLO
            ? std::string("initialize runner")
            : "runner command " + std::to_string(header.opcode);
        throw RunnerResponseError(static_cast<int>(header.status),
            std::generic_category(), "native-a32 " + operation);
    }
    return header;
}

void RunnerClient::receive_reply(std::uint32_t opcode, std::span<std::byte> reply,
    Clock::time_point deadline)
{
    if (receive_header(opcode, deadline).payload_size != reply.size())
        protocol_error("returned an invalid protocol reply size");
    receive_bytes(reply, deadline);
}

void RunnerClient::receive_range_reply(std::uint32_t opcode, std::uint32_t base,
    Clock::time_point deadline)
{
    try {
        receive_reply(opcode, {}, deadline);
    } catch (const RunnerResponseError& error) {
        range_error(opcode, base, error);
    }
}

bool RunnerClient::send_frames(std::span<iovec> pending, Clock::time_point deadline,
    std::size_t expected_replies, StreamFallback fallback, const SvcBatch::Sample* sample)
{
    // Reactivate verified extents on the next ordinary frame, with no
    // separate command or reply. Multi-command transfers never enter RUN.
    // Leave room for the restore list in front of a range repair.
    std::array<iovec, 6> prefixed;
    IlemuA32Header augmented;
    const bool restoring = !restores_.empty() && expected_replies == 1;
    if (restoring) {
        if (pending.empty() || pending.size() >= prefixed.size() ||
            pending.front().iov_len < sizeof(augmented))
            throw std::logic_error("native-a32 invalid immutable restore frame");
        std::memcpy(&augmented, pending.front().iov_base, sizeof(augmented));
        augmented.status = static_cast<std::uint32_t>(restores_.size());
        prefixed[0] = { &augmented, sizeof(augmented) };
        prefixed[1] = { restores_.data(), restores_.size() * sizeof(IlemuA32Range) };
        auto& first = pending.front();
        if (first.iov_len == sizeof(augmented))
            pending = pending.subspan(1);
        else {
            first.iov_base = static_cast<std::byte*>(first.iov_base) + sizeof(augmented);
            first.iov_len -= sizeof(augmented);
        }
        std::copy(pending.begin(), pending.end(), prefixed.begin() + 2);
        pending = std::span(prefixed).first(pending.size() + 2);
    }
    bool run = false;
    bool offered_reply = false;
    // StreamReply only governs a missed slot. A shared range repair can
    // complete during the normal probe, just like a one-page repair.
    bool skip_spin = false;
    if (exchange_active_ && received_.empty()) {
#if defined(__ANDROID__)
        if (auto* scope = ExchangeScope::current())
            scope->track();
#endif
        if (startup_ || start_cancelled_)
            check_startup();
        if (startup_ || expected_replies != 1)
            check_deadline(deadline);
        bool push = false;
        bool stream_group = false;
        // Only singleton RUNs pack a body into the first segment.
        if (expected_replies == 1 && pending.front().iov_len > sizeof(IlemuA32Header)) {
            run = true;
        } else if (expected_replies == 1) {
            IlemuA32Header header;
            std::memcpy(&header, pending.front().iov_base, sizeof(header));
            run = is_run_frame(header.opcode);
            push = header.opcode == ILEMU_A32_PUSH;
            if (header.opcode == ILEMU_A32_RUN_SLOTS) {
                skip_spin = true;
                // The reply can outgrow its slot before the request does.
                // Keep the whole transaction on the stream in that case.
                constexpr auto fixed = sizeof(IlemuA32Header) +
                    ILEMU_A32_MAX_DIRTY_PAGES * sizeof(std::uint32_t);
                constexpr auto capacity = (sizeof(IlemuA32RunExchange::reply_bytes) - fixed) /
                    sizeof(IlemuA32RunResult);
                stream_group = header.payload_size > capacity * sizeof(IlemuA32RunRequest);
            }
        }
        if (stream_group) {
            exchange_->publish_request(ILEMU_A32_STREAM);
        } else if (exchange_->try_send(pending)) {
            if (restoring)
                restores_.clear();
            exchange_->receive_batch(*this, skip_spin, run, deadline, expected_replies, sample);
            return true;
        }
        // A cold handoff can start with a page refresh. Keep pipelined
        // stream replies together and offer the slot only for one command.
        if (!stream_group && fallback == StreamFallback::Allow &&
            ((stream_run_reply_supported_ && run) || (stream_push_reply_supported_ && push))) {
            exchange_->offer_reply();
            offered_reply = true;
            skip_spin = true; // The helper still has to read the stream.
        }
    }
    if (fallback == StreamFallback::Separate)
        return false;
    while (!pending.empty()) {
        check_startup();
        check_deadline(deadline);
        constexpr int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
        ssize_t count;
        if (pending.size() == 1) {
            const auto& part = pending.front();
            count = send(channel_, part.iov_base, part.iov_len, flags);
            if (count == static_cast<ssize_t>(part.iov_len))
                break;
        } else {
            msghdr message {};
            message.msg_iov = pending.data();
            message.msg_iovlen = pending.size();
            count = sendmsg(channel_, &message, flags);
        }
        if (count > 0) {
            auto sent = static_cast<std::size_t>(count);
            while (!pending.empty() && sent >= pending.front().iov_len) {
                sent -= pending.front().iov_len;
                pending = pending.subspan(1);
            }
            if (!pending.empty()) {
                auto& first = pending.front();
                first.iov_base = static_cast<std::byte*>(first.iov_base) + sent;
                first.iov_len -= sent;
            }
        } else if (count == 0) {
            protocol_error("closed its command socket");
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            wait_ready(channel_, POLLOUT, deadline);
        } else if (errno != EINTR) {
            system_error("send command to runner", errno);
        }
    }
    if (restoring)
        restores_.clear();
    if (offered_reply)
        exchange_->receive_batch(*this, skip_spin, run, deadline, expected_replies, sample);
    return true;
}

RunnerClient::Clock::time_point RunnerClient::send_command(std::uint32_t opcode,
    std::span<const std::byte> body, std::span<const std::byte> data,
    const SvcBatch::Sample* sample, Clock::time_point sampled_at)
{
    const auto size = static_cast<std::uint32_t>(body.size() + data.size());
    IlemuA32Header header { ILEMU_A32_MAGIC, ILEMU_A32_VERSION,
        opcode, size, 0 };
    iovec segments[] {
        { &header, sizeof(header) },
        { const_cast<std::byte*>(body.data()), body.size() },
        { const_cast<std::byte*>(data.data()), data.size() }
    };
    const auto deadline = sampled_at == Clock::time_point {} || startup_
        ? transport_deadline() : sampled_at + transport_timeout;
    const std::size_t count = !data.empty() ? 3 : !body.empty() ? 2 : 1;
    send_frames(std::span(segments).first(count), deadline, 1, StreamFallback::Allow, sample);
    return deadline;
}

void RunnerClient::command(std::uint32_t opcode, std::span<const std::byte> body,
    std::span<const std::byte> data, std::span<std::byte> reply)
{
    std::lock_guard control_lock(control_mutex_);
    Clock::time_point sampled_at {};
    if (exchange_active_ && reply.empty() && received_.empty() && restores_.empty() &&
        !startup_ && !start_cancelled_) {
        sampled_at = Clock::now();
        if (exchange_->try_command(*this, opcode, body, data, sampled_at + transport_timeout))
            return;
    }
    const auto deadline = send_command(opcode, body, data, nullptr, sampled_at);
    receive_reply(opcode, reply, deadline);
}

}
#endif
