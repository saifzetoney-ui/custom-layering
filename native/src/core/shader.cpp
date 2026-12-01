#include "core/shader.h"

#include "core/dstorage.h"
#include "core/text.h"
#include "shader/rdna2.h"

#include <algorithm>
#include <cstring>
#include <optional>

namespace xc::shader {

namespace {

constexpr std::size_t kMaxInflated = 16u * 1024 * 1024;
constexpr std::uint64_t kAbsent = 0xdeadbeefdeadbeefull;

std::optional<std::span<const std::uint8_t>> range(std::span<const std::uint8_t> bytes, std::size_t offset,
                                                   std::size_t size) {
    if (offset > bytes.size() || size > bytes.size() - offset) return std::nullopt;
    return bytes.subspan(offset, size);
}

std::optional<std::size_t> word(std::span<const std::uint8_t> bytes, std::size_t offset) {
    const auto r = range(bytes, offset, 4);
    if (!r) return std::nullopt;
    return read32(r->data());
}

std::optional<std::uint64_t> wide(std::span<const std::uint8_t> bytes, std::size_t offset) {
    const auto r = range(bytes, offset, 8);
    if (!r) return std::nullopt;
    return read64(r->data());
}

bool tag_is(std::span<const std::uint8_t> bytes, std::size_t offset, const char (&tag)[5]) {
    const auto r = range(bytes, offset, 4);
    return r && std::memcmp(r->data(), tag, 4) == 0;
}

Classified classify_dxil(std::span<const std::uint8_t> body) {
    if (!tag_is(body, 8, "DXIL") || body.size() < 24) return Invalid{"invalid DXIL program header"};
    if (tag_is(body, 24, "XDAT")) return Xbox{body};
    const auto offset = word(body, 16);
    if (!offset || *offset < 16) return Invalid{"invalid DXIL bitcode offset"};
    const auto count = word(body, 20);
    if (!count) return Invalid{"missing DXIL bitcode length"};
    const auto code = range(body, 8 + *offset, *count);
    if (!code) return Invalid{"truncated DXIL bitcode"};
    if (code->size() >= 4 && std::memcmp(code->data(), "BC\xc0\xde", 4) == 0) return Pc{};
    if (code->size() >= 4 && std::memcmp(code->data(), "NOBC", 4) == 0) return Xbox{body};
    return Invalid{"unknown DXIL program encoding"};
}

const char* read_fssm(std::span<const std::uint8_t> bytes, std::vector<Program>& programs) {
    const auto len = wide(bytes, 8);
    if (!len) return "missing FSSM payload length";
    const auto data = range(bytes, 16, static_cast<std::size_t>(*len));
    if (!data) return "truncated FSSM payload";
    if (!tag_is(bytes, 0, "FSSM") || word(bytes, 4) != 0x101u || wide(*data, 0) != 6u) return "unsupported FSSM layout";
    static constexpr std::pair<std::size_t, const char*> kStages[] = {
        {0x08, "LS"}, {0x10, "HS"}, {0x18, "ES"}, {0x20, "GS"}, {0x28, "VS"}, {0x30, "PS"}, {0x48, "MS"}, {0x60, "CS"}};
    for (const auto& [field, stage] : kStages) {
        const auto record_at = wide(*data, field);
        if (!record_at) return "missing FSSM stage slot";
        if (*record_at == kAbsent) continue;
        const auto record = range(*data, static_cast<std::size_t>(*record_at), 24);
        if (!record) return "invalid FSSM program record";
        const auto code_at = static_cast<std::size_t>(read64(record->data()));
        const auto size = static_cast<std::size_t>(read64(record->data() + 8));
        const std::uint32_t flags = read32(record->data() + 20);
        const auto code = range(*data, code_at, size);
        if (!code || code->empty() || size % 4 != 0) return "native shader code exceeds FSSM payload or has invalid size";
        std::size_t extracted = 0;
        for (const auto& program : programs) extracted += program.code.size();
        if (size > kMaxInflated - extracted) return "native shader code exceeds the extraction limit";
        Program program{stage, (flags & 32) ? 32u : 64u, {code->begin(), code->end()}};
        // The full 0x54-byte record: registers, LDS, root tables, then stage data.
        if (const auto full = range(*data, static_cast<std::size_t>(*record_at), 0x54)) {
            program.vgprs = static_cast<std::uint16_t>(std::clamp<std::uint32_t>(read32(full->data() + 0x50) & 0x3ff, 1, 256));
            program.lds_bytes = read32(full->data() + 0x4c);
            const std::size_t stage_at = static_cast<std::size_t>(*record_at) + 0x54;
            const auto stage_data = data->subspan(stage_at, std::min<std::size_t>(0x460, data->size() - stage_at));
            program.stage_data.assign(stage_data.begin(), stage_data.end());
            // Root layout (+0x28, count +0x38) and used resources (+0x30, count +0x3c), 20-byte entries.
            for (const bool used : {false, true}) {
                const std::uint32_t count = read32(full->data() + (used ? 0x3c : 0x38));
                if (count == 0) continue;
                if (count > 16384) return "implausible FSSM root table size";
                const auto table = range(*data, static_cast<std::size_t>(read64(full->data() + (used ? 0x30 : 0x28))), 20u * count);
                if (!table) return "FSSM root table exceeds the payload";
                for (std::uint32_t i = 0; i < count; ++i) {
                    const std::uint8_t* e = table->data() + 20 * i;
                    if (used)
                        program.used.push_back({e[0], e[1], read32(e + 4), read32(e + 8), read32(e + 12), e[16], e[17], e[18]});
                    else
                        program.layout.push_back({read32(e), read32(e + 4), read32(e + 8), read32(e + 12), e[16], e[17]});
                }
            }
        }
        programs.push_back(std::move(program));
    }
    return nullptr;
}

}  // namespace

Classified classify(std::span<const std::uint8_t> bytes) {
    if (!tag_is(bytes, 0, "DXBC") || word(bytes, 24) != bytes.size()) return Invalid{"invalid DXBC header or length"};
    const auto count = word(bytes, 28);
    if (!count) return Invalid{"missing DXBC part count"};
    if (*count > (bytes.size() - 32) / 4) return Invalid{"invalid DXBC part table"};
    const std::size_t table_end = 32 + *count * 4;
    std::optional<Classified> shader;
    for (std::size_t field = 32; field < table_end; field += 4) {
        const std::size_t offset = *word(bytes, field);
        if (offset < table_end) return Invalid{"DXBC part overlaps part table"};
        if (!range(bytes, offset, 4)) return Invalid{"missing DXBC part tag"};
        const auto size = word(bytes, offset + 4);
        if (!size) return Invalid{"missing DXBC part length"};
        const auto body = range(bytes, offset + 8, *size);
        if (!body) return Invalid{"truncated DXBC part"};
        Classified current;
        if (tag_is(bytes, offset, "DXIL")) {
            current = classify_dxil(*body);
            if (std::holds_alternative<Invalid>(current)) return current;
        } else if (tag_is(bytes, offset, "SHEX") || tag_is(bytes, offset, "SHDR")) {
            if (*size >= 8 && word(*body, 4) == *size / 4 && *size % 4 == 0) current = Pc{};
            else return Invalid{"invalid legacy shader length"};
        } else {
            continue;
        }
        if (shader) return Invalid{"multiple executable parts in DXBC"};
        shader = current;
    }
    if (!shader) return Invalid{"no executable part in DXBC"};
    return *shader;
}

// RDNA2 ISA, VOP1, EXP, SOPP and source operand encodings. Interprets only
// initialized vector registers and one full, uncompressed MRT0 export.
std::string constant_pixel_export(std::span<const std::uint8_t> code, std::uint32_t (&color)[4]) {
    if (code.size() % 4 != 0) return "misaligned RDNA2 program";
    const std::size_t count = code.size() / 4;
    const auto at = [&](std::size_t i) { return read32(code.data() + 4 * i); };
    std::optional<std::uint32_t> registers[256];
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t instruction = at(i);
        if (instruction == 0x7e000000) continue;
        // VOP3 V_NOP has no operands or side effects; consume its full
        // two-word encoding even when unused operand fields are nonzero.
        if ((instruction & 0xffff0000) == 0xd5800000) {
            if (++i >= count) return "truncated VOP3 v_nop";
            continue;
        }
        if (instruction == 0xf800080f || instruction == 0xf800180f) {
            if (++i >= count) return "truncated export";
            const std::uint32_t operands = at(i);
            for (int c = 0; c < 4; ++c) {
                const auto& value = registers[(operands >> (8 * c)) & 0xff];
                if (!value) return "export reads an unknown vector register";
                color[c] = *value;
            }
            if (i + 2 != count || at(i + 1) != 0xbf810000) return "expected endpgm immediately after the final export";
            return {};
        }
        if ((instruction & 0xfe01fe00) == 0x7e000200) {
            const std::uint32_t source = instruction & 0x1ff;
            const std::size_t dest = (instruction >> 17) & 0xff;
            std::uint32_t value;
            if (source >= 128 && source <= 192) {
                value = source - 128;
            } else if (source >= 193 && source <= 208) {
                value = static_cast<std::uint32_t>(192 - static_cast<std::int32_t>(source));
            } else if (source >= 240 && source <= 247) {
                static constexpr float kInline[] = {0.5f, -0.5f, 1.0f, -1.0f, 2.0f, -2.0f, 4.0f, -4.0f};
                std::memcpy(&value, &kInline[source - 240], 4);
            } else if (source == 255) {
                if (++i >= count) return "truncated v_mov_b32 literal";
                value = at(i);
            } else if (source >= 256) {
                if (!registers[source - 256]) return "move reads an unknown vector register";
                value = *registers[source - 256];
            } else {
                return "unsupported v_mov_b32 source";
            }
            registers[dest] = value;
            continue;
        }
        return std::format("unsupported RDNA2 pixel instruction {:#010x} at byte {:#x}", instruction, i * 4);
    }
    return "pixel program has no final color export";
}

