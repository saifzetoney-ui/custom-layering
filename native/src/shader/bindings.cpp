#include "shader/bindings.h"

#include <algorithm>
#include <set>
#include <functional>
#include <map>
#include <optional>
#include <string_view>

namespace xc::shader::bind {

namespace {

using rdna2::Encoding;
using rdna2::Instruction;

constexpr std::uint32_t bits(std::uint32_t word, int high, int low) {
    return (word >> low) & ((1u << (high - low + 1)) - 1);
}

std::string_view name_of(const Instruction& ins) {
    const char* name = rdna2::mnemonic(ins.encoding, ins.opcode);
    return name ? name : "";
}

// The value of an inline or literal source operand code.
std::optional<std::uint32_t> constant_of(const Instruction& ins, std::uint32_t code) {
    if (code >= 128 && code <= 192) return code - 128;
    if (code >= 193 && code <= 208) return static_cast<std::uint32_t>(-static_cast<std::int32_t>(code - 192));
    static constexpr std::uint32_t kFloats[] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000,
                                                0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};
    if (code >= 240 && code <= 248) return kFloats[code - 240];
    if (code == rdna2::kLiteral) return ins.literal;
    return std::nullopt;
}

// User SGPRs start at SGPR 8 in merged stages and mesh shaders.
std::uint32_t user_base(const Program& meta) {
    const std::string_view stage = meta.stage;
    return stage == "MS" || stage == "LS" || stage == "HS" || stage == "ES" || stage == "GS" ? 8 : 0;
}

const RootParam* param_at(const Program& meta, std::uint32_t user_dword) {
    for (const RootParam& p : meta.layout)
        if (p.sgprs && user_dword >= p.user_data && user_dword < p.user_data + p.sgprs) return &p;
    return nullptr;
}

struct Address {
    Kind kind = Kind::Unresolved;
    std::uint8_t slot = 0;
    const char* reason = nullptr;
    std::uint32_t code_offset = 0;  // CodeData
};

// What a 64-bit scalar base address (its low dword's origin) points into.
Address classify_address(const Tracer& t, const ir::Program& p, const Program& meta, const Source& low, bool dynamic) {
    const auto by_param = [&](std::uint32_t user_dword, bool computed) -> Address {
        const RootParam* param = param_at(meta, user_dword);
        // Graphics stages read tables the runtime passes in user data outside
        // the root layout: the vertex-buffer descriptors, and the array root
        // views index. Slot 0xff; code_offset carries the user-data dword.
        if (!param && (std::string_view(meta.stage) == "VS" || std::string_view(meta.stage) == "PS"))
            return {Kind::Table, 0xff, nullptr, user_dword};
        if (!param) return {Kind::Unresolved, 0, "address in user data outside the root layout"};
        switch (param->type) {
            case 3: return {computed || dynamic ? Kind::TableDynamic : Kind::Table, param->slot, nullptr};
            case 1: return {Kind::RootAddress, param->slot, nullptr};
            case 5: case 6: return {Kind::Heap, param->slot, nullptr};
            default: return {Kind::Unresolved, param->slot, "address from root constants"};
        }
    };
    switch (low.origin) {
        case Origin::UserData: return by_param(low.index, false);
        case Origin::Computed: {
            // Walk the address arithmetic back to its root: a code address
            // (pc-relative table), or user data (a table, heap or root
            // descriptor). Offsets on the way are dynamic, which every kind
            // of root handles.
            std::optional<Address> found;
            std::set<std::uint32_t> visited;
            std::function<void(std::uint32_t, int)> walk = [&](std::uint32_t inst, int depth) {
                if (found || depth > 8 || !visited.insert(inst).second) return;
                for (const ir::Ref& ref : p.reads(inst)) {
                    if (ref.keep || ref.reg == rdna2::kExec || ref.reg == rdna2::kExec + 1 || ref.reg == rdna2::kScc) continue;
                    const Source s = t.trace(ref.value);
                    if (s.origin == Origin::Pc) {
                        found = Address{Kind::CodeData, 0, nullptr, s.constant};
                        return;
                    }
                    if (s.origin == Origin::UserData) {
                        const Address a = by_param(s.index, true);
                        if (a.kind != Kind::Unresolved) {
                            found = a;
                            return;
                        }
                    }
                }
                for (const ir::Ref& ref : p.reads(inst)) {
                    if (ref.keep || ref.reg == rdna2::kExec || ref.reg == rdna2::kExec + 1 || ref.reg == rdna2::kScc) continue;
                    const Source s = t.trace(ref.value);
                    if (s.origin == Origin::Computed) walk(s.inst, depth + 1);
                    if (found) return;
                }
            };
            walk(low.inst, 0);
            if (found) return *found;
            return {Kind::Unresolved, 0, "computed address"};
        }
        case Origin::Load: return {Kind::Unresolved, 0, "address loaded from memory"};
        case Origin::Pc: return {Kind::CodeData, 0, nullptr, low.constant};
        case Origin::Merge: return {Kind::Unresolved, 0, "address merges different sources"};
        case Origin::Constant: return {Kind::Unresolved, 0, "constant address"};
        default: return {Kind::Unresolved, 0, "address from system values"};
    }
}

struct Fetch {
    Address address;
    std::uint32_t offset = 0;  // bytes
};

// Where scalar load `inst` reads from, plus `extra` bytes into its result.
Fetch fetch_of(const Tracer& t, const ir::Program& p, const Program& meta, std::uint32_t inst, std::uint32_t extra) {
    const Instruction& ins = p.code[inst];
    if (name_of(ins).starts_with("s_buffer_load")) return {{Kind::Unresolved, 0, "descriptor loaded from a buffer"}, 0};
    const std::uint32_t w1 = ins.words[1];
    const std::uint32_t base = ins.src0 * 2;
    const Source low = t.trace(t.read(inst, static_cast<ir::Reg>(base)));
    auto offset = static_cast<std::int64_t>(static_cast<std::int32_t>(bits(w1, 20, 0) << 11) >> 11);
    bool dynamic = false;
    if (const std::uint32_t soffset = bits(w1, 31, 25); soffset != 125) {
        const Source s = t.trace(t.read(inst, static_cast<ir::Reg>(soffset)));
        if (s.origin == Origin::Constant) offset += s.constant;
        else dynamic = true;
    }
    return {classify_address(t, p, meta, low, dynamic), static_cast<std::uint32_t>(offset + extra)};
}

void match_table(Site& site, const Program& meta) {
    const std::uint32_t dword = site.offset / 4;
    const UsedResource* best = nullptr;
    for (const UsedResource& u : meta.used)
        if (u.slot == site.slot && u.table_offset <= dword && (!best || u.table_offset > best->table_offset)) best = &u;
    if (!best) return;
    const std::uint32_t stride = best->stride ? best->stride : best->dwords;
    if (site.offset % 4 || !stride || (dword - best->table_offset) % stride) return;
    site.matched = true;
    site.resource_kind = best->kind;
    site.reg = best->lower_bound + (dword - best->table_offset) / stride;
}

Site descriptor_site(const Tracer& t, const ir::Program& p, const Program& meta, std::uint32_t inst, Operand operand,
                     ir::Reg first, std::uint32_t dwords) {
    Site site{inst, operand};
    Source* sources = site.sources;
    site.dwords = static_cast<std::uint8_t>(dwords);
    for (std::uint32_t k = 0; k < dwords; ++k) sources[k] = t.trace(t.read(inst, static_cast<ir::Reg>(first + k)));
    if (std::all_of(sources, sources + dwords, [](const Source& s) { return s.origin == Origin::Constant; })) {
        site.kind = Kind::Immediate;
        return site;
    }
    // The load most dwords come from, at a consistent position.
    std::map<std::pair<std::uint32_t, std::int64_t>, std::uint32_t> tally;
    for (std::uint32_t k = 0; k < dwords; ++k)
        if (sources[k].origin == Origin::Load) ++tally[{sources[k].inst, static_cast<std::int64_t>(sources[k].index) - k}];
    const auto best = std::max_element(tally.begin(), tally.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    if (best != tally.end() && best->second * 2 >= dwords && best->first.second >= 0) {
        const Fetch fetch = fetch_of(t, p, meta, best->first.first, static_cast<std::uint32_t>(4 * best->first.second));
        site.kind = fetch.address.kind;
        site.slot = fetch.address.slot;
        site.reason = fetch.address.reason;
        site.offset = fetch.offset;
        if (site.slot == 0xff) site.reg = fetch.address.code_offset;  // the runtime table's user-data dword
        site.patched = best->second < dwords;
        if (site.kind == Kind::Table) match_table(site, meta);
        return site;
    }
    if (std::all_of(sources, sources + dwords, [](const Source& s) { return s.origin == Origin::UserData; })) {
        site.kind = Kind::UserData;
        if (const RootParam* param = param_at(meta, sources[0].index)) site.slot = param->slot;
        return site;
    }
    if (sources[0].origin == Origin::UserData || sources[0].origin == Origin::Computed) {
        // A buffer descriptor built around a root address.
        const Address address = classify_address(t, p, meta, sources[0], false);
        if (address.kind == Kind::RootAddress) {
            site.kind = Kind::RootAddress;
            site.slot = address.slot;
            return site;
        }
    }
    const Source* odd = std::find_if(sources, sources + dwords, [](const Source& s) { return s.origin != Origin::Constant; });
    switch (odd->origin) {
        case Origin::Merge: site.reason = "descriptor merges different sources"; break;
        case Origin::Computed: site.reason = "computed descriptor"; break;
        case Origin::Load: site.reason = "descriptor from several loads"; break;
        case Origin::Pc: site.reason = "pc-relative descriptor"; break;
        case Origin::UserData: site.reason = "descriptor partly in user data"; break;
        default: site.reason = "descriptor from system values"; break;
    }
    return site;
}

}  // namespace

Tracer::Tracer(const ir::Program& program, std::uint32_t user_sgprs)
    : p_(program),
      user_sgprs_(user_sgprs),
      def_inst_(program.values, ir::kNone),
      def_reg_(program.values, 0),
      def_phi_(program.values, ir::kNone),
      phi_index_(program.values, 0),
      state_(program.values, 0),
      memo_(program.values) {
    for (const ir::Ref& in : p_.inputs) def_reg_[in.value] = in.reg;
    for (std::uint32_t b = 0; b < p_.blocks.size(); ++b)
        for (std::uint32_t k = 0; k < p_.blocks[b].phis.size(); ++k) {
            const ir::Phi& phi = p_.blocks[b].phis[k];
            def_phi_[phi.value] = b;
            phi_index_[phi.value] = k;
            def_reg_[phi.value] = phi.reg;
        }
    for (std::uint32_t i = 0; i < p_.code.size(); ++i)
        for (const ir::Ref& w : p_.writes(i)) def_inst_[w.value] = i, def_reg_[w.value] = w.reg;
}

std::uint32_t Tracer::read(std::uint32_t inst, ir::Reg reg) const {
    for (const ir::Ref& r : p_.reads(inst))
        if (r.reg == reg) return r.value;
    return ir::kNone;
}

Source Tracer::trace(std::uint32_t value) const {
    if (value == ir::kNone || value >= state_.size()) return {Origin::Merge};
    if (state_[value] == 2) return memo_[value];
    if (state_[value] == 1) return {Origin::Merge};  // a cycle through phis
    state_[value] = 1;
    const Source s = compute(value);
    memo_[value] = s;
    state_[value] = 2;
    return s;
}

Source Tracer::compute(std::uint32_t value) const {
    if (def_phi_[value] != ir::kNone) {
        const ir::Phi& phi = p_.blocks[def_phi_[value]].phis[phi_index_[value]];
        std::optional<Source> common;
        for (std::uint32_t v : phi.incoming) {
            if (v < state_.size() && state_[v] == 1) continue;  // back edge to a value being traced
            const Source s = trace(v);
            if (s.origin == Origin::Merge || (common && !(*common == s))) return {Origin::Merge};
            common = s;
        }
        return common ? *common : Source{Origin::Merge};
    }
    const ir::Reg reg = def_reg_[value];
    if (def_inst_[value] == ir::kNone) {
        if (reg < user_sgprs_) return {Origin::UserData, reg};
        return {Origin::System, reg};
    }
    const std::uint32_t inst = def_inst_[value];
    const Instruction& ins = p_.code[inst];
    const std::string_view name = name_of(ins);
    if (name == "s_mov_b32" || name == "s_mov_b64" || (name == "v_mov_b32" && ins.encoding == Encoding::Vop1) ||
        name == "v_readfirstlane_b32") {
        const std::uint32_t k = name == "s_mov_b64" ? reg - ins.dst : 0;
        if (ins.encoding == Encoding::Vop1 && (ins.src0 == rdna2::kDpp16 || ins.src0 == rdna2::kSdwa || ins.src0 == rdna2::kDpp8 ||
                                               ins.src0 == rdna2::kDpp8 + 1))
            return {Origin::Computed, 0, inst};
        if (const auto c = constant_of(ins, ins.src0)) {
            std::uint32_t v = *c;
            if (k == 1) v = (ins.src0 >= 193 && ins.src0 <= 208) ? 0xffffffffu : 0;
            return {Origin::Constant, 0, inst, v};
        }
        return trace(read(inst, static_cast<ir::Reg>(ins.src0 + k)));
    }
    // 32-bit scalar arithmetic on constants folds to a constant.
    if ((ins.encoding == Encoding::Sop1 || ins.encoding == Encoding::Sop2) && reg == ins.dst) {
        const auto operand = [&](std::uint32_t code) -> std::optional<std::uint32_t> {
            if (const auto c = constant_of(ins, code)) return c;
            if (code > 105) return std::nullopt;
            const Source s = trace(read(inst, static_cast<ir::Reg>(code)));
            return s.origin == Origin::Constant ? std::optional(s.constant) : std::nullopt;
        };
        const auto a = operand(ins.src0);
        const auto b = ins.encoding == Encoding::Sop2 ? operand(ins.src1) : std::optional<std::uint32_t>(0);
        if (a && b) {
            const std::uint32_t x = *a, y = *b;
            std::optional<std::uint32_t> folded;
            if (name == "s_brev_b32") {
                std::uint32_t r = 0;
                for (int bit = 0; bit < 32; ++bit) r |= ((x >> bit) & 1u) << (31 - bit);
                folded = r;
            }
            else if (name == "s_not_b32") folded = ~x;
            else if (name == "s_and_b32") folded = x & y;
            else if (name == "s_or_b32") folded = x | y;
            else if (name == "s_xor_b32") folded = x ^ y;
            else if (name == "s_andn2_b32") folded = x & ~y;
            else if (name == "s_orn2_b32") folded = x | ~y;
            else if (name == "s_lshl_b32") folded = x << (y & 31);
            else if (name == "s_lshr_b32") folded = x >> (y & 31);
            else if (name == "s_ashr_i32") folded = static_cast<std::uint32_t>(static_cast<std::int32_t>(x) >> (y & 31));
            else if (name == "s_add_u32" || name == "s_add_i32") folded = x + y;
            else if (name == "s_sub_u32" || name == "s_sub_i32") folded = x - y;
            else if (name == "s_mul_i32") folded = x * y;
            else if (name == "s_bfm_b32") folded = ((1u << (x & 31)) - 1) << (y & 31);
            if (folded) return {Origin::Constant, 0, inst, *folded};
        }
    }
    if (name == "s_movk_i32")
        return {Origin::Constant, 0, inst, static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(ins.src0 & 0xffff)))};
    if (name.starts_with("s_load_") || name.starts_with("s_buffer_load_")) return {Origin::Load, reg - ins.dst, inst};
    if (name == "s_getpc_b64") return {Origin::Pc, reg - ins.dst, inst, ins.offset + 4};
    // A code address plus a constant (s_add_u32/s_addc_u32 of a literal and 0).
    if ((name == "s_add_u32" || name == "s_addc_u32" || name == "s_sub_u32" || name == "s_subb_u32") && reg == ins.dst) {
        const Source base = trace(read(inst, static_cast<ir::Reg>(ins.src0)));
        if (base.origin == Origin::Pc) {
            const auto c = constant_of(ins, ins.src1);
            if (c && base.index == 0) {
                const bool sub = name == "s_sub_u32";
                return {Origin::Pc, 0, inst, sub ? base.constant - *c : base.constant + *c};
            }
            if (c && base.index == 1 && *c == 0) return base;
        }
    }
    return {Origin::Computed, 0, inst};
}

