/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "foundation/cpu64.hpp"
#include "cpu64_memory.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/arm64_perf_events.hpp"
#include "foundation/virtual_clock.hpp"

#include <algorithm>
#include <bit>
#include <bitset>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <stdexcept>
#include <utility>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/exclusive_monitor.h>
#if defined(__clang__)
// LocationDescriptor::AdvancePC adds a signed displacement to a u64 PC.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#endif
#include <dynarmic/frontend/A64/a64_location_descriptor.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace ilemu {
namespace {

    constexpr std::size_t instruction_size = sizeof(std::uint32_t);
    constexpr std::size_t instruction_cache_line_size = 64;
    constexpr std::uint32_t sqrshl_vector_mask = 0xbf20fc00U;
    constexpr std::uint32_t sqrshl_vector_encoding = 0x0e205c00U;
    constexpr std::uint32_t simd_q = 1U << 30U;
    constexpr std::uint32_t fpsr_qc = 1U << 27U;
    constexpr auto vector_fallback_halt = Dynarmic::HaltReason::UserDefined3;
    static_assert(std::endian::native == std::endian::little);

    std::uint64_t canonical_pc(std::uint64_t pc)
    {
        return Dynarmic::A64::LocationDescriptor { pc, {} }.PC();
    }

    struct SaturatingVector {
        Dynarmic::A64::Vector value;
        bool saturated;
    };

    template <typename Lane>
    SaturatingVector signed_rounding_saturating_shift(
        const Dynarmic::A64::Vector& input,
        const Dynarmic::A64::Vector& shifts, bool quad)
    {
        using Lanes = std::array<Lane, 16 / sizeof(Lane)>;
        constexpr auto lane_bits = static_cast<int>(sizeof(Lane) * 8U);
        constexpr std::int64_t min = std::numeric_limits<Lane>::min();
        constexpr std::int64_t max = std::numeric_limits<Lane>::max();
        const auto values = std::bit_cast<Lanes>(input);
        const auto amounts = std::bit_cast<Lanes>(shifts);
        const auto lane_count = (quad ? 16U : 8U) / sizeof(Lane);
        Lanes result { };
        bool saturated = false;
        for (std::size_t index = 0; index < lane_count; ++index) {
            const std::int64_t value = values[index];
            const auto shift = std::bit_cast<std::int8_t>(
                static_cast<std::uint8_t>(amounts[index]));
            if (shift < 0) {
                const auto right = -shift;
                if (right < lane_bits) {
                    // Add the discarded rounding bit after the arithmetic
                    // shift to avoid overflowing even a signed 64-bit lane.
                    const auto round = (value >> (right - 1)) & 1;
                    result[index] = static_cast<Lane>((value >> right) + round);
                }
                continue;
            }
            if (shift == 0 || value == 0) {
                result[index] = values[index];
                continue;
            }
            if (shift >= lane_bits || value < (min >> shift)
                || value > (max >> shift)) {
                result[index] = static_cast<Lane>(value < 0 ? min : max);
                saturated = true;
                continue;
            }
            const auto shifted = static_cast<std::uint64_t>(value) << shift;
            result[index] =
                static_cast<Lane>(std::bit_cast<std::int64_t>(shifted));
        }
        return { std::bit_cast<Dynarmic::A64::Vector>(result), saturated };
    }

} // namespace

struct SharedA64CodeCache::Impl {
    explicit Impl(std::size_t capacity)
        : slab { std::make_shared<Dynarmic::A64::SharedImmutableCodeSlab>(capacity) }
    {
    }

    static bool same_region(const AddressSpace64::ImmutableCodeRegion& a,
        const AddressSpace64::ImmutableCodeRegion& b)
    {
        return a.start == b.start && a.end == b.end && a.file_offset == b.file_offset &&
            a.content_identity == b.content_identity;
    }

    std::uint64_t register_domain(const AddressSpace64::ImmutableCodeRegion& region)
    {
        const std::lock_guard lock { mutex };
        const auto found = domains.find(region.start);
        if (found != domains.end()) {
            const auto& [original, id] = found->second;
            return same_region(original, region) ? id : 0;
        }
        const auto id = domains.size() + 1;
        if (!slab->RegisterDomain(id, region.start, region.end))
            return 0;
        domains.emplace(region.start, std::pair { region, id });
        return id;
    }

    std::mutex mutex;
    std::map<std::uint64_t, std::pair<AddressSpace64::ImmutableCodeRegion, std::uint64_t>> domains;
    std::shared_ptr<Dynarmic::A64::SharedImmutableCodeSlab> slab;
};

