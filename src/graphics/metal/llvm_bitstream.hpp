// SPDX-License-Identifier: MPL-2.0

#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
namespace ilemu::metal::bc {
struct Record {
    uint32_t code { };
    std::vector<uint64_t> args;
    std::span<const uint8_t> blob;
};
struct Block {
    uint32_t id { };
    std::vector<Record> records;
    std::vector<Block> blocks;
};
Block read(std::span<const uint8_t>);
std::vector<uint32_t> string_lengths(
    std::span<const uint8_t>, std::size_t count);
}
