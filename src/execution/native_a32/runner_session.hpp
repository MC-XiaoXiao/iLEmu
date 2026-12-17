/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "runner_client.hpp"
#include "guarded_exclusive.hpp"
#include "mirror_page_map.hpp"
#include "data_alias_backing.hpp"
#include "runner/read_shadow.h"
#include "execution/native_a32_layout.hpp"
#include "execution/run.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <csignal>
#include <string>
#include <utility>
#include <vector>

namespace ilemu::execution::native_a32 {

static_assert(low_address_limit == READ_SHADOW_LOW_LIMIT);
static_assert(native_page_size == ILEMU_A32_PAGE_SIZE);
static_assert(unsigned(NativeAccess::Read) == ILEMU_A32_READ);
static_assert(unsigned(NativeAccess::Write) == ILEMU_A32_WRITE);
static_assert(unsigned(NativeAccess::Execute) == ILEMU_A32_EXEC);

inline constexpr std::uint32_t page_base(std::uint32_t address)
{
    return address & ~(ILEMU_A32_PAGE_SIZE - 1U);
}

inline constexpr std::uint64_t low_page_bit(std::uint32_t address)
{
    static_assert(low_address_limit <= 64U * native_page_size);
    return address < low_address_limit
        ? std::uint64_t { 1 } << (address / native_page_size) : 0;
}

enum class WriteGuard { Writable, PrivateSwap };

class InitialImageCollision final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class RunnerSession final : public NativeMemorySession {
public:
    struct FaultRepair {
        RunnerClient::Repair command {};
        std::optional<NativePage> mapping;
        // A checkpoint may stop execution before the retry. Keep the offer
        // local until RUN so cancellation cannot leave a phantom mapping.
        struct Range {
            NativeMemoryLease* memory;
            std::array<NativeMemoryLease::CanonicalPage, ILEMU_A32_MAX_CANONICAL_RANGE> pages;
        };
        std::optional<Range> range;
    };

    explicit RunnerSession(const std::filesystem::path& executable,
        const std::atomic_bool* start_cancelled = nullptr,
        const RunnerStartupControl* startup = nullptr)
        : path(executable), runner(executable, start_cancelled, startup)
    {
    }

    ~RunnerSession() override
    {
        if (!canonical_pages_.empty())
            runner.retire();
    }

    std::optional<std::uint32_t> host_process_id() const noexcept override
    {
        const auto pid = runner.process_id();
        return pid > 0 ? std::optional { static_cast<std::uint32_t>(pid) }
                       : std::nullopt;
    }

    void load_private_layout()
    {
        const auto layout = runner.query_host_load_layout();
        for (std::size_t i = 0; i < layout.count; ++i)
            private_loads_[i] = { layout.loads[i].first_page * ILEMU_A32_PAGE_SIZE,
                std::uint64_t {layout.loads[i].end_page} * ILEMU_A32_PAGE_SIZE };
        private_load_count_ = layout.count;
    }

    std::span<const NativeHostLoad> host_image_loads() const noexcept override
    {
        return {private_loads_.data(), private_load_count_};
    }

    bool supports_anywhere_probe() const noexcept override
    {
        return runner.supports_anywhere_probe();
    }

    bool permits_anywhere_range(std::uint32_t base, std::uint32_t size) override
    {
        return runner.permits_anywhere_range(base, size);
    }

    bool supports_anywhere_search() const noexcept override
    {
        return runner.supports_anywhere_search();
    }

    std::optional<std::uint32_t> find_anywhere_range(
        std::uint32_t base, std::uint32_t size, std::uint32_t limit) override
    {
        // The caller supplies a guest VM gap. A previous guest mapping
        // there is recyclable after refresh, unlike a private runner VMA.
        base = std::max(base, ILEMU_A32_ALIAS_MIN_ADDRESS);
        if (std::uint64_t { base } + size > limit)
            return {};
        sync_layout();
        const auto after = clear_ranges_.upper_bound(base);
        if (after != clear_ranges_.begin() && std::prev(after)->second >= base + size)
            return base;
        auto found = runner.find_anywhere_range(base, size, limit);
        if (found)
            remember_clear(*found, size);
        return found;
    }

    bool reset_for_exec() noexcept override
    {
        try {
            if (!dirty_pages_.empty() || !runner.reset_image())
                return false;
        } catch (...) {
            // A partial reset retires this helper before the new image loads.
            return false;
        }
        clear_ranges_.clear();
        last_read_ = 0;
        shared_pages_.clear();
        untracked_shared_pages_ = 0;
        tracked_generation_.reset();
        pages_.clear();
        canonical_pages_.clear();
        released_since_trim_ = 0;
        canonical_observer_stamp_.reset();
        hot_page_count_ = 0;
        recent_canonical_.fill(0);
        allocations_.fill({});
        last_private_store_ = 0;
        consecutive_private_stores_ = 0;
        has_mapped_data_alias_ = false;
        blocked_low_pages_mask_ = 0;
        exclusive_hint_.reset();
        read_shadows_.clear();
        probed_image_.reset();
        descriptor_generation_.reset();
        invalidate_mirrors();
        return true;
    }

    void anonymous_allocation(std::uint32_t base, std::uint64_t end) noexcept override
    {
        allocations_[next_allocation_++ % allocations_.size()] = { base, end };
    }

    void mapping_changed(std::uint32_t base, std::uint64_t end) noexcept override
    {
        if (last_read_ >= base && last_read_ < end)
            last_read_ = 0;
        if (last_private_store_ >= base && last_private_store_ < end)
            consecutive_private_stores_ = 0;
        for (auto& extent : allocations_)
            if (extent.base < end && extent.end > base)
                extent = {};
    }

    bool has_canonical_page(std::uint32_t base) const noexcept override
    {
        return canonical_pages_.contains(base);
    }