SharedA64CodeCache::SharedA64CodeCache(std::size_t capacity)
    : impl_ { std::make_unique<Impl>(capacity) }
{
}

SharedA64CodeCache::~SharedA64CodeCache() = default;

SharedA64CodeCache::Stats SharedA64CodeCache::stats() const
{
    const auto s = impl_->slab->GetStats();
    return { s.hits, s.misses, s.blocks_emitted, s.bytes_emitted,
        s.domains_registered, s.exclusions, s.clears };
}

void SharedA64CodeCache::exclude_address(std::uint64_t pc)
{
    impl_->slab->ExcludeAddress(pc);
}

class Cpu64::Impl final : public Dynarmic::A64::UserCallbacks {
public:
    Impl(AddressSpace64& memory, std::uint32_t counter_frequency,
        std::uint32_t execution_frequency, std::shared_ptr<SharedA64CodeCache> cache)
        : memory_ { memory }
        , cpu_memory_ { memory }
        , cache_ { std::move(cache) }
        , counter_frequency_ { counter_frequency }
        , execution_frequency_ { execution_frequency }
        , executable_generation_ { memory.executable_generation() }
        , jit_ { config() }
    {
    }

    Arm64State state;

    const auto& code_cache() const noexcept { return cache_; }

    std::unique_ptr<Impl> new_image(const std::shared_ptr<SharedA64CodeCache>& cache)
    {
        // Dynarmic binds the slab, dispatch links and callback addresses at
        // construction. Nothing from the previous image may point into it.
        auto next = std::make_unique<Impl>(memory_, counter_frequency_, execution_frequency_, cache);
        next->execution_clock_ticks_ = execution_clock_ticks_;
        next->counter_source_ = std::move(counter_source_);
        return next;
    }

    Arm64State& inspect(bool writable) noexcept
    {
        if (registers_ == Registers::Jit) {
            state.x = jit_.GetRegisters();
            state.v = jit_.GetVectors();
            state.sp = jit_.GetSP();
            state.pc = jit_.GetPC();
            state.pstate = jit_.GetPstate();
            state.fpcr = live_fpcr_ = jit_.GetFpcr();
            state.fpsr = live_fpsr_ = jit_.GetFpsr();
            fp_exported_ = true;
            registers_ = Registers::Synced;
        }
        if (writable)
            registers_ = Registers::State;
        return state;
    }

    void set_counter_source(std::function<std::uint64_t()> source)
    {
        counter_source_ = std::move(source);
    }
    [[nodiscard]] std::uint64_t counter_ticks() const noexcept
    {
        if (counter_source_)
            return counter_source_();
        return VirtualClock::scale_ticks(
            execution_clock_ticks_, execution_frequency_, counter_frequency_);
    }
    [[nodiscard]] std::uint64_t last_run_guest_ticks() const noexcept
    {
        return result_.ticks_consumed;
    }
    [[nodiscard]] std::uint32_t counter_frequency() const noexcept
    {
        return counter_frequency_;
    }
    void advance_counter_to(std::uint64_t ticks) noexcept
    {
        advance_execution_clock_to(VirtualClock::scale_ticks(
            ticks, counter_frequency_, execution_frequency_, true));
    }
    [[nodiscard]] std::uint32_t execution_frequency() const noexcept
    {
        return execution_frequency_;
    }
    [[nodiscard]] std::uint64_t execution_clock_ticks() const noexcept
    {
        return execution_clock_ticks_;
    }
    void advance_execution_clock_to(std::uint64_t ticks) noexcept
    {
        execution_clock_ticks_ = std::max(execution_clock_ticks_, ticks);
    }

