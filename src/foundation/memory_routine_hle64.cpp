// SPDX-License-Identifier: MPL-2.0
#include "foundation/memory_routine_hle64.hpp"

#include <cstring>

#include "foundation/address_space64.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/file_page_cache.hpp"
#include "foundation/macho.hpp"
#include "foundation/userland_hle64.hpp"

namespace ilemu {
namespace {
    enum class Op { Move, Zero, Set, Pattern };
    struct Routine {
        Op op;
        const char* symbol;
        std::size_t size;
        const char* digest;
        unsigned offset;
    };
    // N51 11A470a. Each gate follows the conditional branch to the short
    // implementation. The bzero identity includes memset's shared tail.
    constexpr Routine routines[] {
        { Op::Move, "__platform_memmove", 408,
            "5c9c0682fad877aeba184d8beebc7888c751e11c44d957a0f07783d7deafa503", 0x20 },
        { Op::Zero, "__platform_bzero", 268,
            "4405c7fb0cb38943fa45d3ee95a6913d13726d10c60213acb23531a06e972627", 0x1c },
        { Op::Set, "__platform_memset", 156,
            "66a0f4921ce290a40329cf8baecdf3ef8a7b6cdc2632a21d9af66bb992547cf2", 0x20 },
        { Op::Pattern, "__platform_memset_pattern16", 204,
            "9000f1cc3cd625f79eef7305dff9807077facf3b63cf89bc7657251c0f7cd274", 0x14 },
    };

    struct CodeIdentity {
        std::uint64_t start;
        std::uint64_t generation {};
        bool verified {};

        bool verify(AddressSpace64& memory, std::size_t size, const char* digest)
        {
            const auto current = memory.executable_generation();
            if (generation == current)
                return verified;
            std::array<std::byte, 408> bytes;
            const auto code = std::span { bytes }.first(size);
            if (!memory.copy_out(start, code, MemoryPermission::Execute))
                return false;
            const bool matches = sha256(code).hex() == digest;
            if (memory.executable_generation() != current)
                return false;
            generation = current;
            verified = matches;
            return verified;
        }
    };

    struct Leaf {
        const Routine* routine;
        CodeIdentity code;
        bool backward {};