    StopReason refresh(NativeMemoryLease& memory, const auto& checkpoint)
    {
        if (!canonical_pages_.empty()) {
            if (const auto reason = checkpoint(); reason != StopReason::None)
                return reason;
            const auto stamp = memory.canonical_observer_stamp();
            if (!stamp || stamp != canonical_observer_stamp_) {
                const auto previous = std::exchange(canonical_observer_stamp_, std::nullopt);
                const auto changes = memory.canonical_changes(previous);
                // Both sources are sorted. Keep pins through the corresponding
                // UNMAP even when only part of a range has lost permission.
                revoked_.clear();
                const auto validate = [&](auto& mapping) {
                    memory.validate_unobserved_canonical_pages({ &mapping, 1 });
                    if (!mapping.permitted)
                        revoked_.push_back(mapping.base);
                };
                if (changes) {
                    for (const auto base : *changes) {
                        auto page = canonical_pages_.find(base);
                        if (page != canonical_pages_.end())
                            validate(page->second);
                    }
                } else {
                    for (auto& [base, mapping] : canonical_pages_)
                        validate(mapping);
                }
                for (std::size_t i = 0; i < revoked_.size();) {
                    if (const auto reason = checkpoint(); reason != StopReason::None)
                        return reason;
                    // Extend across adjacent retired mirrors, including
                    // bridges between two runs of revoked canonical pages.
                    const auto retired = [&](std::uint32_t address) {
                        const auto page = pages_.find_uncached(address);
                        return page != pages_.end() && !page->second.dirty &&
                               !memory.is_page_current(address, page->second) &&
                               !memory.refresh_page(address);
                    };
                    auto first = revoked_[i];
                    auto limit = first + ILEMU_A32_PAGE_SIZE;
                    while (limit - first < ILEMU_A32_MAX_RANGE &&
                           first >= ILEMU_A32_PAGE_SIZE && retired(first - ILEMU_A32_PAGE_SIZE))
                        first -= ILEMU_A32_PAGE_SIZE;
                    auto end = i + 1;
                    while (limit - first < ILEMU_A32_MAX_RANGE &&
                           limit <= UINT32_MAX - ILEMU_A32_PAGE_SIZE) {
                        if (end < revoked_.size() && revoked_[end] == limit)
                            ++end;
                        else if (!retired(limit))
                            break;
                        limit += ILEMU_A32_PAGE_SIZE;
                    }
                    runner.unmap(first, limit - first);
                    remember_clear(first, limit - first);
                    if (limit - first != (end - i) * native_page_size) {
                        for (auto address = first; address < limit; address += ILEMU_A32_PAGE_SIZE) {
                            auto mirror = pages_.find_uncached(address);
                            if (mirror != pages_.end()) {
                                erase_shared_page(mirror);
                                pages_.erase(mirror);
                            }
                        }
                    }
                    for (auto j = i; j < end; ++j) {
                        const auto base = revoked_[j];
                        canonical_pages_.erase(base);
                        recent_canonical(base) = base;
                    }
                    released_since_trim_ += end - i;
                    for (; i < end; ++i) {
                        if (const auto reason = checkpoint(); reason != StopReason::None)
                            return reason;
                        rebuild_canonical_mirror(memory, revoked_[i]);
                    }
                }
                canonical_observer_stamp_ = stamp;
            }
        }
        if (released_since_trim_ >= 32) {
            memory.reclaim_canonical_storage();
            released_since_trim_ = 0;
        }
        const auto descriptor_generation = memory.descriptor_write_generation();
        const auto tracked_generation = shared_pages_.empty()
            ? std::nullopt : memory.tracked_write_generation();
        if (!descriptor_generation || descriptor_generation != descriptor_generation_ ||
            needs_full_refresh()) {
            if (const auto reason = refresh_range(memory, pages_.begin(),
                    std::uint64_t { 1 } << 32U, checkpoint); reason != StopReason::None)
                return reason;
        } else {
            for (auto changed = changed_pages(); !changed.empty();) {
                const auto base = changed.front();
                changed = changed.subspan(1);
                const auto first = pages_.find_uncached(base);
                if (first == pages_.end())
                    continue;
                auto end = std::uint64_t { base } + ILEMU_A32_PAGE_SIZE;
                while (!changed.empty() && changed.front() == end) {
                    end += ILEMU_A32_PAGE_SIZE;
                    changed = changed.subspan(1);
                }
                if (const auto reason = refresh_range(memory, first, end, checkpoint);
                    reason != StopReason::None)
                    return reason;
            }
            // The aggregate covers physical writes only. Always process
            // local mapping, permission and content changes first.
            if (untracked_shared_pages_ || !tracked_generation ||
                tracked_generation != tracked_generation_) {
                if (const auto reason = refresh_shared_pages(memory, checkpoint);
                    reason != StopReason::None)
                    return reason;
            }
        }
        // Commit only pre-scan samples, and only after a complete pass.
        // A concurrent publication must force another validation.
        descriptor_generation_ = descriptor_generation;
        tracked_generation_ = tracked_generation;
        validate_mirrors();
        // Promotion is optional. Bound its work independently of how many
        // dirty pages were published during the preceding execution window.
        for (unsigned attempts = 0; attempts < 2 && hot_page_count_ &&
             canonical_pages_.size() < canonical_page_limit; ++attempts) {
            if (const auto reason = checkpoint(); reason != StopReason::None)
                return reason;
            promote_canonical_page(memory, hot_pages_[--hot_page_count_]);
        }
        return StopReason::None;
    }

    void probe_image(std::optional<std::uint32_t> address, bool retry_initial_collision = false)
    {
        if (!address)
            return;
        const auto base = page_base(*address);
        if (probed_image_ == base)
            return;
        if (!pages_.contains(base) && !has_canonical_page(base) && !requires_assist(base)) {
            bool mapping_probe = true;
            try {
                const bool mapped = map(base, ILEMU_A32_READ | ILEMU_A32_EXEC);
                mapping_probe = false;
                if (mapped)
                    runner.unmap(base);
            } catch (const RunnerResponseError& error) {
                auto message = std::string("native-a32 main image preflight: ") + error.what();
                if (mapping_probe && retry_initial_collision && error.code().value() == EEXIST)
                    throw InitialImageCollision(std::move(message));
                throw std::runtime_error(std::move(message));
            } catch (const std::exception& error) {
                throw std::runtime_error(
                    std::string("native-a32 main image preflight: ") + error.what());
            }
        }
        probed_image_ = base;
    }

    [[nodiscard]] std::uint64_t blocked_low_pages_mask() const noexcept
    {
        return blocked_low_pages_mask_;
    }

    bool requires_assist(std::uint32_t address) const
    {
        return (blocked_low_pages_mask_ & low_page_bit(address)) != 0;
    }

    void refresh_read_shadows(NativeMemoryLease& memory)
    {
        for (auto page = read_shadows_.begin(); page != read_shadows_.end();) {
            if (memory.is_page_current(page->first, page->second)) {
                ++page;
                continue;
            }
            // Never issue another RUN if we cannot retire stale data.
            runner.revoke_read_shadow(page->first);
            page = read_shadows_.erase(page);
        }
    }

    bool prepare_read_shadow(NativeMemoryLease& memory,
        const IlemuA32RunResult& fault, const CpuThreadState& thread)
    {
        if (!read_shadow_enabled_ || fault.signal_number != SIGSEGV ||
            fault.fault_access != ILEMU_A32_ACCESS_READ ||
            fault.exception_pc != thread.registers[15] ||
            !requires_assist(fault.fault_address))
            return false;
        const auto base = page_base(fault.fault_address);
        if (read_shadows_.contains(base))
            return false;

        const auto pc = thread.registers[15];
        const bool thumb = (thread.cpsr & 0x20U) != 0;
        const auto code = pages_.find(page_base(pc));
        if (pc < low_address_limit || (pc & (thumb ? 1U : 3U)) != 0 ||
            code == pages_.end() || code->second.dirty ||
            (code->second.permissions & (ILEMU_A32_READ | ILEMU_A32_EXEC)) !=
                (ILEMU_A32_READ | ILEMU_A32_EXEC))
            return false;
        std::uint32_t opcode = 0;
        const auto offset = pc - page_base(pc);
        for (unsigned i = 0; i < (thumb ? 2U : 4U); ++i)
            opcode |= std::to_integer<std::uint32_t>(code->second.bytes[offset + i]) << (8U * i);
        ReadShadowLoad load;
        if (!shadow_decode(opcode, thread.registers.data(), thread.cpsr, fault.fault_address, &load))
            return false;

        auto canonical = memory.snapshot_page(fault.fault_address, NativeAccess::Read);
        if (!canonical.page || canonical.fault || canonical.incompatibility ||
            (canonical.page->permissions & ILEMU_A32_READ) == 0 ||
            !canonical.page->private_read_safe)
            return false;
        // Allocate before installing. No successfully authorized helper slot
        // can outlive the parent's validation record.
        const auto pending = read_shadows_.emplace(base, std::move(*canonical.page)).first;
        if (!runner.install_read_shadow(base, pending->second.bytes)) {
            read_shadows_.erase(pending);
            read_shadow_enabled_ = false;
            return false;
        }
        return true;
    }

