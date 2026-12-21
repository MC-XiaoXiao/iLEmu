// SPDX-License-Identifier: MPL-2.0
#include "foundation/memory_routine_hle64.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/dyld_shared_cache.hpp"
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

    struct Leaf {
        const Routine* routine;
        std::uint64_t start;
        std::uint64_t generation;
        bool backward {};
        bool verified {};

        bool verify(AddressSpace64& memory)
        {
            const auto current = memory.executable_generation();
            if (generation == current)
                return verified;
            std::array<std::byte, 408> bytes;
            const auto code = std::span { bytes }.first(routine->size);
            if (!memory.copy_out(start, code, MemoryPermission::Execute))
                return false;
            const bool matches = sha256(code).hex() == routine->digest;
            if (memory.executable_generation() != current)
                return false;
            generation = current;
            verified = matches;
            return verified;
        }

        using Result = UserlandHleRegistry64::LeafResult;
        Result operator()(AddressSpace64& memory, Cpu64&, Arm64State& state)
        {
            const auto dst = state.x[0], size = state.x[2], sp = state.sp;
            if (size < (routine->op == Op::Zero ? 128U : 64U) || size > 4 * 1024 * 1024 ||
                sp > AddressSpace64::user_address_end - 16 ||
                dst > AddressSpace64::user_address_end - size ||
                (dst < sp + 16 && sp < dst + size) || !verify(memory))
                return Result::Declined;
            std::array<std::byte, 16> frame;
            if (!memory.copy_out(sp, frame))
                return Result::Declined;
            const auto saved = [&](unsigned offset) {
                std::uint64_t word = 0;
                for (unsigned i = 0; i < 8; ++i)
                    word |= std::to_integer<std::uint64_t>(frame[offset + i]) << (8 * i);
                return word;
            };
            bool done = false;
            switch (routine->op) {
            case Op::Move:
                done = memory.bulk_memmove_user(dst, backward ? state.x[1] - size : state.x[1], size);
                break;
            case Op::Zero:
            case Op::Set:
                done = memory.bulk_memset_user(dst, routine->op == Op::Zero ? 0 :
                    static_cast<std::uint8_t>(state.x[1]), size);
                break;
            case Op::Pattern:
                done = memory.bulk_memset_pattern16_user(dst, state.x[4], state.x[5], size);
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

MemoryRoutineFunctions64 resolve_memory_routines64(const DyldSharedCache& cache)
{
    MemoryRoutineFunctions64 result {};
    const auto library = cache.find_image("/usr/lib/system/libsystem_platform.dylib");
    if (library) {
        if (const auto image = cache.parse_arm64_image(library->index)) {
            for (std::size_t i = 0; i < result.size(); ++i) {
                const auto symbol = image->find_symbol(routines[i].symbol);
                if (symbol && symbol->section)
                    result[i] = symbol->value;
            }
        }
    }
    return result;
}

void register_memory_routines64(UserlandHleRegistry64& registry, AddressSpace64& memory,
    const MemoryRoutineFunctions64& functions, std::uint32_t slide)
{
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const auto& routine = routines[i];
        if (!functions[i] || functions[i] > AddressSpace64::user_address_end - slide - routine.size)
            continue;
        Leaf leaf { &routine, functions[i] + slide, 0 };
        if (!leaf.verify(memory))
            continue;
        static_cast<void>(registry.register_leaf(leaf.start + routine.offset, leaf));
        if (routine.op == Op::Move) {
            leaf.backward = true;
            static_cast<void>(registry.register_leaf(leaf.start + 0xe4, leaf));
        }
    }
}
} // namespace ilemu