    Cpu64RunResult execute(std::uint64_t ticks, bool single_step,
        std::uint64_t execution_origin, Cpu64Memory::Execution execution_mode)
    {
        result_ = { };
        execution_origin_ = execution_origin;
        advance_execution_clock_to(execution_origin);
        const TaskVmEvents::Scope execution { &memory_.task_vm_events() };
        if (ticks == 0)
            return result_;

        const Cpu64Memory::Slice slice { cpu_memory_, execution_mode };
        invalidate_changed_code(cpu_memory_.slice_code_generation());
        if (cache_ && domains_generation_ != executable_generation_)
            refresh_domains();

        const auto pc = registers_ == Registers::Jit ? jit_.GetPC() : state.pc;
        if (pc % instruction_size != 0) {
            result_.fault = Cpu64MemoryFault { pc, instruction_size,
                MemoryPermission::Execute };
            result_.reason = Dynarmic::HaltReason::MemoryAbort;
            return result_;
        }

        // Dynarmic's generated code tests the remaining budget as a signed
        // value.
        ticks_remaining_ =
            std::min(ticks, static_cast<std::uint64_t>(
                                std::numeric_limits<std::int64_t>::max()));
        if (registers_ == Registers::State) {
            jit_.SetRegisters(state.x);
            jit_.SetVectors(state.v);
            jit_.SetSP(state.sp);
            jit_.SetPC(state.pc);
            jit_.SetPstate(state.pstate);
            if (!fp_exported_ || state.fpcr != live_fpcr_)
                jit_.SetFpcr(state.fpcr);
            if (!fp_exported_ || state.fpsr != live_fpsr_)
                jit_.SetFpsr(state.fpsr);
        }
        // TLS registers are backed by state itself. Everything else stays
        // native across budget polls until the coordinator inspects it.
        registers_ = Registers::Jit;
        fp_exported_ = false;
        translation_started_ = true;

        if (next_fetch_bypass_ && *next_fetch_bypass_ == canonical_pc(pc) &&
            fetch_overrides_.contains(*next_fetch_bypass_)) {
            // Step has a distinct, private translation key. Keep the original
            // instruction there and leave the ordinary Run gate and callers
            // warm. Code changes and override mutations evict both keys.
            if (arm64_perf_events)
                ++arm64_perf_events->fetch_bypasses;
            active_fetch_bypass_ = std::exchange(next_fetch_bypass_, std::nullopt);
            result_.reason = jit_.Step();
            if (Dynarmic::Has(result_.reason, vector_fallback_halt)) {
                complete_sqrshl();
                result_.reason &= ~vector_fallback_halt;
            }
            if (!single_step)
                result_.reason &= ~Dynarmic::HaltReason::Step;
            active_fetch_bypass_.reset();
        }
        for (;;) {
            if (single_step && result_.ticks_consumed != 0)
                break;
            if (ticks_remaining_ == 0 ||
                result_.reason != Dynarmic::HaltReason { })
                break;
            result_.reason = single_step ? step_with_gates() : jit_.Run();
            if (!Dynarmic::Has(result_.reason, vector_fallback_halt))
                break;

            // Dynarmic already charged the interpreted instruction. Complete
            // it with the saved JIT state before resuming the same CPU slice.
            complete_sqrshl();
            result_.reason &= ~vector_fallback_halt;
            if (single_step || ticks_remaining_ == 0
                || result_.reason != Dynarmic::HaltReason { })
                break;
        }

        if (result_.svc || result_.fault || result_.exception)
            clear_exclusive_state();
        return result_;
    }

    void clear_cache()
    {
        if (arm64_perf_events)
            ++arm64_perf_events->cache_clears;
        jit_.ClearCache();
    }

    void invalidate_cache_range(std::uint64_t address, std::size_t length)
    {
        if (length == 0)
            return;
        if (length - 1 > std::numeric_limits<std::uint64_t>::max() - address) {
            clear_cache();
            return;
        }
        if (arm64_perf_events)
            ++arm64_perf_events->range_invalidations;
        jit_.InvalidateCacheRange(address, length);
    }

    void clear_exclusive_state()
    {
        jit_.ClearExclusiveState();
        monitor_.ClearProcessor(0);
    }

    bool set_instruction_fetch_override(
        std::uint64_t address, std::uint32_t instruction)
    {
        address = canonical_pc(address);
        if (address % instruction_size != 0)
            return false;
        const auto original =
            memory_.read32(address, MemoryPermission::Execute);
        if (!original)
            return false;
        const auto existing = fetch_overrides_.find(address);
        if (existing != fetch_overrides_.end() && existing->second.original == *original &&
            existing->second.instruction == instruction)
            return true;
        if (cache_)
            cache_->exclude_address(address);
        fetch_overrides_.insert_or_assign(
            address, FetchOverride { *original, instruction });
        override_pages_.set(override_bucket(address));
        override_words_.set(override_word(address));
        invalidate_fetch_override(address);
        return true;
    }

    void remove_instruction_fetch_override(std::uint64_t address)
    {
        address = canonical_pc(address);
        if (next_fetch_bypass_ == address)
            next_fetch_bypass_.reset();
        if (fetch_overrides_.erase(address) != 0) {
            // Both filters only reject misses. Leave colliding bits set
            // until the last gate is gone instead of rebuilding on each erase.
            if (fetch_overrides_.empty()) {
                override_pages_.reset();
                override_words_.reset();
            }
            invalidate_fetch_override(address);
        }
    }

