// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {

// Link-time adaptation only. Keep the guest source and interface unchanged.
class EglRectangleSource {
    using View = std::string_view;
    static bool word(char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    }

    static std::vector<View> tokens(View source)
    {
        std::vector<View> result;
        for (std::size_t i = 0; i < source.size();) {
            const auto start = i;
            if (source.substr(i, 2) == "//") {
                i = source.find('\n', i + 2);
                continue;
            }
            if (source.substr(i, 2) == "/*") {
                i = source.find("*/", i + 2);
                if (i != View::npos)
                    i += 2;
                continue;
            }
            const char c = source[i++];
            if (c == '"' || c == '\'') {
                while (i < source.size()) {
                    if (source[i++] == c)
                        break;
                    if (source[i - 1] == '\\' && i < source.size())
                        ++i;
                }
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(c)))
                continue;
            if (word(c))
                while (i < source.size() && word(source[i]))
                    ++i;
            result.push_back(source.substr(start, i - start));
        }
        return result;
    }

    std::string prefix_ = "ilemu_rect_";

public:
    EglRectangleSource(View vertex, View fragment)
    {
        // Use one namespace across stages, including user helper functions.
        while (vertex.find(prefix_) != View::npos || fragment.find(prefix_) != View::npos)
            prefix_ += "x";
    }

    std::map<std::string, std::string, std::less<>> uniforms;
    std::set<std::string, std::less<>> hidden;

    std::string lower(View source)
    {
        if (source.find("2DRect") == View::npos)
            return std::string(source);
        const auto t = tokens(source);
        std::vector<std::string> before(t.size()), after(t.size());
        auto replacement = t;
        std::map<View, std::set<std::size_t>> parameters;
        const auto inverse = [&](View name) {
            return prefix_ + "inv_size_" + std::string(name);
        };
        std::size_t first = t.size();
        for (std::size_t i = 0; i + 1 < t.size(); ++i) {
            if (i + 4 < t.size() && t[i] == "#" && t[i + 1] == "extension" &&
                (t[i + 2] == "GL_ARB_texture_rectangle" ||
                    t[i + 2] == "GL_EXT_texture_rectangle" ||
                    t[i + 2] == "GL_APPLE_texture_rectangle") && t[i + 3] == ":") {
                // The host implements this extension through the lowering.
                std::fill_n(replacement.begin() + static_cast<std::ptrdiff_t>(i), 5, View {});
                continue;
            }
            if (t[i] != "sampler2DRect")
                continue;
            replacement[i] = "sampler2D";
            auto start = i;
            while (start && (t[start - 1] == "lowp" || t[start - 1] == "mediump" ||
                              t[start - 1] == "highp" || t[start - 1] == "in" ||
                              t[start - 1] == "const"))
                --start;
            if (!start)
                continue;
            if (t[start - 1] == "uniform") {
                first = std::min(first, start - 1);
                for (auto j = i + 1; j < t.size() && t[j] != ";"; ++j) {
                    if (j != i + 1 && t[j - 1] != ",")
                        continue;
                    auto name = inverse(t[j]);
                    uniforms.emplace(t[j], name);
                    hidden.insert(name);
                    auto declaration = "uniform highp vec2 " + name;
                    if (j + 1 < t.size() && t[j + 1] == "[")
                        while (j + 1 < t.size() && t[j] != "]")
                            declaration += t[++j];
                    before[start - 1] += declaration + ";\n";
                }
            } else if (t[start - 1] == "(" || t[start - 1] == ",") {
                auto open = start - 1;
                std::size_t arg = 0;
                while (open && t[open] != "(") {
                    arg += t[open] == ",";
                    --open;
                }
                if (open < 2)
                    continue;
                first = std::min(first, open - 2);
                parameters[t[open - 1]].insert(arg);
                after[i + 1] += ", highp vec2 " + inverse(t[i + 1]);
            }
        }
        bool projected = false;
        for (std::size_t i = 0; i + 2 < t.size(); ++i) {
            if (t[i + 1] != "(")
                continue;
            const bool proj = t[i] == "texture2DRectProj";
            const bool lookup = proj || t[i] == "texture2DRect";
            const auto fn = parameters.find(t[i]);
            if (!lookup && fn == parameters.end())
                continue;
            std::size_t depth = 0, arg = 0, begin = i + 2;
            std::string scale;
            for (auto j = begin; j < t.size(); ++j) {
                if (t[j] == "(" || t[j] == "[")
                    ++depth;
                else if (depth && (t[j] == ")" || t[j] == "]"))
                    --depth;
                else if (!depth && (t[j] == "," || t[j] == ")")) {
                    if (j == begin)
                        break;
                    if (lookup && !arg) {
                        scale = inverse(t[begin]);
                        for (auto k = begin + 1; k < j; ++k)
                            scale += t[k];
                    } else if (lookup && arg == 1) {
                        replacement[i] = proj ? "texture2DProj" : "texture2D";
                        projected |= proj;
                        before[begin] += proj ? prefix_ + "project(" : "(";
                        before[j] += proj ? ", " + scale + ")" : ") * " + scale;
                        break;
                    } else if (!lookup && fn->second.contains(arg) && j == begin + 1) {
                        before[j] += ", " + inverse(t[begin]);
                    }
                    if (t[j] == ")")
                        break;
                    begin = j + 1;
                    ++arg;
                }
            }
        }
        // Overloading preserves the divisor and evaluates the coordinate once.
        if (projected && first < t.size())
            before[first] +=
                "highp vec3 " + prefix_ + "project(highp vec3 p, highp vec2 s){return vec3(p.xy*s,p.z);}\n"
                "highp vec4 " + prefix_ + "project(highp vec4 p, highp vec2 s){return vec4(p.xy*s,p.zw);}\n";
        std::string result;
        auto cursor = source.data();
        for (std::size_t i = 0; i < t.size(); ++i) {
            result.append(cursor, t[i].data());
            result += before[i];
            result += replacement[i];
            result += after[i];
            cursor = t[i].data() + t[i].size();
        }
        result.append(cursor, source.data() + source.size());
        return result;
    }
};
} // namespace ilemu