    bool permits(std::uint32_t address, NativeAccess access)
    {
        const auto page = pages_.find(page_base(address));
        if (page != pages_.end())
            return (page->second.permissions & unsigned(access)) != 0;
        return access != NativeAccess::Execute && has_canonical_page(page_base(address));
    }

    std::optional<std::uint32_t> arm_instruction_at(std::uint32_t pc)
    {
        if ((pc & 3U) != 0)
            return {};
        const auto base = page_base(pc);
        const auto page = pages_.find(base);
        if (page == pages_.end() || (page->second.permissions & ILEMU_A32_EXEC) == 0)
            return {};
        if (page->second.dirty)
            return arm_word(runner.pull(base), pc - base);
        return arm_word(page->second.bytes, pc - base);
    }

    std::optional<MemoryFault> load(NativeMemoryLease& memory,
        std::uint32_t address, NativeAccess access, FaultRepair* repair = nullptr)
    {
        const auto base = page_base(address);
        // Publish any stores before reloading this page for a new access.
        const auto existing = pages_.find(base);
        if (existing != pages_.end() && existing->second.dirty) {
            if (existing->second.alias) {
                publish_writes(memory);
            } else {
                std::erase(dirty_pages_, base);
                if (auto error = publish_page(memory, base))
                    std::rethrow_exception(error);
            }
        }
        auto result = memory.snapshot_page(address, access);
        if (result.incompatibility)
            throw std::runtime_error(
                std::string("native-a32 memory: ") + result.incompatibility);
        if (result.fault)
            return result.fault;
        if (has_canonical_page(base))
            throw std::logic_error("native-a32 canonical mapping changed during a lease");
        if (!result.page)
            throw std::runtime_error("native-a32 cannot mirror this guest page");
        if ((result.page->permissions & unsigned(access)) == 0)
            throw std::runtime_error("native-a32 memory source returned a page without the requested access");

        if (existing != pages_.end()) {
            replace(memory, existing, std::move(*result.page));
            acknowledge_page(base);
            return {};
        }
        auto alias = ensure_data_alias(memory, base, *result.page);
        // Acknowledging a hardware write must not have to allocate. Reserve
        // enough journal slots before presenting another page to the helper.
        if (dirty_pages_.capacity() == pages_.size())
            dirty_pages_.reserve(std::max(std::size_t { 16 }, pages_.size() * 2));
        if (alias && alias_writers_.capacity() < pages_.size() + 1)
            alias_writers_.reserve(std::max(std::size_t { 16 }, (pages_.size() + 1) * 2));
        // Fresh anonymous runner pages already contain zeros.
        static constexpr NativePageBytes zero_page {};
        // An actual store has already faulted. For a new RW mirror the
        // snapshot and alias check authorize the same permission we would
        // otherwise request immediately after MAP. Journal it either way.
        const bool grant_write = access == NativeAccess::Write &&
            result.page->permissions == (ILEMU_A32_READ | ILEMU_A32_WRITE);
        // Hints carry no backing or permissions. Take a fresh offer under
        // this lease before mapping the page that actually faulted.
        if (grant_write && result.page->private_write_safe && !alias &&
            !result.page->shared_storage && base >= low_address_limit &&
            runner.supports_canonical_pages() && canonical_pages_.size() < canonical_page_limit) {
            const bool direct = prefer_direct_mapping(base);
            if (try_anonymous_range(memory, base, repair) ||
                (direct && promote_canonical_page(memory, base, true)))
                return {};
        }
        const auto access_mode = mirror_access(*result.page, alias);
        const auto permissions = grant_write ? access_mode.granted : access_mode.armed;
        if (access == NativeAccess::Read && base >= low_address_limit &&
            !result.page->shared_storage && !alias &&
            try_read_ahead(memory, base, *result.page, permissions, repair))
            return {};
        const bool needs_data = result.page->bytes != zero_page;
        if (repair && runner.supports_run_repair() && base >= low_address_limit &&
            !result.page->shared_storage && access != NativeAccess::Write &&
            (permissions & ILEMU_A32_WRITE) == 0) {
            repair->command = { needs_data ? ILEMU_A32_REPAIR_MAP_DATA : ILEMU_A32_REPAIR_MAP_ZERO,
                base, permissions };
            repair->mapping = std::move(*result.page);
            return {};
        }
        if (alias) {
            runner.map_data_alias(base, alias->fd);
            if (grant_write)
                runner.protect(base, permissions);
        } else if (needs_data && base >= low_address_limit) {
            runner.map_and_push(base, permissions, result.page->bytes);
        } else {
            // A low mapping can be refused while its address space continues
            // with software assistance, so only send data after it succeeds.
            if (!map(base, permissions))
                return {};
            if (needs_data)
                runner.push(base, result.page->bytes);
        }
        const auto page = pages_.emplace(base,
            MirrorPage { std::move(*result.page), std::move(alias) }).first;
        update_shared_page(page);
        if (grant_write)
            record_dirty(base, page->second);
        acknowledge_page(base);
        return {};
    }

    bool permit_write(std::uint32_t address, WriteGuard guard, FaultRepair* repair = nullptr)
    {
        const auto base = page_base(address);
        const auto page = pages_.find(base);
        if (page == pages_.end() || (page->second.permissions & ILEMU_A32_WRITE) == 0 ||
            page->second.dirty)
            return false;
        if (guard == WriteGuard::PrivateSwap &&
            (!page->second.private_write_safe || page->second.shared_storage || page->second.alias ||
                page->second.permissions != (ILEMU_A32_READ | ILEMU_A32_WRITE)))
            return false;
        // The first hardware store traps on the read-only mirror. Leave the
        // page writable across internal retries and rearm at the next boundary.
        const auto permissions = mirror_access(page->second).granted;
        if (repair && runner.supports_run_repair() && base >= low_address_limit &&
            permissions != page->second.permissions) {
            repair->command = { ILEMU_A32_REPAIR_PROTECT, base, permissions };
            return true;
        }
        runner.protect(base, permissions);
        record_dirty(base, page->second);
        return true;
    }