    void set_instruction_fetch_bypass(std::optional<std::uint64_t> address)
    {
        next_fetch_bypass_ = address ? std::optional { canonical_pc(*address) } : std::nullopt;
    }

private:
    void invalidate_fetch_override(std::uint64_t address)
    {
        // Dyld installs gates in newly mapped text in batches. No local
        // block (including a Step or a fault) can contain an instruction
        // outside the fetch envelope. Shared exclusions still apply above.
        if (address >= first_code_ && address <= last_code_)
            invalidate_cache_range(address, instruction_size);
    }

    Dynarmic::HaltReason step_with_gates()
    {
        // A debugger stepping a gate must see the replacement, never the
        // cached original from a one-shot bypass. Do not leave the debugger
        // variant behind either. Normalize tagged PCs exactly as Step does.
        const auto pc = canonical_pc(jit_.GetPC());
        if (!may_have_override(pc) || !fetch_overrides_.contains(pc))
            return jit_.Step();
        invalidate_cache_range(pc, instruction_size);
        const auto reason = jit_.Step();
        invalidate_cache_range(pc, instruction_size);
        return reason;
    }

    using Vector = Dynarmic::A64::Vector;
    using VAddr = Dynarmic::A64::VAddr;
    using Exception = Dynarmic::A64::Exception;
    using InstructionCacheOperation = Dynarmic::A64::InstructionCacheOperation;

    Dynarmic::A64::UserConfig config()
    {
        if (counter_frequency_ == 0 || execution_frequency_ == 0)
            throw std::invalid_argument {
                "ARM64 clock frequencies must be non-zero"
            };

        Dynarmic::A64::UserConfig config;
        config.callbacks = this;
        config.global_monitor = &monitor_;
        config.cntfrq_el0 = counter_frequency_;
        config.tpidr_el0 = &state.tpidr_el0;
        config.tpidrro_el0 = &state.tpidrro_el0;
        // Cyclone executes STXR/STLXR with overlapping status and data
        // registers by storing the original data before writing status.
        config.define_unpredictable_behaviour = true;
        config.check_halt_on_memory_access = true;
        config.page_table = cpu_memory_.write_table();
        config.read_page_table = cpu_memory_.read_table();
        config.absolute_offset_page_table = Cpu64Memory::absolute_offset_page_table
            && config.page_table && config.read_page_table;
        config.inline_page_table_exclusives = config.absolute_offset_page_table;
        config.page_table_address_space_bits = Cpu64Memory::address_bits;
        config.silently_mirror_page_table = false;
        // Unaligned ordered accesses can fault in host instructions even
        // within one guest page. Keep them on the checked callback path.
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        // x64 fast compilation skips ConstProp through eight cycles. Keep
        // register elimination on all blocks and folding on longer ones,
        // including the hot paths shared by all JITs attached to this slab.
        config.fast_compilation = true;
        // The fallback executes one instruction at a time. Keep Dynarmic
        // from merging and charging adjacent instructions before they run.
        config.optimizations &= ~Dynarmic::OptimizationFlag::MiscIROpt;
        // Growing tasks otherwise repeatedly evict their entire translations
        // while loading frameworks and composing the SpringBoard interface.
        config.code_cache_size = 64 * 1024 * 1024;
        if (cache_)
            config.shared_slab = cache_->impl_->slab;
        return config;
    }

    void refresh_domains()
    {
        // The slice pins the VM map. Slab registrations are permanent, even
        // across code eviction. Private executable changes often leave the
        // entire immutable prefix intact, and dyld can append more regions.
        const auto& regions = cpu_memory_.immutable_code_regions();
        const auto prefix = checked_regions_.size();
        if (prefix > regions.size() ||
            !std::equal(checked_regions_.begin(), checked_regions_.end(),
                regions.begin(), SharedA64CodeCache::Impl::same_region)) {
            checked_regions_.clear();
            domains_.clear();
            recent_domain_ = {};
        }
        if (checked_regions_.size() != regions.size()) {
            recent_domain_ = {};
            const auto first_new = checked_regions_.size();
            if (domains_.empty())
                domains_.reserve(regions.size());
            bool sorted = true;
            for (auto i = first_new; i < regions.size(); ++i) {
                const auto& region = regions[i];
                if (const auto id = cache_->impl_->register_domain(region)) {
                    sorted &= domains_.empty() || domains_.back().start < region.start;
                    domains_.push_back({ region.start, region.end, id });
                }
            }
            if (!sorted)
                std::ranges::sort(domains_, {}, &Domain::start);
            // Different executables often occupy the same VA. A conflict
            // with a permanent slab domain stays private for this identity.
            // Remember the full prefix so an unrelated VM change doesn't
            // retry every registration and sort all accepted regions again.
            checked_regions_.insert(checked_regions_.end(),
                regions.begin() + static_cast<std::ptrdiff_t>(first_new), regions.end());
        }
        // An exec can reset the fetch envelope even for identical mappings.
        // Slab dispatch hits need coverage without a local instruction fetch.
        if (!domains_.empty())
            cover_code(domains_.front().start, domains_.back().end - 1);
        domains_generation_ = executable_generation_;
    }

