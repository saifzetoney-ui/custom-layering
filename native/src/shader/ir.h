// SSA form of a native RDNA2 program: the lifter's IR.
//
// Every machine instruction stays one instruction with its decoded fields, so
// its exact semantics stay with it. What the IR adds is dataflow: each
// register dword read names the SSA value it sees, each write defines a new
// value, and phis merge values where control flow joins. Registers read
// before any write are program inputs (user SGPRs, system values, VGPR
// initialisers set up by the hardware).
#pragma once

#include "shader/operands.h"
#include "shader/rdna2.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace xc::shader::ir {

using rdna2::Reg;

inline constexpr std::uint32_t kNone = 0xffffffffu;

struct Ref {
    Reg reg;
    bool keep = false;  // read only to keep the old value in disabled lanes
    std::uint32_t value = 0;
};

struct Phi {
    Reg reg;
    std::uint32_t value;
    std::vector<std::uint32_t> incoming;  // one per predecessor, in Block::preds order
};

enum class Exit : std::uint8_t {
    Fall,    // into the next block in code order
    Jump,    // s_branch: succs[0]
    Branch,  // s_cbranch_*: succs[0] taken, succs[1] not taken
    End,     // s_endpgm
};

struct Block {
    std::uint32_t begin = 0, end = 0;  // instruction range in Program::code
    Exit exit = Exit::Fall;
    std::vector<std::uint32_t> preds, succs;
    std::uint32_t idom = kNone;  // immediate dominator; the entry's is itself
    std::vector<Phi> phis;
};

struct Inst {
    std::uint32_t reads = 0, read_count = 0;    // range in Program::refs
    std::uint32_t writes = 0, write_count = 0;  // range in Program::refs
};

struct Program {
    bool wave64 = true;
    std::uint16_t vgprs = 256;
    std::vector<rdna2::Instruction> code;  // reachable instructions, in code order
    std::vector<Inst> insts;               // parallel to code
    std::vector<Block> blocks;             // reachable blocks in code order; block 0 is the entry
    std::vector<Ref> refs;
    std::vector<Ref> inputs;               // values on entry, by register
    std::uint32_t values = 0;              // SSA values defined (inputs, phis, writes)

    std::span<const Ref> reads(std::uint32_t inst) const { return {refs.data() + insts[inst].reads, insts[inst].read_count}; }
    std::span<const Ref> writes(std::uint32_t inst) const { return {refs.data() + insts[inst].writes, insts[inst].write_count}; }
};

struct Error {
    std::uint32_t offset = 0;  // byte offset of the instruction
    std::string what;          // the construct, e.g. a mnemonic and reason
};

struct Options {
    bool wave64 = true;
    std::uint16_t vgprs = 256;
    // A vertex shader's s_swappc into the fetch shader the runtime builds from
    // the input layout: when set, the call is lifted as an instruction that
    // returns and defines these registers (the VS input VGPRs).
    bool fetch_call = false;
    std::vector<rdna2::Span> fetch_writes;
};

// Lifts a program to SSA. Returns false with `error` set if any reachable
// instruction cannot be described or control flow leaves the program. Long
// jumps (s_getpc_b64, s_add_u32/s_sub_u32 of a literal, s_addc_u32/s_subb_u32,
// s_setpc_b64) become jumps.
bool lift(std::span<const std::uint32_t> words, const Options& options, Program& out, Error& error);

// Checks the SSA invariants: every read names a value defined by an input, a
// phi or a write that dominates it; phis have one incoming value per
// predecessor. Returns an empty string when they hold.
std::string verify(const Program& program);

}  // namespace xc::shader::ir