    RunnerClient::RunOutcome run(const CpuThreadState& thread, std::uint32_t timeout_ms,
        FaultRepair& repair, SvcBatch* svc_batch = nullptr,
        RegisterCallBatch* calls = nullptr)
    {
        if (!repair.command.operation)
            return runner.run(thread, timeout_ms, inline_request(), nullptr, svc_batch, calls);
        const auto base = repair.command.base;
        if (repair.command.operation == ILEMU_A32_REPAIR_MAP_RANGE) {
            const auto count = repair.command.count;
            const auto complete = [&] {
                for (unsigned i = 0; i < count; ++i) {
                    last_read_ = base + i * ILEMU_A32_PAGE_SIZE;
                    acknowledge_page(last_read_);
                }
                repair.command = {};
            };
            // Establish all records before RUN. On a confirmed rejection
            // retain only the demand snapshot for a single-page retry.
            for (unsigned i = 0; i < count; ++i)
                pages_.emplace(base + i * ILEMU_A32_PAGE_SIZE, MirrorPage { std::move(read_ahead_[i]) });
            try {
                auto outcome = runner.run(thread, timeout_ms, inline_request(), &repair.command);
                complete();
                return outcome;
            } catch (const RunnerResponseError&) {
                if (repair.command.applied) {
                    complete();
                    throw;
                }
                repair.mapping = std::move(static_cast<NativePage&>(pages_.at(base)));
                for (unsigned i = 0; i < count; ++i)
                    pages_.erase(base + i * ILEMU_A32_PAGE_SIZE);
                repair.command = { ILEMU_A32_REPAIR_MAP_DATA, base, ILEMU_A32_READ };
            } catch (...) {
                runner.retire();
                throw;
            }
        }
        if (repair.range) {
            const auto count = repair.command.count;
            install_range(std::span(repair.range->pages).first(count));
            try {
                auto outcome = runner.run(thread, timeout_ms, inline_request(), &repair.command);
                acknowledge_range(base, count);
                repair.range.reset();
                repair.command = {};
                return outcome;
            } catch (const RunnerResponseError&) {
                if (repair.command.applied) {
                    acknowledge_range(base, count);
                    repair.range.reset();
                    repair.command = {};
                    throw;
                }
                // The outer error confirms no guest entry and a closed FD.
                // Retry with the same demand-only mirror as standalone MAP.
                reject_range(*repair.range->memory, base, count);
                repair.range.reset();
                repair.command = {};
                return runner.run(thread, timeout_ms, inline_request());
            } catch (...) {
                // An ambiguous exchange may still hold the descriptor or
                // have installed the mapping. Retire before dropping pins.
                runner.retire();
                throw;
            }
        }
        const bool mapping = repair.mapping.has_value();
        if (mapping) {
            // Establish the parent record before a guarded RUN can report a
            // store to the new page. The lease keeps the snapshot current.
            const auto page = pages_.emplace(base, MirrorPage { std::move(*repair.mapping) }).first;
            if (repair.command.operation == ILEMU_A32_REPAIR_MAP_DATA)
                repair.command.data = page->second.bytes;
        } else {
            // Inline selection must include the newly writable page. Its
            // journal entry is undone on a matched, unapplied repair error.
            record_dirty(base, pages_.at(base));
        }
        try {
            auto outcome = runner.run(thread, timeout_ms, inline_request(), &repair.command);
            if (mapping)
                acknowledge_page(base);
            repair.command = {};
            repair.mapping.reset();
            return outcome;
        } catch (const RunnerResponseError&) {
            if (!repair.command.applied) {
                if (mapping) {
                    pages_.erase(base);
                } else {
                    dirty_pages_.pop_back();
                    pages_.at(base).dirty = false;
                }
            }
            throw;
        }
    }

    void observe_guarded_exclusive(NativeMemoryLease& memory,
        std::uint32_t address, std::uint32_t pc, std::uint64_t incarnation)
    {
        if (!incarnation || !GuardedExclusiveWindow::valid_fault_site(address, pc))
            return;
        const auto data = pages_.find(page_base(address));
        if (data == pages_.end() || data->second.dirty ||
            !data->second.private_write_safe ||
            data->second.storage == 0 || data->second.shared_storage ||
            mirror_access(data->second).armed != (ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD) ||
            !memory.is_page_current(data->first, data->second))
            return;

        const auto code = inspect_exclusive_code(memory,
            pc - GuardedExclusiveWindow::Signature::bytes_before_store);
        if (code) {
            if (auto window = GuardedExclusiveWindow::from_guard_fault(*code, pc))
                exclusive_hint_ = ExclusiveHint { *window, address, data->second.storage, incarnation };
        }
    }

    std::optional<InstructionRegion> take_guarded_exclusive_window(NativeMemoryLease& memory,
        const CpuThreadState& thread, std::uint64_t incarnation)
    {
        if (!exclusive_hint_ || exclusive_hint_->incarnation != incarnation)
            return page_tail_exclusive_window(memory, thread);
        auto& pending = *exclusive_hint_;
        if (!pending.window.accepts_entry(thread)) {
            if (--pending.remaining_entries == 0)
                exclusive_hint_.reset();
            return page_tail_exclusive_window(memory, thread);
        }
        const auto hint = *std::exchange(exclusive_hint_, std::nullopt);
        // The interrupted store's writeback can legitimately advance the
        // stamp. Obtain the new canonical certificate for the same backing.
        const auto data = memory.refresh_page(page_base(hint.data));
        if (!data || !data->private_write_safe || data->storage != hint.data_storage ||
            data->shared_storage || data->permissions != (ILEMU_A32_READ | ILEMU_A32_WRITE))
            return {};
        const auto code = inspect_exclusive_code(memory, hint.window.signature_start);
        return code ? hint.window.validated_region(thread, *code, hint.data, data->bytes)
                    : std::nullopt;
    }

    [[nodiscard]] std::optional<RunnerClient::InlineRequest> inline_request()
    {
        const auto limit = std::max(runner.inline_batch_limit(), std::size_t { 1 });
        if (dirty_pages_.size() > limit)
            return std::nullopt;

        RunnerClient::InlineRequest request;
        for (const auto base : dirty_pages_) {
            if (mirror_access(pages_.at(base)).guarded())
                request.previous_pages[request.previous_count++] = base;
        }
        request.all_eligible = request.previous_count == dirty_pages_.size();
        return request;
    }

    void accept_promoted_pages(std::span<const std::uint32_t> pages)
    {
        for (const auto base : pages) {
            const auto page = pages_.find(base);
            if (page == pages_.end() || page->second.dirty ||
                !mirror_access(page->second).guarded())
                throw std::runtime_error("native-a32 runner reported an unauthorized dirty page");
            record_dirty(base, page->second);
        }
    }

    void publish_inline_pages(NativeMemoryLease& memory,
        std::span<const RunnerClient::InlinePage> updates)
    {
        // Check all addresses before publishing any bytes, including before
        // reporting a protection error from a valid record.
        for (std::size_t i = 0; i < updates.size(); ++i) {
            const auto base = updates[i].address;
            const auto page = pages_.find(base);
            const auto earlier = updates.first(i);
            if (page == pages_.end() || !page->second.dirty ||
                !mirror_access(page->second).guarded() ||
                std::ranges::find(earlier, base, &RunnerClient::InlinePage::address) != earlier.end())
                throw std::runtime_error("native-a32 runner returned an unauthorized inline dirty page");
        }

        std::uint32_t first_error = 0;
        for (const auto& update : updates) {
            commit_page(memory, update.address, update.bytes);
            if (!first_error)
                first_error = update.rearm_status;
        }
        std::erase_if(dirty_pages_, [this](auto base) { return !pages_.at(base).dirty; });
        if (first_error != 0)
            throw RunnerResponseError(static_cast<int>(first_error),
                std::generic_category(), "native-a32 runner rearm inline dirty page");
    }