bool Program::constant_pixel_hlsl(std::string& out) const {
    if (std::string_view(stage) != "PS") {
        out = "constant-color lowering requires a pixel shader";
        return false;
    }
    std::uint32_t c[4];
    if (std::string error = constant_pixel_export(code, c); !error.empty()) {
        out = std::move(error);
        return false;
    }
    out = std::format(
        "float4 ps() : SV_Target0 {{ return asfloat(uint4(0x{:08x}u, 0x{:08x}u, 0x{:08x}u, 0x{:08x}u)); }}", c[0], c[1],
        c[2], c[3]);
    return true;
}

const char* loose_metadata(std::span<const std::uint8_t> meta, Program& program) {
    if (meta.size() < 0x10) return "short loose metadata";
    const std::uint32_t version = read32(meta.data());
    std::size_t head = 0, from = 0;
    if (version == 2) head = 0xc, from = 0x10;
    else if (version == 3) head = 0x14, from = 0x38;
    else return "unknown loose metadata version";
    if (read32(meta.data() + 4) + head != meta.size()) return "loose metadata size disagrees";
    for (std::size_t at = from; at + 32 <= meta.size(); at += 32) {
        const std::uint8_t* e = meta.data() + at;
        if (e[0] == 0x43) break;
        if (e[0] == 0x42) continue;
        if (e[0] != 0x41) return "unknown loose metadata record";
        const UsedResource used{e[4], e[5], read32(e + 8), read32(e + 12), 0, e[20], e[21], e[22]};
        program.used.push_back(used);
        // Root type 0 on a view (SRV 0, CBV 2, UAV 3) is a root descriptor the
        // console passes as an index (one SGPR) into a runtime-built array of
        // 16-byte buffer descriptors; it becomes root type 7 here.
        std::uint32_t type = used.root, sgprs = 0;
        if (used.root == 0 && (used.kind == 0 || used.kind == 2 || used.kind == 3)) type = 7, sgprs = 1;
        else if (used.root == 3) sgprs = 1;
        else if (used.root == 1) sgprs = 2;
        else if (used.root == 0) sgprs = used.dwords;
        const bool known = std::any_of(program.layout.begin(), program.layout.end(), [&](const RootParam& p) { return p.slot == used.slot; });
        if (sgprs && !known) program.layout.push_back({type, used.table_offset, sgprs, used.lower_bound, used.user_data, used.slot});
    }
    return nullptr;
}

