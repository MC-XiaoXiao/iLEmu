/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace ilemu::execution {
enum class AccessSize : std::uint32_t { Byte = 1, Half = 2, Word = 4 };
struct MemoryFault {
    std::uint32_t address = 0;
    std::uint32_t status = 0;
    bool operator==(const MemoryFault&) const = default;
};
struct MemoryRead {
    std::uint32_t value = 0;
    std::optional<MemoryFault> fault;
};
class MemoryAccess;
struct ExclusiveRead {
    std::uint64_t value = 0;
    std::optional<MemoryFault> fault;
};
struct ExclusiveWrite {
    bool stored = false;
    std::optional<MemoryFault> fault;
};
// One local monitor per execution slot, supplied by the memory adapter. It
// owns no guest backing. Replacement, clear and destruction retire guards;
// cooperative Run boundaries preserve it. Adapter lifetime must be checked.
class ExclusiveMonitor {
public:
    virtual ~ExclusiveMonitor() = default;
    virtual bool bound_to(const MemoryAccess&) const noexcept = 0;
    virtual ExclusiveRead load(std::uint32_t, unsigned) = 0;
    virtual ExclusiveWrite store(std::uint32_t, unsigned, std::uint64_t) = 0;
    virtual void clear() = 0;
};
// Optional A32 4 KiB page views, valid while the instruction lease is held.
// Entry + full zero-extended guest address denotes the host byte address.
// Null tables/entries use checked access. Writable entries must exclude code,
// aliases of code, overlays, COW, reservations and observable write tracking.
struct DirectMemory {
    std::uint8_t* const* read = nullptr;
    std::uint8_t* const* write = nullptr;
    std::uint32_t permits_unaligned = 0;
    std::uint32_t pc_store_offset = 8;
};
class MemoryAccess {
public:
    virtual ~MemoryAccess() = default;
    // Values are address-ordered little endian; the executor applies CPSR.E.
    // Checked operations must not partially update memory on a reported fault.
    // Host exceptions propagate at the C++ execution boundary, never through
    // generated code. Fault policy/paging belongs to the address-space adapter.
    virtual MemoryRead read(std::uint32_t, AccessSize) = 0;
    virtual std::optional<MemoryFault> write(
        std::uint32_t, AccessSize, std::uint32_t) = 0;
    // Atomic exchange of one byte or naturally aligned word, in address order.
    // Nullopt means unsupported with no memory side effects; a fault also
    // leaves the entire location unchanged. Never approximate with read/write.
    // Like other checked callbacks, the instruction lease must be released.
    virtual std::optional<MemoryRead> exchange(
        std::uint32_t, AccessSize, std::uint32_t)
    {
        return { };
    }
    virtual DirectMemory direct_memory() { return { }; }
    // Optional, while holding an instruction lease. Commit all bytes of a
    // private data store without changing mappings, faulting or calling an
    // observer. A refusal has no side effects and needs checked access.
    virtual bool try_write_leased(std::uint32_t, std::span<const std::byte>)
    {
        return false;
    }
    virtual std::unique_ptr<ExclusiveMonitor> create_exclusive_monitor()
    {
        return { };
    }
};
}
