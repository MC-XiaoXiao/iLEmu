// SPDX-License-Identifier: MPL-2.0
#include "arm64_metal_internal.hpp"
#include <cctype>
#include <charconv>

namespace ilemu::metal_runtime {
namespace {
    // Keep the original source outside parameter lists. Skip comments and
    // directives just as the MSL front end does.
    Name token(Name& input)
    {
        while (!input.empty()) {
            if (input.starts_with("//") || input.front() == '#') {
                input.remove_prefix(std::min(input.size(), input.find('\n')));
            } else if (input.starts_with("/*")) {
                auto end = input.find("*/", 2);
                check(end != Name::npos);
                input.remove_prefix(end + 2);
            } else if (std::isspace(
                           static_cast<unsigned char>(input.front()))) {
                input.remove_prefix(1);
            } else {
                size_t length = 0;
                while (length < input.size() &&
                       (input[length] == '_' ||
                           std::isalnum(
                               static_cast<unsigned char>(input[length]))))
                    ++length;
                auto result = input.substr(0, std::max(size_t(1), length));
                input.remove_prefix(result.size());
                return result;
            }
        }
        return { };
    }
    unsigned stride(Name type)
    {
        unsigned lanes = 1;
        if (type.ends_with('2') || type.ends_with('3') || type.ends_with('4')) {
            lanes = type.back() == '2' ? 2 : 4;
            type.remove_suffix(1);
        }
        check(type == "uint" || type == "int" || type == "float" ||
                  type == "half",
            "Unsupported threadgroup type");
        return lanes * (type == "half" ? 2u : 4u);
    }
}
WorkgroupSource::WorkgroupSource(Name msl)
{
    Name input = msl;
    const char* copied = msl.data();
    while (!input.empty()) {
        if (token(input) != "kernel")
            continue;
        if (token(input) != "void")
            continue;
        auto kernel = token(input);
        check(token(input) == "(");
        std::vector<std::vector<Name>> args(1);
        int depth = 1;
        while (depth) {
            auto t = token(input);
            check(!t.empty() && args.size() <= 256 && args.back().size() < 256);
            if (t == "(")
                ++depth;
            if (t == ")" && --depth == 0)
                break;
            if (t == "," && depth == 1)
                args.emplace_back();
            else
                args.back().push_back(t);
        }
        auto body = token(input);
        check(body == "{");
        std::vector<Bound> local;
        std::string preamble, parameters;
        for (auto& a : args) {
            if (a.empty())
                continue;
            if (a.front() != "threadgroup") {
                if (!parameters.empty())
                    parameters += ", ";
                parameters.append(
                    a.front().data(), a.back().data() + a.back().size());
                continue;
            }
            // threadgroup T *name [[threadgroup(index)]]
            check(a.size() == 12 && a[2] == "*" && a[4] == "[" && a[5] == "[" &&
                  a[6] == "threadgroup" && a[7] == "(" && a[9] == ")" &&
                  a[10] == "]" && a[11] == "]");
            unsigned index { };
            auto end = a[8].data() + a[8].size();
            auto parsed = std::from_chars(a[8].data(), end, index);
            check(parsed.ec == std::errc { } && parsed.ptr == end &&
                  index < Lengths { }.size());
            preamble += "threadgroup ";
            preamble += a[1];
            preamble += ' ';
            preamble += a[3];
            preamble += '[';
            local.push_back(
                { preamble.size(), std::string(kernel), index, stride(a[1]) });
            preamble += "1];";
        }
        if (local.empty())
            continue;
        source.append(copied, kernel.data() + kernel.size());
        source += '(';
        source += parameters;
        source += "){";
        for (auto& bound : local) {
            bound.position += source.size();
            bounds.push_back(std::move(bound));
        }
        source += preamble;
        copied = body.data() + 1;
    }
    if (!bounds.empty())
        source.append(copied, msl.data() + msl.size());
}

std::string WorkgroupSource::specialize(
    Name kernel, const Lengths& lengths) const
{
    std::string result;
    size_t copied = 0;
    Word total = 0;
    for (auto& bound : bounds) {
        if (bound.kernel != kernel)
            continue;
        auto bytes = lengths.at(bound.index);
        check(bytes >= bound.stride && bytes <= 32768 - total,
            "Invalid threadgroup allocation");
        total += bytes;
        result.append(source, copied, bound.position - copied);
        result += std::to_string(bytes / bound.stride);
        copied = bound.position + 1;
    }
    if (copied)
        result.append(source, copied);
    return result;
}

MetalHandle Object::specialize(const Lengths& lengths)
{
    if (!workgroups)
        return handle;
    if (auto it = variants.find(lengths); it != variants.end())
        return it->second;
    auto source = workgroups->specialize(function.name, lengths);
    if (source.empty())
        return handle;
    auto compiled = host->compile_msl(source);
    auto pipeline =
        host->link_compute_pipeline(compiled.function(function.name));
    auto variant = host->create_compute_pipeline(pipeline);
    variants.emplace(lengths, variant);
    return variant;
}
}