    void publish_writes(NativeMemoryLease& memory)
    {
        if (dirty_pages_.empty())
            return;
        std::exception_ptr first_error;
        if (has_mapped_data_alias_) {
            for (const auto base : dirty_pages_) {
                auto& page = pages_.at(base);
                if (page.dirty && page.alias) {
                    if (auto error = publish_data_alias(memory, page); error && !first_error)
                        first_error = std::move(error);
                }
            }
            std::erase_if(dirty_pages_, [this](auto base) { return !pages_.at(base).dirty; });
        }
        if (dirty_pages_.size() == 1) {
            if (auto error = publish_page(memory, dirty_pages_.front()); error && !first_error)
                first_error = std::move(error);
            dirty_pages_.clear();
        }

        std::sort(dirty_pages_.begin(), dirty_pages_.end());
        const RunnerClient::PageCommit commit =
            [this, &memory](std::uint32_t base, const NativePageBytes& bytes) {
                commit_page(memory, base, bytes);
            };
        std::array<RunnerClient::PageRearm, RunnerClient::writeback_batch_size> requests;
        for (std::span remaining { dirty_pages_ }; !remaining.empty();) {
            const auto chunk = remaining.first(std::min(remaining.size(), requests.size()));
            for (std::size_t i = 0; i < chunk.size(); ++i) {
                const auto base = chunk[i];
                requests[i] = { base, mirror_access(pages_.at(base)).armed };
            }
            if (auto error = runner.pull_and_protect_pages(
                    std::span(requests).first(chunk.size()), commit); error && !first_error)
                first_error = std::move(error);
            remaining = remaining.subspan(chunk.size());
        }
        dirty_pages_.clear();
        if (first_error)
            std::rethrow_exception(first_error);
    }

    const std::filesystem::path path;
    RunnerClient runner;
    // Only the lease owner may dispatch user threads. Reuse the result
    // buffer at the VM's high-water mark, without reserving it on the stack.
    std::vector<IlemuA32RunResult> thread_results;

private:
    static constexpr auto canonical_page_limit = native_canonical_arena_count * ILEMU_A32_CANONICAL_SLOTS;
    // Short-lived pages often get written twice during initialization.
    // Reserve the bounded direct mappings for repeatedly published pages.
    static constexpr std::uint8_t required_writebacks = 4;

    struct SharedPage {
        std::pair<std::uint64_t, std::uint32_t> key;
        MirrorPageMap::iterator page;
        const std::atomic<std::uint64_t>* write_token;
        std::uint64_t write_generation;
    };

    struct ExclusiveHint {
        GuardedExclusiveWindow window;
        std::uint32_t data;
        std::uint64_t data_storage;
        std::uint64_t incarnation;
        unsigned remaining_entries = 8;
    };

    static std::uint32_t arm_word(const NativePageBytes& bytes, std::uint32_t offset)
    {
        std::uint32_t word = 0;
        for (unsigned i = 0; i < 4; ++i)
            word |= std::to_integer<std::uint32_t>(bytes[offset + i]) << (8U * i);
        return word;
    }

    // A fetch fault on the next code page can lose a native reservation
    // before the store even reaches its data guard. When resuming at a
    // page-tail LDREX (possibly through a short taken branch), run the
    // original instructions under the lease. Never synthesize STREX success
    // or fault in the following page speculatively.
    std::optional<InstructionRegion> page_tail_exclusive_window(
        NativeMemoryLease& memory, const CpuThreadState& thread)
    {
        constexpr auto span = GuardedExclusiveWindow::Signature::bytes_before_store;
        const auto pc = thread.registers[15];
        const auto base = page_base(pc);
        if (pc - base < native_page_size - span || (pc & 3U) || (thread.cpsr & 0x220U))
            return {};
        const auto code = pages_.find(base);
        if (code == pages_.end() || code->second.dirty || code->second.shared_storage ||
            code->second.permissions != (ILEMU_A32_READ | ILEMU_A32_EXEC) ||
            !memory.is_page_current(base, code->second))
            return {};
        auto inst = arm::decode_a32(arm_word(code->second.bytes, pc - base));
        if (inst.kind == arm::InstructionKind::Branch && !inst.link && !inst.exchange &&
            arm::condition_passed(inst.condition, thread.cpsr)) {
            const auto target = pc + 8U + inst.immediate;
            if (target <= pc || page_base(target) != base || (target & 3U))
                return {};
            inst = arm::decode_a32(arm_word(code->second.bytes, target - base));
        }
        if (inst.kind != arm::InstructionKind::ExclusiveTransfer || !inst.load ||
            !arm::condition_passed(inst.condition, thread.cpsr))
            return {};
        return InstructionRegion { pc, std::uint64_t { pc } + span + 4U };
    }

    // Only inspect readable, executable, non-writable code mirrors whose
    // canonical identities are still current under the address space lease.
    std::optional<GuardedExclusiveWindow::Signature> inspect_exclusive_code(NativeMemoryLease& memory,
        std::uint32_t first)
    {
        GuardedExclusiveWindow::Signature code {};
        const NativePage* page = nullptr;
        std::uint32_t base = 0;
        std::size_t code_page = 0;
        for (std::size_t index = 0; index < code.words.size(); ++index) {
            const auto pc = first + static_cast<std::uint32_t>(index * 4);
            const auto pc_base = page_base(pc);
            if (!page || pc_base != base) {
                const auto current = pages_.find(pc_base);
                if (current == pages_.end() || current->second.dirty ||
                    current->second.permissions != (ILEMU_A32_READ | ILEMU_A32_EXEC) ||
                    current->second.shared_storage || !current->second.storage ||
                    !memory.is_page_current(pc_base, current->second))
                    return {};
                page = &current->second;
                base = pc_base;
                code.code_storage[code_page++] = page->storage;
            }
            code.words[index] = arm_word(page->bytes, pc - base);
        }
        return code;
    }

    void record_dirty(std::uint32_t base, MirrorPage& page)
    {
        dirty_pages_.push_back(base);
        page.dirty = true;
        if (page.alias)
            ++page.alias->writers;
    }

    StopReason refresh_shared_pages(NativeMemoryLease& memory, const auto& checkpoint)
    {
        for (std::size_t index = 0; index < shared_pages_.size();) {
            const auto& shared = shared_pages_[index];
            const bool current = shared.write_token &&
                shared.write_token->load(std::memory_order_acquire) == shared.write_generation;
            // Batch only the cheap generation comparisons. Check before
            // every refresh that can issue a runner request. Guest entry
            // has its own mandatory checkpoint after this scan.
            if (current && index % 32U == 0) {
                if (const auto reason = checkpoint(); reason != StopReason::None)
                    return reason;
            }
            if (current) {
                ++index;
                continue;
            }
            const auto key = shared.key;
            // The shared index is ordered by storage, not virtual address.
            if (const auto reason = refresh_range(memory, shared.page,
                    std::uint64_t { key.second } + ILEMU_A32_PAGE_SIZE, checkpoint);
                reason != StopReason::None)
                return reason;
            if (index < shared_pages_.size() && shared_pages_[index].key == key)
                ++index;
        }
        return StopReason::None;
    }

    StopReason refresh_range(NativeMemoryLease& memory, MirrorPageMap::iterator page,
        std::uint64_t end, const auto& checkpoint)
    {
        auto revoked = page;
        std::uint32_t bytes = 0;
        const auto unmap = [&] {
            if (!bytes)
                return;
            // Retain every mirror and alias until the runner acknowledges
            // the whole range. A stopped pass can retry an unissued batch.
            runner.unmap(revoked->first, bytes);
            remember_clear(revoked->first, bytes);
            do {
                erase_shared_page(revoked);
                pages_.erase(revoked++);
                bytes -= ILEMU_A32_PAGE_SIZE;
            } while (bytes);
        };
        while (page != pages_.end() && page->first < end) {
            if (const auto reason = checkpoint(); reason != StopReason::None)
                return reason;
            const auto current = page++;
            const auto base = current->first;
            if (memory.is_page_current(base, current->second)) {
                unmap();
                continue;
            }
            if (auto updated = memory.refresh_page(base)) {
                unmap();
                replace(memory, current, std::move(*updated));
                continue;
            }
            if (bytes && (bytes == ILEMU_A32_MAX_RANGE || base != revoked->first + bytes))
                unmap();
            if (!bytes)
                revoked = current;
            bytes += ILEMU_A32_PAGE_SIZE;
        }
        unmap();
        return StopReason::None;
    }