        using Result = UserlandHleRegistry64::LeafResult;
        Result operator()(AddressSpace64& memory, Cpu64&, Arm64State& state)
        {
            const auto dst = state.x[0], size = state.x[2], sp = state.sp;
            if (size < (routine->op == Op::Zero ? 128U : 64U) || size > 4 * 1024 * 1024 ||
                !code.verify(memory, routine->size, routine->digest))
                return Result::Declined;
            AddressSpace64::BulkFrame frame { sp, {} };
            const auto saved = [&](unsigned offset) {
                std::uint64_t word = 0;
                for (unsigned i = 0; i < 8; ++i)
                    word |= std::to_integer<std::uint64_t>(frame.bytes[offset + i]) << (8 * i);
                return word;
            };
            bool done = false;
            switch (routine->op) {
            case Op::Move:
                done = memory.bulk_memmove_user(dst,
                    backward ? state.x[1] - size : state.x[1], size, &frame);
                break;
            case Op::Zero:
            case Op::Set:
                done = memory.bulk_memset_user(dst, routine->op == Op::Zero ? 0 :
                    static_cast<std::uint8_t>(state.x[1]), size, &frame);
                break;
            case Op::Pattern:
                done = memory.bulk_memset_pattern16_user(dst, state.x[4], state.x[5], size, &frame);
                break;
            }
            if (!done)
                return Result::Declined;
            state.x[29] = saved(0);
            state.x[30] = saved(8);
            state.sp += 16;
            state.pc = state.x[30];
            return Result::Completed;
        }
    };
} // namespace

// N51 11A470a libcorecrypto +0x1768c. The local symbol is redacted.
// Verified all 61 instructions through +0x1777c (RET to x30). No SP,
// SIMD, FP or other GPR changes beyond those below. CBZ preserves NZCV:
// n=0 returns untouched, n=1 stores x4:x5 (low first), x6=t[0], x7=0.
// For both parities n>=2, the first row and carry loops write only r[0..2n).
// x4,x5 end with the top pair, x6=t[n-1], x7,x13 are the pair before
// the final multiply-add. x1,x12 point at r[n-1],s[n-1], x11 at r[2n-2],
// x8=x9=n, x10=0. The final CMP x9,x0 leaves NZCV=0110.
struct Arm64MultiplyLeaf {
    static constexpr std::size_t size = 244;
    static constexpr auto digest = "dcdb12e162df969ef0c61c4eadae0eb34e986b222abfeef993fd788283a5f8e9";
    CodeIdentity code;
    using Result = UserlandHleRegistry64::LeafResult;
    Result operator()(AddressSpace64& memory, Cpu64&, Arm64State& state)
    {
        const auto& x = state.x;
        const auto n = x[0], dst = x[1], a = x[2], b = x[3];
        constexpr std::size_t limit = 128;
        if (n > limit)
            return Result::Declined;
        auto lock = memory.lock_mappings();
        auto shared = memory.lock_shared_pages();
        if (code.generation != memory.executable_generation_locked() || !code.verified) {
            // Release in reverse order while the facade still pins the map.
            shared = {};
            lock.vfork = {};
            lock.facade.unlock();
            if (!code.verify(memory, size, digest))
                return Result::Declined;
            lock = memory.lock_mappings();
            shared = memory.lock_shared_pages();
            if (code.generation != memory.executable_generation_locked())
                return Result::Declined;
        }
        if (!n) {
            state.pc = x[30];
            return Result::Completed;
        }
        constexpr auto page_size = AddressSpace64::page_size;
        static_assert(16 * limit <= page_size);
        using Pages = std::array<AddressSpace64::Page*, 2>;
        auto& mappings = *memory.mappings_;
        // Resolve all private resident RAM under the map lease before any COW.
        const auto plain = [&](std::uint64_t address, std::size_t bytes, bool output, Pages& pages) {
            if (address > AddressSpace64::user_address_end - bytes)
                return false;
            const auto access = output ? MemoryPermission::Read | MemoryPermission::Write
                                       : MemoryPermission::Read;
            const auto end = address + bytes;
            const auto summary = mappings.map.region_summary_at(address);
            if (!summary || !has_permission(summary->permissions, access) ||
                has_permission(summary->permissions, MemoryPermission::Execute))
                return false;
            if (end > summary->end && (!memory.accessible_locked(address, bytes, access) ||
                    mappings.map.overlaps(address, end, MemoryPermission::Execute)))
                return false;
            unsigned index = 0;
            for (auto base = address & ~(page_size - 1); base < end; base += page_size) {
                if (memory.shared_pages_locked(base))
                    return false;
                const auto it = mappings.local_page_lower_bound(base);
                if (it == mappings.pages.end() || it->first != base ||
                    it->second.may_have_external_writers() || it->second.backing->file_backed() ||
                    it->second.backing->surface_publication_gate())
                    return false;
                pages[index++] = &it->second;
            }
            return true;
        };
        Pages out, left, right;
        if (!plain(dst, 16 * n, true, out) || !plain(a, 8 * n, false, left) ||
            !plain(b, 8 * n, false, right) ||
            (dst < a + 8 * n && a < dst + 16 * n) || (dst < b + 8 * n && b < dst + 16 * n))
            return Result::Declined;
        std::array<std::uint64_t, limit> lhs, rhs;
        std::array<std::uint64_t, 2 * limit> product;
        const auto read = [&](const Pages& pages, std::uint64_t address, auto& words) {
            const auto offset = address & (page_size - 1);
            const auto first = std::min(page_size - offset, 8 * n);
            auto* data = reinterpret_cast<std::byte*>(words.data());
            std::memcpy(data, pages[0]->backing->bytes.data() + offset, first);
            if (first < 8 * n)
                std::memcpy(data + first, pages[1]->backing->bytes.data(), 8 * n - first);
        };
        read(left, a, lhs);
        read(right, b, rhs);
        // Each full row initializes its own new high limb. Only the last
        // (short) row needs to add its carry to an existing limb.
        if (n > 1) {
            std::uint64_t carry = 0;
            for (std::size_t i = 0; i < n; ++i) {
                const auto sum = __uint128_t(lhs[i]) * rhs[0] + carry;
                product[i] = static_cast<std::uint64_t>(sum);
                carry = static_cast<std::uint64_t>(sum >> 64);
            }
            product[n] = carry;
        }
        // Stop before the last partial product. Its two addends are still
        // visible in x7 and x13 at RET, including any carry from below.
        for (std::size_t j = 1; j < n; ++j) {
            std::uint64_t carry = 0;
            const auto count = j + 1 == n ? n - 1 : n;
            for (std::size_t i = 0; i < count; ++i) {
                const auto sum = __uint128_t(lhs[i]) * rhs[j] + product[i + j] + carry;
                product[i + j] = static_cast<std::uint64_t>(sum);
                carry = static_cast<std::uint64_t>(sum >> 64);
            }
            if (j + 1 < n) {
                product[j + n] = carry;
            } else {
                const auto sum = __uint128_t(product[2 * n - 2]) + carry;
                product[2 * n - 2] = static_cast<std::uint64_t>(sum);
                product[2 * n - 1] = static_cast<std::uint64_t>(sum >> 64);
            }
        }
        const auto low = n == 1 ? 0 : product[2 * n - 2];
        const auto high = n == 1 ? 0 : product[2 * n - 1];
        const auto last = __uint128_t(lhs[n - 1]) * rhs[n - 1] + low + (__uint128_t(high) << 64);
        product[2 * n - 2] = static_cast<std::uint64_t>(last);
        product[2 * n - 1] = static_cast<std::uint64_t>(last >> 64);
        auto bytes = std::as_bytes(std::span(product).first(2 * n));
        auto address = dst;
        for (unsigned i = 0; !bytes.empty(); ++i) {
            const auto base = address & ~(page_size - 1);
            const auto offset = address - base;
            const auto count = std::min<std::size_t>(page_size - offset, bytes.size());
            auto* page = out[i];
            if (page->file_cached || page->backing.use_count() > 1)
                memory.detach_page(base, *page, false);
            if (!mappings.immutable_code_regions.empty())
                memory.revoke_immutable_code_locked(base, base + page_size);
            page->backing->invalidate_verified_code();
            std::memcpy(page->backing->bytes.data() + offset, bytes.data(), count);
            bytes = bytes.subspan(count);
            address += count;
        }
        state.x[4] = product[2 * n - 2];
        state.x[5] = product[2 * n - 1];
        state.x[6] = rhs[n - 1];
        state.x[7] = low;
        if (n > 1) {
            state.x[1] = dst + 8 * (n - 1);
            state.x[8] = state.x[9] = n;
            state.x[10] = 0;
            state.x[11] = dst + 16 * (n - 1);
            state.x[12] = a + 8 * (n - 1);
            state.x[13] = high;
            state.pstate = 0x60000000; // cmp x9, x0
        }
        state.pc = x[30];
        return Result::Completed;
    }
};

MemoryRoutineFunctions64 resolve_memory_routines64(const DyldSharedCache& cache)
{
    MemoryRoutineFunctions64 result {};
    static_assert(std::size(routines) + 1 == result.size());
    const auto library = cache.find_image("/usr/lib/system/libsystem_platform.dylib");
    if (library) {
        if (const auto image = cache.parse_arm64_image(library->index)) {
            for (std::size_t i = 0; i < std::size(routines); ++i) {
                const auto symbol = image->find_symbol(routines[i].symbol);
                if (symbol && symbol->section)
                    result[i] = symbol->value;
            }
        }
    }
    if (const auto crypto = cache.find_image("/usr/lib/system/libcorecrypto.dylib"))
        result.back() = crypto->unslid_load_address + 0x1768c;
    return result;
}

void register_memory_routines64(UserlandHleRegistry64& registry, AddressSpace64& memory,
    const MemoryRoutineFunctions64& functions, std::uint32_t slide)
{
    const auto multiply = functions.back();
    if (multiply && multiply <= AddressSpace64::user_address_end - slide - Arm64MultiplyLeaf::size) {
        Arm64MultiplyLeaf leaf { { multiply + slide } };
        if (leaf.code.verify(memory, leaf.size, leaf.digest))
            static_cast<void>(registry.register_leaf(multiply + slide, leaf));
    }
    for (std::size_t i = 0; i < std::size(routines); ++i) {
        const auto& routine = routines[i];
        if (!functions[i] || functions[i] > AddressSpace64::user_address_end - slide - routine.size)
            continue;
        Leaf leaf { &routine, { functions[i] + slide } };
        if (!leaf.code.verify(memory, routine.size, routine.digest))
            continue;
        static_cast<void>(registry.register_leaf(leaf.code.start + routine.offset, leaf));
        if (routine.op == Op::Move) {
            leaf.backward = true;
            static_cast<void>(registry.register_leaf(leaf.code.start + 0xe4, leaf));
        }
    }
}
} // namespace ilemu