    std::uint64_t CanUseSharedDomain(VAddr pc) const override
    {
        if (domains_generation_ != executable_generation_ || domains_.empty())
            return 0;
        // Translation, linking and dispatch tend to stay within dyld text.
        if (pc >= recent_domain_.start && pc < recent_domain_.end)
            return recent_domain_.id;
        // Reject private images outside the shared extent before binary search.
        if (pc < domains_.front().start || pc >= domains_.back().end)
            return 0;
        const auto next = std::ranges::upper_bound(domains_, pc, {}, &Domain::start);
        const auto& domain = *std::prev(next);
        if (pc >= domain.end) {
            recent_domain_ = { domain.end, next->start, 0 };
            return 0;
        }
        recent_domain_ = domain;
        return domain.id;
    }

    std::optional<std::uint32_t> MemoryReadCode(VAddr address) override
    {
        // Include faults: a failed fetch may itself be cached by the JIT.
        const auto last = address | (instruction_size - 1);
        if (address < first_code_ || last > last_code_)
            cover_code(address, last);
        const auto word = cpu_memory_.read_code(address);
        if (!word)
            return std::nullopt;
        if (may_have_override(address) && active_fetch_bypass_ != address) {
            const auto found = fetch_overrides_.find(address);
            if (found != fetch_overrides_.end() && found->second.original == *word)
                return found->second.instruction;
        }
        return word;
    }

    template <typename T> T read(VAddr address)
    {
        std::array<std::byte, sizeof(T)> bytes { };
        if (!cpu_memory_.read(address, bytes, MemoryPermission::Read)) {
            memory_fault(address, bytes.size(), MemoryPermission::Read);
            return { };
        }
        return std::bit_cast<T>(bytes);
    }

    template <typename T> void write(VAddr address, T value)
    {
        const auto bytes =
            std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
        if (!cpu_memory_.write(address, bytes)) {
            memory_fault(address, bytes.size(), MemoryPermission::Write);
            return;
        }
        invalidate_changed_code(cpu_memory_.executable_generation());
    }

    template <typename T>
    bool write_exclusive(VAddr address, T value, T expected)
    {
        const auto before =
            std::bit_cast<std::array<std::byte, sizeof(T)>>(expected);
        const auto after =
            std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
        if (!cpu_memory_.writable(address, after.size())) {
            memory_fault(address, after.size(), MemoryPermission::Write);
            return false;
        }
        const bool written = cpu_memory_.write_exclusive(address, before, after);
        if (written)
            invalidate_changed_code(cpu_memory_.executable_generation());
        return written;
    }

    void cover_code(std::uint64_t first, std::uint64_t last)
    {
        first_code_ = std::min(first_code_, first);
        last_code_ = std::max(last_code_, last);
    }

    void invalidate_changed_code(std::uint64_t generation)
    {
        if (generation == executable_generation_)
            return;

        cpu_memory_.sync_code_pages(generation);
        // Loading an image can overflow the range journal before the first
        // instruction. No private translations, RSB entries or dispatch
        // pointers exist yet. Shared exclusions are still applied at install.
        if (!translation_started_) {
            if (arm64_perf_events)
                ++arm64_perf_events->initial_code_syncs;
            executable_generation_ = generation;
            return;
        }
        // Exec deliberately breaks the old map's journal. A fork/exec
        // trampoline often touched just a few instructions. Retire the
        // entire old fetch envelope, including shared dispatch hints, while
        // preserving the private emitter and its page-table fallbacks.
        if (cpu_memory_.replaced_image_since(executable_generation_) &&
            first_code_ <= last_code_ && last_code_ - first_code_ < std::numeric_limits<std::size_t>::max()) {
            invalidate_cache_range(first_code_, static_cast<std::size_t>(last_code_ - first_code_ + 1));
            first_code_ = UINT64_MAX;
            last_code_ = 0;
        } else if (const auto changes = cpu_memory_.executable_ranges_since(
                executable_generation_, generation)) {
            for (std::size_t i = 0; i < changes->count; ++i) {
                const auto& range = changes->ranges[i];
                if (range.end <= first_code_ || range.start > last_code_)
                    continue;
                if (range.end - range.start > std::numeric_limits<std::size_t>::max()) {
                    clear_cache();
                    break;
                }
                invalidate_cache_range(range.start,
                    static_cast<std::size_t>(range.end - range.start));
            }
        } else {
            if (arm64_perf_events)
                ++arm64_perf_events->generation_clears;
            clear_cache();
        }
        executable_generation_ = generation;
    }