const char* kind_name(Kind kind) {
    switch (kind) {
        case Kind::Table: return "table";
        case Kind::TableDynamic: return "table, dynamic index";
        case Kind::RootAddress: return "root descriptor address";
        case Kind::UserData: return "in user data";
        case Kind::Heap: return "descriptor heap";
        case Kind::Immediate: return "immediate";
        case Kind::CodeData: return "code data";
        default: return "unresolved";
    }
}

const char* operand_name(Operand operand) {
    switch (operand) {
        case Operand::Resource: return "resource";
        case Operand::Sampler: return "sampler";
        case Operand::ScalarBuffer: return "scalar buffer";
        case Operand::ScalarPointer: return "scalar pointer";
        case Operand::DescriptorFetch: return "descriptor fetch";
        default: return "global pointer";
    }
}

std::uint32_t user_sgprs(const Program& meta) {
    if (meta.user_sgprs_hint) return meta.user_sgprs_hint;
    if (std::string_view(meta.stage) == "CS" && meta.stage_data.size() >= 0x28) {
        std::uint32_t rsrc2 = 0;
        std::copy_n(meta.stage_data.data() + 0x24, 4, reinterpret_cast<std::uint8_t*>(&rsrc2));
        return rsrc2 >> 1 & 31;
    }
    std::uint32_t end = 0;
    for (const RootParam& p : meta.layout) end = std::max(end, p.user_data + p.sgprs);
    return end + user_base(meta);
}

