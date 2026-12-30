/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/file_page_cache.hpp"
#include <tsl/robin_map.h>

namespace ilemu {

// Only encode() runs without the owning address-space gate. Records are
// indexed by guest page number and never shared with a fork or a runner.
class NativeColdPageStore {
public:
    static constexpr std::size_t max_payload = 3072;
    static constexpr std::size_t slab_bytes = 64 * 1024;
    enum class Kind : std::uint8_t { Resident, Zero, Word, Lz4 };
    struct Encoded {
        Kind kind;
        std::uint16_t size;
        std::array<std::byte, max_payload> payload;
    };
    struct Census {
        std::atomic_size_t zero {}, words {}, lz4 {}, payload {}, slabs {};
    };
    static Census census;

    NativeColdPageStore() = default;
    NativeColdPageStore(const NativeColdPageStore&) = delete;
    NativeColdPageStore& operator=(const NativeColdPageStore&) = delete;
    ~NativeColdPageStore();

    static void encode(const GuestPageBytes& bytes, Encoded& output);
    void insert(std::uint32_t base, const Encoded& encoded);
    void restore(std::uint32_t base, GuestPageBytes& output);
    void erase(std::uint32_t base);
    [[nodiscard]] bool empty() const noexcept { return records_.empty(); }

private:
    struct Slab;
    struct Record {
        std::shared_ptr<Slab> slab;
        union {
            std::uint64_t word;
            std::size_t offset;
        };
        Kind kind;
        std::uint16_t size;
        void account(bool add) const noexcept;
    };
    tsl::robin_map<std::uint32_t, Record> records_;
    // A partially filled tail must not keep an empty slab alive.
    std::weak_ptr<Slab> tail_;
};

}
