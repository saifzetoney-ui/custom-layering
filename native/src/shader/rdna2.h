// RDNA2 (GFX10.3) instruction decoding: the first stage of the Xbox shader
// lifter. Encodings, field layouts and operand codes follow AMD's public
// "RDNA 2 Instruction Set Architecture" reference (chapter 13, Microcode
// Formats). The decoder walks any program: it classifies every instruction
// by encoding, extracts its opcode and fields, and knows its length
// (literal constants, DPP/SDWA extension words, MIMG NSA address words).
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace xc::shader::rdna2 {

enum class Encoding : std::uint8_t {
    Sop2, Sopk, Sop1, Sopc, Sopp, Smem,
    Vop2, Vop1, Vopc, Vop3, Vop3p, Vintrp,
    Ds, Mubuf, Mtbuf, Mimg, Flat, Global, Scratch, Exp,
    Invalid,
};
const char* encoding_name(Encoding encoding);

// Source operand codes shared by scalar and vector sources (9 bits for VOP src0/VOP3).
inline constexpr std::uint32_t kLiteral = 255;
inline constexpr std::uint32_t kDpp16 = 250;
inline constexpr std::uint32_t kDpp8 = 233;   // 234 is DPP8 with fetch-inactive
inline constexpr std::uint32_t kSdwa = 249;

struct Instruction {
    Encoding encoding = Encoding::Invalid;
    std::uint32_t opcode = 0;
    std::uint32_t words[4] = {};      // instruction words (up to 64-bit base + extension)
    std::uint32_t length = 1;         // in dwords, including literal/extension words
    std::uint32_t literal = 0;
    bool has_literal = false;
    std::uint32_t offset = 0;         // byte offset in the program
    // Common fields (meaning depends on encoding; 0 when absent).
    std::uint32_t dst = 0, src0 = 0, src1 = 0, src2 = 0;
};

// Decodes the instruction at `at` (in dwords). Returns Invalid with length 1
// for an unknown encoding; never reads past the program.
Instruction decode(std::span<const std::uint32_t> program, std::size_t at);

// Walks a whole program. Stops early at s_endpgm only if `stop_at_end` is set.
std::vector<Instruction> decode_all(std::span<const std::uint32_t> program, bool stop_at_end = false);

// A short textual form for logs and tests: encoding, opcode name if known, fields.
std::string to_string(const Instruction& instruction);

// Mnemonic of an opcode within its encoding, or nullptr if not in the table.
const char* mnemonic(Encoding encoding, std::uint32_t opcode);

// Whether a program runs as wave64, judged by how it treats EXEC: 64-bit
// operations on EXEC mean wave64, 32-bit saveexec forms wave32. Graphics
// stages of pipeline descriptions carry no wave-size flag the layer reads.
bool looks_wave64(std::span<const std::uint32_t> program);

// Scalar program-control opcodes the decoder needs to know.
inline constexpr std::uint32_t kSoppEndpgm = 1;

}  // namespace xc::shader::rdna2
