// Register operands of RDNA2 instructions: which register dwords each one
// reads and writes, implicit ones included (SCC, VCC, EXEC, M0). This is what
// the SSA lift needs; what an instruction computes stays with its opcode and
// fields. Rules follow AMD's "RDNA 2 Instruction Set Architecture" reference.
//
// Vector writes also read the destination's old value: lanes disabled in
// EXEC keep it. Every vector instruction reads EXEC.
#pragma once

#include "shader/rdna2.h"

#include <cstdint>

namespace xc::shader::rdna2 {

// One register dword. Scalars by operand code: SGPRs 0-105, VCC 106/107,
// trap temporaries 108-123, M0 124, EXEC 126/127. SCC is 128. VGPR n is 256 + n,
// the same as its 9-bit source operand code.
using Reg = std::uint16_t;
inline constexpr Reg kVcc = 106;
inline constexpr Reg kM0 = 124;
inline constexpr Reg kExec = 126;
inline constexpr Reg kScc = 128;
inline constexpr Reg kVgpr0 = 256;
inline constexpr Reg kRegCount = 512;

struct Span {
    Reg first;
    std::uint16_t count;
    // A vector destination's old value, read only to keep it in lanes
    // disabled in EXEC (not a source of the operation).
    bool keep = false;
};

struct Operands {
    static constexpr std::size_t kMax = 24;
    Span reads[kMax] = {};
    Span writes[kMax] = {};
    std::uint8_t read_count = 0;
    std::uint8_t write_count = 0;
    // Set when the instruction cannot be described: the reason, naming the construct.
    const char* unsupported = nullptr;

    void read(Reg first, std::uint16_t count, bool keep = false);
    void write(Reg first, std::uint16_t count);
};

// `vgprs` bounds M0-relative VGPR access (v_movrels/v_movreld): the whole
// range from the encoded register up to it is read (and written).
Operands operands(const Instruction& instruction, bool wave64, std::uint16_t vgprs = 256);

// Address dwords of an image instruction before NSA packing (0 when its
// modifiers are not understood), the count operands() reads.
std::uint16_t image_address_count(const Instruction& instruction);

// Whether a VOP3-only opcode reads two sources (src2 unused).
bool vop3_two_sources(const Instruction& instruction);

// Branch helpers for the control-flow graph.
enum class Flow : std::uint8_t { Next, Jump, Branch, End, Indirect };
Flow flow(const Instruction& instruction);
// Target of a SOPP jump or branch, as a byte offset in the program.
std::int64_t branch_target(const Instruction& instruction);

}  // namespace xc::shader::rdna2