    std::exception_ptr publish_page(NativeMemoryLease& memory, std::uint32_t base)
    {
        auto& page = pages_.at(base);
        auto update = runner.pull_and_protect(base, mirror_access(page).armed);
        commit_page(memory, base, page, update.bytes);
        return update.protection_error;
    }

    void commit_page(NativeMemoryLease& memory, std::uint32_t base, const NativePageBytes& bytes)
    {
        commit_page(memory, base, pages_.at(base), bytes);
    }

    void commit_page(NativeMemoryLease& memory, std::uint32_t base, MirrorPage& page,
        const NativePageBytes& bytes)
    {
        if (!memory.commit_dirty_page(base, page.bytes, bytes))
            throw std::runtime_error("native-a32 could not publish guest memory writes");
        page.bytes = bytes;
        page.dirty = false;
        // Materialization and COW can change eligibility for hardware SWP
        // retries. Keep those pages pending until their snapshots are checked.
        if (page.private_write_safe)
            acknowledge_page(base);
        if (runner.supports_canonical_pages() && page.private_write_safe &&
            !page.alias && base >= low_address_limit &&
            page.writebacks < required_writebacks && hot_page_count_ < hot_pages_.size() &&
            ++page.writebacks == required_writebacks)
            hot_pages_[hot_page_count_++] = base;
    }

    void rebuild_canonical_mirror(NativeMemoryLease& memory, std::uint32_t base)
    {
        auto updated = memory.refresh_page(base);
        if (!updated)
            return;
        if (dirty_pages_.capacity() <= pages_.size())
            dirty_pages_.reserve(std::max(std::size_t { 16 }, pages_.size() * 2));
        auto alias = ensure_data_alias(memory, base, *updated);
        if (alias) {
            runner.map_data_alias(base, alias->fd);
            if (alias_writers_.capacity() <= pages_.size())
                alias_writers_.reserve(std::max(std::size_t { 16 }, pages_.size() * 2));
        } else {
            runner.map_and_push(base, mirror_access(*updated, alias).armed, updated->bytes);
        }
        auto page = pages_.emplace(base, MirrorPage { std::move(*updated), std::move(alias) }).first;
        update_shared_page(page);
        acknowledge_page(base);
    }

    std::uint32_t& recent_canonical(std::uint32_t base)
    {
        return recent_canonical_[(base / ILEMU_A32_PAGE_SIZE) % recent_canonical_.size()];
    }

    bool prefer_direct_mapping(std::uint32_t base)
    {
        // Keep half the slots for repeated writebacks and recycled mappings.
        // Outside known allocation boundaries, admit only the faulting page.
        consecutive_private_stores_ = last_private_store_ + native_page_size == base
            ? consecutive_private_stores_ + 1 : 1;
        last_private_store_ = base;
        return recent_canonical(base) == base ||
            (consecutive_private_stores_ >= 8 &&
                canonical_pages_.size() + hot_page_count_ < canonical_page_limit / 2);
    }

    bool try_read_ahead(NativeMemoryLease& memory, std::uint32_t base,
        const NativePage& demand, unsigned armed, FaultRepair* repair)
    {
        constexpr std::size_t max_pages = ILEMU_A32_MAX_READ_AHEAD;
        static_assert(max_pages * native_page_size <= ILEMU_A32_MAX_RANGE);
        const bool sequential = last_read_ + native_page_size == base;
        last_read_ = base;
        read_ahead_.clear();
        for (std::size_t i = 1; i < max_pages; ++i) {
            const auto address = std::uint64_t { base } + i * native_page_size;
            if (address + native_page_size > UINT32_MAX)
                break;
            const auto next = static_cast<std::uint32_t>(address);
            if (pages_.contains(next) || has_canonical_page(next))
                break;
            auto page = memory.read_ahead_page(base, next, demand.permissions, sequential);
            if (!page || page->shared_storage || page->permissions != demand.permissions ||
                mirror_access(*page, {}).armed != armed)
                break;
            if (read_ahead_.empty()) {
                read_ahead_.reserve(max_pages);
                read_ahead_.push_back(demand);
            }
            read_ahead_.push_back(std::move(*page));
        }
        if (read_ahead_.empty())
            return false;
        dirty_pages_.reserve(std::max(dirty_pages_.capacity(), pages_.size() + read_ahead_.size()));
        read_bytes_.clear();
        read_bytes_.reserve(max_pages * native_page_size);
        for (const auto& page : read_ahead_)
            read_bytes_.insert(read_bytes_.end(), page.bytes.begin(), page.bytes.end());
        // One outstanding fault per lease. No mirror is installed until the
        // retry checkpoint passes. Cancellation just discards the command.
        if (repair && runner.supports_range_repair() && armed == ILEMU_A32_READ) {
            repair->command = { ILEMU_A32_REPAIR_MAP_RANGE, base, armed, read_bytes_ };
            repair->command.count = static_cast<std::uint32_t>(read_ahead_.size());
            return true;
        }
        if (!runner.try_map_and_push(base, armed, read_bytes_))
            return false;
        for (auto& page : read_ahead_) {
            pages_.emplace(base, MirrorPage { std::move(page) });
            acknowledge_page(base);
            last_read_ = base;
            base += ILEMU_A32_PAGE_SIZE;
        }
        return true;
    }

    bool try_anonymous_range(NativeMemoryLease& memory, std::uint32_t base, FaultRepair* repair)
    {
        if (!runner.supports_canonical_ranges() ||
            canonical_pages_.size() + hot_page_count_ >= canonical_page_limit / 2)
            return false;
        const auto extent = std::ranges::find_if(allocations_, [base](const auto& allocation) {
            return allocation.base <= base && base < allocation.end;
        });
        if (extent == allocations_.end())
            return false;
        constexpr auto max_pages = ILEMU_A32_MAX_CANONICAL_RANGE;
        // Admit small allocations on the first store. For large sparse
        // regions require three consecutive stores within this allocation.
        const bool bounded = extent->end - extent->base <= max_pages * native_page_size;
        if (!bounded && (consecutive_private_stores_ < 3 ||
                         base - extent->base < 2 * native_page_size))
            return false;
        const auto limit = bounded ? max_pages : 8U;
        const auto count = std::min<std::size_t>({ limit, (extent->end - base) / native_page_size,
            canonical_page_limit / 2 - canonical_pages_.size() - hot_page_count_ });
        std::size_t available = 1;
        while (available < count) {
            const auto next = static_cast<std::uint32_t>(base + available * native_page_size);
            if (pages_.contains(next) || has_canonical_page(next))
                break;
            ++available;
        }
        if (available < 2)
            return false;
        std::array<NativeMemoryLease::CanonicalPage, ILEMU_A32_MAX_CANONICAL_RANGE> offer {};
        const auto length = memory.offer_anonymous_range(base, std::span(offer).first(available));
        if (!length)
            return false;
        if (length < 2 || length > available)
            throw std::logic_error("invalid native canonical range length");
        for (std::size_t i = 0; i < length; ++i) {
            const auto& page = offer[i];
            if (!page.pin || page.base != base + i * native_page_size ||
                page.descriptor != offer.front().descriptor ||
                page.offset != offer.front().offset + i * native_page_size ||
                !page.storage || !page.permitted)
                throw std::logic_error("invalid native canonical range offer");
        }
        if (repair && runner.supports_canonical_run()) {
            repair->command = { ILEMU_A32_RUN_AFTER_CANONICAL, base, 0, {}, false,
                offer.front().descriptor, offer.front().offset, static_cast<std::uint32_t>(length) };
            auto& pending = repair->range.emplace();
            pending.memory = &memory;
            std::ranges::move(std::span(offer).first(length), pending.pages.begin());
            return true;
        }
        install_range(std::span(offer).first(length));
        const auto& first = canonical_pages_.at(base);
        try {
            runner.map_canonical_page(base, first.descriptor, first.offset,
                RunnerClient::CanonicalTarget::Empty, static_cast<std::uint32_t>(length));
        } catch (const RunnerResponseError&) {
            reject_range(memory, base, length);
            return true;
        }
        acknowledge_range(base, length);
        return true;
    }

