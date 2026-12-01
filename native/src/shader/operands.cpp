#include "shader/operands.h"

#include <algorithm>
#include <bit>
#include <string_view>

namespace xc::shader::rdna2 {

void Operands::read(Reg first, std::uint16_t count, bool keep) {
    if (count == 0) return;
    if (read_count == kMax) {
        unsupported = "too many register operands";
        return;
    }
    reads[read_count++] = {first, count, keep};
}

void Operands::write(Reg first, std::uint16_t count) {
    if (count == 0) return;
    if (write_count == kMax) {
        unsupported = "too many register operands";
        return;
    }
    writes[write_count++] = {first, count};
}

namespace {

constexpr std::uint32_t bits(std::uint32_t word, int high, int low) {
    return (word >> low) & ((1u << (high - low + 1)) - 1);
}

using Name = std::string_view;

bool starts(Name name, Name prefix) { return name.starts_with(prefix); }
bool has(Name name, Name part) { return name.find(part) != Name::npos; }

// Dword widths of the type tokens in a mnemonic ("_b64", "_i32", "_f16"...),
// in order: s_bcnt1_i32_b64 gives {1, 2}, the result's then the source's.
struct Types {
    std::uint16_t dst = 1, src = 1;
};
Types types(Name name) {
    std::uint16_t found[4] = {};
    std::size_t count = 0;
    for (std::size_t at = 0; at < name.size() && count < 4;) {
        const std::size_t next = name.find('_', at);
        const Name token = name.substr(at, next == Name::npos ? Name::npos : next - at);
        if (token.size() >= 2 && Name("biuf").find(token[0]) != Name::npos) {
            const Name width = token.substr(1);
            if (width == "8" || width == "16" || width == "24" || width == "32") found[count++] = 1;
            else if (width == "64") found[count++] = 2;
        }
        if (next == Name::npos) break;
        at = next + 1;
    }
    if (count == 0) return {};
    return {found[0], count > 1 ? found[1] : found[0]};
}

// Dwords of data moved by a memory instruction, by its mnemonic.
std::uint16_t data_dwords(Name name) {
    if (const auto at = name.find("dwordx"); at != Name::npos) {
        std::uint16_t n = 0;
        for (std::size_t i = at + 6; i < name.size() && name[i] >= '0' && name[i] <= '9'; ++i)
            n = static_cast<std::uint16_t>(n * 10 + (name[i] - '0'));
        return n;
    }
    const auto format = [&](Name prefix) -> std::uint16_t {
        const Name rest = name.substr(name.find(prefix) + prefix.size());
        return static_cast<std::uint16_t>(rest.starts_with("xyzw") ? 4 : rest.starts_with("xyz") ? 3 : rest.starts_with("xy") ? 2 : 1);
    };
    if (has(name, "format_d16_")) return static_cast<std::uint16_t>((format("format_d16_") + 1) / 2);
    if (has(name, "format_")) return format("format_");
    std::uint16_t n = name.ends_with("_x2") || has(name, "_b64") || has(name, "_u64") || has(name, "_i64") || has(name, "_f64") ? 2 : 1;
    if (has(name, "cmpswap")) n = static_cast<std::uint16_t>(n * 2);
    return n;
}

class Builder {
  public:
    Builder(Operands& o, bool wave64) : o_(o), mask_(wave64 ? 2 : 1) {}

    std::uint16_t mask() const { return mask_; }

