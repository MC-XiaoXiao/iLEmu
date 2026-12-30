/* SPDX-License-Identifier: MPL-2.0 */
#include "foundation/native_cold_pages.hpp"

#include <cstring>
#include <lz4.h>
#include <stdexcept>
#include <sys/mman.h>

namespace ilemu {
NativeColdPageStore::Census NativeColdPageStore::census;

struct NativeColdPageStore::Slab {
    std::byte* data;
    std::size_t used {};

    Slab()
    {
        auto* mapping = mmap(nullptr, slab_bytes, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            throw std::bad_alloc();
        data = static_cast<std::byte*>(mapping);
        census.slabs.fetch_add(1, std::memory_order_relaxed);
    }
    ~Slab()
    {
        munmap(data, slab_bytes);
        census.slabs.fetch_sub(1, std::memory_order_relaxed);
    }
};

void NativeColdPageStore::Record::account(bool add) const noexcept
{
    auto& count = kind == Kind::Zero ? census.zero : kind == Kind::Word ? census.words : census.lz4;
    if (add) {
        count.fetch_add(1, std::memory_order_relaxed);
        census.payload.fetch_add(size, std::memory_order_relaxed);
    } else {
        count.fetch_sub(1, std::memory_order_relaxed);
        census.payload.fetch_sub(size, std::memory_order_relaxed);
    }
}

NativeColdPageStore::~NativeColdPageStore()
{
    for (const auto& entry : records_)
        entry.second.account(false);
}

void NativeColdPageStore::encode(const GuestPageBytes& bytes, Encoded& output)
{
    constexpr auto width = sizeof(std::uint64_t);
    // A repeated 32-bit word also repeats every eight bytes.
    if (!std::memcmp(bytes.data(), bytes.data() + width, bytes.size() - width)) {
        std::uint64_t word;
        std::memcpy(&word, bytes.data(), width);
        output.kind = word ? Kind::Word : Kind::Zero;
        output.size = word ? width : 0;
        std::memcpy(output.payload.data(), &word, width);
        return;
    }
    const int length = LZ4_compress_default(reinterpret_cast<const char*>(bytes.data()),
        reinterpret_cast<char*>(output.payload.data()), guest_memory_page_size, max_payload);
    output.kind = length ? Kind::Lz4 : Kind::Resident;
    output.size = static_cast<std::uint16_t>(length);
}

void NativeColdPageStore::insert(std::uint32_t base, const Encoded& encoded)
{
    Record record {};
    record.kind = encoded.kind;
    record.size = encoded.size;
    if (record.kind == Kind::Word) {
        std::memcpy(&record.word, encoded.payload.data(), sizeof(record.word));
    } else if (record.kind == Kind::Lz4 && record.size && record.size <= max_payload) {
        record.slab = tail_.lock();
        if (!record.slab || slab_bytes - record.slab->used < record.size) {
            record.slab = std::make_shared<Slab>();
            tail_ = record.slab;
        }
        record.offset = record.slab->used;
        std::memcpy(record.slab->data + record.offset, encoded.payload.data(), record.size);
    } else if (record.kind != Kind::Zero) {
        throw std::logic_error("invalid native cold page");
    }
    if (!records_.emplace(base / guest_memory_page_size, record).second)
        throw std::logic_error("duplicate native cold page");
    if (record.slab)
        record.slab->used += record.size;
    record.account(true);
}

void NativeColdPageStore::restore(std::uint32_t base, GuestPageBytes& output)
{
    const auto& record = records_.at(base / guest_memory_page_size);
    if (record.kind == Kind::Zero) {
        output.fill(std::byte {});
    } else if (record.kind == Kind::Word) {
        for (std::size_t i = 0; i < output.size(); i += sizeof(record.word))
            std::memcpy(output.data() + i, &record.word, sizeof(record.word));
    } else if (LZ4_decompress_safe(
                   reinterpret_cast<const char*>(record.slab->data + record.offset),
                   reinterpret_cast<char*>(output.data()), record.size,
                   guest_memory_page_size) != guest_memory_page_size) {
        throw std::runtime_error("invalid native cold LZ4 block");
    }
    erase(base);
}

void NativeColdPageStore::erase(std::uint32_t base)
{
    const auto it = records_.find(base / guest_memory_page_size);
    if (it == records_.end())
        throw std::logic_error("missing native cold page");
    it->second.account(false);
    records_.erase(it);
}
}