    void install_range(std::span<NativeMemoryLease::CanonicalPage> offer)
    {
        for (auto& page : offer)
            canonical_pages_.emplace(page.base, std::move(page));
    }

    void reject_range(NativeMemoryLease& memory, std::uint32_t base, std::size_t length)
    {
        for (std::size_t i = 0; i < length; ++i)
            canonical_pages_.erase(static_cast<std::uint32_t>(base + i * native_page_size));
        rebuild_canonical_mirror(memory, base);
    }

    void acknowledge_range(std::uint32_t base, std::size_t length)
    {
        // Stores within this writable run no longer fault. Continue at its end.
        last_private_store_ = static_cast<std::uint32_t>(base + (length - 1) * native_page_size);
        for (std::size_t i = 0; i < length; ++i)
            acknowledge_page(static_cast<std::uint32_t>(base + i * native_page_size));
    }

    bool promote_canonical_page(NativeMemoryLease& memory, std::uint32_t base,
        bool initial = false)
    {
        auto page = pages_.find_uncached(base);
        if (!initial &&
            (page == pages_.end() || page->second.dirty ||
             page->second.alias || !page->second.private_write_safe ||
             page->second.writebacks != required_writebacks))
            return false;
        auto mapping = memory.offer_unobserved_canonical_page(base);
        if (!mapping || !mapping->pin || !mapping->storage || mapping->base != base)
            return false;
        // Pin before sending. Ambiguous replies retire the runner before
        // session destruction releases any borrowed physical storage.
        auto& pending = canonical_pages_.emplace(base, std::move(*mapping)).first->second;
        if (!initial)
            pages_.erase(page);
        try {
            runner.map_canonical_page(base, pending.descriptor, pending.offset,
                initial ? RunnerClient::CanonicalTarget::Empty
                        : RunnerClient::CanonicalTarget::PrivateMirror);
        } catch (const RunnerResponseError&) {
            canonical_pages_.erase(base);
            rebuild_canonical_mirror(memory, base);
            return true;
        }
        // A permitted offer already validated this pin under the current
        // lease. Retain the previous stamp for the other pages so the next
        // refresh can still check changes since their last validation.
        if (!pending.permitted)
            canonical_observer_stamp_.reset();
        acknowledge_page(base);
        return true;
    }

    bool map(std::uint32_t base, unsigned permissions)
    {
        try {
            runner.map(base, permissions);
            return true;
        } catch (const RunnerResponseError& error) {
            const auto code = error.code().value();
            if (base >= low_address_limit ||
                (code != EPERM && code != EACCES && code != EADDRNOTAVAIL))
                throw;
            blocked_low_pages_mask_ |= low_page_bit(base);
            return false;
        }
    }

    struct MirrorAccess {
        unsigned armed;
        unsigned granted;

        bool guarded() const
        {
            return armed == (ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD) ||
                   armed == (ILEMU_A32_READ | ILEMU_A32_TRACKED_WRITE_GUARD);
        }
    };

    MirrorAccess mirror_access(const NativePage& page,
        const std::shared_ptr<DataAliasBacking>& alias) const
    {
        constexpr unsigned rw = ILEMU_A32_READ | ILEMU_A32_WRITE;
        if (!alias && page.permissions == rw) {
            if (runner.has_write_guards() && page.private_write_safe && !page.shared_storage) {
                const auto granted = runner.inline_batch_limit() != 0
                    ? rw | ILEMU_A32_PRIVATE_WRITE_GRANTED : rw;
                return { ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD, granted };
            }
            // Only a snapshot is writable here, never a live shared backing.
            // Publish through the normal three-way merge at the next boundary.
            if (runner.has_tracked_write_guards() && page.shared_storage && page.external_write_token)
                return { ILEMU_A32_READ | ILEMU_A32_TRACKED_WRITE_GUARD,
                         rw | ILEMU_A32_TRACKED_WRITE_GUARD };
        }
        return { page.permissions & ~unsigned(ILEMU_A32_WRITE), page.permissions };
    }

    MirrorAccess mirror_access(const MirrorPage& page) const
    {
        return mirror_access(page, page.alias);
    }

    static bool data_alias_eligible(std::uint32_t base, const NativePage& page)
    {
        return base >= ILEMU_A32_ALIAS_MIN_ADDRESS &&
            (page.permissions & (ILEMU_A32_READ | ILEMU_A32_EXEC)) == ILEMU_A32_READ;
    }

    std::shared_ptr<DataAliasBacking> ensure_data_alias(NativeMemoryLease& memory,
        std::uint32_t base, NativePage& snapshot)
    {
        const auto storage = snapshot.shared_storage;
        if (!storage)
            return {};
        const auto first = find_shared_page(storage, 0);
        auto last = first;
        const auto existing = pages_.find(base);
        bool writable = (snapshot.permissions & ILEMU_A32_WRITE) != 0;
        bool has_peer = false;
        bool eligible = runner.supports_data_alias() && data_alias_eligible(base, snapshot);
        std::shared_ptr<DataAliasBacking> alias;
        for (; last != shared_pages_.end() && last->key.first == storage; ++last) {
            if (last->page == existing)
                continue;
            has_peer = true;
            const auto& peer = last->page->second;
            writable |= (peer.permissions & ILEMU_A32_WRITE) != 0;
            eligible &= data_alias_eligible(last->key.second, peer);
            if (peer.alias)
                alias = peer.alias;
        }
        if (!has_peer)
            return {};
        if (!eligible) {
            if (writable || alias)
                throw std::runtime_error("native-a32 cannot mirror these writable guest aliases");
            return {};
        }
        if (alias)
            return alias;

        // Promotion happens after an actual helper stop. Publish completed
        // writes before changing the old mapping, including if MAP later fails.
        const bool dirty = std::any_of(first, last,
            [](const auto& entry) { return entry.page->second.dirty; });
        if (dirty)
            publish_writes(memory);
        auto current = memory.refresh_page(base);
        if (!current || current->shared_storage != storage)
            throw std::runtime_error("native-a32 alias changed during promotion");
        snapshot = std::move(*current);
        alias = std::make_shared<DataAliasBacking>(snapshot.bytes);
        for (auto entry = first; entry != last; ++entry) {
            if (entry->page == existing)
                continue;
            const auto peer_base = entry->key.second;
            runner.unmap(peer_base);
            runner.map_data_alias(peer_base, alias->fd);
            entry->page->second.alias = alias;
        }
        has_mapped_data_alias_ = true;
        return alias;
    }