// Some position-only descriptions have blank VS resource registers.
// The fetch prologue still reads the vertex table from s[0:1] and the base
// vertex from s2, the same ABI as descriptions with those registers set.
bool has_vertex_fetch_prologue(std::span<const std::uint32_t> words) {
    const auto instructions = rdna2::decode_all(words.first(std::min<std::size_t>(words.size(), 32)));
    const auto is = [](const rdna2::Instruction& inst, std::string_view name) {
        const char* mnemonic = rdna2::mnemonic(inst.encoding, inst.opcode);
        return mnemonic && name == mnemonic;
    };
    for (std::size_t i = 0; i + 3 < instructions.size(); ++i) {
        const auto& move = instructions[i], &mask = instructions[i + 1], &load = instructions[i + 2], &add = instructions[i + 3];
        if (is(move, "s_mov_b64") && move.src0 == 0 && move.dst >= 4 && move.dst % 2 == 0 &&
            is(mask, "s_bfe_u32") && mask.dst == move.dst + 1 && mask.src0 == mask.dst &&
            mask.has_literal && mask.literal == 0x00080000 &&
            is(load, "s_load_dwordx4") && load.src0 * 2 == move.dst &&
            is(add, "v_add_nc_u32") && add.dst == 0 && add.src0 == 2 && add.src1 == 0)
            return true;
    }
    return false;
}

