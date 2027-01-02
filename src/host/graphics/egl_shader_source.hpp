// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace ilemu::egl_shader {

inline std::size_t line_end(std::string_view source)
{
    auto end = source.find('\n');
    while (end != source.npos) {
        const auto last = end && source[end - 1] == '\r' ? end - 1 : end;
        if (!last || source[last - 1] != '\\')
            return end + 1;
        end = source.find('\n', end + 1);
    }
    return source.size();
}

// Preserve offsets/newlines while excluding comments from source matching.
inline std::string mask_comments(std::string_view source)
{
    std::string result { source };
    for (std::size_t offset = 0; offset + 1U < source.size();) {
        const auto pair = source.substr(offset, 2U);
        if (pair != "//" && pair != "/*") {
            ++offset;
            continue;
        }
        auto end = pair == "//" ? offset + line_end(source.substr(offset))
                                : source.find("*/", offset + 2U);
        if (end == source.npos)
            end = source.size();
        else if (pair == "/*")
            end += 2U;
        for (; offset < end; ++offset)
            if (result[offset] != '\n')
                result[offset] = ' ';
    }
    return result;
}

inline std::string_view word(std::string_view& line)
{
    const auto start = line.find_first_not_of(" \t\r\n\v\f");
    if (start == line.npos)
        return {};
    line.remove_prefix(start);
    std::size_t n = 0;
    while (n < line.size() && (std::isalnum(static_cast<unsigned char>(line[n])) || line[n] == '_'))
        ++n;
    const auto token = line.substr(0, n);
    line.remove_prefix(n);
    return token;
}

struct Line {
    std::string_view text, directive, args;
    bool code {};
};

inline Line take_line(std::string_view& source)
{
    const auto text = source.substr(0, line_end(source));
    source.remove_prefix(text.size());
    const auto first = text.find_first_not_of(" \t\r\n\v\f");
    if (first == text.npos || text[first] != '#')
        return { text, {}, {}, first != text.npos };
    auto args = text.substr(first + 1);
    const auto directive = word(args);
    return { text, directive, args };
}

// Return an empty string when the original source can go straight to GLES.
// Run after all lowering, since even a generated uniform can precede a guest
// extension. Leave guard evaluation to the host GLSL preprocessor.
inline std::string order_directives(std::string_view source)
{
    if (source.find("extension") == source.npos &&
        (source.starts_with("#version") || source.find("version") == source.npos))
        return {};
    auto body = mask_comments(source);
    const auto blank = [&](std::string_view line) {
        const auto offset = static_cast<std::size_t>(line.data() - body.data());
        for (std::size_t i = 0; i < line.size(); ++i)
            if (line[i] != '\n')
                body[offset + i] = ' ';
    };
    std::string_view remaining = body;
    std::string version;
    std::size_t depth = 0, last_extension = 0, open_guards = 0;
    bool code = false, guarded = false, move_version = false;
    while (!remaining.empty()) {
        const auto line = take_line(remaining);
        const auto key = line.directive;
        code |= line.code;
        if (key == "version" && !depth && version.empty()) {
            const auto start = line.text.find('#');
            move_version = line.text.data() != body.data() || start != 0;
            version = line.text.substr(start);
            blank(line.text);
        } else if (key == "if" || key == "ifdef" || key == "ifndef") {
            ++depth;
        } else if (key == "endif" && depth) {
            --depth;
        } else if (key == "extension") {
            guarded |= depth != 0;
            if (code) {
                last_extension = body.size() - remaining.size();
                open_guards = depth;
            }
        }
    }
    if (!last_extension && !move_version)
        return {};

    // Unconditional extensions can move as a group. For conditional ones,
    // replay the directives through the last extension with the same line
    // numbers, then undo guest defines before compiling the original body.
    std::string prefix = version, cleanup;
    if (guarded)
        prefix += "#line 1\n";
    remaining = std::string_view(body).substr(0, last_extension);
    while (!remaining.empty()) {
        auto line = take_line(remaining);
        const auto key = line.directive;
        if (key == "extension") {
            prefix += line.text;
            blank(line.text);
        } else if (guarded) {
            if (key == "define") {
                const auto name = word(line.args);
                if (!name.empty() && !name.starts_with("GL_") && !name.starts_with("__"))
                    cleanup.append("#undef ").append(name).append("\n");
            }
            if (key == "define" || key == "undef" || key == "line" || key == "if" ||
                key == "ifdef" || key == "ifndef" || key == "elif" || key == "else" || key == "endif")
                prefix += line.text;
            else
                prefix.append(static_cast<std::size_t>(std::ranges::count(line.text, '\n')), '\n');
        }
    }
    if (!prefix.ends_with('\n'))
        prefix += '\n';
    for (; open_guards; --open_guards)
        prefix += "#endif\n";
    prefix += cleanup;
    prefix += "#line 1\n";
    prefix += body;
    return prefix;
}

} // namespace ilemu::egl_shader
