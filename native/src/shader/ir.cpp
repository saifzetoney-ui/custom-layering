#include "shader/ir.h"

#include <algorithm>
#include <array>
#include <format>
#include <string_view>

namespace xc::shader::ir {

namespace {

using rdna2::Flow;
using rdna2::Instruction;
using rdna2::kRegCount;

std::string describe(const Instruction& ins, const char* what) {
    const char* name = rdna2::mnemonic(ins.encoding, ins.opcode);
    return std::format("{}: {}", name ? name : rdna2::encoding_name(ins.encoding), what);
}

// Cooper, Harvey and Kennedy, "A Simple, Fast Dominance Algorithm".
void dominators(std::vector<Block>& blocks) {
    const std::size_t n = blocks.size();
    std::vector<std::uint32_t> order;  // reverse postorder
    std::vector<std::uint32_t> rpo(n, kNone);
    {
        std::vector<std::uint8_t> state(n, 0);
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{0u, 0u}};
        state[0] = 1;
        while (!stack.empty()) {
            auto& [block, next] = stack.back();
            if (next < blocks[block].succs.size()) {
                const std::uint32_t succ = blocks[block].succs[next++];
                if (!state[succ]) state[succ] = 1, stack.push_back({succ, 0});
                continue;
            }
            order.push_back(block);
            stack.pop_back();
        }
        std::reverse(order.begin(), order.end());
        for (std::uint32_t i = 0; i < order.size(); ++i) rpo[order[i]] = i;
    }
    for (auto& block : blocks) block.idom = kNone;
    blocks[0].idom = 0;
    const auto intersect = [&](std::uint32_t a, std::uint32_t b) {
        while (a != b) {
            while (rpo[a] > rpo[b]) a = blocks[a].idom;
            while (rpo[b] > rpo[a]) b = blocks[b].idom;
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t i = 1; i < order.size(); ++i) {
            Block& block = blocks[order[i]];
            std::uint32_t idom = kNone;
            for (std::uint32_t pred : block.preds) {
                if (blocks[pred].idom == kNone) continue;
                idom = idom == kNone ? pred : intersect(pred, idom);
            }
            if (idom != block.idom) block.idom = idom, changed = true;
        }
    }
}

// Pre/post numbering of the dominator tree, for O(1) dominance queries.
struct DomTree {
    std::vector<std::vector<std::uint32_t>> children;
    std::vector<std::uint32_t> pre, post;

    explicit DomTree(const std::vector<Block>& blocks)
        : children(blocks.size()), pre(blocks.size()), post(blocks.size()) {
        for (std::uint32_t b = 1; b < blocks.size(); ++b) children[blocks[b].idom].push_back(b);
        std::uint32_t clock = 0;
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{0u, 0u}};
        pre[0] = clock++;
        while (!stack.empty()) {
            auto& [block, next] = stack.back();
            if (next < children[block].size()) {
                const std::uint32_t child = children[block][next++];
                pre[child] = clock++;
                stack.push_back({child, 0});
                continue;
            }
            post[block] = clock++;
            stack.pop_back();
        }
    }
    bool dominates(std::uint32_t a, std::uint32_t b) const { return pre[a] <= pre[b] && post[b] <= post[a]; }
};

bool named(const Instruction& ins, std::string_view name) {
    const char* m = rdna2::mnemonic(ins.encoding, ins.opcode);
    return m && name == m;
}

// The byte target of a long jump ending at `all[i]` (an s_setpc_b64), or -1.
std::int64_t long_jump(const std::vector<Instruction>& all, std::size_t i) {
    if (i < 3) return -1;
    const Instruction &pc = all[i - 3], &low = all[i - 2], &high = all[i - 1], &set = all[i];
    const std::uint32_t r = set.src0;
    if (!named(pc, "s_getpc_b64") || pc.dst != r || r + 1 > 105) return -1;
    const bool add = named(low, "s_add_u32") && named(high, "s_addc_u32");
    const bool sub = named(low, "s_sub_u32") && named(high, "s_subb_u32");
    if (!(add || sub) || low.dst != r || low.src0 != r || !low.has_literal || low.src1 != rdna2::kLiteral) return -1;
    if (high.dst != r + 1 || high.src0 != r + 1 || high.src1 != 128) return -1;  // + 0 and the carry
    const std::int64_t base = static_cast<std::int64_t>(pc.offset) + 4;  // s_getpc_b64 gives the next instruction's address
    return add ? base + low.literal : base - low.literal;
}

}  // namespace

