// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/file_page_cache.hpp"
#include "foundation/task_vm_events.hpp"
#include "foundation/vm_map.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <vector>

namespace ilemu {

class FilePageTransform;
struct GuestVerifiedCodeFile;

// Sparse AArch64 guest memory. Mapping intervals reserve virtual addresses,
// and anonymous pages acquire backing only on the first write.
class AddressSpace64 {
public:
    static constexpr std::uint64_t page_size = guest_memory_page_size;
    static constexpr std::uint64_t user_page_size = 0x4000;
    static constexpr std::uint64_t shared_region_base = 0x1'8000'0000;
    static constexpr std::uint64_t user_address_end = 0x1'c000'0000;
    using MappingRegion = VmMap64::MappingRegion;
    struct ImmutableCodeRegion {
        std::uint64_t start, end, file_offset;
        ContentIdentity content_identity;
    };
    [[nodiscard]] std::vector<ImmutableCodeRegion> immutable_code_regions() const;

    enum class MappingMode { Exclusive, Replace };

    // Map, unmap, and protect round the interval out to whole guest pages.
    [[nodiscard]] bool map(std::uint64_t address, std::uint64_t size,
        MemoryPermission permissions, MappingMode mode = MappingMode::Exclusive,
        VmMappingAttributes attributes = { },
        std::shared_ptr<VmPurgableObject> purgable = { });
    [[nodiscard]] std::optional<std::uint64_t> allocate(std::uint64_t size,
        MemoryPermission permissions, std::uint64_t hint = 0,
        std::uint64_t alignment = page_size,
        VmMappingAttributes attributes = { },
        std::shared_ptr<VmPurgableObject> purgable = { });
    [[nodiscard]] bool unmap(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool protect(std::uint64_t address, std::uint64_t size,
        MemoryPermission permissions, bool set_maximum = false,
        bool copy = false);
    [[nodiscard]] bool inherit(
        std::uint64_t address, std::uint64_t size, VmInheritance inheritance);
    [[nodiscard]] std::unique_ptr<AddressSpace64> clone();
    [[nodiscard]] std::unique_ptr<AddressSpace64> borrow_for_vfork();
    [[nodiscard]] std::optional<SharedMemoryIdentity> shared_memory_identity(
        std::uint64_t address);
    [[nodiscard]] std::shared_ptr<VmPurgableObject> purgable_object_in_range(
        std::uint64_t address, std::uint64_t size) const;
    void purge_volatile_objects();

    // Share physical pages with another guest mapping or a device consumer.
    [[nodiscard]] std::optional<std::vector<std::shared_ptr<GuestPageBacking>>>
    share_pages(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool map_page_backings(std::uint64_t address,
        std::span<const std::shared_ptr<GuestPageBacking>> backings,
        MemoryPermission permissions);
    [[nodiscard]] std::optional<std::uint64_t> map_page_backings(
        std::uint64_t hint,
        std::span<const std::shared_ptr<GuestPageBacking>> backings,
        MemoryPermission permissions, std::uint64_t alignment,
        VmMappingAttributes attributes, std::optional<MappingMode> fixed_mode,
        bool copy, std::shared_ptr<VmPurgableObject> purgable = { });
    // Region bounds are offsets within the supplied backing range.
    [[nodiscard]] std::optional<std::uint64_t> map_page_backings(
        std::uint64_t hint, std::span<const std::shared_ptr<GuestPageBacking>> backings,
        std::span<const MappingRegion> regions, std::uint64_t alignment,
        std::optional<MappingMode> fixed_mode, bool copy);

    // Private mappings use the common file-page cache until a write detaches
    // a page. The source descriptor, if supplied, pins the opened file.
    [[nodiscard]] bool map_file(std::uint64_t address, std::uint64_t size,
        MemoryPermission permissions, const std::filesystem::path& path,
        std::uint64_t file_offset, MappingMode mode = MappingMode::Exclusive,
        int source_descriptor = -1, VmMappingAttributes attributes = { },
        std::shared_ptr<const GuestVerifiedCodeFile> verified = { },
        std::shared_ptr<GuestFileGenerationRegistry> live_file_registry = { });
    // Attach a loader recipe to private data before the first page fault.
    [[nodiscard]] bool transform_file_mapping(std::uint64_t address,
        std::shared_ptr<const FilePageTransform> transform);
    [[nodiscard]] std::optional<std::uint64_t> allocate_file(std::uint64_t size,
        MemoryPermission permissions, const std::filesystem::path& path,
        std::uint64_t file_offset, std::uint64_t hint = 0,
        int source_descriptor = -1, std::uint64_t alignment = page_size,
        VmMappingAttributes attributes = { },
        std::shared_ptr<const GuestVerifiedCodeFile> verified = { },
        std::shared_ptr<GuestFileGenerationRegistry> live_file_registry = { });
    [[nodiscard]] std::optional<std::uint64_t> map_shared_object(
        std::uint64_t hint, std::uint64_t size, MemoryPermission permissions,
        std::shared_ptr<GuestFileBacking> backing, bool fixed,
        VmMappingAttributes attributes);
    void clear();
    enum class FileSyncResult { Success, Unmapped, IoError };
    [[nodiscard]] FileSyncResult synchronize_file_mappings(
        std::uint64_t address, std::uint64_t size, bool synchronous);
    [[nodiscard]] static bool flush_shared_file_descriptor(int descriptor);
    static void reflect_file_descriptor_write(int descriptor,
        std::uint64_t offset, std::span<const std::byte> bytes);
    static void reflect_file_descriptor_truncate(int descriptor, std::uint64_t size);
    // Publish a fully prepared exec image without changing the address-space
    // object borrowed by the CPU and kernel. The prepared owner retires the
    // previous image when it is destroyed.
    void replace_contents(AddressSpace64& prepared);

    [[nodiscard]] std::optional<MappingRegion> region_at_or_after(
        std::uint64_t address) const;
    struct MappingInfo {
        MappingRegion region;
        std::uint64_t backing_offset { };
        bool shared { };
    };
    [[nodiscard]] std::optional<MappingInfo> user_mapping_at_or_after(
        std::uint64_t address) const;
    struct MemoryUsage {
        std::uint64_t virtual_bytes;
        std::uint64_t resident_bytes;
    };
    [[nodiscard]] MemoryUsage memory_usage() const;
    struct TaskMemoryUsage {
        std::uint64_t resident_bytes { };
        std::uint64_t footprint_bytes { };
    };
    [[nodiscard]] TaskMemoryUsage task_memory_usage() const;
    [[nodiscard]] std::size_t resident_page_count() const;
    [[nodiscard]] std::size_t peak_resident_page_count() const;
    [[nodiscard]] static std::size_t resident_page_count(
        std::span<const AddressSpace64* const> spaces);
    struct ResidentPages {
        std::size_t total { };
        std::size_t file_backed { };
        std::size_t purgeable { };
    };
    [[nodiscard]] static ResidentPages resident_page_categories(
        std::span<const AddressSpace64* const> spaces);
    [[nodiscard]] TaskVmEvents& task_vm_events() noexcept { return vm_events_; }
    [[nodiscard]] const TaskVmEvents& task_vm_events() const noexcept { return vm_events_; }
    [[nodiscard]] bool accessible(
        std::uint64_t address, std::size_t size, MemoryPermission access) const;
    void require_verified_execution(bool required);
    [[nodiscard]] bool requires_verified_execution() const;
    [[nodiscard]] bool verified_code(std::uint64_t address, std::size_t size) const;
    [[nodiscard]] bool mark_verified_code(std::uint64_t address, std::uint64_t size,
        std::optional<std::uint64_t> image_file_offset = std::nullopt);

    // Bulk operations preflight all user permissions and surface gates before writing.
    struct BulkFrame {
        std::uint64_t sp;
        std::array<std::byte, 16> bytes;
    };
    [[nodiscard]] bool bulk_memmove_user(std::uint64_t dst, std::uint64_t src, std::size_t size,
        BulkFrame* frame = nullptr);
    [[nodiscard]] bool bulk_memset_user(std::uint64_t dst, std::uint8_t value, std::size_t size,
        BulkFrame* frame = nullptr);
    [[nodiscard]] bool bulk_memset_pattern16_user(std::uint64_t dst, std::uint64_t lo,
        std::uint64_t hi, std::size_t size,
        BulkFrame* frame = nullptr);

    // The loader can populate mapped pages regardless of their permissions.
    [[nodiscard]] bool copy_in(
        std::uint64_t address, std::span<const std::byte> data);
    [[nodiscard]] bool copy_out(std::uint64_t address,
        std::span<std::byte> data,
        MemoryPermission access = MemoryPermission::Read) const;
    // Diagnostic reads never map a missing page or consult a file backing.
    [[nodiscard]] bool copy_resident(
        std::uint64_t address, std::span<std::byte> data) const;
    // Kernel copyout retains any prefix transferred before a protection fault.
    [[nodiscard]] bool copy_to_user(std::uint64_t address,
        std::span<const std::byte> data, std::size_t* transferred = nullptr);
    [[nodiscard]] std::optional<std::string> read_c_string(
        std::uint64_t address, std::size_t maximum_size = 4096) const;

    [[nodiscard]] std::optional<std::uint8_t> read8(std::uint64_t address,
        MemoryPermission access = MemoryPermission::Read) const;
    [[nodiscard]] std::optional<std::uint16_t> read16(std::uint64_t address,
        MemoryPermission access = MemoryPermission::Read) const;
    [[nodiscard]] std::optional<std::uint32_t> read32(std::uint64_t address,
        MemoryPermission access = MemoryPermission::Read) const;
    [[nodiscard]] std::optional<std::uint64_t> read64(std::uint64_t address,
        MemoryPermission access = MemoryPermission::Read) const;

    [[nodiscard]] bool write(
        std::uint64_t address, std::span<const std::byte> data);
    [[nodiscard]] bool write8(std::uint64_t address, std::uint8_t value);
    [[nodiscard]] bool write16(std::uint64_t address, std::uint16_t value);
    [[nodiscard]] bool write32(std::uint64_t address, std::uint32_t value);
    [[nodiscard]] bool write64(std::uint64_t address, std::uint64_t value);
    [[nodiscard]] bool compare_exchange(std::uint64_t address,
        std::span<const std::byte> expected,
        std::span<const std::byte> desired);

    [[nodiscard]] std::uint64_t executable_generation() const noexcept;

private:
    friend class Cpu64Memory;
    void revoke_immutable_code_locked(std::uint64_t start, std::uint64_t end);
    friend struct AddressSpace64CacheCheck;
    friend struct Arm64MultiplyLeaf;

    struct ExecutableRange {
        std::uint64_t start;
        std::uint64_t end;
    };
    struct ExecutableChange {
        ExecutableRange range;
        std::uint64_t previous_generation;
        std::uint64_t current_generation;
        std::uint64_t image_generation;
    };
    [[nodiscard]] std::uint64_t executable_generation_locked() const noexcept;
    static constexpr std::size_t change_capacity = 64;
    // Code history can span many loader writes between two CPU observations.
    // The much hotter read/write PTE journals have independent eviction costs.
    static constexpr std::size_t code_change_capacity = 512;
    struct ExecutableRanges {
        std::array<ExecutableRange, code_change_capacity> ranges;
        std::size_t count {};
    };
    [[nodiscard]] std::optional<ExecutableRanges> executable_ranges_since_locked(
        std::uint64_t previous, std::uint64_t current) const noexcept;
    [[nodiscard]] bool compare_exchange_locked(std::uint64_t address,
        std::span<const std::byte> expected, std::span<const std::byte> desired);
    struct Page {
        std::shared_ptr<GuestPageBacking> backing;
        bool file_cached { };
        bool shared_writable { };

        [[nodiscard]] bool may_have_external_writers() const
        {
            // Only a still-attached file cache page can receive reflected
            // writes. Imported aliases and purgable pages are shared_writable.
            return shared_writable || (file_cached && backing->reflects_file_writes());
        }
    };
    using PageMap = std::map<std::uint64_t, Page>;
    struct RecentPage {
        std::uint64_t base { std::numeric_limits<std::uint64_t>::max() };
        PageMap::iterator iterator {};
    };
    struct SharedPages {
        // Fork-family lock protects these nodes. Unmapping drops an interval,
        // never a resident node. Both arrays and nodes die with this backing.
        std::array<RecentPage, 4096> recent_pages {};
        RecentPage& recent_page(std::uint64_t base)
        {
            const auto page = base / page_size;
            return recent_pages[(page ^ (page >> 12)) & (recent_pages.size() - 1)];
        }
        PageMap::iterator lower_bound(std::uint64_t base);
        PageMap resident;
        bool executable { };
    };
    struct SharedMapping {
        std::uint64_t end;
        std::shared_ptr<SharedPages> backing;
    };
    struct FileMapping {
        std::uint64_t end;
        std::uint64_t file_offset;
        std::shared_ptr<GuestFileBacking> backing;
        std::shared_ptr<const GuestVerifiedCodeFile> verified { };
        bool shared_vnode { };
        std::shared_ptr<const FilePageTransform> transform { };
    };

    struct MappingState {
        ~MappingState();
        std::vector<ImmutableCodeRegion> immutable_code_regions;
        [[nodiscard]] bool sync_shared_files(std::uint64_t start,
            std::uint64_t end, bool synchronous) const;
        VmMap64 map;
        std::map<std::uint64_t, FileMapping> files;
        struct FileInterval {
            std::uint64_t start {}, end {};
            decltype(files)::const_iterator mapping {};
        };
        mutable FileInterval file_interval;
        [[nodiscard]] auto file_mapping_at(std::uint64_t base) const
        {
            if (base >= file_interval.start && base < file_interval.end)
                return file_interval.mapping;
            const auto next = files.upper_bound(base);
            std::uint64_t start = 0;
            if (next != files.begin()) {
                const auto prev = std::prev(next);
                if (base < prev->second.end) {
                    file_interval = { prev->first, prev->second.end, prev };
                    return prev;
                }
                start = prev->second.end;
            }
            file_interval = { start, next == files.end() ? user_address_end : next->first, files.end() };
            return files.end();
        }
        mutable PageMap pages;

        // Cache exact resident tree nodes. The mapping lock owns both the
        // iterator lifetime and the cache, including across vfork facades.
        using RecentSet = std::array<RecentPage, 2>;
        static constexpr std::size_t max_recent_sets = 32768;
        mutable std::vector<RecentSet> recent_pages { 4096 };
        [[nodiscard]] auto& recent_set(std::uint64_t base) const
        {
            const auto page = base / page_size;
            return recent_pages[(page ^ (page >> 12)) & (recent_pages.size() - 1)];
        }
        [[nodiscard]] const RecentPage& recent_page(std::uint64_t base) const
        {
            auto& ways = recent_set(base);
            if (ways[0].base != base && ways[1].base == base)
                std::swap(ways[0], ways[1]);
            return ways[0];
        }
        void grow_page_cache() const;
        void remember_page(RecentPage entry) const;

        // Accessed under the map lease shared by all vfork facades. Advance
        // this when a readable page loses its permission or its backing.
        std::uint64_t read_page_table_generation {};
        // Advance whenever a private writable page can cease to be directly writable.
        std::uint64_t write_page_table_generation {};
        struct PteInvalidation { std::uint64_t generation {}, start {}, end {}; };
        std::array<PteInvalidation, change_capacity> read_pte_invalidations {}, write_pte_invalidations {};
        std::size_t read_pte_head {}, read_pte_count {}, write_pte_head {}, write_pte_count {};
        void invalidate_read_pte_range(std::uint64_t start, std::uint64_t end) noexcept {
            ++read_page_table_generation;
            read_pte_invalidations[read_pte_head] = { read_page_table_generation, start, end };
            read_pte_head = (read_pte_head + 1) % change_capacity;
            read_pte_count = std::min(read_pte_count + 1, change_capacity);
        }
        void invalidate_write_pte_range(std::uint64_t start, std::uint64_t end) noexcept {
            ++write_page_table_generation;
            write_pte_invalidations[write_pte_head] = { write_page_table_generation, start, end };
            write_pte_head = (write_pte_head + 1) % change_capacity;
            write_pte_count = std::min(write_pte_count + 1, change_capacity);
        }
        void invalidate_read_pte_all() noexcept { invalidate_read_pte_range(0, 0); }
        void invalidate_write_pte_all() noexcept { invalidate_write_pte_range(0, 0); }
        [[nodiscard]] PageMap::iterator local_page_lower_bound(std::uint64_t base) const;
        void erase_local_pages(std::uint64_t start, std::uint64_t end);
        void clear_local_pages();

        std::map<std::uint64_t, SharedMapping> shared_mappings;
        struct SharedInterval {
            std::uint64_t start, end;
            SharedPages* pages;
        };
        mutable SharedInterval recent_shared {};
        // A fork family locks shared backing bytes after locking its local map.
        std::shared_ptr<std::mutex> fork_mutex;
        // vfork facades share the whole map and serialize metadata/bytes here.
        std::unique_ptr<std::mutex> vfork_mutex;
        // Conservative union of virtual ranges that may see writes from
        // another map. Rebuild on demand after executable mappings shrink,
        // including recovery from a previously unrepresentable union.
        std::array<ExecutableRange, 16> shared_code {};
        std::size_t shared_code_count {};
        bool shared_code_dirty {};
        void include_shared_code(ExecutableRange) noexcept;
        std::uint64_t shared_code_epoch {};
        std::uint64_t shared_coverage_generation {};
        std::uint64_t verification_generation {};
        // No CPU has observed any intermediate endpoint of this suffix.
        std::size_t open_code_changes {};
        std::array<ExecutableChange, code_change_capacity> executable_changes {};
        std::size_t change_head {};
        std::size_t change_count {};
        std::atomic<std::uint64_t> executable_generation { 1 };
    };
    struct MappingLock {
        std::unique_lock<std::mutex> facade;
        std::unique_lock<std::mutex> vfork;
    };

    [[nodiscard]] MappingLock lock_mappings() const;
    [[nodiscard]] bool map_locked(std::uint64_t start, std::uint64_t end,
        MemoryPermission permissions, MappingMode mode,
        VmMappingAttributes attributes,
        std::shared_ptr<GuestFileBacking> file = { },
        std::shared_ptr<VmPurgableObject> purgable = { },
        std::shared_ptr<const GuestVerifiedCodeFile> verified = { },
        bool shared_vnode = false);
    bool unmap_locked(std::uint64_t start, std::uint64_t end);
    void unmap_file_locked(std::uint64_t start, std::uint64_t end);
    void unmap_shared_locked(std::uint64_t start, std::uint64_t end);
    [[nodiscard]] std::optional<std::uint64_t> find_free_range_locked(
        std::uint64_t size, std::uint64_t hint, std::uint64_t alignment) const;

    [[nodiscard]] bool accessible_locked(
        std::uint64_t address, std::size_t size, MemoryPermission access) const;
    [[nodiscard]] bool verified_code_locked(
        std::uint64_t address, std::size_t size) const;
    [[nodiscard]] Page* find_or_fault_page_locked(std::uint64_t base) const;
    [[nodiscard]] Page* find_or_fault_page_locked(
        std::uint64_t base, PageMap& resident_pages, bool* faulted = nullptr,
        bool* anonymous_hole = nullptr) const
    {
        if (&resident_pages == &mappings_->pages) {
            const auto& hit = mappings_->recent_page(base);
            if (hit.base == base)
                return &hit.iterator->second;
        }
        return resolve_uncached_page_locked(base, resident_pages, faulted, anonymous_hole);
    }
    [[nodiscard]] Page* resolve_uncached_page_locked(
        std::uint64_t base, PageMap& pages, bool* faulted,
        bool* anonymous_hole) const;
    void detach_page(std::uint64_t base, Page& page, bool faulted);
    [[nodiscard]] Page* allocate_page_locked(std::uint64_t base, PageMap& pages);
    [[nodiscard]] SharedPages* shared_pages_locked(std::uint64_t base) const;
    [[nodiscard]] std::unique_lock<std::mutex> lock_read_range(
        std::uint64_t address, std::size_t size) const;
    [[nodiscard]] std::unique_lock<std::mutex> lock_shared_pages() const;
    [[nodiscard]] std::size_t resident_page_count_locked() const;
    [[nodiscard]] bool volatile_mapping_at_locked(std::uint64_t address,
        std::optional<MappingRegion>& region) const;
    void preserve_resident_peak_locked() const;
    [[nodiscard]] static bool read_page_locked(const Page* page,
        std::uint32_t offset, std::span<std::byte> data, bool verified = false)
    {
        if (!page) {
            if (verified)
                return false;
            std::fill(data.begin(), data.end(), std::byte { });
            return true;
        }
        if (page->may_have_external_writers())
            return read_shared_page_locked(*page, offset, data, verified);
        if (verified && !page->backing->verified_code(offset, data.size()))
            return false;
        const auto* source = page->backing->bytes.data() + offset;
        // Keep common unaligned guest loads inline even for dynamic spans.
        if (data.size() == 8)
            std::memcpy(data.data(), source, 8);
        else if (data.size() == 4)
            std::memcpy(data.data(), source, 4);
        else
            std::memcpy(data.data(), source, data.size());
        return true;
    }
    [[nodiscard]] static bool read_shared_page_locked(const Page& page,
        std::uint32_t offset, std::span<std::byte> data, bool verified);
    template <bool ResidentOnly = false>
    [[nodiscard]] bool read_locked(std::uint64_t address,
        std::span<std::byte> data, bool verified = false) const;
    template <typename Write>
    Page* mutate_page_locked(std::uint64_t address, std::size_t count, PageMap& pages,
        Page* page, bool faulted, bool lock_backings, Write write);
    template <typename Fill>
    bool bulk_write_user(std::uint64_t dst, std::size_t size,
        std::optional<std::uint64_t> src, BulkFrame* frame, Fill fill);
    [[nodiscard]] Page* write_page_locked(std::uint64_t address, std::span<const std::byte> data,
        PageMap& pages, Page* page, bool faulted, bool lock_backings);
    void finish_write_locked(std::uint64_t start, std::uint64_t end,
        bool shared_code_written);
    [[nodiscard]] bool write_locked(std::uint64_t address, std::span<const std::byte> data,
        bool lock_backings = true);
    [[nodiscard]] bool write_checked(std::uint64_t address,
        std::span<const std::byte> data, MemoryPermission access);
    [[nodiscard]] bool write_checked_locked(std::uint64_t address,
        std::span<const std::byte> data, MemoryPermission access);
    [[nodiscard]] bool copy_out_locked(std::uint64_t address,
        std::span<std::byte> data, MemoryPermission access) const;
    void track_shared_execution(ExecutableRange range) const noexcept;
    void rebuild_shared_execution() const noexcept;
    [[nodiscard]] static std::uint64_t shared_code_epoch() noexcept;
    [[nodiscard]] std::uint64_t local_executable_generation_locked() const noexcept;
    [[nodiscard]] bool overlaps_shared_file(std::uint64_t start, std::uint64_t end) const;
    void invalidate_executable(
        std::optional<ExecutableRange> range = std::nullopt) const noexcept;
    [[nodiscard]] static std::uint64_t next_executable_generation(std::uint64_t floor = 0) noexcept;

    mutable std::mutex mutex_;
    std::shared_ptr<MappingState> mappings_ {
        std::make_shared<MappingState>()
    };
    std::uint64_t image_generation_ { 1 };
    bool verified_execution_required_ { };
    mutable std::size_t peak_resident_pages_ { };
    TaskVmEvents vm_events_;
    static std::atomic<std::uint64_t> executable_generation_source_;
    static std::atomic<std::uint64_t> shared_executable_generation_;
};

} // namespace ilemu