    std::exception_ptr publish_data_alias(NativeMemoryLease& memory, MirrorPage& mirror)
    {
        auto& backing = *mirror.alias;
        alias_writers_.clear();
        for (auto entry = find_shared_page(mirror.shared_storage, 0);
            entry != shared_pages_.end() && entry->key.first == mirror.shared_storage; ++entry) {
            if (entry->page->second.dirty)
                alias_writers_.push_back(entry->key.second);
        }
        const auto base = alias_writers_.front();
        auto update = runner.pull_and_protect(base, mirror_access(pages_.at(base)).armed);
        if (!memory.commit_dirty_aliases(alias_writers_, backing.image, update.bytes))
            throw std::runtime_error("native-a32 could not publish guest alias writes");
        backing.image = update.bytes;
        backing.writers = 0;
        for (const auto writer : std::span(alias_writers_).subspan(1)) {
            try {
                runner.protect(writer, mirror_access(pages_.at(writer)).armed);
            } catch (...) {
                if (!update.protection_error)
                    update.protection_error = std::current_exception();
            }
        }
        for (const auto writer : alias_writers_)
            pages_.at(writer).dirty = false;
        return update.protection_error;
    }

    std::vector<SharedPage>::iterator find_shared_page(std::uint64_t storage, std::uint32_t base)
    {
        return std::ranges::lower_bound(shared_pages_, std::pair { storage, base }, {}, &SharedPage::key);
    }

    void erase_shared_page(MirrorPageMap::iterator page)
    {
        if (page->second.shared_storage == 0)
            return;
        if (!page->second.external_write_token)
            --untracked_shared_pages_;
        shared_pages_.erase(find_shared_page(page->second.shared_storage, page->first));
    }

    void update_shared_page(MirrorPageMap::iterator page)
    {
        const auto& snapshot = page->second;
        if (snapshot.shared_storage == 0)
            return;
        const auto key = std::pair { snapshot.shared_storage, page->first };
        const auto index = find_shared_page(key.first, key.second);
        const SharedPage shared { key, page, snapshot.external_write_token.get(),
            snapshot.external_write_generation };
        if (index != shared_pages_.end() && index->key == key) {
            if (!index->write_token)
                --untracked_shared_pages_;
            *index = shared;
        } else {
            shared_pages_.insert(index, shared);
        }
        if (!shared.write_token)
            ++untracked_shared_pages_;
    }

    void replace(NativeMemoryLease& memory, MirrorPageMap::iterator page, NativePage updated)
    {
        const auto base = page->first;
        auto& old = page->second;
        auto alias = old.alias;
        if (old.shared_storage != updated.shared_storage ||
            old.permissions != updated.permissions) {
            if (!alias || old.shared_storage != updated.shared_storage ||
                !data_alias_eligible(base, updated))
                alias = ensure_data_alias(memory, base, updated);
        }
        if (alias != old.alias) {
            runner.unmap(base);
            if (alias) {
                runner.map_data_alias(base, alias->fd);
                if (alias_writers_.capacity() < pages_.size())
                    alias_writers_.reserve(std::max(std::size_t {16}, pages_.size() * 2));
            } else {
                runner.map_and_push(base, mirror_access(updated, alias).armed, updated.bytes);
            }
        } else if (const auto armed = mirror_access(updated, alias).armed;
                   armed != mirror_access(old).armed) {
            runner.protect(base, armed);
        }
        // An attach via a guest fault can occur while a sibling is dirty.
        // Never replace that in-flight physical image with a canonical snapshot.
        if (alias) {
            if (!alias->writers && updated.bytes != alias->image) {
                runner.push(base, updated.bytes);
                alias->image = updated.bytes;
            }
        } else if (!old.alias && updated.bytes != old.bytes) {
            runner.push(base, updated.bytes);
        }
        if (old.shared_storage != updated.shared_storage)
            erase_shared_page(page);
        if (old.storage != updated.storage || old.permissions != updated.permissions)
            old.writebacks = 0;
        old.alias = std::move(alias);
        static_cast<NativePage&>(old) = std::move(updated);
        update_shared_page(page);
    }

    void sync_layout()
    {
        if (layout_generation_ != runner.layout_generation()) {
            clear_ranges_.clear();
            layout_generation_ = runner.layout_generation();
        }
    }

    void remember_clear(std::uint32_t base, std::uint32_t size)
    {
        sync_layout();
        auto end = base + size;
        auto it = clear_ranges_.lower_bound(base);
        if (it != clear_ranges_.begin() && std::prev(it)->second >= base)
            --it;
        while (it != clear_ranges_.end() && it->first <= end) {
            base = std::min(base, it->first);
            end = std::max(end, it->second);
            it = clear_ranges_.erase(it);
        }
        if (clear_ranges_.size() >= 256)
            clear_ranges_.clear();
        clear_ranges_.emplace(base, end);
    }

    std::map<std::uint32_t, std::uint32_t> clear_ranges_;
    std::uint64_t layout_generation_ = 0;
    std::uint32_t last_read_ = 0;
    std::vector<NativePage> read_ahead_;
    std::vector<std::byte> read_bytes_;
    bool read_shadow_enabled_ = runner.supports_read_shadow();
    std::map<std::uint32_t, NativePage> read_shadows_;
    MirrorPageMap pages_;
    std::vector<SharedPage> shared_pages_;
    std::size_t untracked_shared_pages_ = 0;
    std::optional<std::uint64_t> tracked_generation_;
    std::vector<std::uint32_t> dirty_pages_;
    std::vector<std::uint32_t> alias_writers_;
    // Disjoint from pages_: canonical pages never retain a 4 KiB snapshot.
    std::map<std::uint32_t, NativeMemoryLease::CanonicalPage> canonical_pages_;
    std::vector<std::uint32_t> revoked_;
    std::size_t released_since_trim_ = 0;
    std::optional<NativeMemoryLease::CanonicalObserverStamp> canonical_observer_stamp_;
    // Direct-mapped history. A collision only delays promotion until the
    // normal writeback threshold. Zero cannot name an eligible page.
    std::array<std::uint32_t, 128> recent_canonical_ {};
    struct Allocation { std::uint32_t base; std::uint64_t end; };
    std::array<Allocation, 64> allocations_ {};
    std::size_t next_allocation_ = 0;
    std::uint32_t last_private_store_ = 0;
    unsigned consecutive_private_stores_ = 0;
    std::array<std::uint32_t, canonical_page_limit> hot_pages_;
    std::size_t hot_page_count_ = 0;
    bool has_mapped_data_alias_ = false;
    std::uint64_t blocked_low_pages_mask_ { };
    std::array<NativeHostLoad, ILEMU_A32_MAX_HOST_LOADS> private_loads_ {};
    std::size_t private_load_count_ {};
    std::optional<std::uint32_t> probed_image_;
    std::optional<std::uint64_t> descriptor_generation_;
    std::optional<ExclusiveHint> exclusive_hint_;
};

} // namespace ilemu::execution::native_a32
