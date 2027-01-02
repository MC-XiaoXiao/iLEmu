// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <optional>
#include <span>
#include <vector>

// XNU libkern/OSSerializeBinary.h. Records are little-endian and padded to
// four bytes. The last child (the value for a dictionary) ends a collection.
namespace ilemu::kernel_iokit::binary {
using Property = KernelSharedState::IOKitRegistryProperty;
using Kind = Property::Kind;
constexpr std::uint32_t signature = 0xd3;
constexpr std::uint32_t dictionary = 0x01000000, array = 0x02000000,
    set = 0x03000000, number = 0x04000000, symbol = 0x08000000,
    string = 0x09000000, data = 0x0a000000, boolean = 0x0b000000,
    reference = 0x0c000000, end = 0x80000000, length_mask = 0xffffff;

class Encoder {
public:
    template<class T>
    static std::vector<std::byte> encode(const T& value)
    {
        Encoder encoder;
        encoder.word(signature);
        encoder.write(value, end);
        return std::move(encoder.bytes_);
    }

private:
    std::vector<std::byte> bytes_;

    void word(std::uint32_t value)
    {
        const auto bytes = std::as_bytes(std::span { &value, 1 });
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }

    void payload(std::span<const std::byte> bytes)
    {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
        bytes_.resize((bytes_.size() + 3) & ~std::size_t { 3 });
    }

    void write(const std::map<std::string, Property>& entries, std::uint32_t flags)
    {
        word(flags | dictionary | static_cast<std::uint32_t>(entries.size()));
        auto remaining = entries.size();
        for (const auto& [key, value] : entries) {
            word(symbol | static_cast<std::uint32_t>(key.size() + 1));
            payload(std::as_bytes(std::span { key.c_str(), key.size() + 1 }));
            write(value, --remaining ? 0 : end);
        }
    }

    void write(const Property& property, std::uint32_t flags)
    {
        const auto& bytes = property.value;
        switch (property.kind) {
        case Kind::Dictionary:
            return write(property.dictionary_value, flags);
        case Kind::Array: {
            auto remaining = property.array_value.size();
            word(flags | array | static_cast<std::uint32_t>(remaining));
            for (const auto& child : property.array_value)
                write(child, --remaining ? 0 : end);
            break;
        }
        case Kind::Number: {
            word(flags | number | (bytes.size() > 4 ? 64U : 32U));
            std::array<std::byte, 8> value {};
            std::copy_n(bytes.begin(), std::min(bytes.size(), value.size()), value.begin());
            payload(value);
            break;
        }
        case Kind::Boolean:
            word(flags | boolean | (!bytes.empty() && bytes.front() != std::byte {}));
            break;
        case Kind::String:
        case Kind::Data:
            word(flags | (property.kind == Kind::String ? string : data) |
                 static_cast<std::uint32_t>(bytes.size()));
            payload(bytes);
            break;
        }
    }
};

class Decoder {
public:
    explicit Decoder(std::span<const std::byte> bytes) : bytes_(bytes) {}

    std::optional<Property> decode()
    {
        Property root;
        if (word() != signature || !read(root, true, 0) || !bytes_.empty())
            return std::nullopt;
        return root;
    }

    std::optional<Property> matching()
    {
        auto root = decode();
        if (!root || root->kind != Kind::Dictionary)
            return std::nullopt;
        return root;
    }

private:
    std::span<const std::byte> bytes_;
    // References in matching dictionaries normally reuse keys and scalar
    // values. Never expand recursive graphs or allocate from a wire count.
    std::vector<std::optional<Property>> objects_;
    std::size_t budget_ = 1U << 20;

    std::uint32_t word()
    {
        std::uint32_t value {};
        if (bytes_.size() >= sizeof(value)) {
            std::memcpy(&value, bytes_.data(), sizeof(value));
            bytes_ = bytes_.subspan(sizeof(value));
        }
        return value;
    }

    bool read(Property& item, bool last, unsigned depth)
    {
        if (depth > 32 || bytes_.size() < 4 || objects_.size() >= 4096)
            return false;
        const auto tag = word();
        const auto type = tag & ~(end | length_mask);
        auto size = tag & length_mask;
        if (bool(tag & end) != last)
            return false;
        if (type == reference) {
            if (size >= objects_.size() || !objects_[size] ||
                objects_[size]->value.size() > budget_)
                return false;
            item = *objects_[size];
            budget_ -= item.value.size();
            return true;
        }
        objects_.emplace_back();
        if (type == dictionary || type == array || type == set) {
            item.kind = type == dictionary ? Kind::Dictionary : Kind::Array;
            for (std::uint32_t i = 0; i < size; ++i) {
                Property key, child;
                if (type == dictionary && (!read(key, false, depth + 1) ||
                        key.kind != Kind::String || key.value.empty()))
                    return false;
                if (!read(child, i + 1 == size, depth + 1))
                    return false;
                if (type == dictionary) {
                    std::string name(reinterpret_cast<const char*>(key.value.data()), key.value.size());
                    if (!item.dictionary_value.emplace(std::move(name), std::move(child)).second)
                        return false;
                } else {
                    item.array_value.push_back(std::move(child));
                }
            }
            return true;
        }
        switch (type) {
        case boolean:
            if (size > 1)
                return false;
            item = { Kind::Boolean, { static_cast<std::byte>(size) } };
            objects_.back() = item;
            return true;
        case number:
            if (size != 8 && size != 16 && size != 32 && size != 64)
                return false;
            item.kind = Kind::Number;
            size = 8;
            break;
        case symbol: case string:
            item.kind = Kind::String;
            break;
        case data:
            item.kind = Kind::Data;
            break;
        default:
            return false;
        }
        const auto padded = (size + 3U) & ~3U;
        if (padded > bytes_.size() || size > budget_)
            return false;
        budget_ -= size;
        if (type == symbol) {
            if (!size || bytes_[size - 1] != std::byte {})
                return false;
            --size;
        }
        item.value.assign(bytes_.begin(), bytes_.begin() + size);
        bytes_ = bytes_.subspan(padded);
        objects_.back() = item;
        return true;
    }
};
} // namespace ilemu::kernel_iokit::binary