bool lift(std::span<const std::uint32_t> words, const Options& options, Program& out, Error& error) {
    const bool wave64 = options.wave64;
    const std::uint16_t vgprs = options.vgprs;
    out = Program{};
    out.wave64 = wave64;
    out.vgprs = vgprs;
    const std::vector<Instruction> all = rdna2::decode_all(words);
    // Control flow of each instruction, with long jumps and the fetch call resolved.
    std::vector<Flow> flows(all.size());
    std::vector<std::int64_t> jump_to(all.size(), -1);
    for (std::size_t i = 0; i < all.size(); ++i) {
        flows[i] = rdna2::flow(all[i]);
        if (flows[i] == Flow::Jump || flows[i] == Flow::Branch) jump_to[i] = rdna2::branch_target(all[i]);
        if (flows[i] != Flow::Indirect) continue;
        if (named(all[i], "s_setpc_b64")) {
            if (const std::int64_t to = long_jump(all, i); to >= 0) flows[i] = Flow::Jump, jump_to[i] = to;
        } else if (options.fetch_call && named(all[i], "s_swappc_b64")) {
            flows[i] = Flow::Next;
        }
    }
    std::vector<std::uint32_t> at_offset(words.size() + 1, kNone);
    for (std::uint32_t i = 0; i < all.size(); ++i) at_offset[all[i].offset / 4] = i;
    const auto fail = [&](const Instruction& ins, std::string what) {
        error = {ins.offset, std::move(what)};
        return false;
    };
    if (all.empty()) return error = {0, "empty program"}, false;

    // Reachable instructions, their operands, and block leaders.
    std::vector<std::uint8_t> reached(all.size(), 0), leader(all.size(), 0);
    std::vector<std::uint32_t> target(all.size(), kNone);
    std::vector<rdna2::Operands> operands(all.size());
    std::vector<std::uint32_t> work{0};
    reached[0] = leader[0] = 1;
    const auto reach = [&](std::uint32_t i) {
        if (!reached[i]) reached[i] = 1, work.push_back(i);
    };
    while (!work.empty()) {
        const std::uint32_t i = work.back();
        work.pop_back();
        const Instruction& ins = all[i];
        operands[i] = rdna2::operands(ins, wave64, vgprs);
        if (operands[i].unsupported) return fail(ins, describe(ins, operands[i].unsupported));
        const Flow flow = flows[i];
        if (flow == Flow::Indirect) return fail(ins, describe(ins, "indirect control flow"));
        if (named(ins, "s_swappc_b64"))
            for (const rdna2::Span& span : options.fetch_writes) operands[i].write(span.first, span.count);
        if (operands[i].unsupported) return fail(ins, describe(ins, operands[i].unsupported));
        if (flow == Flow::Jump || flow == Flow::Branch) {
            const std::int64_t to = jump_to[i];
            if (to < 0 || to % 4 || static_cast<std::size_t>(to / 4) >= words.size() || at_offset[to / 4] == kNone)
                return fail(ins, describe(ins, "branch target outside the program"));
            target[i] = at_offset[to / 4];
            leader[target[i]] = 1;
            reach(target[i]);
        }
        if (flow == Flow::Next || flow == Flow::Branch) {
            if (i + 1 >= all.size()) return fail(ins, describe(ins, "execution runs past the program"));
            reach(i + 1);
        }
        if (flow != Flow::Next && i + 1 < all.size()) leader[i + 1] = 1;
    }

    // Compact code, blocks in code order.
    std::vector<std::uint32_t> compact(all.size(), kNone), block_at(all.size(), kNone);
    // A loop back to the first instruction gets an empty entry block in front,
    // so the entry has no predecessors and the loop header can hold phis.
    const bool entry_loop = std::find(target.begin(), target.end(), 0u) != target.end();
    if (entry_loop) out.blocks.push_back(Block{});
    for (std::uint32_t i = 0; i < all.size(); ++i) {
        if (!reached[i]) continue;
        const bool starts = leader[i] || i == 0 || !reached[i - 1] || flows[i - 1] != Flow::Next;
        if (starts) {
            Block block;
            block.begin = static_cast<std::uint32_t>(out.code.size());
            out.blocks.push_back(block);
        }
        compact[i] = static_cast<std::uint32_t>(out.code.size());
        block_at[i] = static_cast<std::uint32_t>(out.blocks.size() - 1);
        out.code.push_back(all[i]);
        out.blocks.back().end = static_cast<std::uint32_t>(out.code.size());
    }
    std::vector<std::uint32_t> original(out.code.size());
    for (std::uint32_t i = 0; i < all.size(); ++i)
        if (compact[i] != kNone) original[compact[i]] = i;
    for (std::uint32_t b = 0; b < out.blocks.size(); ++b) {
        Block& block = out.blocks[b];
        if (block.begin == block.end) {
            block.exit = Exit::Fall, block.succs = {b + 1};
            continue;
        }
        const std::uint32_t last = original[block.end - 1];
        switch (flows[last]) {
            case Flow::End: block.exit = Exit::End; break;
            case Flow::Jump: block.exit = Exit::Jump, block.succs = {block_at[target[last]]}; break;
            case Flow::Branch: {
                const std::uint32_t taken = block_at[target[last]], fall = block_at[last + 1];
                if (taken == fall) block.exit = Exit::Jump, block.succs = {taken};  // redundant branch
                else block.exit = Exit::Branch, block.succs = {taken, fall};
                break;
            }
            default: block.exit = Exit::Fall, block.succs = {block_at[last + 1]}; break;
        }
    }
    for (std::uint32_t b = 0; b < out.blocks.size(); ++b)
        for (std::uint32_t succ : out.blocks[b].succs) out.blocks[succ].preds.push_back(b);
    dominators(out.blocks);
    const std::size_t block_count = out.blocks.size();

    // Per-instruction register dwords, deduplicated; registers live across blocks.
    struct Access {
        std::vector<Reg> reads, writes;
        std::vector<std::uint8_t> keep;  // per read
    };
    std::vector<Access> access(out.code.size());
    // Liveness per block, as bitsets over the register file.
    constexpr std::size_t kWords = kRegCount / 64;
    using Set = std::array<std::uint64_t, kWords>;
    std::vector<Set> uses(block_count, Set{}), defs(block_count, Set{}), live_in(block_count, Set{});
    const auto test = [](const Set& s, Reg r) { return (s[r / 64] >> (r % 64) & 1) != 0; };
    const auto set = [](Set& s, Reg r) { s[r / 64] |= 1ull << (r % 64); };
    std::vector<std::vector<std::uint32_t>> def_blocks(kRegCount);
    {
        std::vector<std::uint32_t> written_in(kRegCount, kNone), seen(kRegCount, kNone);
        for (std::uint32_t b = 0; b < block_count; ++b) {
            for (std::uint32_t i = out.blocks[b].begin; i < out.blocks[b].end; ++i) {
                const rdna2::Operands& o = operands[original[i]];
                Access& a = access[i];
                for (std::uint8_t k = 0; k < o.read_count; ++k)
                    for (Reg r = o.reads[k].first; r < o.reads[k].first + o.reads[k].count; ++r) {
                        if (seen[r] == 2 * i) {
                            // Read twice: a real source wins over a kept old value.
                            if (!o.reads[k].keep)
                                for (std::size_t j = 0; j < a.reads.size(); ++j)
                                    if (a.reads[j] == r) a.keep[j] = 0;
                            continue;
                        }
                        seen[r] = 2 * i;
                        a.reads.push_back(r);
                        a.keep.push_back(o.reads[k].keep ? 1 : 0);
                        if (!test(defs[b], r)) set(uses[b], r);
                    }
                for (std::uint8_t k = 0; k < o.write_count; ++k)
                    for (Reg r = o.writes[k].first; r < o.writes[k].first + o.writes[k].count; ++r) {
                        if (seen[r] == 2 * i + 1) continue;
                        seen[r] = 2 * i + 1;
                        a.writes.push_back(r);
                        set(defs[b], r);
                        if (written_in[r] != b) written_in[r] = b, def_blocks[r].push_back(b);
                    }
            }
        }
    }

    {
        std::vector<std::uint32_t> pending;
        std::vector<std::uint8_t> queued(block_count, 1);
        for (std::uint32_t b = 0; b < block_count; ++b) pending.push_back(b);
        while (!pending.empty()) {
            const std::uint32_t b = pending.back();
            pending.pop_back();
            queued[b] = 0;
            Set out_set{};
            for (std::uint32_t succ : out.blocks[b].succs)
                for (std::size_t w = 0; w < kWords; ++w) out_set[w] |= live_in[succ][w];
            Set in_set;
            for (std::size_t w = 0; w < kWords; ++w) in_set[w] = uses[b][w] | (out_set[w] & ~defs[b][w]);
            if (in_set == live_in[b]) continue;
            live_in[b] = in_set;
            for (std::uint32_t pred : out.blocks[b].preds)
                if (!queued[pred]) queued[pred] = 1, pending.push_back(pred);
        }
    }

    // Phis at the iterated dominance frontier of each register's definitions,
    // where the register is live (pruned SSA).
    std::vector<std::vector<std::uint32_t>> frontier(block_count);
    for (std::uint32_t b = 0; b < block_count; ++b) {
        if (out.blocks[b].preds.size() < 2) continue;
        for (std::uint32_t pred : out.blocks[b].preds)
            for (std::uint32_t runner = pred; runner != out.blocks[b].idom; runner = out.blocks[runner].idom) {
                auto& f = frontier[runner];
                if (f.empty() || f.back() != b) f.push_back(b);
                if (runner == 0) break;
            }
    }
    {
        std::vector<std::uint32_t> has_phi(block_count, kNone), queued(block_count, kNone);
        for (Reg r = 0; r < kRegCount; ++r) {
            if (def_blocks[r].empty()) continue;
            std::vector<std::uint32_t> queue = def_blocks[r];
            for (std::uint32_t b : queue) queued[b] = r;
            while (!queue.empty()) {
                const std::uint32_t b = queue.back();
                queue.pop_back();
                for (std::uint32_t f : frontier[b]) {
                    if (has_phi[f] == r || !test(live_in[f], r)) continue;
                    has_phi[f] = r;
                    out.blocks[f].phis.push_back({r, kNone, std::vector<std::uint32_t>(out.blocks[f].preds.size(), kNone)});
                    if (queued[f] != r) queued[f] = r, queue.push_back(f);
                }
            }
        }
    }

    // Renaming over the dominator tree.
    DomTree tree(out.blocks);
    std::vector<std::vector<std::uint32_t>> stacks(kRegCount);
    std::vector<std::uint32_t> input_of(kRegCount, kNone);
    const auto current = [&](Reg r) {
        if (!stacks[r].empty()) return stacks[r].back();
        if (input_of[r] == kNone) {
            input_of[r] = out.values++;
            out.inputs.push_back({r, false, input_of[r]});
        }
        return input_of[r];
    };
    out.insts.resize(out.code.size());
    std::vector<std::pair<std::uint32_t, std::size_t>> walk{{0u, 0u}};
    std::vector<std::vector<Reg>> pushed(block_count);
    const auto enter = [&](std::uint32_t b) {
        Block& block = out.blocks[b];
        for (Phi& phi : block.phis) {
            phi.value = out.values++;
            stacks[phi.reg].push_back(phi.value);
            pushed[b].push_back(phi.reg);
        }
        for (std::uint32_t i = block.begin; i < block.end; ++i) {
            Inst& inst = out.insts[i];
            inst.reads = static_cast<std::uint32_t>(out.refs.size());
            for (std::size_t j = 0; j < access[i].reads.size(); ++j)
                out.refs.push_back({access[i].reads[j], access[i].keep[j] != 0, current(access[i].reads[j])});
            inst.read_count = static_cast<std::uint32_t>(out.refs.size()) - inst.reads;
            inst.writes = static_cast<std::uint32_t>(out.refs.size());
            for (Reg r : access[i].writes) {
                const std::uint32_t value = out.values++;
                out.refs.push_back({r, false, value});
                stacks[r].push_back(value);
                pushed[b].push_back(r);
            }
            inst.write_count = static_cast<std::uint32_t>(out.refs.size()) - inst.writes;
        }
        for (std::uint32_t succ : block.succs) {
            const auto& preds = out.blocks[succ].preds;
            const std::size_t slot = static_cast<std::size_t>(std::find(preds.begin(), preds.end(), b) - preds.begin());
            for (Phi& phi : out.blocks[succ].phis) phi.incoming[slot] = current(phi.reg);
        }
    };
    enter(0);
    while (!walk.empty()) {
        auto& [b, next] = walk.back();
        if (next < tree.children[b].size()) {
            const std::uint32_t child = tree.children[b][next++];
            enter(child);
            walk.push_back({child, 0});
            continue;
        }
        for (Reg r : pushed[b]) stacks[r].pop_back();
        walk.pop_back();
    }
    return true;
}

