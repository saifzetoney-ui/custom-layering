// Shader lifter: register operands, SSA construction and binding resolution
// on hand-encoded RDNA2 programs.
#include "core/shader.h"
#include "shader/bindings.h"
#include "shader/ir.h"
#include "shader/operands.h"
#include "test.h"

#include <algorithm>

using namespace xc::shader;

namespace {

bool reads(const rdna2::Operands& o, rdna2::Reg reg, bool keep = false) {
    for (std::uint8_t k = 0; k < o.read_count; ++k)
        if (reg >= o.reads[k].first && reg < o.reads[k].first + o.reads[k].count && o.reads[k].keep == keep) return true;
    return false;
}
bool writes(const rdna2::Operands& o, rdna2::Reg reg) {
    for (std::uint8_t k = 0; k < o.write_count; ++k)
        if (reg >= o.writes[k].first && reg < o.writes[k].first + o.writes[k].count) return true;
    return false;
}
rdna2::Instruction one(std::initializer_list<std::uint32_t> words) {
    const std::vector<std::uint32_t> program(words);
    return rdna2::decode(program, 0);
}

}  // namespace

TEST(operands_name_implicit_registers) {
    // v_add_f32 v3, s4, v5: sources, EXEC, and v3's old value kept for disabled lanes.
    const auto add = rdna2::operands(one({0x06060a04}), true);
    CHECK(!add.unsupported);
    CHECK(reads(add, 4) && reads(add, rdna2::kVgpr0 + 5) && reads(add, rdna2::kExec) && reads(add, rdna2::kExec + 1));
    CHECK(reads(add, rdna2::kVgpr0 + 3, true) && writes(add, rdna2::kVgpr0 + 3));
    // s_and_saveexec_b64 s[2:3], s[4:5]: EXEC in and out, SCC out.
    const auto save = rdna2::operands(one({0xbe822404}), true);
    CHECK(reads(save, 4) && reads(save, 5) && reads(save, rdna2::kExec) && writes(save, rdna2::kExec));
    CHECK(writes(save, 2) && writes(save, 3) && writes(save, rdna2::kScc));
    // v_cmp_lt_f32 (VOPC 0x01) writes VCC; in wave32 only its low half.
    const auto cmp = rdna2::operands(one({0x7c020101}), false);
    CHECK(writes(cmp, rdna2::kVcc) && !writes(cmp, rdna2::kVcc + 1) && !writes(cmp, rdna2::kExec));
    // v_cmpx_lt_f32 (VOPC 0x11) writes EXEC instead.
    const auto cmpx = rdna2::operands(one({0x7c220101}), true);
    CHECK(writes(cmpx, rdna2::kExec) && !writes(cmpx, rdna2::kVcc));
}

TEST(operands_size_memory_instructions) {
    // image_sample v[0:3], v[4:5], s[8:15], s[16:19] dmask 0xf, 2D.
    const auto sample = rdna2::operands(one({0xf0800f08, 0x00820004}), true);
    CHECK(!sample.unsupported);
    CHECK(reads(sample, rdna2::kVgpr0 + 4) && reads(sample, rdna2::kVgpr0 + 5) && !reads(sample, rdna2::kVgpr0 + 6));
    CHECK(reads(sample, 8) && reads(sample, 15) && reads(sample, 16) && reads(sample, 19) && !reads(sample, 20));
    CHECK(writes(sample, rdna2::kVgpr0 + 0) && writes(sample, rdna2::kVgpr0 + 3) && !writes(sample, rdna2::kVgpr0 + 4));
    // s_load_dwordx8 s[8:15], s[2:3], 0x20.
    const auto load = rdna2::operands(one({0xf40c0201, 0xfa000020}), true);
    CHECK(reads(load, 2) && reads(load, 3) && writes(load, 8) && writes(load, 15) && !writes(load, 16));
    // buffer_load_dwordx4 v[0:3], v4, s[8:11], 0 offen.
    const auto buffer = rdna2::operands(one({0xe0381000, 0x80020004}), true);
    CHECK(reads(buffer, rdna2::kVgpr0 + 4) && reads(buffer, 8) && reads(buffer, 11) && writes(buffer, rdna2::kVgpr0 + 3));
}

