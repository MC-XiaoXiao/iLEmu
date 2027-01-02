// SPDX-License-Identifier: MPL-2.0

#include "llvm_bitstream.hpp"
#include "metal_ir.hpp"

namespace ilemu::metal::bc {
namespace {
    using Wide = uint64_t;
    struct Bits {
        std::span<const uint8_t> bytes;
        size_t position { }, limit = bytes.size() * 8;
        Wide fixed(unsigned width)
        {
            check(width <= 64 && position <= limit && width <= limit - position,
                "truncated bitstream");
            Wide value = 0;
            for (unsigned shift = 0; shift < width;) {
                unsigned bit = position % 8,
                         n = std::min(8 - bit, width - shift);
                value |= Wide((bytes[position / 8] >> bit) & ((1u << n) - 1))
                         << shift;
                shift += n;
                position += n;
            }
            return value;
        }
        Wide vbr(unsigned width)
        {
            check(width >= 2 && width <= 32, "VBR width");
            Wide result = 0, flag = Wide(1) << (width - 1);
            for (unsigned shift = 0; shift < 64; shift += width - 1) {
                auto word = fixed(width);
                auto payload = word & (flag - 1);
                check(payload <= (UINT64_MAX >> shift), "VBR overflow");
                result |= payload << shift;
                if (!(word & flag))
                    return result;
            }
            fail("unterminated VBR");
        }
        void align()
        {
            position = (position + 31) & ~size_t(31);
            check(position <= limit, "block alignment");
        }
    };
    struct Operand {
        unsigned kind;
        Wide value;
    };
    using Abbrev = std::vector<Operand>;
    struct Reader : Bits {
        std::map<Id, std::vector<Abbrev>> inherited;
        size_t budget = 4000000;
        void charge(size_t n)
        {
            check(n <= budget, "bitcode expansion limit");
            budget -= n;
        }
        Abbrev define()
        {
            auto count = vbr(5);
            check(count && count <= 256, "abbreviation size");
            Abbrev a;
            while (count--) {
                if (fixed(1))
                    a.push_back({ 0, vbr(8) });
                else {
                    auto kind = unsigned(fixed(3));
                    check(kind >= 1 && kind <= 5, "abbreviation encoding");
                    auto width = kind <= 2 ? vbr(5) : 0;
                    check(width <= 32, "operand width");
                    a.push_back({ kind, width });
                }
            }
            return a;
        }
        Wide scalar(Operand op)
        {
            switch (op.kind) {
            case 0:
                return op.value;
            case 1:
                return fixed(unsigned(op.value));
            case 2:
                return op.value ? vbr(unsigned(op.value)) : 0;
            case 4:
                return uint8_t(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ012"
                    "3456789._"[fixed(6)]);
            default:
                fail("expected scalar abbreviation");
            }
        }
        Record record(const Abbrev& a)
        {
            Record r;
            check(!a.empty(), "empty abbreviation");
            r.code = Id(scalar(a[0]));
            charge(a.size());
            for (size_t k = 1; k < a.size(); k++) {
                auto op = a[k];
                if (op.kind == 3) {
                    check(k + 2 == a.size(), "array abbreviation");
                    auto n = vbr(6);
                    charge(n);
                    auto item = a[++k];
                    while (n--)
                        r.args.push_back(scalar(item));
                } else if (op.kind == 5) {
                    auto n = vbr(6);
                    align();
                    check(n <= (limit - position) / 8, "truncated blob");
                    r.blob = bytes.subspan(position / 8, n);
                    position += n * 8;
                    align();
                } else
                    r.args.push_back(scalar(op));
            }
            return r;
        }
        Block block(Id id, unsigned width, unsigned depth)
        {
            check(depth <= 32 && width >= 2 && width <= 32,
                "block nesting or width");
            Block result;
            result.id = id;
            auto& base = inherited[id];
            std::vector<Abbrev> local;
            Id target = 0;
            while (position < limit) {
                charge(1);
                auto code = fixed(width);
                if (!code) {
                    align();
                    check(depth && position == limit, "block length mismatch");
                    return result;
                }
                if (code == 1) {
                    auto child = Id(vbr(8));
                    auto bits = unsigned(vbr(4));
                    align();
                    auto words = fixed(32);
                    check(
                        words <= (limit - position) / 32, "invalid block size");
                    size_t end = position + words * 32;
                    if (child == 0 || child == 8 || child == 11 ||
                        child == 12 || child == 14 || child == 15 ||
                        child == 17 || child == 23) {
                        auto parent = limit;
                        limit = end;
                        result.blocks.push_back(block(child, bits, depth + 1));
                        limit = parent;
                    } else
                        position = end;
                    continue;
                }
                if (code == 2) {
                    auto a = define();
                    if (id == 0)
                        inherited[target].push_back(std::move(a));
                    else
                        local.push_back(std::move(a));
                    continue;
                }
                Record r;
                if (code == 3) {
                    r.code = Id(vbr(6));
                    auto n = vbr(6);
                    charge(n);
                    while (n--)
                        r.args.push_back(vbr(6));
                } else {
                    auto i = code - 4;
                    check(
                        i < base.size() + local.size(), "unknown abbreviation");
                    r = record(
                        i < base.size() ? base[i] : local[i - base.size()]);
                }
                if (id == 0 && r.code == 1)
                    target = Id(r.args.at(0));
                else
                    result.records.push_back(std::move(r));
            }
            check(!depth, "missing END_BLOCK");
            return result;
        }
    };
}
Block read(std::span<const uint8_t> bytes)
{
    check(bytes.size() <= 128 * 1024 * 1024, "bitcode size");
    Reader r { { bytes }, { } };
    check(r.fixed(32) == 0xdec04342, "missing LLVM BC magic");
    return r.block(UINT32_MAX, 2, 0);
}
std::vector<uint32_t> string_lengths(std::span<const uint8_t> bytes, size_t n)
{
    Bits r { bytes };
    check(n <= 1000000, "metadata string count");
    Words lengths;
    while (n--)
        lengths.push_back(Id(r.vbr(6)));
    return lengths;
}
}
