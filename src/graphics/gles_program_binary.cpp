// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "graphics/gles_program_state.hpp"

#include <algorithm>
#include <bit>

namespace ilemu {
namespace {
    // ILE3 uses little-endian words, length-prefixed strings and
    // a trailing FNV-1a checksum. No driver handles or host layout are stored.
    std::uint32_t checksum(std::span<const std::byte> bytes)
    {
        std::uint32_t hash = 2166136261U;
        for (auto byte : bytes)
            hash = (hash ^ std::to_integer<std::uint32_t>(byte)) * 16777619U;
        return hash;
    }
    struct Reader {
        std::span<const std::byte> data;
        bool valid { true };
        std::uint32_t word()
        {
            if (data.size() < 4) {
                valid = false;
                return 0;
            }
            std::uint32_t value = 0;
            for (auto i = 0U; i < 4; ++i)
                value |= std::to_integer<std::uint32_t>(data[i]) << (8 * i);
            data = data.subspan(4);
            return value;
        }
        std::string string()
        {
            const auto length = word();
            if (length > data.size() ||
                length > gles_abi::maximum_shader_source_bytes) {
                valid = false;
                return { };
            }
            std::string result(
                reinterpret_cast<const char*>(data.data()), length);
            data = data.subspan(length);
            return result;
        }
    };
}

std::vector<std::byte> GlesProgramState::Program::binary() const
{
    std::vector<std::byte> data;
    if (!linked)
        return data;
    const auto word = [&](std::uint32_t value) {
        for (auto i = 0U; i < 4; ++i)
            data.push_back(static_cast<std::byte>((value >> (8 * i)) & 255));
    };
    const auto string = [&](std::string_view value) {
        word(static_cast<std::uint32_t>(value.size()));
        const auto bytes = std::as_bytes(std::span { value });
        data.insert(data.end(), bytes.begin(), bytes.end());
    };
    word(gles_abi::program_binary_format);
    // Preserve the original encoding for programs without feedback.
    const bool feedback = !feedback_varyings.empty() ||
                          feedback_mode != gles_abi::interleaved_attribs;
    word(feedback ? 2U : 1U);
    word(1U | (linked_separable ? 2U : 0U));
    string(vertex_source);
    string(fragment_source);
    word(static_cast<std::uint32_t>(attributes.size()));
    for (const auto& [name, location] : attributes) {
        string(name);
        word(location);
    }
    word(static_cast<std::uint32_t>(uniform_blocks.size()));
    for (const auto& block : uniform_blocks) {
        string(block.name);
        word(block.binding);
    }
    word(static_cast<std::uint32_t>(uniforms.size()));
    for (const auto& [location, value] : uniforms) {
        static_cast<void>(location);
        string(value.name);
        word(value.type);
        word(value.components() * value.count);
        for (auto component : value.values)
            word(std::bit_cast<std::uint32_t>(component));
        for (auto component : value.integers)
            word(std::bit_cast<std::uint32_t>(component));
        for (auto component : value.unsigned_values)
            word(component);
    }
    if (feedback) {
        word(feedback_mode);
        word(static_cast<std::uint32_t>(feedback_varyings.size()));
        for (const auto& varying : feedback_varyings)
            string(varying.name);
    }
    word(checksum(data));
    return data;
}

bool GlesProgramState::Program::load_binary(
    std::span<const std::byte> data, BinaryState& saved)
{
    if (data.size() < 36 ||
        checksum(data.first(data.size() - 4)) != Reader { data.last(4) }.word())
        return false;
    Reader in { data.first(data.size() - 4) };
    if (in.word() != gles_abi::program_binary_format)
        return false;
    const auto version = in.word();
    if (version != 1 && version != 2)
        return false;
    const auto flags = in.word();
    if (flags != 1 && flags != 3)
        return false;
    Program candidate;
    candidate.linked_separable = candidate.separable = (flags & 2) != 0;
    candidate.vertex_source = in.string();
    candidate.fragment_source = in.string();
    if ((candidate.vertex_source.empty() &&
            candidate.fragment_source.empty()) ||
        (!candidate.separable && (candidate.vertex_source.empty() ||
                                     candidate.fragment_source.empty())))
        return false;
    const auto entries = [&](auto& map, std::uint32_t limit) {
        auto count = in.word();
        if (count > in.data.size() / 8)
            return false;
        while (count--) {
            auto name = in.string();
            const auto value = in.word();
            if (name.empty() || value >= limit ||
                !map.emplace(std::move(name), value).second)
                return false;
        }
        return in.valid;
    };
    if (!entries(candidate.attributes, gles_abi::maximum_vertex_attributes) ||
        !entries(saved.bindings, gles_abi::uniform_bindings))
        return false;
    auto count = in.word();
    std::size_t remaining = 2 * maximum_uniform_components;
    if (count > remaining)
        return false;
    while (count--) {
        auto name = in.string();
        const auto type = in.word(), size = in.word();
        if (name.empty() || !size || size > remaining ||
            size > in.data.size() / 4)
            return false;
        remaining -= size;
        auto [it, inserted] = saved.values.try_emplace(std::move(name));
        if (!inserted)
            return false;
        it->second.type = type;
        for (auto i = 0U; i < size; ++i)
            it->second.words.push_back(in.word());
    }
    if (version == 2) {
        const auto mode = in.word();
        const auto size = in.word();
        if ((mode != gles_abi::interleaved_attribs &&
                mode != gles_abi::separate_attribs) ||
            size > (mode == gles_abi::separate_attribs
                        ? gles_abi::feedback_bindings : 64U))
            return false;
        candidate.pending_feedback_mode = mode;
        for (auto i = 0U; i < size; ++i)
            candidate.pending_feedback_varyings.push_back(in.string());
    }
    if (!in.valid || !in.data.empty())
        return false;
    candidate.linked = true;
    candidate.shaders = std::move(shaders);
    candidate.bindings = bindings;
    candidate.delete_pending = delete_pending;
    candidate.binary_retrievable_hint = binary_retrievable_hint;
    *this = std::move(candidate);
    return true;
}

void GlesProgramState::Program::restore_values(const BinaryState& saved)
{
    for (auto& block : uniform_blocks) {
        const auto it = saved.bindings.find(block.name);
        if (it != saved.bindings.end())
            block.binding = it->second;
    }
    auto& entries = uniforms.write();
    ++entries.revision;
    for (auto& [location, value] : entries.values) {
        static_cast<void>(location);
        const auto it = saved.values.find(value.name);
        if (it == saved.values.end() || it->second.type != value.type ||
            it->second.words.size() != value.components() * value.count)
            continue;
        value.revision = entries.revision;
        const auto& words = it->second.words;
        if (!value.values.empty())
            std::ranges::transform(words, value.values.begin(),
                [](auto word) { return std::bit_cast<float>(word); });
        else if (!value.integers.empty())
            std::ranges::transform(words, value.integers.begin(),
                [](auto word) { return std::bit_cast<std::int32_t>(word); });
        else
            value.unsigned_values = words;
    }
    refresh_sampled_units();
}
} // namespace ilemu
