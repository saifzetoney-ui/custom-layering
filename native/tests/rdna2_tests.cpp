// RDNA2 decoder: encodings, fields and instruction lengths on hand-encoded words.
#include "shader/rdna2.h"
#include "test.h"

using namespace xc::shader::rdna2;

TEST(decodes_scalar_encodings_and_their_literals) {
    // s_mov_b32 s5, 0x3f800000 (SOP1 op 3, src0 = literal), then s_endpgm.
    const std::uint32_t program[] = {0xbe8503ff, 0x3f800000, 0xbf810000};
    const auto decoded = decode_all(program);
    CHECK_EQ(decoded.size(), std::size_t{2});
    CHECK(decoded[0].encoding == Encoding::Sop1 && decoded[0].opcode == 3 && decoded[0].dst == 5);
    CHECK(decoded[0].has_literal && decoded[0].literal == 0x3f800000 && decoded[0].length == 2);
    CHECK(decoded[1].encoding == Encoding::Sopp && decoded[1].opcode == kSoppEndpgm);
    CHECK_EQ(std::string(mnemonic(Encoding::Sopp, decoded[1].opcode)), std::string("s_endpgm"));
    // SOPC with a literal second source; SOPK s_setreg_imm32_b32 (op 0x15) carries 32 bits.
    const std::uint32_t sopc[] = {0xbf06ff00, 0x12345678};
    CHECK(decode(sopc, 0).encoding == Encoding::Sopc && decode(sopc, 0).length == 2);
    const std::uint32_t setreg[] = {0xba800000 | (0x15u << 23 & 0x0f800000), 0xdeadbeef};
    const auto sopk = decode(setreg, 0);
    CHECK(sopk.encoding == Encoding::Sopk && sopk.opcode == 0x15 && sopk.length == 2 && sopk.literal == 0xdeadbeef);
}

TEST(decodes_vector_alu_forms_and_extension_words) {
    // v_mov_b32 v1, 0x3e800000 (VOP1 op 1, src0 literal).
    const std::uint32_t mov[] = {0x7e0202ff, 0x3e800000};
    const auto m = decode(mov, 0);
    CHECK(m.encoding == Encoding::Vop1 && m.opcode == 1 && m.dst == 1 && m.length == 2 && m.literal == 0x3e800000);
    // v_madak_f32 (VOP2 0x21) takes a literal after the base word: seen in GTA VI CS programs.
    const std::uint32_t madak[] = {0x42687334, 0xc1000000};
    const auto k = decode(madak, 0);
    CHECK(k.encoding == Encoding::Vop2 && k.opcode == 0x21 && k.length == 2 && k.literal == 0xc1000000);
    // v_fmac_f32 (VOP2 0x2b) has none.
    const std::uint32_t fmac[] = {0x56000101};
    CHECK(decode(fmac, 0).encoding == Encoding::Vop2 && decode(fmac, 0).opcode == 0x2b && decode(fmac, 0).length == 1);
    // DPP16 (src0 = 250) adds a control word.
    const std::uint32_t dpp[] = {0x7e0002fa, 0x00ff0001};
    CHECK(decode(dpp, 0).length == 2);
    // VOPC (0111110).
    const std::uint32_t vopc[] = {0x7da40101};
    CHECK(decode(vopc, 0).encoding == Encoding::Vopc && decode(vopc, 0).opcode == 0xd2);
    // VOP3 (110101) with a literal in src1: three words. VOP3P (11001100) without.
    const std::uint32_t vop3[] = {0xd54b0000, 0x0001fe00, 0x40490fdb};
    const auto v3 = decode(vop3, 0);
    CHECK(v3.encoding == Encoding::Vop3 && v3.opcode == 0x14b && v3.length == 3 && v3.literal == 0x40490fdb);
    const std::uint32_t vop3p[] = {0xcc200000, 0x00020100};
    CHECK(decode(vop3p, 0).encoding == Encoding::Vop3p && decode(vop3p, 0).opcode == 0x20 && decode(vop3p, 0).length == 2);
}

TEST(decodes_memory_encodings_and_mimg_nsa_words) {
    const std::uint32_t smem[] = {0xf4080000, 0xfa000000};
    CHECK(decode(smem, 0).encoding == Encoding::Smem && decode(smem, 0).opcode == 2 && decode(smem, 0).length == 2);
    const std::uint32_t buffer[] = {0xe0300000, 0x80000000};
    CHECK(decode(buffer, 0).encoding == Encoding::Mubuf && decode(buffer, 0).opcode == 0x0c);
    // MIMG with NSA = 2 (bits 2:1): two extra address dwords.
    const std::uint32_t mimg[] = {0xf09c0004, 0x00000000, 0x03020100, 0x07060504};
    const auto image = decode(mimg, 0);
    CHECK(image.encoding == Encoding::Mimg && image.opcode == 0x27 && image.length == 4);
    const std::uint32_t ds[] = {0xd8d80000, 0x01000000};
    CHECK(decode(ds, 0).encoding == Encoding::Ds && decode(ds, 0).length == 2);
    const std::uint32_t exp[] = {0xf800080f, 0x03020100};
    CHECK(decode(exp, 0).encoding == Encoding::Exp && decode(exp, 0).opcode == 0 && decode(exp, 0).dst == 0xf);
}

TEST(never_reads_past_a_truncated_program) {
    const std::uint32_t truncated[] = {0xd54b0000};  // VOP3 needs two words
    const auto ins = decode(truncated, 0);
    CHECK(ins.encoding == Encoding::Invalid && ins.length == 1);
    const std::uint32_t literal_missing[] = {0x7e0202ff};
    CHECK(decode(literal_missing, 0).encoding == Encoding::Invalid);
}