std::vector<Site> resolve(const ir::Program& p, const Program& meta) {
    const std::uint32_t base = user_base(meta);
    // The tracer numbers user data by SGPR; shift into user-data dwords for the layout.
    Program shifted = meta;
    for (RootParam& param : shifted.layout) param.user_data = static_cast<std::uint8_t>(param.user_data + base);
    const Tracer t(p, user_sgprs(meta));
    std::vector<Site> sites;
    for (std::uint32_t i = 0; i < p.code.size(); ++i) {
        const Instruction& ins = p.code[i];
        const std::string_view name = name_of(ins);
        switch (ins.encoding) {
            case Encoding::Mubuf: case Encoding::Mtbuf:
                if (name.starts_with("buffer_gl")) break;
                sites.push_back(descriptor_site(t, p, shifted, i, Operand::Resource, static_cast<ir::Reg>(ins.src1 * 4), 4));
                break;
            case Encoding::Mimg: {
                const bool small = bits(ins.words[0], 15, 15) || name.find("intersect_ray") != std::string_view::npos;
                sites.push_back(descriptor_site(t, p, shifted, i, Operand::Resource, static_cast<ir::Reg>(ins.src1 * 4), small ? 4 : 8));
                if (name.starts_with("image_sample") || name.starts_with("image_gather4"))
                    sites.push_back(descriptor_site(t, p, shifted, i, Operand::Sampler, static_cast<ir::Reg>(ins.src2 * 4), 4));
                break;
            }
            case Encoding::Smem:
                if (name.starts_with("s_buffer_load")) {
                    sites.push_back(descriptor_site(t, p, shifted, i, Operand::ScalarBuffer, static_cast<ir::Reg>(ins.src0 * 2), 4));
                } else if (name.starts_with("s_load")) {
                    const Fetch fetch = fetch_of(t, p, shifted, i, 0);
                    const bool descriptors = fetch.address.kind == Kind::Table || fetch.address.kind == Kind::TableDynamic ||
                                             fetch.address.kind == Kind::Heap;
                    Site site{i, descriptors ? Operand::DescriptorFetch : Operand::ScalarPointer, fetch.address.kind,
                              fetch.address.slot};
                    if (site.slot == 0xff) site.reg = fetch.address.code_offset;  // the runtime table's user-data dword
                    site.reason = fetch.address.reason;
                    site.offset = fetch.address.kind == Kind::CodeData ? fetch.address.code_offset + fetch.offset : fetch.offset;
                    sites.push_back(site);
                }
                break;
            case Encoding::Global: {
                const std::uint32_t saddr = bits(ins.words[1], 22, 16);
                if (saddr == 125) {
                    // A 64-bit VGPR address: a scalar base plus a per-lane offset
                    // (v_add_co_u32 lo, v_add_co_ci_u32 hi). Find the base's low dword.
                    Site site{i, Operand::GlobalPointer};
                    site.reason = "vector address without a scalar base";
                    const Source low = t.trace(t.read(i, static_cast<ir::Reg>(rdna2::kVgpr0 + ins.src0)));
                    if (low.origin == Origin::Computed) {
                        const Address address = classify_address(t, p, shifted, low, false);
                        site.kind = address.kind;
                        site.slot = address.slot;
                        site.reason = address.kind == Kind::Unresolved ? "vector address without a resolvable base" : nullptr;
                        site.offset = address.code_offset;
                    }
                    sites.push_back(site);
                    break;
                }
                const Address address = classify_address(t, p, shifted, t.trace(t.read(i, static_cast<ir::Reg>(saddr))), false);
                Site site{i, Operand::GlobalPointer, address.kind, address.slot};
                site.reason = address.reason;
                site.offset = address.code_offset;
                sites.push_back(site);
                break;
            }
            default: break;
        }
    }
    return sites;
}

}  // namespace xc::shader::bind