    std::uint8_t MemoryRead8(VAddr address) override
    {
        return read<std::uint8_t>(address);
    }
    std::uint16_t MemoryRead16(VAddr address) override
    {
        return read<std::uint16_t>(address);
    }
    std::uint32_t MemoryRead32(VAddr address) override
    {
        return read<std::uint32_t>(address);
    }
    std::uint64_t MemoryRead64(VAddr address) override
    {
        return read<std::uint64_t>(address);
    }
    Vector MemoryRead128(VAddr address) override
    {
        return read<Vector>(address);
    }

    void MemoryWrite8(VAddr address, std::uint8_t value) override
    {
        write(address, value);
    }
    void MemoryWrite16(VAddr address, std::uint16_t value) override
    {
        write(address, value);
    }
    void MemoryWrite32(VAddr address, std::uint32_t value) override
    {
        write(address, value);
    }
    void MemoryWrite64(VAddr address, std::uint64_t value) override
    {
        write(address, value);
    }
    void MemoryWrite128(VAddr address, Vector value) override
    {
        write(address, value);
    }

    bool MemoryWriteExclusive8(
        VAddr address, std::uint8_t value, std::uint8_t expected) override
    {
        return write_exclusive(address, value, expected);
    }

    bool MemoryWriteExclusive16(
        VAddr address, std::uint16_t value, std::uint16_t expected) override
    {
        return write_exclusive(address, value, expected);
    }

    bool MemoryWriteExclusive32(
        VAddr address, std::uint32_t value, std::uint32_t expected) override
    {
        return write_exclusive(address, value, expected);
    }

    bool MemoryWriteExclusive64(
        VAddr address, std::uint64_t value, std::uint64_t expected) override
    {
        return write_exclusive(address, value, expected);
    }

    bool MemoryWriteExclusive128(
        VAddr address, Vector value, Vector expected) override
    {
        return write_exclusive(address, value, expected);
    }

    void memory_fault(VAddr address, std::size_t width, MemoryPermission access)
    {
        if (!result_.fault)
            result_.fault = Cpu64MemoryFault { address, width, access };
        jit_.HaltExecution(Dynarmic::HaltReason::MemoryAbort);
    }

    void stop_at_instruction(VAddr pc, Cpu64Exception::Kind kind)
    {
        result_.exception = Cpu64Exception { kind, pc };
        jit_.SetPC(pc);
        jit_.HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }

    void InterpreterFallback(VAddr pc, std::size_t instruction_count) override
    {
        if (instruction_count == 1) {
            const auto instruction = MemoryReadCode(pc);
            if (!instruction) {
                memory_fault(pc, instruction_size, MemoryPermission::Execute);
                return;
            }
            if ((*instruction & sqrshl_vector_mask) == sqrshl_vector_encoding) {
                if ((*instruction & simd_q) == 0
                    && ((*instruction >> 22U) & 3U) == 3U) {
                    stop_at_instruction(
                        pc, Cpu64Exception::Kind::UndefinedInstruction);
                    return;
                }
                sqrshl_instruction_ = *instruction;
                jit_.HaltExecution(vector_fallback_halt);
                return;
            }
        }
        stop_at_instruction(pc, Cpu64Exception::Kind::UnsupportedInstruction);
    }

    void complete_sqrshl()
    {
        const auto instruction = sqrshl_instruction_;
        const bool quad = (instruction & simd_q) != 0;
        const auto size = (instruction >> 22U) & 3U;
        const auto input = jit_.GetVector((instruction >> 5U) & 31U);
        const auto shifts = jit_.GetVector((instruction >> 16U) & 31U);
        SaturatingVector result;
        switch (size) {
        case 0:
            result = signed_rounding_saturating_shift<std::int8_t>(
                input, shifts, quad);
            break;
        case 1:
            result = signed_rounding_saturating_shift<std::int16_t>(
                input, shifts, quad);
            break;
        case 2:
            result = signed_rounding_saturating_shift<std::int32_t>(
                input, shifts, quad);
            break;
        default:
            result = signed_rounding_saturating_shift<std::int64_t>(
                input, shifts, quad);
            break;
        }
        jit_.SetVector(instruction & 31U, result.value);
        if (result.saturated)
            jit_.SetFpsr(jit_.GetFpsr() | fpsr_qc);
        jit_.SetPC(jit_.GetPC() + instruction_size);
    }

