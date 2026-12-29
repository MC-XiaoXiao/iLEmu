// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ilemu::runtime_detail {

// Scratch for one serial draw preparation. Only the remapped indices and
// packed attribute bytes are retained by the render queue.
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

// Merge only adjacent referenced elements. Padding and skipped vertices
// can cross unmapped pages and must never be touched by a bulk read.
template<class Memory>
bool copy_arm64_vertices(const Memory& memory, std::uint64_t base, std::uint32_t stride,
    std::uint32_t first, std::span<const std::uint16_t> vertices,
    std::uint32_t element, std::span<std::byte> output)
{
    if (!element || output.size() % element)
        return false;
    const auto count = output.size() / element;
    if (!vertices.empty() && vertices.size() != count)
        return false;
    for (std::size_t i = 0; i < count;) {
        const auto index = vertices.empty() ? std::uint64_t { first } + i : vertices[i];
        if (index > UINT32_MAX || index * stride > UINT64_MAX - base)
            return false;
        auto end = i + 1;
        if (element == stride) {
            if (vertices.empty())
                end = count;
            else
                while (end < count && vertices[end] == vertices[end - 1] + 1U)
                    ++end;
        }
        if (!memory.copy_out(base + index * stride, output.subspan(i * element, (end - i) * element)))
            return false;
        i = end;
    }
    return true;
}

} // namespace ilemu::runtime_detail