    // A source operand by its 8/9-bit code.
    void source(std::uint32_t code, std::uint16_t dwords) {
        if (code <= 123) o_.read(static_cast<Reg>(code), dwords);   // SGPRs, VCC, trap temporaries
        else if (code == 124) o_.read(kM0, 1);
        else if (code == 125) {}                                     // null
        else if (code == 126 || code == 127) o_.read(static_cast<Reg>(code), dwords);
        else if (code <= 208) {}                                     // inline integers
        else if (code >= 240 && code <= 248) {}                      // inline floats
        else if (code == 251) o_.read(kVcc, mask_);                  // vccz
        else if (code == 252) o_.read(kExec, mask_);                 // execz
        else if (code == 253) o_.read(kScc, 1);
        else if (code == 255) {}                                     // literal
        else if (code >= 256) o_.read(static_cast<Reg>(code), std::min<std::uint16_t>(dwords, static_cast<std::uint16_t>(kRegCount - code)));
        else o_.unsupported = "source operand (hardware register or LDS direct)";
    }
    // A scalar destination by its 7-bit code.
    void sdst(std::uint32_t code, std::uint16_t dwords) {
        if (code == 125) return;
        if (code > 127) {
            o_.unsupported = "scalar destination";
            return;
        }
        o_.write(static_cast<Reg>(code), dwords);
    }
    void vgpr_read(std::uint32_t index, std::uint16_t dwords) {
        o_.read(static_cast<Reg>(kVgpr0 + index), std::min<std::uint16_t>(dwords, static_cast<std::uint16_t>(256 - std::min(index, 256u))));
    }
    // A vector destination: written, and its old value read for disabled lanes.
    void vdst(std::uint32_t index, std::uint16_t dwords) {
        const auto n = std::min<std::uint16_t>(dwords, static_cast<std::uint16_t>(256 - std::min(index, 256u)));
        o_.read(static_cast<Reg>(kVgpr0 + index), n, true);
        o_.write(static_cast<Reg>(kVgpr0 + index), n);
    }
    void scc_read() { o_.read(kScc, 1); }
    void scc_write() { o_.write(kScc, 1); }
    void exec_read() { o_.read(kExec, mask_); }
    void exec_write() { o_.write(kExec, mask_); }
    void vcc_read() { o_.read(kVcc, mask_); }
    void vcc_write() { o_.write(kVcc, mask_); }
    void fail(const char* why) { o_.unsupported = why; }

