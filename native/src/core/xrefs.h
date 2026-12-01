// Finds code that reaches an import through its address-table slot. Port of
// src/xrefs.rs: RIP-relative `call [rip+d]`, `jmp [rip+d]`, `mov reg,[rip+d]`
// whose operand lands on a slot, plus `call rel32` to a `jmp [rip+slot]` thunk.
#pragma once

#include "core/pe.h"

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace xc::xrefs {

enum class Kind { Call, Jump, Load, ThunkCall };
const char* kind_name(Kind kind);

struct Site {
    std::uint32_t rva;  // the opcode byte (after any REX prefix)
    Kind kind;
};

using Found = std::unordered_map<std::size_t, std::vector<Site>>;

// RIP-relative calls, jumps and loads in `code` (at `code_rva`) whose target
// is a key of `slots`, grouped by the mapped value.
Found scan(std::span<const std::uint8_t> code, std::uint32_t code_rva,
           const std::unordered_map<std::uint32_t, std::size_t>& slots);

// `call rel32` sites whose target is a key of `thunks`. A byte pattern can
// match by chance, so each site is a candidate, not proof.
Found scan_thunk_calls(std::span<const std::uint8_t> code, std::uint32_t code_rva,
                       const std::unordered_map<std::uint32_t, std::size_t>& thunks);

// Prints call sites for each import from `library`, at the preferred base.
void report(pe::Source& source, const std::string& library);

}  // namespace xc::xrefs
