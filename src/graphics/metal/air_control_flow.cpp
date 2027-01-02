// SPDX-License-Identifier: MPL-2.0

#include "metal_ir.hpp"
#include <algorithm>
#include <set>

namespace ilemu::metal {
namespace {
    // AIR follows LLVM's block numbering, which need not be a dominance
    // order. Keep SSA ids stable while adding Vulkan's structured exits.
    struct Graph {
        MetalIR& ir;
        std::vector<Words> blocks;
        std::map<Id, Id> loops;

        explicit Graph(MetalIR& module)
            : ir(module)
            , blocks(module.labels + 1)
        {
            Id current = 0;
            for (Id id = 1; id <= ir.code.size(); ++id) {
                const auto& ins = ir.code[id - 1];
                if (ins.op == Op::Label)
                    current = ins.args.at(0);
                blocks.at(current).push_back(id);
            }
        }
        std::span<Id> successors(Id block)
        {
            const auto& ids = blocks.at(block);
            check(!ids.empty(), "empty AIR block");
            auto& ins = ir.code.at(ids.back() - 1);
            if (ins.op == Op::Jump)
                return ins.args;
            if (ins.op == Op::Branch)
                return std::span(ins.args).subspan(1);
            check(ins.op == Op::Return || ins.op == Op::Discard ||
                      ins.op == Op::Unreachable,
                "missing AIR terminator");
            return { };
        }
        Words order()
        {
            Words postorder, stack { 0 };
            std::vector<unsigned char> state(blocks.size());
            state[0] = 1;
            while (!stack.empty()) {
                const auto node = stack.back();
                for (auto next : successors(node)) {
                    if (state.at(next) == 1)
                        loops[next] = node;
                    if (!state[next]) {
                        state[next] = 1;
                        stack.push_back(next);
                        break;
                    }
                }
                if (stack.back() == node) {
                    state[node] = 2;
                    postorder.push_back(node);
                    stack.pop_back();
                }
            }
            check(postorder.size() == blocks.size(), "unreachable AIR block");
            std::ranges::reverse(postorder);
            return postorder;
        }
        // Redirect a group of incoming edges through one new block.
        // Combine only those inputs of each phi that cross the split.
        Id split(const std::set<Id>& from, Id target)
        {
            const auto label = ++ir.labels;
            auto& block = blocks.emplace_back();
            block.push_back(ir.emit(Op::Label, { }, { label }));
            for (auto b : from)
                for (auto& next : successors(b))
                    if (next == target)
                        next = label;
            for (auto id : blocks.at(target)) {
                const auto& ins = ir.code.at(id - 1);
                if (ins.op != Op::Phi)
                    continue;
                Words keep, moved;
                for (size_t i = 0; i < ins.args.size(); i += 2) {
                    const auto pred = ins.args.at(i + 1);
                    auto& group = from.contains(pred) ? moved : keep;
                    group.insert(group.end(), { ins.args[i], pred });
                }
                check(!moved.empty(), "missing AIR phi predecessor");
                Id v = moved.front();
                if (moved.size() > 2) {
                    v = ir.emit(Op::Phi, ins.type, std::move(moved));
                    block.push_back(v);
                }
                keep.insert(keep.end(), { v, label });
                ir.code[id - 1].args = std::move(keep);
            }
            block.push_back(ir.emit(Op::Jump, { }, { target }));
            return label;
        }
        // A loop header may select between two paths inside its body.
        // SPIR-V needs separate loop and selection headers in this case.
        Id move_branch(Id head)
        {
            const auto label = ++ir.labels;
            for (auto next : successors(head)) {
                for (auto id : blocks.at(next)) {
                    auto& ins = ir.code.at(id - 1);
                    if (ins.op == Op::Phi)
                        for (size_t i = 1; i < ins.args.size(); i += 2)
                            if (ins.args[i] == head)
                                ins.args[i] = label;
                }
            }
            const auto branch = blocks.at(head).back();
            blocks.at(head).back() = ir.emit(Op::Jump, { }, { label });
            blocks.push_back({ ir.emit(Op::Label, { }, { label }), branch });
            return label;
        }
        void run()
        {
            auto sorted = order();
            std::vector<Words> predecessors(blocks.size());
            for (auto node : sorted)
                for (auto next : successors(node))
                    predecessors[next].push_back(node);
            std::map<Id, std::set<Id>> members;
            std::map<Id, Id> merges;
            std::set<Id> latches;
            for (auto [head, tail] : loops) {
                auto& loop = members[head];
                loop.insert(head);
                Words todo { tail };
                while (!todo.empty()) {
                    auto n = todo.back();
                    todo.pop_back();
                    if (!loop.insert(n).second)
                        continue;
                    const auto& incoming = predecessors.at(n);
                    todo.insert(todo.end(), incoming.begin(), incoming.end());
                }
                for (auto n : loop)
                    for (auto next : successors(n))
                        if (!loop.contains(next)) {
                            check(
                                !merges.contains(head) || merges[head] == next,
                                "multiple AIR loop exits");
                            merges[head] = next;
                            latches.insert(n);
                        }
                check(merges.contains(head), "missing AIR loop exit");
                latches.insert(tail);
            }
            for (auto [head, tail] : loops) {
                if (latches.contains(head) || successors(head).size() != 2)
                    continue;
                const auto selection = move_branch(head);
                for (auto& [_, loop] : members)
                    if (loop.contains(head))
                        loop.insert(selection);
                for (auto next : successors(selection))
                    std::ranges::replace(predecessors[next], head, selection);
                predecessors.push_back({ head });
            }
            if (blocks.size() != sorted.size())
                sorted = order();
            // Walk the forward edges of each selection. Its first common
            // successor in reverse postorder is the join. A discarded arm
            // can terminate without reaching the other arm.
            auto reachable = [&](Id begin, Id stop = UINT32_MAX) {
                std::set<Id> seen;
                Words todo { begin };
                while (!todo.empty()) {
                    const auto n = todo.back();
                    todo.pop_back();
                    if (n == stop || !seen.insert(n).second)
                        continue;
                    for (auto next : successors(n))
                        if (!loops.contains(next) || loops.at(next) != n)
                            todo.push_back(next);
                }
                return seen;
            };
            for (auto n : sorted) {
                auto out = successors(n);
                if (out.size() != 2 || loops.contains(n) || latches.contains(n))
                    continue;
                auto a = reachable(out[0]), b = reachable(out[1]);
                auto join = std::ranges::find_if(sorted,
                    [&](Id v) { return a.contains(v) && b.contains(v); });
                const auto end =
                    join == sorted.end()
                        ? (successors(out[0]).empty() ? out[1] : out[0])
                        : *join;
                merges[n] = end;
                members[n] = reachable(n, end);
            }
            // Each merge belongs to one construct and must be dominated by
            // that construct, including when a path bypasses a selection.
            Words shared;
            std::set<Id> used;
            for (auto n : sorted) {
                if (!merges.contains(n))
                    continue;
                const auto& region = members.at(n);
                const auto& incoming = predecessors.at(merges.at(n));
                if (!used.insert(merges.at(n)).second ||
                    std::ranges::any_of(incoming,
                        [&](Id pred) { return !region.contains(pred); }))
                    shared.push_back(n);
            }
            // Split outer exits first. Nested constructs that target the
            // same join must now split their inputs from the new phi.
            for (auto n : shared) {
                const auto end = merges.at(n);
                const auto& region = members.at(n);
                const auto label = split(region, end);
                for (auto inner : region)
                    if (merges.contains(inner) && merges.at(inner) == end)
                        merges[inner] = label;
            }
            for (auto [head, end] : merges) {
                Id marker;
                if (loops.contains(head)) {
                    auto tail = loops.at(head);
                    auto cont = head == tail ? head : split({ tail }, head);
                    marker = ir.emit(Op::Loop, { }, { end, cont });
                } else
                    marker = ir.emit(Op::Merge, { }, { end });
                auto& ids = blocks.at(head);
                ids.insert(ids.end() - 1, marker);
            }
            for (auto n : order()) {
                const auto& ids = blocks.at(n);
                ir.schedule.insert(ir.schedule.end(), ids.begin(), ids.end());
            }
        }
    };
}
void structure_air_branches(MetalIR& ir)
{
    if (ir.labels)
        Graph(ir).run();
}
}
