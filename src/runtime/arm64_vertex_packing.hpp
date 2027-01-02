// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ilemu::runtime_detail {

// A bound buffer interprets addresses as byte offsets, including zero.
class Arm64BufferView {
public:
    explicit Arm64BufferView(std::span<const std::byte> bytes) : bytes_(bytes) {}
    bool copy_out(std::uint64_t offset, std::span<std::byte> out) const
    {
        if (offset > bytes_.size() || out.size() > bytes_.size() - offset)
            return false;
        std::memcpy(out.data(), bytes_.data() + offset, out.size());
        return true;
    }
private:
    std::span<const std::byte> bytes_;
};

// Only packed attributes and remapped indices cross the render queue.
class Arm64VertexPacking {
public:
    std::span<const std::uint16_t> decode(std::span<const std::uint8_t> elements,
        bool wide, std::vector<std::uint16_t>& indices)
    {
        const auto width = wide ? 2U : 1U;
        const auto count = elements.size() / width;
        const std::size_t domain = wide ? 65536 : 256;
        vertices_.clear();
        vertices_.reserve(std::min(count, domain));
        indices.clear();
        indices.reserve(count);
        // Each stale slot is validated against this draw's reverse mapping.
        // Small draws need no table allocation. Large ones never fill the
        // entire unsigned-short namespace again after the first allocation.
        if (count > (wide ? 64U : 16U) && slots_.size() < domain)
            slots_.resize(domain);
        const bool lookup = slots_.size() >= domain;
        for (std::size_t i = 0; i < count; ++i) {
            const auto index = static_cast<std::uint16_t>(elements[i * width] |
                (wide ? elements[i * width + 1] << 8 : 0));
            std::size_t slot = lookup ? slots_[index] :
                static_cast<std::size_t>(std::ranges::find(vertices_, index) - vertices_.begin());
            if (slot >= vertices_.size() || vertices_[slot] != index) {
                slot = vertices_.size();
                vertices_.push_back(index);
                if (lookup)
                    slots_[index] = static_cast<std::uint16_t>(slot);
            }
            indices.push_back(static_cast<std::uint16_t>(slot));
        }
        return vertices_;
    }

private:
    std::vector<std::uint16_t> vertices_, slots_;
};

// Interleaved attributes can share a validation and page lock. Never span
// a page of padding, or read beyond the last referenced attribute.
template<class Memory>
bool copy_arm64_vertices(const Memory& memory, std::uint64_t base, std::uint32_t stride,
    std::uint32_t first, std::span<const std::uint16_t> vertices,
    std::uint32_t element, std::span<std::byte> output)
{
    if (!element || output.size() % element)
        return false;
    const auto count = output.size() / element;
    if ((!vertices.empty() && vertices.size() != count) ||
        (vertices.empty() && count && count - 1 > UINT32_MAX - first))
        return false;
    constexpr std::size_t page = [] {
        if constexpr (requires { Memory::page_size; })
            return std::size_t { Memory::page_size };
        else
            return std::size_t { 4096 };
    }();
    std::array<std::byte, page> scratch;
    for (std::size_t i = 0; i < count;) {
        const auto index = vertices.empty() ? std::uint64_t { first } + i : vertices[i];
        if (index * stride > UINT64_MAX - base)
            return false;
        const auto address = base + index * stride;
        auto limit = count;
        if (element != stride) {
            const auto room = page - address % page;
            // Keep sparse streams scalar and let copy_out validate any
            // individual element that straddles two pages.
            limit = stride && stride <= 128 && room >= element
                ? std::min(count, i + 1 + (room - element) / stride) : i + 1;
        }
        auto end = limit;
        if (!vertices.empty()) {
            end = i + 1;
            while (end < limit && vertices[end] == vertices[end - 1] + 1U)
                ++end;
        }
        const auto length = (end - i - 1) * stride + element;
        if (length - 1 > UINT64_MAX - address)
            return false;
        auto bytes = output.subspan(i * element, (end - i) * element);
        if (element == stride || end == i + 1) {
            if (!memory.copy_out(address, bytes))
                return false;
        } else {
            if (!memory.copy_out(address, std::span { scratch }.first(length)))
                return false;
            for (std::size_t j = 0; j < end - i; ++j)
                std::memcpy(bytes.data() + j * element, scratch.data() + j * stride, element);
        }
        i = end;
    }
    return true;
}

} // namespace ilemu::runtime_detail