const char* description_stage(const GraphicsParts& parts, int stage, Program& out) {
    if (stage != kStagePs && stage != kStageVs) return "only vertex and pixel stages";
    const auto code = parts.code[stage];
    const auto meta = parts.meta[stage];
    if (code.empty() || code.size() % 4) return "the stage has no code";
    if (parts.packet.size() < 0x5c) return "short register packet";
    out = Program{stage == kStagePs ? "PS" : "VS", 64, {}};
    if (const char* error = loose_metadata(meta, out)) return error;
    const std::uint32_t dwords = meta.size() >= 12 ? read32(meta.data() + 8) : 0;
    const std::size_t bytes = dwords && dwords * 4ull <= code.size() ? dwords * 4ull : code.size();
    out.code.assign(code.begin(), code.begin() + static_cast<std::ptrdiff_t>(bytes));
    std::vector<std::uint32_t> words(bytes / 4);
    std::memcpy(words.data(), out.code.data(), bytes);
    out.wave_size = rdna2::looks_wave64(words) ? 64 : 32;
    const std::size_t rsrc1 = stage == kStagePs ? 0x038 : 0x04c;
    const std::uint32_t r1 = read32(parts.packet.data() + rsrc1), r2 = read32(parts.packet.data() + rsrc1 + 4);
    out.user_sgprs_hint = (r2 >> 1) & 31;
    if (stage == kStageVs && r1 == 0 && r2 == 0 && out.layout.empty() && has_vertex_fetch_prologue(words))
        out.user_sgprs_hint = 3;
    out.vgprs = static_cast<std::uint16_t>(std::min<std::uint32_t>(((r1 & 0x3f) + 1) * (out.wave_size == 64 ? 4 : 8), 256));
    return nullptr;
}

std::uint32_t description_ps_input_ena(const GraphicsParts& parts) {
    return parts.packet.size() >= 0x5c ? read32(parts.packet.data() + 0x058) : 0;
}

std::optional<std::vector<VsInput>> vs_inputs(const Program& program) {
    const auto& data = program.stage_data;
    if (data.size() < 0xc8) return std::nullopt;
    const std::uint32_t count = read32(data.data() + 0xc4);
    if (count > 32) return std::nullopt;
    std::vector<VsInput> inputs;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* e = data.data() + 0x24 + 5 * i;
        inputs.push_back({e[0], e[1], static_cast<std::uint8_t>(e[2] & 0xf), e[3]});
    }
    return inputs;
}

const char* native_programs(std::span<const std::uint8_t> dxil, std::vector<Program>& programs) {
    if (!tag_is(dxil, 24, "XDAT")) return "Xbox program has no XDAT index";
    const auto count = word(dxil, 28);
    if (!count || *count > 64) return "invalid XDAT count";
    const std::size_t end = 36 + *count * 12;
    if (end > dxil.size()) return "truncated XDAT index";
    for (std::size_t at = 36; at < end; at += 12) {
        const std::size_t kind = *word(dxil, at), offset = *word(dxil, at + 4), size = *word(dxil, at + 8);
        if (offset < end) return "XDAT entry overlaps its index";
        const auto blob = range(dxil, offset, size);
        if (!blob) return "XDAT entry outside DXIL";
        if (kind == 12) {
            if (const char* error = read_fssm(*blob, programs)) return error;
        } else if (kind == 13) {
            if (!tag_is(*blob, 0, "XBCH") || word(*blob, 4) != 3u) return "unsupported XBCH version";
            const auto packed = wide(*blob, 8);
            if (!packed) return "missing XBCH packed size";
            const auto expanded = wide(*blob, 16);
            if (!expanded) return "missing XBCH expanded size";
            const auto zlib = range(*blob, 24, static_cast<std::size_t>(*packed));
            if (!zlib) return "truncated XBCH stream";
            if (*expanded > kMaxInflated || zlib->size() < 6 || ((*zlib)[1] & 0x20)) return "unsupported XBCH compressed payload";
            std::vector<std::uint8_t> unpacked(static_cast<std::size_t>(*expanded));
            const auto inflated = dstorage::zlib_decompress(*zlib, unpacked);
            if (inflated.error) return inflated.error;
            const std::uint32_t checksum = adler32(unpacked);
            const std::uint8_t* trailer = zlib->data() + zlib->size() - 4;
            const std::uint32_t stored = (std::uint32_t{trailer[0]} << 24) | (std::uint32_t{trailer[1]} << 16) |
                                         (std::uint32_t{trailer[2]} << 8) | trailer[3];
            if (inflated.written != unpacked.size() || stored != checksum)
                return "XBCH expanded length or checksum mismatch";
            if (const char* error = read_fssm(unpacked, programs)) return error;
        }
    }
    if (programs.empty()) return "XDAT contains no supported native programs";
    return nullptr;
}

std::uint32_t adler32(std::span<const std::uint8_t> data) {
    std::uint32_t a = 1, b = 0;
    for (std::uint8_t byte : data) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

}  // namespace xc::shader