    void CallSVC(std::uint32_t immediate) override
    {
        result_.svc = immediate;
        jit_.HaltExecution(Dynarmic::HaltReason::UserDefined1);
    }

    void ExceptionRaised(VAddr pc, Exception exception) override
    {
        switch (exception) {
        case Exception::NoExecuteFault:
            jit_.SetPC(pc);
            memory_fault(pc, instruction_size, MemoryPermission::Execute);
            return;
        case Exception::UnallocatedEncoding:
        case Exception::ReservedValue:
            stop_at_instruction(pc, Cpu64Exception::Kind::UndefinedInstruction);
            return;
        case Exception::UnpredictableInstruction:
            stop_at_instruction(
                pc, Cpu64Exception::Kind::UnpredictableInstruction);
            return;
        case Exception::Breakpoint:
            stop_at_instruction(pc, Cpu64Exception::Kind::Breakpoint);
            return;
        case Exception::WaitForInterrupt:
        case Exception::WaitForEvent:
        case Exception::SendEvent:
        case Exception::SendEventLocal:
        case Exception::Yield:
            return; // Hints do not block the serial execution context.
        }
    }

    void InstructionCacheOperationRaised(
        InstructionCacheOperation operation, VAddr address) override
    {
        if (operation == InstructionCacheOperation::InvalidateByVAToPoU) {
            const auto start = address & ~(instruction_cache_line_size - 1U);
            invalidate_cache_range(start, instruction_cache_line_size);
            return;
        }
        if (arm64_perf_events)
            ++arm64_perf_events->guest_icache_clears;
        clear_cache();
    }

    void OnPrivateCodeCacheFull() noexcept override
    {
        if (arm64_perf_events)
            ++arm64_perf_events->private_capacity_clears;
    }

    void AddTicks(std::uint64_t ticks) override
    {
        result_.ticks_consumed += ticks;
        ticks_remaining_ -= std::min(ticks_remaining_, ticks);
        const auto elapsed = std::min(result_.ticks_consumed,
            std::numeric_limits<std::uint64_t>::max() - execution_origin_);
        advance_execution_clock_to(execution_origin_ + elapsed);
    }

    std::uint64_t GetTicksRemaining() override { return ticks_remaining_; }
    std::uint64_t GetCNTPCT() override { return counter_ticks(); }

    AddressSpace64& memory_;
    Cpu64Memory cpu_memory_;
    std::shared_ptr<SharedA64CodeCache> cache_;
    struct Domain {
        std::uint64_t start, end, id;
    };
    std::vector<AddressSpace64::ImmutableCodeRegion> checked_regions_;
    std::vector<Domain> domains_;
    mutable Domain recent_domain_ {};
    std::uint64_t domains_generation_ { };
    struct FetchOverride {
        std::uint32_t original;
        std::uint32_t instruction;
    };
    std::bitset<4096> override_pages_;
    std::bitset<4096> override_words_;
    bool may_have_override(std::uint64_t address) const
    {
        return override_pages_[override_bucket(address)] && override_words_[override_word(address)];
    }
    static std::size_t override_word(std::uint64_t address)
    {
        return ((address / instruction_size) ^ (address / AddressSpace64::page_size)) % 4096;
    }
    static std::size_t override_bucket(std::uint64_t address)
    {
        return (address / AddressSpace64::page_size) % 4096;
    }
    std::map<std::uint64_t, FetchOverride> fetch_overrides_;
    std::optional<std::uint64_t> next_fetch_bypass_;
    std::optional<std::uint64_t> active_fetch_bypass_;
    const std::uint32_t counter_frequency_;
    const std::uint32_t execution_frequency_;
    std::function<std::uint64_t()> counter_source_;
    std::uint64_t executable_generation_;
    std::uint64_t first_code_ { UINT64_MAX }, last_code_ {};
    bool translation_started_ {};
    enum class Registers { State, Synced, Jit };
    Registers registers_ { Registers::State };
    bool fp_exported_ {};
    std::uint32_t live_fpcr_ {}, live_fpsr_ {};
    Dynarmic::ExclusiveMonitor monitor_ { 1 };
    Cpu64RunResult result_;
    std::uint32_t sqrshl_instruction_ { };
    std::uint64_t ticks_remaining_ { };
    std::uint64_t execution_origin_ { };
    std::uint64_t execution_clock_ticks_ { };
    Dynarmic::A64::Jit jit_;
};

