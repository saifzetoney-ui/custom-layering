#include "shader/rdna2.h"

#include <algorithm>
#include <format>
#include <string_view>

namespace xc::shader::rdna2 {

namespace {

constexpr std::uint32_t bits(std::uint32_t word, int high, int low) {
    return (word >> low) & ((1u << (high - low + 1)) - 1);
}

// Encodings with a 64-bit base, by the top bits of their first word.
struct Wide {
    std::uint32_t prefix, shift;
    Encoding encoding;
};
constexpr Wide kWide[] = {
    {0b110101, 26, Encoding::Vop3},   {0b11001100, 24, Encoding::Vop3p}, {0b110110, 26, Encoding::Ds},
    {0b111000, 26, Encoding::Mubuf},  {0b111010, 26, Encoding::Mtbuf},   {0b111100, 26, Encoding::Mimg},
    {0b110111, 26, Encoding::Flat},   {0b111110, 26, Encoding::Exp},     {0b111101, 26, Encoding::Smem},
};

}  // namespace

const char* encoding_name(Encoding encoding) {
    switch (encoding) {
        case Encoding::Sop2: return "sop2";
        case Encoding::Sopk: return "sopk";
        case Encoding::Sop1: return "sop1";
        case Encoding::Sopc: return "sopc";
        case Encoding::Sopp: return "sopp";
        case Encoding::Smem: return "smem";
        case Encoding::Vop2: return "vop2";
        case Encoding::Vop1: return "vop1";
        case Encoding::Vopc: return "vopc";
        case Encoding::Vop3: return "vop3";
        case Encoding::Vop3p: return "vop3p";
        case Encoding::Vintrp: return "vintrp";
        case Encoding::Ds: return "ds";
        case Encoding::Mubuf: return "mubuf";
        case Encoding::Mtbuf: return "mtbuf";
        case Encoding::Mimg: return "mimg";
        case Encoding::Flat: return "flat";
        case Encoding::Global: return "global";
        case Encoding::Scratch: return "scratch";
        case Encoding::Exp: return "exp";
        default: return "invalid";
    }
}

namespace {

struct OpcodeName {
    std::uint16_t opcode;
    const char* name;
};
#include "shader/rdna2_opcodes.inc"

template <std::size_t N>
const char* find(const OpcodeName (&table)[N], std::uint32_t opcode) {
    const auto it = std::lower_bound(std::begin(table), std::end(table), opcode,
                                     [](const OpcodeName& entry, std::uint32_t op) { return entry.opcode < op; });
    return it != std::end(table) && it->opcode == opcode ? it->name : nullptr;
}

}  // namespace

const char* mnemonic(Encoding encoding, std::uint32_t opcode) {
    switch (encoding) {
        case Encoding::Sop2: return find(kSop2, opcode);
        case Encoding::Sopk: return find(kSopk, opcode);
        case Encoding::Sop1: return find(kSop1, opcode);
        case Encoding::Sopc: return find(kSopc, opcode);
        case Encoding::Sopp: return find(kSopp, opcode);
        case Encoding::Smem: return find(kSmem, opcode);
        case Encoding::Vop2: return find(kVop2, opcode);
        case Encoding::Vop1: return find(kVop1, opcode);
        case Encoding::Vopc: return find(kVopc, opcode);
        case Encoding::Vop3:
            if (opcode < 0x100) return find(kVopc, opcode);
            if (opcode < 0x140) return find(kVop2, opcode - 0x100);
            if (opcode >= 0x180 && opcode < 0x200) return find(kVop1, opcode - 0x180);
            return find(kVop3, opcode);
        case Encoding::Vop3p: return find(kVop3p, opcode);
        case Encoding::Vintrp: return find(kVintrp, opcode);
        case Encoding::Ds: return find(kDs, opcode);
        case Encoding::Mubuf: return find(kMubuf, opcode);
        case Encoding::Mtbuf: return find(kMtbuf, opcode);
        case Encoding::Mimg: return find(kMimg, opcode);
        case Encoding::Flat: return find(kFlat, opcode);
        case Encoding::Global: return find(kGlobal, opcode);
        case Encoding::Scratch: return find(kScratch, opcode);
        case Encoding::Exp: return "exp";
        default: return nullptr;
    }
}

Instruction decode(std::span<const std::uint32_t> program, std::size_t at) {
    Instruction ins;
    ins.offset = static_cast<std::uint32_t>(at * 4);
    if (at >= program.size()) return ins;
    const std::uint32_t w = program[at];
    ins.words[0] = w;
    const auto word = [&](std::size_t i) -> std::uint32_t { return at + i < program.size() ? program[at + i] : 0; };
    const auto fits = [&](std::uint32_t length) { return at + length <= program.size(); };
    const auto take_literal = [&](std::uint32_t index) {
        ins.has_literal = true;
        ins.literal = word(index);
        ins.words[index] = ins.literal;
        ins.length = index + 1;
    };

    // Scalar ALU: SOP1, SOPC and SOPP share the 0x17d-0x17f prefixes inside SOP2's space; SOPK is 1011.
    const std::uint32_t top9 = bits(w, 31, 23);
    if (top9 == 0x17d || top9 == 0x17e || top9 == 0x17f) {
        if (top9 == 0x17d) {
            ins.encoding = Encoding::Sop1;
            ins.opcode = bits(w, 15, 8);
            ins.dst = bits(w, 22, 16);
            ins.src0 = bits(w, 7, 0);
        } else if (top9 == 0x17e) {
            ins.encoding = Encoding::Sopc;
            ins.opcode = bits(w, 22, 16);
            ins.src1 = bits(w, 15, 8);
            ins.src0 = bits(w, 7, 0);
        } else {
            ins.encoding = Encoding::Sopp;
            ins.opcode = bits(w, 22, 16);
            ins.src0 = bits(w, 15, 0);  // simm16
            return ins;
        }
        if (ins.src0 == kLiteral || (ins.encoding == Encoding::Sopc && ins.src1 == kLiteral)) take_literal(1);
        return ins;
    }
    if (bits(w, 31, 28) == 0b1011) {
        ins.encoding = Encoding::Sopk;
        ins.opcode = bits(w, 27, 23);
        ins.dst = bits(w, 22, 16);
        ins.src0 = bits(w, 15, 0);  // simm16
        if (ins.opcode == 0x15) take_literal(1);  // s_setreg_imm32_b32 carries a 32-bit immediate
        return ins;
    }
    if (bits(w, 31, 30) == 0b10) {
        ins.encoding = Encoding::Sop2;
        ins.opcode = bits(w, 29, 23);
        ins.dst = bits(w, 22, 16);
        ins.src1 = bits(w, 15, 8);
        ins.src0 = bits(w, 7, 0);
        if (ins.src0 == kLiteral || ins.src1 == kLiteral) take_literal(1);
        return ins;
    }

    // Vector ALU, 32-bit forms: VOP1 and VOPC are carved out of VOP2's opcode space.
    if (bits(w, 31, 31) == 0) {
        const std::uint32_t top7 = bits(w, 31, 25);
        if (top7 == 0b0111111) {
            ins.encoding = Encoding::Vop1;
            ins.opcode = bits(w, 16, 9);
            ins.dst = bits(w, 24, 17);
        } else if (top7 == 0b0111110) {
            ins.encoding = Encoding::Vopc;
            ins.opcode = bits(w, 24, 17);
            ins.src1 = bits(w, 16, 9);
        } else {
            ins.encoding = Encoding::Vop2;
            ins.opcode = bits(w, 30, 25);
            ins.dst = bits(w, 24, 17);
            ins.src1 = bits(w, 16, 9);
        }
        ins.src0 = bits(w, 8, 0);
        if (ins.src0 == kLiteral) {
            take_literal(1);
        } else if (ins.src0 == kDpp16 || ins.src0 == kSdwa || ins.src0 == kDpp8 || ins.src0 == kDpp8 + 1) {
            ins.words[1] = word(1);  // DPP/SDWA extension word holds the real src0 and controls
            ins.length = 2;
        }
        // v_madmk/v_madak_f32 (0x20/0x21), v_fmamk/v_fmaak_f32 (0x2c/0x2d) and the f16
        // forms (0x37/0x38) take a literal constant after the base word.
        if (ins.encoding == Encoding::Vop2 && (ins.opcode == 0x20 || ins.opcode == 0x21 || ins.opcode == 0x2c || ins.opcode == 0x2d || ins.opcode == 0x37 ||
                                               ins.opcode == 0x38) && !ins.has_literal)
            take_literal(ins.length);
        if (!fits(ins.length)) ins.encoding = Encoding::Invalid;
        return ins;
    }

    // VINTRP (32-bit, 110010).
    if (bits(w, 31, 26) == 0b110010) {
        ins.encoding = Encoding::Vintrp;
        ins.opcode = bits(w, 17, 16);
        ins.dst = bits(w, 25, 18);
        ins.src0 = bits(w, 7, 0);
        return ins;
    }

    // 64-bit encodings.
    for (const Wide& wide : kWide) {
        if (bits(w, 31, wide.shift) != wide.prefix) continue;
        if (!fits(2)) return ins;  // truncated
        ins.encoding = wide.encoding;
        ins.words[1] = word(1);
        ins.length = 2;
        const std::uint32_t w1 = ins.words[1];
        switch (wide.encoding) {
            case Encoding::Vop3:
                ins.opcode = bits(w, 25, 16);
                ins.dst = bits(w, 7, 0);
                ins.src0 = bits(w1, 8, 0);
                ins.src1 = bits(w1, 17, 9);
                ins.src2 = bits(w1, 26, 18);
                if (ins.src0 == kLiteral || ins.src1 == kLiteral || ins.src2 == kLiteral) take_literal(2);
                break;
            case Encoding::Vop3p:
                ins.opcode = bits(w, 22, 16);
                ins.dst = bits(w, 7, 0);
                ins.src0 = bits(w1, 8, 0);
                ins.src1 = bits(w1, 17, 9);
                ins.src2 = bits(w1, 26, 18);
                if (ins.src0 == kLiteral || ins.src1 == kLiteral || ins.src2 == kLiteral) take_literal(2);
                break;
            case Encoding::Smem:
                ins.opcode = bits(w, 25, 18);
                ins.dst = bits(w, 12, 6);   // sdata
                ins.src0 = bits(w, 5, 0);   // sbase (in register pairs)
                break;
            case Encoding::Ds:
                ins.opcode = bits(w, 25, 18);
                ins.dst = bits(w1, 31, 24);  // vdst
                ins.src0 = bits(w1, 7, 0);   // addr
                ins.src1 = bits(w1, 15, 8);  // data0
                ins.src2 = bits(w1, 23, 16); // data1
                break;
            case Encoding::Mubuf:
                ins.opcode = bits(w, 24, 18) | (bits(w, 25, 25) << 7);  // opm (bit 25) extends the opcode
                ins.dst = bits(w1, 15, 8);   // vdata
                ins.src0 = bits(w1, 7, 0);   // vaddr
                ins.src1 = bits(w1, 20, 16); // srsrc (in groups of 4)
                ins.src2 = bits(w1, 31, 24); // soffset
                break;
            case Encoding::Mtbuf:
                ins.opcode = bits(w, 18, 16) | (bits(w1, 21, 21) << 3);
                ins.dst = bits(w1, 15, 8);
                ins.src0 = bits(w1, 7, 0);
                ins.src1 = bits(w1, 20, 16);
                ins.src2 = bits(w1, 31, 24);
                break;
            case Encoding::Mimg: {
                ins.opcode = bits(w, 24, 18) | (bits(w, 0, 0) << 7);
                ins.dst = bits(w1, 15, 8);    // vdata
                ins.src0 = bits(w1, 7, 0);    // vaddr
                ins.src1 = bits(w1, 20, 16);  // srsrc
                ins.src2 = bits(w1, 25, 21);  // ssamp
                // NSA: extra dwords of address registers, 4 per dword.
                const std::uint32_t nsa = bits(w, 2, 1);
                for (std::uint32_t i = 0; i < nsa && i < 2; ++i) ins.words[2 + i] = word(2 + i);
                ins.length = 2 + nsa;
                break;
            }
            case Encoding::Flat:
                // seg (bits 15:14): 0 flat, 1 scratch, 2 global.
                if (bits(w, 15, 14) == 1) ins.encoding = Encoding::Scratch;
                if (bits(w, 15, 14) == 2) ins.encoding = Encoding::Global;
                if (bits(w, 15, 14) == 3) return Instruction{.offset = ins.offset, .dst = 0};
                ins.opcode = bits(w, 24, 18);
                ins.dst = bits(w1, 31, 24);   // vdst
                ins.src0 = bits(w1, 7, 0);    // addr
                ins.src1 = bits(w1, 15, 8);   // data
                ins.src2 = bits(w1, 22, 16);  // saddr
                break;
            case Encoding::Exp:
                ins.opcode = bits(w, 9, 4);   // target
                ins.dst = bits(w, 3, 0);      // enable mask
                ins.src0 = bits(w1, 7, 0);
                ins.src1 = bits(w1, 15, 8);
                ins.src2 = bits(w1, 23, 16);
                break;
            default: break;
        }
        if (!fits(ins.length)) ins.encoding = Encoding::Invalid, ins.length = 1;
        return ins;
    }
    return ins;  // Invalid, length 1
}

std::vector<Instruction> decode_all(std::span<const std::uint32_t> program, bool stop_at_end) {
    std::vector<Instruction> out;
    for (std::size_t at = 0; at < program.size();) {
        Instruction ins = decode(program, at);
        at += ins.length;
        const bool end = ins.encoding == Encoding::Sopp && ins.opcode == kSoppEndpgm;
        out.push_back(ins);
        if (end && stop_at_end) break;
    }
    return out;
}

bool looks_wave64(std::span<const std::uint32_t> program) {
    int wide = 0, narrow = 0;
    for (const Instruction& ins : decode_all(program, true)) {
        if (ins.encoding != Encoding::Sop1 && ins.encoding != Encoding::Sop2) continue;
        const char* name = mnemonic(ins.encoding, ins.opcode);
        if (!name) continue;
        const std::string_view n = name;
        const bool exec = ins.dst == 126 || ins.src0 == 126 || (ins.encoding == Encoding::Sop2 && ins.src1 == 126);
        if (n.find("saveexec") != std::string_view::npos || n.find("wrexec") != std::string_view::npos || exec) {
            if (n.ends_with("_b64")) ++wide;
            else if (n.ends_with("_b32")) ++narrow;
        }
    }
    return narrow == 0 || wide > 0;
}

std::string to_string(const Instruction& ins) {
    const char* name = mnemonic(ins.encoding, ins.opcode);
    std::string text = name ? std::string(name) : std::format("{}.op{:#x}", encoding_name(ins.encoding), ins.opcode);
    if (ins.encoding == Encoding::Exp) text += std::format(" target={}", ins.opcode);
    text += std::format(" dst={} src0={} src1={} src2={}", ins.dst, ins.src0, ins.src1, ins.src2);
    if (ins.has_literal) text += std::format(" lit={:#010x}", ins.literal);
    return std::format("{:#06x}: {}", ins.offset, text);
}

}  // namespace xc::shader::rdna2
