// SPDX-License-Identifier: MPL-2.0
#include "foundation/memory_routine_hle64.hpp"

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
        if (n > limit || !code.verify(memory, size, digest))
            return Result::Declined;
        if (!n) {
            state.pc = x[30];
            return Result::Completed;
        }
        const auto lock = memory.lock_mappings();
        const auto shared = memory.lock_shared_pages();
        // Only private resident RAM can be staged without observing a gate,
        // a file fault or a writable alias. Validate every page before writing.
        const auto plain = [&](std::uint64_t address, std::size_t bytes, bool output) {
            if (address > AddressSpace64::user_address_end - bytes ||
                !memory.accessible_locked(address, bytes, MemoryPermission::Read) ||
                (output && (!memory.accessible_locked(address, bytes, MemoryPermission::Write) ||
                    memory.mappings_->map.overlaps(address, address + bytes, MemoryPermission::Execute))))
                return false;
            constexpr auto page = AddressSpace64::page_size;
            for (auto base = address & ~(page - 1); base < address + bytes; base += page) {
                if (memory.shared_pages_locked(base))
                    return false;
                const auto it = memory.mappings_->pages.find(base);
                if (it == memory.mappings_->pages.end() || it->second.may_have_external_writers() ||
                    it->second.backing->file_backed() || it->second.backing->surface_publication_gate())
                    return false;
            }
            return true;
        };
        if (memory.executable_generation_locked() != code.generation ||
            !plain(dst, 16 * n, true) || !plain(a, 8 * n, false) || !plain(b, 8 * n, false) ||
            (dst < a + 8 * n && a < dst + 16 * n) || (dst < b + 8 * n && b < dst + 16 * n))
            return Result::Declined;
        std::array<std::uint64_t, limit> lhs, rhs;
        std::array<std::uint64_t, 2 * limit> product {};
        if (!memory.read_locked(a, std::as_writable_bytes(std::span(lhs).first(n))) ||
            !memory.read_locked(b, std::as_writable_bytes(std::span(rhs).first(n))))
            return Result::Declined;
        // Stop before the last partial product. Its two addends are still
        // visible in x7 and x13 at RET, including any carry from below.
        for (std::size_t j = 0; j < n; ++j) {
            std::uint64_t carry = 0;
            const auto count = j + 1 == n ? n - 1 : n;
            for (std::size_t i = 0; i < count; ++i) {
                const auto sum = __uint128_t(lhs[i]) * rhs[j] + product[i + j] + carry;
                product[i + j] = static_cast<std::uint64_t>(sum);
                carry = static_cast<std::uint64_t>(sum >> 64);
            }
            const auto sum = __uint128_t(product[j + count]) + carry;
            product[j + count] = static_cast<std::uint64_t>(sum);
            if (j + 1 == n)
                product[2 * n - 1] = static_cast<std::uint64_t>(sum >> 64);
        }
        const auto low = product[2 * n - 2], high = product[2 * n - 1];
        const auto last = __uint128_t(lhs[n - 1]) * rhs[n - 1] + low + (__uint128_t(high) << 64);
        product[2 * n - 2] = static_cast<std::uint64_t>(last);
        product[2 * n - 1] = static_cast<std::uint64_t>(last >> 64);
        if (!memory.write_locked(dst, std::as_bytes(std::span(product).first(2 * n))))
            return Result::Declined;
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