Cpu64::Cpu64(AddressSpace64& memory, std::uint32_t counter_frequency,
    std::shared_ptr<SharedA64CodeCache> cache)
    : Cpu64(memory, counter_frequency, counter_frequency, std::move(cache))
{
}

Cpu64::Cpu64(AddressSpace64& memory, std::uint32_t counter_frequency,
    std::uint32_t execution_frequency, std::shared_ptr<SharedA64CodeCache> cache)
    : impl_ { std::make_unique<Impl>(
          memory, counter_frequency, execution_frequency, std::move(cache)) }
{
}

Cpu64::~Cpu64() = default;

const std::shared_ptr<SharedA64CodeCache>& Cpu64::code_cache() const noexcept
{
    return impl_->code_cache();
}

void Cpu64::select_code_cache_for_exec(const std::shared_ptr<SharedA64CodeCache>& cache)
{
    if (code_cache() == cache)
        return;
    try {
        impl_ = impl_->new_image(cache);
        prior_slice_ticks_ = 0;
    } catch (const std::bad_alloc&) {
        // Affinity is optional. Exec already replaced the map, and the old
        // JIT will invalidate its image on entry. Admission uses its real slab.
    }
}

Arm64State& Cpu64::state() noexcept { return impl_->inspect(true); }
const Arm64State& Cpu64::state() const noexcept { return impl_->inspect(false); }
void Cpu64::set_counter_source(std::function<std::uint64_t()> source)
{
    impl_->set_counter_source(std::move(source));
}
std::uint64_t Cpu64::counter_ticks() const noexcept
{
    return impl_->counter_ticks();
}
std::uint64_t Cpu64::last_run_guest_ticks() const noexcept
{
    return impl_->last_run_guest_ticks();
}
std::uint64_t Cpu64::pending_slice_ticks() const noexcept
{
    return prior_slice_ticks_ + std::min(last_run_guest_ticks(), UINT64_MAX - prior_slice_ticks_);
}
std::uint32_t Cpu64::counter_frequency() const noexcept
{
    return impl_->counter_frequency();
}
std::uint32_t Cpu64::execution_frequency() const noexcept
{
    return impl_->execution_frequency();
}
std::uint64_t Cpu64::execution_clock_ticks() const noexcept
{
    return impl_->execution_clock_ticks();
}
void Cpu64::advance_execution_clock_to(std::uint64_t ticks) noexcept
{
    impl_->advance_execution_clock_to(ticks);
}
void Cpu64::advance_counter_to(std::uint64_t ticks) noexcept
{
    impl_->advance_counter_to(ticks);
}
Cpu64RunResult Cpu64::run(std::uint64_t ticks)
{
    return run_at(ticks, execution_clock_ticks());
}
Cpu64RunResult Cpu64::run_at(
    std::uint64_t ticks, std::uint64_t execution_origin, std::uint64_t prior_slice_ticks)
{
    const auto result = run_scheduled(ticks, execution_origin, prior_slice_ticks, Execution::Serial);
    // Public callers may retain a mutable state reference across runs.
    impl_->inspect(true);
    return result;
}
Cpu64RunResult Cpu64::run_scheduled(std::uint64_t ticks, std::uint64_t execution_origin,
    std::uint64_t prior_slice_ticks, Execution execution)
{
    prior_slice_ticks_ = prior_slice_ticks;
    return impl_->execute(ticks, false, execution_origin, execution == Execution::Concurrent
        ? Cpu64Memory::Execution::Concurrent : Cpu64Memory::Execution::Serial);
}
Cpu64RunResult Cpu64::step()
{
    prior_slice_ticks_ = 0;
    const auto result = impl_->execute(1, true, execution_clock_ticks(), Cpu64Memory::Execution::Serial);
    impl_->inspect(true);
    return result;
}
void Cpu64::clear_cache() { impl_->clear_cache(); }
void Cpu64::clear_exclusive_state() { impl_->clear_exclusive_state(); }
bool Cpu64::set_instruction_fetch_override(
    std::uint64_t address, std::uint32_t instruction)
{
    return impl_->set_instruction_fetch_override(address, instruction);
}
void Cpu64::remove_instruction_fetch_override(std::uint64_t address)
{
    impl_->remove_instruction_fetch_override(address);
}
void Cpu64::set_instruction_fetch_bypass(std::optional<std::uint64_t> address)
{
    impl_->set_instruction_fetch_bypass(address);
}

void Cpu64::invalidate_cache_range(std::uint64_t address, std::size_t length)
{
    impl_->invalidate_cache_range(address, length);
}

} // namespace ilemu
