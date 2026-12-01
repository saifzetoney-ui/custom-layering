// Resource binding resolution over the SSA form.
//
// Xbox shaders read raw hardware descriptors: the root signature's arguments
// arrive in user SGPRs (table addresses, root descriptor addresses, root
// constants), and the program loads descriptors from those tables with
// s_load_dwordx4/x8 before an image, buffer or scalar buffer access. To
// translate an access to a host binding, each descriptor operand is traced
// back through copies to its origin and matched against the program's FSSM
// root layout and used-resource tables.
#pragma once

#include "core/shader.h"
#include "shader/ir.h"

#include <cstdint>
#include <vector>

namespace xc::shader::bind {

// Where an SSA value comes from, following copies.
enum class Origin : std::uint8_t {
    UserData,  // a user SGPR on entry; `index` is its user-data dword
    System,    // another register on entry (workgroup ids, thread ids, EXEC)
    Constant,  // an immediate, in `constant`
    Load,      // dword `index` of the scalar memory load `inst`
    Pc,        // from s_getpc_b64, plus constants: dword `index` of code address `constant`
    Computed,  // written by any other instruction `inst`
    Merge,     // a phi of different origins
};

struct Source {
    Origin origin = Origin::Computed;
    std::uint32_t index = 0;
    std::uint32_t inst = ir::kNone;
    std::uint32_t constant = 0;
    bool operator==(const Source&) const = default;
};

class Tracer {
  public:
    Tracer(const ir::Program& program, std::uint32_t user_sgprs);
    Source trace(std::uint32_t value) const;
    // The value instruction `inst` reads from `reg`, or kNone.
    std::uint32_t read(std::uint32_t inst, ir::Reg reg) const;

  private:
    Source compute(std::uint32_t value) const;
    const ir::Program& p_;
    std::uint32_t user_sgprs_;
    std::vector<std::uint32_t> def_inst_;    // writing instruction, or kNone
    std::vector<ir::Reg> def_reg_;
    std::vector<std::uint32_t> def_phi_;     // block of the phi, or kNone
    std::vector<std::uint32_t> phi_index_;
    mutable std::vector<std::uint8_t> state_;  // 0 unknown, 1 in progress, 2 done
    mutable std::vector<Source> memo_;
};

enum class Kind : std::uint8_t {
    Table,         // descriptor at a constant offset in a root descriptor table
    TableDynamic,  // descriptor at a computed offset in a root descriptor table
    RootAddress,   // read through, or built from, a root descriptor's address
    UserData,      // the descriptor itself sits in user SGPRs
    Heap,          // through the resource or sampler heap address
    Immediate,     // every descriptor dword is a constant (a static sampler)
    CodeData,      // a pc-relative address: constant data in the program itself, at byte `offset`
    Unresolved,
};
const char* kind_name(Kind kind);

enum class Operand : std::uint8_t {
    Resource,       // MUBUF/MTBUF/MIMG resource descriptor
    Sampler,        // MIMG sampler descriptor
    ScalarBuffer,   // s_buffer_load buffer descriptor
    ScalarPointer,  // s_load address that is not a descriptor fetch
    GlobalPointer,  // global_* scalar base address
    DescriptorFetch,  // s_load from a descriptor table or heap: reads descriptor memory
};
const char* operand_name(Operand operand);

struct Site {
    std::uint32_t inst = 0;
    Operand operand = Operand::Resource;
    Kind kind = Kind::Unresolved;
    std::uint8_t slot = 0;                // root parameter
    std::uint8_t resource_kind = 0xff;    // UsedResource::kind, when matched
    std::uint32_t reg = 0;                // shader register (Table), when matched
    std::uint32_t offset = 0;             // byte offset in the table (Table)
    bool matched = false;                 // found in the used-resource table
    bool patched = false;                 // some descriptor dwords are modified after the load
    const char* reason = nullptr;         // why it is Unresolved
    Source sources[8] = {};               // origin of each descriptor dword
    std::uint8_t dwords = 0;
};

// User SGPRs of a program: COMPUTE_PGM_RSRC2 for compute, else the end of the
// root layout.
std::uint32_t user_sgprs(const Program& meta);

std::vector<Site> resolve(const ir::Program& program, const Program& meta);

}  // namespace xc::shader::bind