std::string verify(const Program& p) {
    if (p.blocks.empty()) return "no blocks";
    DomTree tree(p.blocks);
    // Where each value is defined: block, and position (-1 for inputs and phis).
    struct Def {
        std::uint32_t block = kNone;
        std::int64_t position = 0;
    };
    std::vector<Def> defs(p.values);
    const auto define = [&](std::uint32_t value, std::uint32_t block, std::int64_t position) -> bool {
        if (value >= p.values || defs[value].block != kNone) return false;
        defs[value] = {block, position};
        return true;
    };
    for (const Ref& in : p.inputs)
        if (!define(in.value, 0, -2)) return std::format("input value {} defined twice", in.value);
    for (std::uint32_t b = 0; b < p.blocks.size(); ++b) {
        for (const Phi& phi : p.blocks[b].phis) {
            if (phi.incoming.size() != p.blocks[b].preds.size()) return std::format("phi in block {} has a wrong arity", b);
            if (!define(phi.value, b, -1)) return std::format("phi value {} defined twice", phi.value);
        }
        for (std::uint32_t i = p.blocks[b].begin; i < p.blocks[b].end; ++i)
            for (const Ref& w : p.writes(i))
                if (!define(w.value, b, i)) return std::format("value {} defined twice", w.value);
    }
    const auto reaches = [&](std::uint32_t value, std::uint32_t block, std::int64_t position) {
        if (value >= p.values) return false;
        const Def& d = defs[value];
        if (d.block == kNone) return false;
        if (d.block == block) return d.position < position;
        return tree.dominates(d.block, block);
    };
    for (std::uint32_t b = 0; b < p.blocks.size(); ++b) {
        const Block& block = p.blocks[b];
        for (const Phi& phi : block.phis)
            for (std::size_t k = 0; k < phi.incoming.size(); ++k)
                if (!reaches(phi.incoming[k], block.preds[k], 1ll << 40))
                    return std::format("phi in block {} takes value {} that does not reach predecessor {}", b, phi.incoming[k], block.preds[k]);
        for (std::uint32_t i = block.begin; i < block.end; ++i)
            for (const Ref& r : p.reads(i))
                if (!reaches(r.value, b, i)) return std::format("instruction {:#x} reads value {} that does not reach it", p.code[i].offset, r.value);
    }
    return {};
}

}  // namespace xc::shader::ir
