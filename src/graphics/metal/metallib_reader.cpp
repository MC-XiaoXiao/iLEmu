// SPDX-License-Identifier: MPL-2.0

#include "metal_ir.hpp"
#include <algorithm>
#include <mutex>

namespace ilemu {
namespace {
    using namespace metal;
    using Bytes = std::span<const uint8_t>;
    Bytes slice(Bytes bytes, uint64_t offset, uint64_t length)
    {
        check(offset <= bytes.size() && length <= bytes.size() - offset,
            "metallib section exceeds input");
        return bytes.subspan(size_t(offset), size_t(length));
    }
    uint64_t integer(Bytes bytes, size_t offset, size_t size = 8)
    {
        auto field = slice(bytes, offset, size);
        uint64_t value = 0;
        for (auto it = field.rbegin(); it != field.rend(); it++)
            value = (value << 8) | *it;
        return value;
    }
    std::string_view text(Bytes bytes)
    {
        return { reinterpret_cast<const char*>(bytes.data()), bytes.size() };
    }
    Bytes unwrap(Bytes bytes)
    {
        if (integer(bytes, 0, 4) == 0x0b17c0de) {
            auto off = integer(bytes, 8, 4), size = integer(bytes, 12, 4);
            check(off >= 20, "invalid LLVM wrapper");
            bytes = slice(bytes, off, size);
        }
        check(integer(bytes, 0, 4) == 0xdec04342, "expected LLVM bitcode");
        return bytes;
    }
    struct Entry {
        std::string name;
        std::optional<Stage> stage;
        uint64_t offset { }, size { };
    };
    Entry tags(Bytes bytes, size_t& cursor)
    {
        Entry e;
        auto length = integer(bytes, cursor, 4);
        cursor += 4;
        check(length >= 4 && length <= bytes.size() - cursor + 4,
            "function record length");
        auto start = cursor;
        while (true) {
            auto tag = text(slice(bytes, cursor, 4));
            cursor += 4;
            if (tag == "ENDT")
                break;
            auto n = integer(bytes, cursor, 2);
            cursor += 2;
            auto data = slice(bytes, cursor, n);
            cursor += n;
            if (tag == "NAME") {
                check(!data.empty() && !data.back(), "invalid function name");
                e.name = text(data.first(data.size() - 1));
            } else if (tag == "TYPE") {
                check(n == 1 && data[0] <= 2, "unsupported shader type");
                e.stage = static_cast<Stage>(data[0]);
            } else if (tag == "HASH")
                check(n == 32, "invalid function hash length");
            else if (tag == "MDSZ")
                e.size = integer(data, 0);
            else if (tag == "OFFT")
                e.offset = integer(data, 16);
            else if (tag == "VERS")
                check(n == 8, "invalid version tag");
            check(cursor - start <= length, "tag overrun");
        }
        check(!e.name.empty() && e.stage && cursor - start <= length + 4,
            "invalid function record");
        return e;
    }
}

struct MetalLibrary::Archive {
    std::vector<uint8_t> bitcode;
    struct Module {
        size_t offset, size;
        std::optional<MetalFunction> compiled;
    };
    std::vector<Module> modules;
    std::mutex mutex;
};

const MetalFunction& MetalLibrary::function(std::string_view name) const
{
    auto it = std::ranges::find(functions, name, &MetalFunction::name);
    if (it == functions.end())
        fail("unknown function " + std::string(name));
    if (!archive)
        return *it;
    std::lock_guard lock(archive->mutex);
    auto& module = archive->modules.at(size_t(it - functions.begin()));
    if (!module.compiled) {
        auto code = slice(archive->bitcode, module.offset, module.size);
        auto lib = decode_air(code, it->name, it->stage);
        check(lib.functions.size() == 1, "missing archive entry");
        module.compiled.emplace(std::move(lib.functions.front()));
    }
    return *module.compiled;
}

MetalLibrary MetalShaderTranslator::parse_metallib(
    std::span<const uint8_t> bytes) const
{
    if (text(slice(bytes, 0, 4)) != "MTLB")
        return decode_air(unwrap(bytes));
    auto version = integer(bytes, 6, 2);
    check(version == 1 || version == 2, "unsupported metallib version");
    auto total = integer(bytes, 16);
    check(total >= 88 && total <= bytes.size(), "invalid archive length");
    bytes = bytes.first(size_t(total));
    for (size_t i = 24; i < 88; i += 16)
        slice(bytes, integer(bytes, i), integer(bytes, i + 8));
    auto begin = integer(bytes, 24), size = integer(bytes, 32);
    auto bitcode = slice(bytes, integer(bytes, 72), integer(bytes, 80));
    // Some writers exclude the count and section terminator from the size.
    auto functions =
        slice(bytes, begin, std::min<uint64_t>(bytes.size() - begin, size + 8));
    auto count = integer(functions, 0, 4);
    check(count && count <= 65536, "function count");
    size_t cursor = 4;
    std::vector<Entry> entries;
    for (size_t i = 0; i < count; i++)
        entries.push_back(tags(functions, cursor));
    MetalLibrary lib;
    lib.archive = std::make_shared<MetalLibrary::Archive>();
    lib.archive->bitcode.assign(bitcode.begin(), bitcode.end());
    for (size_t i = 0; i < entries.size(); i++) {
        auto& e = entries[i];
        auto end =
            i + 1 < entries.size() ? entries[i + 1].offset : bitcode.size();
        if (!e.size) {
            check(end >= e.offset, "bitcode order");
            e.size = end - e.offset;
        }
        auto code = unwrap(slice(bitcode, e.offset, e.size));
        lib.archive->modules.push_back(
            { size_t(code.data() - bitcode.data()), code.size(), { } });
        auto& entry = lib.functions.emplace_back();
        entry.name = std::move(e.name);
        entry.stage = *e.stage;
    }
    return lib;
}
}