  private:
    Operands& o_;
    std::uint16_t mask_;
};

void scalar_alu(const Instruction& ins, Name name, Builder& b) {
    const Types t = types(name);
    switch (ins.encoding) {
        case Encoding::Sop2: {
            std::uint16_t s1 = t.src;
            std::uint16_t s0 = t.src;
            if (starts(name, "s_lshl_b64") || starts(name, "s_lshr_b64") || starts(name, "s_ashr_i64") ||
                starts(name, "s_bfe_u64") || starts(name, "s_bfe_i64"))
                s1 = 1;
            if (starts(name, "s_bfm_b64")) s0 = s1 = 1;
            b.source(ins.src0, s0);
            b.source(ins.src1, s1);
            if (starts(name, "s_cselect") || starts(name, "s_addc") || starts(name, "s_subb")) b.scc_read();
            b.sdst(ins.dst, t.dst);
            if (!(starts(name, "s_cselect") || starts(name, "s_bfm") || starts(name, "s_mul_") || starts(name, "s_pack_")))
                b.scc_write();
            return;
        }
        case Encoding::Sop1: {
            if (starts(name, "s_getpc")) return b.sdst(ins.dst, 2);
            if (starts(name, "s_setpc")) return b.source(ins.src0, 2);
            if (starts(name, "s_swappc")) return b.source(ins.src0, 2), b.sdst(ins.dst, 2);
            if (starts(name, "s_movrel") || starts(name, "s_rfe") || starts(name, "s_cbranch_join"))
                return b.fail("M0-relative or trap scalar instruction");
            std::uint16_t s = t.src;
            if (starts(name, "s_cmov")) b.scc_read();
            if (starts(name, "s_bitset")) {
                s = 1;
                b.source(ins.dst, t.dst);  // the other bits are kept
            }
            if (has(name, "saveexec") || has(name, "wrexec")) {
                b.exec_read();
                b.exec_write();
            }
            b.source(ins.src0, s);
            b.sdst(ins.dst, t.dst);
            static constexpr Name kKeepScc[] = {"s_mov_", "s_cmov_", "s_brev_", "s_ff0_", "s_ff1_", "s_flbit_", "s_sext_",
                                                "s_bitset", "s_bitreplicate"};
            if (std::none_of(std::begin(kKeepScc), std::end(kKeepScc), [&](Name p) { return starts(name, p); })) b.scc_write();
            return;
        }
        case Encoding::Sopc: {
            if (starts(name, "s_setvskip") || starts(name, "s_set_gpr_idx")) return b.fail("vskip or GPR indexing mode");
            b.source(ins.src0, t.src);
            b.source(ins.src1, starts(name, "s_bitcmp") ? 1 : t.src);
            b.scc_write();
            return;
        }
        case Encoding::Sopk: {
            if (starts(name, "s_movk_")) return b.sdst(ins.dst, 1);
            if (starts(name, "s_cmovk_")) return b.scc_read(), b.source(ins.dst, 1), b.sdst(ins.dst, 1);
            if (starts(name, "s_cmpk_")) return b.source(ins.dst, 1), b.scc_write();
            if (starts(name, "s_addk_")) return b.source(ins.dst, 1), b.sdst(ins.dst, 1), b.scc_write();
            if (starts(name, "s_mulk_")) return b.source(ins.dst, 1), b.sdst(ins.dst, 1);
            if (starts(name, "s_getreg_")) return b.sdst(ins.dst, 1);
            if (starts(name, "s_setreg_b32")) return b.source(ins.dst, 1);
            if (starts(name, "s_setreg_imm32") || starts(name, "s_waitcnt_")) return;
            if (starts(name, "s_call_")) return b.sdst(ins.dst, 2);
            return b.fail("scalar immediate instruction");
        }
        case Encoding::Sopp: {
            if (name == "s_cbranch_scc0" || name == "s_cbranch_scc1") return b.scc_read();
            if (name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") return b.vcc_read();
            if (name == "s_cbranch_execz" || name == "s_cbranch_execnz") return b.exec_read();
            if (starts(name, "s_sendmsg")) return b.source(124, 1);
            return;
        }
        default: return;
    }
}

void smem(const Instruction& ins, Name name, Builder& b) {
    const std::uint32_t w1 = ins.words[1];
    if (starts(name, "s_load_") || starts(name, "s_buffer_load_")) {
        b.source(ins.src0 * 2, starts(name, "s_buffer_") ? 4 : 2);
        b.source(bits(w1, 31, 25), 1);  // soffset (null when unused)
        b.sdst(ins.dst, data_dwords(name));
        return;
    }
    if (starts(name, "s_memtime") || starts(name, "s_memrealtime")) return b.sdst(ins.dst, 2);
    if (starts(name, "s_dcache_inv") || starts(name, "s_gl1_inv")) return;
    b.fail("scalar memory instruction");
}

// Real source 0 of a 32-bit VOP form, unwrapping DPP and SDWA.
void vop_src0(const Instruction& ins, std::uint16_t dwords, Builder& b) {
    const std::uint32_t w1 = ins.words[1];
    if (ins.src0 == kDpp16 || ins.src0 == kDpp8 || ins.src0 == kDpp8 + 1) return b.vgpr_read(bits(w1, 7, 0), dwords);
    if (ins.src0 == kSdwa) return bits(w1, 23, 23) ? b.source(bits(w1, 7, 0), dwords) : b.vgpr_read(bits(w1, 7, 0), dwords);
    b.source(ins.src0, dwords);
}

bool is_vop3b(Name name) {
    return starts(name, "v_add_co_u32") || starts(name, "v_sub_co_u32") || starts(name, "v_subrev_co_u32") ||
           starts(name, "v_div_scale_") || starts(name, "v_mad_u64_u32") || starts(name, "v_mad_i64_i32");
}

bool two_source_vop3(Name name) {
    static constexpr Name kTwo[] = {
        "v_lshlrev_b64", "v_lshrrev_b64", "v_ashrrev_i64", "v_add_nc_u16", "v_sub_nc_u16", "v_mul_lo_u16",
        "v_lshrrev_b16", "v_ashrrev_i16", "v_lshlrev_b16", "v_max_u16", "v_max_i16", "v_min_u16", "v_min_i16",
        "v_add_nc_i16", "v_sub_nc_i16", "v_pack_b32_f16", "v_cvt_pknorm_", "v_cvt_pk_u16_u32", "v_cvt_pk_i16_i32",
        "v_cvt_pk_u16_f32", "v_cvt_pk_i16_f32", "v_add_co_u32", "v_sub_co_u32", "v_subrev_co_u32", "v_bfm_b32",
        "v_bcnt_u32_b32", "v_mbcnt_lo_u32_b32", "v_mbcnt_hi_u32_b32", "v_ldexp_f32", "v_ldexp_f64", "v_readlane_b32",
        "v_writelane_b32", "v_mul_lo_u32", "v_mul_hi_u32", "v_mul_hi_i32", "v_mul_f64", "v_add_f64", "v_min_f64",
        "v_max_f64", "v_trig_preop_f64", "v_add_nc_i32", "v_sub_nc_i32", "v_cvt_pkrtz_f16_f32"};
    return std::any_of(std::begin(kTwo), std::end(kTwo), [&](Name p) { return starts(name, p); });
}

void vector_alu(const Instruction& ins, Name name, Builder& b, std::uint16_t vgprs) {
    const Types t = types(name);
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    if (name == "v_nop" || starts(name, "v_pipeflush") || starts(name, "v_clrexcp")) return;
    b.exec_read();
    const bool vop3 = ins.encoding == Encoding::Vop3;

    // M0-relative moves name every VGPR from the encoded one up to the allocation.
    if (starts(name, "v_movrel") || starts(name, "v_swaprel")) {
        b.source(124, 1);
        const std::uint32_t src = ins.src0;
        const std::uint32_t dst = ins.dst;
        if (src < 256) return b.fail("M0-relative move from a scalar");
        const auto span = [&](std::uint32_t first) {
            return static_cast<std::uint16_t>(first < vgprs ? vgprs - first : 1);
        };
        if (starts(name, "v_movrels_") || starts(name, "v_movrelsd") || starts(name, "v_swaprel")) b.vgpr_read(src - 256, span(src - 256));
        else b.vgpr_read(src - 256, 1);
        if (starts(name, "v_movreld_") || starts(name, "v_movrelsd") || starts(name, "v_swaprel")) b.vdst(dst, span(dst));
        else b.vdst(dst, 1);
        if (starts(name, "v_swaprel")) b.vdst(src - 256, span(src - 256));
        return;
    }

    // VOPC, and VOPC as VOP3: the result is a lane mask.
    if (ins.encoding == Encoding::Vopc || (vop3 && ins.opcode < 0x100)) {
        const std::uint16_t s1 = has(name, "_class_") ? 1 : t.src;
        if (vop3) b.source(ins.src0, t.src), b.source(ins.src1, s1);
        else vop_src0(ins, t.src, b), b.vgpr_read(ins.src1, s1);
        if (starts(name, "v_cmpx_")) return b.exec_write();
        if (vop3) return b.sdst(ins.dst, b.mask());
        if (ins.src0 == kSdwa && bits(w1, 15, 15)) return b.sdst(bits(w1, 14, 8), b.mask());
        return b.vcc_write();
    }

    // VOP1 forms.
    if (ins.encoding == Encoding::Vop1 || (vop3 && ins.opcode >= 0x180 && ins.opcode < 0x200)) {
        if (vop3) b.source(ins.src0, t.src);
        else vop_src0(ins, t.src, b);
        if (starts(name, "v_readfirstlane")) return b.sdst(ins.dst, 1);
        if (starts(name, "v_swap_b32")) {
            if (ins.src0 < 256) return b.fail("v_swap_b32 from a scalar");
            b.vdst(ins.src0 - 256, 1);
        }
        return b.vdst(ins.dst, t.dst);
    }

    // VOP2 forms.
    if (ins.encoding == Encoding::Vop2 || (vop3 && ins.opcode >= 0x100 && ins.opcode < 0x140)) {
        if (vop3) b.source(ins.src0, t.src), b.source(ins.src1, t.src);
        else vop_src0(ins, t.src, b), b.vgpr_read(ins.src1, t.src);
        const bool carry = has(name, "_co_ci_");
        if (starts(name, "v_cndmask") || carry) {
            if (vop3) b.source(ins.src2, b.mask());
            else b.vcc_read();
        }
        if (carry) {
            if (vop3) b.sdst(bits(w0, 14, 8), b.mask());
            else b.vcc_write();
        }
        return b.vdst(ins.dst, t.dst);  // also the accumulator of v_fmac/v_mac
    }

    if (ins.encoding == Encoding::Vop3p) {
        const bool three = starts(name, "v_pk_fma") || starts(name, "v_pk_mad") || starts(name, "v_fma_mix") || starts(name, "v_dot");
        b.source(ins.src0, 1);
        b.source(ins.src1, 1);
        if (three) b.source(ins.src2, 1);
        return b.vdst(ins.dst, 1);
    }

    // VOP3-only opcodes.
    if (starts(name, "v_readlane_b32")) return b.source(ins.src0, 1), b.source(ins.src1, 1), b.sdst(ins.dst, 1);
    if (starts(name, "v_writelane_b32")) return b.source(ins.src0, 1), b.source(ins.src1, 1), b.vdst(ins.dst, 1);
    if (starts(name, "v_permlane")) return b.source(ins.src0, 1), b.source(ins.src1, 1), b.source(ins.src2, 1), b.vdst(ins.dst, 1);
    std::uint16_t s0 = t.src, s1 = t.src, s2 = t.src, d = t.dst;
    if (starts(name, "v_lshlrev_b64") || starts(name, "v_lshrrev_b64") || starts(name, "v_ashrrev_i64")) s0 = 1, s1 = 2, d = 2;
    if (starts(name, "v_ldexp_f64") || starts(name, "v_trig_preop_f64")) s1 = 1;
    if (starts(name, "v_mad_u64_u32") || starts(name, "v_mad_i64_i32")) s0 = s1 = 1, s2 = 2, d = 2;
    b.source(ins.src0, s0);
    b.source(ins.src1, s1);
    if (!two_source_vop3(name)) b.source(ins.src2, s2);
    if (starts(name, "v_div_fmas_")) b.vcc_read();
    if (is_vop3b(name)) b.sdst(bits(w0, 14, 8), b.mask());
    b.vdst(ins.dst, d);
}

void interpolation(const Instruction& ins, Name name, Builder& b) {
    b.exec_read();
    b.source(124, 1);  // M0: attribute data in LDS
    if (name != "v_interp_mov_f32") b.vgpr_read(bits(ins.words[0], 7, 0), 1);
    b.vdst(ins.dst, 1);  // p2 also accumulates into it
}

void lds(const Instruction& ins, Name name, Builder& b) {
    if (bits(ins.words[0], 17, 17)) return b.fail("GDS access");
    if (starts(name, "ds_nop")) return;
    if (starts(name, "ds_append") || starts(name, "ds_consume") || starts(name, "ds_gws") || starts(name, "ds_ordered"))
        return b.fail("GDS or ordered-count LDS instruction");
    b.exec_read();
    std::uint16_t element = 1;
    if (has(name, "_b64") || has(name, "_u64") || has(name, "_i64") || has(name, "_f64")) element = 2;
    if (has(name, "_b96")) element = 3;
    if (has(name, "_b128")) element = 4;
    const bool pair = has(name, "read2") || has(name, "write2") || has(name, "wrxchg2");
    if (starts(name, "ds_swizzle")) return b.vgpr_read(ins.src0, 1), b.vdst(ins.dst, 1);
    if (starts(name, "ds_permute") || starts(name, "ds_bpermute"))
        return b.vgpr_read(ins.src0, 1), b.vgpr_read(ins.src1, 1), b.vdst(ins.dst, 1);
    b.vgpr_read(ins.src0, 1);  // address
    if (starts(name, "ds_read")) return b.vdst(ins.dst, static_cast<std::uint16_t>(element * (pair ? 2 : 1)));
    b.vgpr_read(ins.src1, element);
    if (pair || has(name, "cmpst") || has(name, "cmpswap") || has(name, "mskor") || has(name, "condxchg"))
        if (!starts(name, "ds_write_") && !starts(name, "ds_wrxchg_")) b.vgpr_read(ins.src2, element);
    if (has(name, "_rtn_") || starts(name, "ds_wrxchg")) b.vdst(ins.dst, static_cast<std::uint16_t>(element * (pair ? 2 : 1)));
}

void buffer(const Instruction& ins, Name name, Builder& b) {
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    if (starts(name, "buffer_gl0_inv") || starts(name, "buffer_gl1_inv")) return;
    if (ins.encoding == Encoding::Mubuf && bits(w0, 16, 16)) return b.fail("buffer load to LDS");
    b.exec_read();
    const std::uint16_t addresses = static_cast<std::uint16_t>(bits(w0, 12, 12) + bits(w0, 13, 13));
    b.vgpr_read(ins.src0, addresses);
    b.source(ins.src1 * 4, 4);
    b.source(bits(w1, 31, 24), 1);  // soffset
    const std::uint16_t n = data_dwords(name);
    const std::uint16_t tfe = static_cast<std::uint16_t>(bits(w1, 23, 23));
    if (has(name, "_load_")) return b.vdst(ins.dst, static_cast<std::uint16_t>(n + tfe));
    b.vgpr_read(ins.dst, n);  // store data or atomic operand
    if (has(name, "_atomic_") && bits(w0, 14, 14))
        b.vdst(ins.dst, static_cast<std::uint16_t>((has(name, "cmpswap") ? n / 2 : n) + tfe));
    else if (!has(name, "_store_") && !has(name, "_atomic_")) b.fail("buffer instruction");
}

// Address dwords of an image instruction (before NSA), or 0 when unknown.
std::uint16_t image_addresses(Name name, std::uint32_t w0, std::uint32_t w1) {
    const bool a16 = bits(w1, 30, 30);
    if (starts(name, "image_bvh64_intersect_ray")) return a16 ? 9 : 12;
    if (starts(name, "image_bvh_intersect_ray")) return a16 ? 8 : 11;
    static constexpr std::uint16_t kCoords[] = {1, 2, 3, 3, 2, 3, 3, 4};
    static constexpr std::uint16_t kGradients[] = {1, 2, 3, 2, 1, 2, 2, 2};
    const std::uint32_t dim = bits(w0, 5, 3);
    if (starts(name, "image_get_resinfo")) return 1;
    std::uint16_t front = 0, gradients = 0, packed = kCoords[dim];
    const bool sample = starts(name, "image_sample") || starts(name, "image_gather4");
    if (sample) {
        // Modifier tokens after the base name: image_sample_c_d_cl_o gives c, d, cl, o.
        Name rest = name.substr(starts(name, "image_sample") ? 12 : 13);
        while (!rest.empty()) {
            if (rest[0] == '_') rest.remove_prefix(1);
            const std::size_t next = rest.find('_');
            const Name token = rest.substr(0, next);
            rest = next == Name::npos ? Name() : rest.substr(next);
            if (token == "o" || token == "b" || token == "c") ++front;   // offset, bias, compare
            else if (token == "d" || token == "cd") gradients = static_cast<std::uint16_t>(2 * kGradients[dim]);
            else if (token == "l" || token == "cl") ++packed;             // lod, lod clamp
            else if (token == "lz") {}
            else return 0;
        }
    } else if (has(name, "_mip")) {
        ++packed;
    }
    if (a16) {
        packed = static_cast<std::uint16_t>((packed + 1) / 2);
        gradients = static_cast<std::uint16_t>(gradients ? 2 * ((gradients / 2 + 1) / 2) : 0);
    }
    return static_cast<std::uint16_t>(front + gradients + packed);
}

void image(const Instruction& ins, Name name, Builder& b) {
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    b.exec_read();
    const std::uint16_t addresses = image_addresses(name, w0, w1);
    if (addresses == 0) return b.fail("image instruction modifiers");
    const std::uint32_t nsa = bits(w0, 2, 1);
    if (nsa) {
        // Non-sequential addresses: the first in vaddr, then one VGPR per byte.
        if (addresses <= 1 + 4 * (nsa - 1) || addresses > 1 + 4 * nsa) return b.fail("image address count (NSA mismatch)");
        b.vgpr_read(ins.src0, 1);
        for (std::uint16_t i = 1; i < addresses; ++i) b.vgpr_read(bits(ins.words[2 + (i - 1) / 4], 8 * ((i - 1) % 4) + 7, 8 * ((i - 1) % 4)), 1);
    } else {
        b.vgpr_read(ins.src0, addresses);
    }
    const bool bvh = has(name, "_intersect_ray");
    b.source(ins.src1 * 4, bvh || bits(w0, 15, 15) ? 4 : 8);  // resource (R128: 4 dwords)
    if (starts(name, "image_sample") || starts(name, "image_gather4")) b.source(ins.src2 * 4, 4);
    const bool d16 = bits(w1, 31, 31);
    std::uint16_t n = bvh ? 4 : starts(name, "image_gather4") ? 4 : static_cast<std::uint16_t>(std::popcount(bits(w0, 11, 8)));
    if (d16) n = static_cast<std::uint16_t>((n + 1) / 2);
    const std::uint16_t extra = static_cast<std::uint16_t>(bits(w0, 16, 16) | bits(w0, 17, 17));
    if (starts(name, "image_store")) return b.vgpr_read(ins.dst, n);
    if (starts(name, "image_atomic")) {
        b.vgpr_read(ins.dst, n);
        if (bits(w0, 13, 13)) b.vdst(ins.dst, static_cast<std::uint16_t>((has(name, "cmpswap") ? n / 2 : n) + extra));
        return;
    }
    b.vdst(ins.dst, static_cast<std::uint16_t>(n + extra));
}

void flat(const Instruction& ins, Name name, Builder& b) {
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    if (bits(w0, 13, 13)) return b.fail("flat load to LDS");
    b.exec_read();
    const std::uint32_t saddr = bits(w1, 22, 16);
    const bool off = saddr == 125;
    if (ins.encoding == Encoding::Flat) b.vgpr_read(ins.src0, 2);
    else if (ins.encoding == Encoding::Global) b.vgpr_read(ins.src0, off ? 2 : 1), b.source(saddr, off ? 0 : 2);
    else if (off) b.vgpr_read(ins.src0, 1);
    else b.source(saddr, 1);
    const std::uint16_t n = data_dwords(name);
    if (has(name, "_load_")) return b.vdst(ins.dst, n);
    b.vgpr_read(ins.src1, n);
    if (has(name, "_atomic_") && bits(w0, 16, 16)) b.vdst(ins.dst, has(name, "cmpswap") ? static_cast<std::uint16_t>(n / 2) : n);
}

void exports(const Instruction& ins, Builder& b) {
    b.exec_read();
    const std::uint32_t enable = bits(ins.words[0], 3, 0);
    const bool compressed = bits(ins.words[0], 10, 10);
    const std::uint32_t sources[] = {ins.src0, ins.src1, ins.src2, bits(ins.words[1], 31, 24)};
    for (int i = 0; i < 4; ++i) {
        if (!(enable >> i & 1)) continue;
        b.vgpr_read(compressed ? sources[i / 2] : sources[i], 1);
    }
}

}  // namespace

Operands operands(const Instruction& ins, bool wave64, std::uint16_t vgprs) {
    Operands o;
    Builder b(o, wave64);
    if (ins.encoding == Encoding::Invalid) {
        o.unsupported = "invalid instruction";
        return o;
    }
    const char* raw = mnemonic(ins.encoding, ins.opcode);
    if (!raw) {
        o.unsupported = "unknown opcode";
        return o;
    }
    const Name name(raw);
    switch (ins.encoding) {
        case Encoding::Sop2: case Encoding::Sop1: case Encoding::Sopc: case Encoding::Sopk: case Encoding::Sopp:
            scalar_alu(ins, name, b);
            break;
        case Encoding::Smem: smem(ins, name, b); break;
        case Encoding::Vop1: case Encoding::Vop2: case Encoding::Vopc: case Encoding::Vop3: case Encoding::Vop3p:
            vector_alu(ins, name, b, vgprs);
            break;
        case Encoding::Vintrp: interpolation(ins, name, b); break;
        case Encoding::Ds: lds(ins, name, b); break;
        case Encoding::Mubuf: case Encoding::Mtbuf: buffer(ins, name, b); break;
        case Encoding::Mimg: image(ins, name, b); break;
        case Encoding::Flat: case Encoding::Global: case Encoding::Scratch: flat(ins, name, b); break;
        case Encoding::Exp: exports(ins, b); break;
        default: o.unsupported = "encoding"; break;
    }
    return o;
}

bool vop3_two_sources(const Instruction& ins) {
    const char* name = mnemonic(ins.encoding, ins.opcode);
    return name && two_source_vop3(name);
}

std::uint16_t image_address_count(const Instruction& ins) {
    const char* name = mnemonic(ins.encoding, ins.opcode);
    return name ? image_addresses(name, ins.words[0], ins.words[1]) : 0;
}

Flow flow(const Instruction& ins) {
    if (ins.encoding == Encoding::Sopp) {
        switch (ins.opcode) {
            case 0x01: return Flow::End;                     // s_endpgm
            case 0x02: return Flow::Jump;                    // s_branch
            case 0x04: case 0x05: case 0x06: case 0x07:      // s_cbranch_scc0/scc1/vccz/vccnz
            case 0x08: case 0x09:                            // s_cbranch_execz/execnz
                return Flow::Branch;
            case 0x1b: case 0x1c: case 0x1d: case 0x1e:      // s_endpgm_saved, ordered_ps_done...
                return Flow::End;
            default: return Flow::Next;
        }
    }
    if (ins.encoding == Encoding::Sop1) {
        const char* name = mnemonic(ins.encoding, ins.opcode);
        if (name && (starts(name, "s_setpc") || starts(name, "s_swappc") || starts(name, "s_rfe"))) return Flow::Indirect;
    }
    if (ins.encoding == Encoding::Sopk && ins.opcode == 0x16) return Flow::Indirect;  // s_call_b64
    return Flow::Next;
}

std::int64_t branch_target(const Instruction& ins) {
    const auto simm16 = static_cast<std::int16_t>(ins.src0 & 0xffff);
    return static_cast<std::int64_t>(ins.offset) + 4 + 4 * static_cast<std::int64_t>(simm16);
}

}  // namespace xc::shader::rdna2