TEST(lifts_a_loop_to_pruned_ssa) {
    const std::uint32_t program[] = {
        0xbe800380,  // s_mov_b32 s0, 0
        0x80008100,  // L: s_add_u32 s0, s0, 1
        0xbf0a8800,  // s_cmp_lt_u32 s0, 8
        0xbf85fffd,  // s_cbranch_scc1 L
        0xbf810000,  // s_endpgm
    };
    ir::Program p;
    ir::Error error;
    CHECK(ir::lift(program, {}, p, error));
    CHECK_EQ(p.blocks.size(), std::size_t{3});
    CHECK(p.blocks[1].preds.size() == 2 && p.blocks[1].exit == ir::Exit::Branch);
    // One phi for s0 at the loop header; SCC never crosses a block, so none for it.
    CHECK_EQ(p.blocks[1].phis.size(), std::size_t{1});
    CHECK(p.blocks[1].phis[0].reg == 0 && p.blocks[1].phis[0].incoming.size() == 2);
    CHECK(p.inputs.empty());
    CHECK_EQ(ir::verify(p), std::string());
}

TEST(lifts_long_jumps_and_rejects_indirect_ones) {
    const std::uint32_t program[] = {
        0xbe801f00,              // s_getpc_b64 s[0:1]          (offset 0, gives 4)
        0x8000ff00, 0x00000014,  // s_add_u32 s0, s0, 20
        0x82018001,              // s_addc_u32 s1, s1, 0
        0xbe802000,              // s_setpc_b64 s[0:1]          -> offset 24
        0xffffffff,              // never reached
        0xbf810000,              // s_endpgm                    (offset 24)
    };
    ir::Program p;
    ir::Error error;
    CHECK(ir::lift(program, {}, p, error));
    CHECK(p.blocks.size() == 2 && p.blocks[0].exit == ir::Exit::Jump && p.blocks[1].exit == ir::Exit::End);
    const std::uint32_t indirect[] = {0xbe802004, 0xbf810000};  // s_setpc_b64 s[4:5]
    CHECK(!ir::lift(indirect, {}, p, error));
    CHECK(error.what.find("indirect") != std::string::npos);
}

TEST(resolves_a_table_descriptor_to_its_register) {
    const std::uint32_t code[] = {
        0xbe820300,              // s_mov_b32 s2, s0             (table address, user data 0)
        0xbe830380,              // s_mov_b32 s3, 0
        0xf40c0201, 0xfa000020,  // s_load_dwordx8 s[8:15], s[2:3], 0x20
        0xf0000f08, 0x00020004,  // image_load v[0:3], v[4:5], s[8:15] dmask 0xf, 2D
        0xbf810000,              // s_endpgm
    };
    Program meta{"CS", 64, {}, 256};
    meta.stage_data.resize(0x34);
    meta.stage_data[0x24] = 2 << 1;  // COMPUTE_PGM_RSRC2: two user SGPRs
    meta.layout.push_back({3, 0, 1, 0, 0, 1});            // slot 1: a table at user data 0
    meta.used.push_back({0, 3, 0, 5, 8, 8, 0, 1});        // SRVs t5.. at its start, 8 dwords apart
    ir::Program p;
    ir::Error error;
    CHECK(ir::lift(code, {}, p, error));
    auto sites = bind::resolve(p, meta);
    // The s_load is a descriptor fetch from the table; the image_load uses what it fetched.
    CHECK(std::any_of(sites.begin(), sites.end(), [](const bind::Site& s) { return s.operand == bind::Operand::DescriptorFetch && s.kind == bind::Kind::Table; }));
    std::erase_if(sites, [](const bind::Site& s) { return s.operand != bind::Operand::Resource; });
    CHECK_EQ(sites.size(), std::size_t{1});
    CHECK(sites[0].operand == bind::Operand::Resource && sites[0].kind == bind::Kind::Table);
    CHECK(sites[0].slot == 1 && sites[0].offset == 0x20 && sites[0].matched);
    CHECK(sites[0].resource_kind == 0 && sites[0].reg == 6);  // 0x20 bytes = one descriptor past t5
}
