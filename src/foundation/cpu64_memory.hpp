/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/address_space64.hpp"
#include "foundation/jit_page_table.hpp"
#include "foundation/vm_purgable.hpp"

#include <array>
#include <bitset>
#include <optional>
#include <vector>

namespace ilemu {

// Both modes retain private and immutable pages under the mapping lease.
// Only serial guest execution may bypass callbacks for non-surface aliases.
class Cpu64Memory {
public:
    static constexpr unsigned address_bits = 33;
#if defined(__x86_64__) || defined(_M_X64)
    static constexpr bool absolute_offset_page_table =
        sizeof(std::uintptr_t) == sizeof(std::uint64_t);
#else
    static constexpr bool absolute_offset_page_table = false;
#endif
    explicit Cpu64Memory(AddressSpace64& memory);

    enum class Execution { Concurrent, Serial };
    class Slice {
    public:
        explicit Slice(Cpu64Memory& owner, Execution execution = Execution::Concurrent)
            : owner_(owner)
            , lock_(owner.memory_.lock_mappings())
        {
            owner_.serial_ = execution == Execution::Serial;
            owner_.begin_slice();
        }
        ~Slice()
        {
            owner_.clear();
        }

    private:
        Cpu64Memory& owner_;
        AddressSpace64::MappingLock lock_;
    };

    [[nodiscard]] void** read_table() const
    {
        return tables_ ? reinterpret_cast<void**>(tables_->reads.entries())
                       : nullptr;
    }
    [[nodiscard]] void** write_table() const
    {
        return tables_ ? reinterpret_cast<void**>(tables_->writes.entries())
                       : nullptr;
    }
    [[nodiscard]] std::optional<std::uint32_t> read_code(std::uint64_t address);
    [[nodiscard]] bool read(std::uint64_t address, std::span<std::byte> bytes,
        MemoryPermission access);
    [[nodiscard]] bool write(
        std::uint64_t address, std::span<const std::byte> bytes);
    [[nodiscard]] bool writable(std::uint64_t address, std::size_t size) const
    {
        const auto index = address / AddressSpace64::page_size;
        if (tables_ && index < pages && size &&
            size <= AddressSpace64::page_size - address % AddressSpace64::page_size &&
            tables_->writes.entries()[index])
            return true;
        return memory_.accessible_locked(
            address, size, MemoryPermission::Write);
    }
    [[nodiscard]] bool write_exclusive(std::uint64_t address,
        std::span<const std::byte> expected, std::span<const std::byte> bytes);
    [[nodiscard]] std::uint64_t executable_generation() const
    {
        return memory_.executable_generation_locked();
    }
    [[nodiscard]] std::uint64_t slice_code_generation() const { return code_generation_; }
    [[nodiscard]] bool replaced_image_since(std::uint64_t generation) const
    {
        return generation < memory_.image_generation_;
    }
    // The caller owns the mapping lock through Slice.
    [[nodiscard]] const auto& immutable_code_regions() const
    {
        return memory_.mappings_->immutable_code_regions;
    }
    void sync_code_pages(std::uint64_t generation)
    {
        if (code_generation_ != generation) {
            // The mapping lock also serializes other CPUs and vfork users.
            // Preserve this endpoint for the next range-invalidation query.
            memory_.mappings_->open_code_changes = 0;
            code_pages_.fill({});
            code_generation_ = generation;
        }
    }
    [[nodiscard]] auto executable_ranges_since(
        std::uint64_t previous, std::uint64_t current) const
    {
        return memory_.executable_ranges_since_locked(previous, current);
    }

private:
    static_assert(AddressSpace64::page_size == 4096);
    static constexpr std::size_t pages =
        (std::uint64_t { 1 } << address_bits) / AddressSpace64::page_size;
    struct PageTables {
        PageTables()
            : reads { pages }
            , writes { pages }
        {
        }
        JitPageTableStorage reads { pages };
        JitPageTableStorage writes { pages };
        bool compact_reads {}, compact_writes {};
        std::vector<std::size_t> transient_reads;
        std::vector<std::size_t> retained_reads;
        std::vector<std::size_t> transient_writes;
        std::vector<std::size_t> retained_writes;
        // A concurrent slice must revoke these serial-only entries without
        // dropping every unrelated private page when execution modes alternate.
        std::vector<std::size_t> purgable_pages;
    };
    struct CodePage {
        std::uint64_t base;
        const GuestPageBacking* backing;
    };
    struct ReadPage {
        std::uint64_t index;
        const AddressSpace64::Page* page;
        bool direct;
    };
    static constexpr std::size_t read_cache_size = 64;
    [[nodiscard]] bool read_single_page(std::uint64_t address,
        std::span<std::byte> bytes);
    [[nodiscard]] bool write_single_page(std::uint64_t address,
        std::span<const std::byte> bytes);
    enum class PageAccess { Checked, SerialAlias, SerialPurgable, Stable };
    [[nodiscard]] PageAccess page_access(const AddressSpace64::Page& page,
        bool purgable, bool shared) const;
    void publish_page(std::size_t index, const AddressSpace64::Page& page,
        MemoryPermission permissions, bool written, PageAccess access);
    void publish(std::uint64_t address, std::size_t size, bool written);
    void begin_slice();
    void clear();
    AddressSpace64& memory_;
    bool serial_ {};
    std::weak_ptr<AddressSpace64::MappingState> read_mapping_;
    std::uint64_t read_page_table_generation_ {};
    std::uint64_t write_page_table_generation_ {};
    std::uint64_t purgable_discard_epoch_ {};
    std::optional<PageTables> tables_;
    std::uint64_t code_generation_ {};
    std::array<CodePage, 256> code_pages_ {};
    std::array<ReadPage, read_cache_size> read_pages_ { };
    std::bitset<read_cache_size> cached_read_pages_;
};

} // namespace ilemu
