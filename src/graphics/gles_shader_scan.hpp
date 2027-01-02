// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "graphics/gles_program_interface_profile.hpp"
#include <cctype>
#include <memory>
#include <string>
#include <string_view>

namespace ilemu::shader {

inline constexpr std::size_t cache_capacity = 128;
inline constexpr std::size_t max_source_bytes = 8192;
std::shared_ptr<const GlesProgramInterfaceProfile> cached_profile(
    std::string_view vertex, std::string_view fragment);
GlesFilterProfile analyze_filter(
    std::string_view vertex, std::string_view uncommented);

// Textual contracts historically delete comments without inserting a separator.
// The declaration tokenizer separately treats comments as token boundaries.
inline std::string strip_comments(std::string_view source)
{
    std::string result;
    result.reserve(source.size());
    bool no_more_closers = false;
    while (!source.empty()) {
        const auto slash = source.find('/');
        result.append(source.substr(0, slash));
        if (slash == source.npos)
            break;
        source.remove_prefix(slash);
        if (source.starts_with("//")) {
            const auto newline = source.find('\n');
            if (newline == source.npos)
                break;
            source.remove_prefix(newline);
            continue;
        }
        if (!no_more_closers && source.starts_with("/*")) {
            const auto end = source.find("*/", 2);
            if (end != source.npos) {
                source.remove_prefix(end + 2);
                continue;
            }
            // Preserve an unterminated opener, but still strip later // lines.
            no_more_closers = true;
        }
        result += '/';
        source.remove_prefix(1);
    }
    return result;
}

// A cheap copy is a checkpoint for optional grammar productions. Keep raw
// punctuation separate from whitespace-tolerant tokens (e.g. ".rgb").
struct Cursor {
    std::string_view rest;

    bool take(std::string_view literal)
    {
        if (!rest.starts_with(literal))
            return false;
        rest.remove_prefix(literal.size());
        return true;
    }

    bool spaces()
    {
        const auto size = rest.size();
        while (!rest.empty() &&
               std::isspace(static_cast<unsigned char>(rest.front())))
            rest.remove_prefix(1);
        return rest.size() != size;
    }

    bool token(std::string_view literal)
    {
        spaces();
        return take(literal);
    }

    std::string_view word()
    {
        const auto input = rest;
        while (!rest.empty() &&
               (rest.front() == '_' ||
                   std::isalnum(static_cast<unsigned char>(rest.front()))))
            rest.remove_prefix(1);
        return input.substr(0, input.size() - rest.size());
    }

    bool precision()
    {
        auto trial = *this;
        if (!(trial.take("highp") || trial.take("mediump") ||
                trial.take("lowp")) ||
            !trial.spaces())
            return false;
        *this = trial;
        return true;
    }

    std::string_view typed_name(std::string_view type)
    {
        spaces();
        precision();
        return take(type) && spaces() ? word() : std::string_view { };
    }

    bool number(std::string_view digit)
    {
        if (!token(digit))
            return false;
        if (take("."))
            while (take("0")) { }
        return true;
    }
};

} // namespace ilemu::shader
