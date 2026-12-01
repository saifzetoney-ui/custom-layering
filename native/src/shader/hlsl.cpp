#include "shader/hlsl.h"

#include "shader/bindings.h"

#include <algorithm>
#include <cctype>
#include <bit>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace xc::shader::hlsl {

namespace {

using rdna2::Encoding;
using rdna2::Instruction;
using Name = std::string_view;

constexpr std::uint32_t bits(std::uint32_t word, int high, int low) {
    return (word >> low) & ((1u << (high - low + 1)) - 1);
}
bool starts(Name name, Name prefix) { return name.starts_with(prefix); }
bool has(Name name, Name part) { return name.find(part) != Name::npos; }
std::string hex(std::uint32_t v) { return std::format("0x{:08x}u", v); }

constexpr std::uint32_t kInlineFloats[] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000,
                                           0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};

// Helpers every lowered program shares.
constexpr const char* kPrelude = R"(static uint g_lane;
uint64_t U64(uint lo, uint hi) { return (uint64_t(hi) << 32) | uint64_t(lo); }
uint lane_bit(uint lo, uint hi, uint l) { return ((l < 32u ? lo : hi) >> (l & 31u)) & 1u; }
float mul_legacy(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; }
float med3f(float a, float b, float c) { return max(min(a, b), min(max(a, b), c)); }
int med3i(int a, int b, int c) { return max(min(a, b), min(max(a, b), c)); }
uint med3u(uint a, uint b, uint c) { return max(min(a, b), min(max(a, b), c)); }
uint bfe_u(uint x, uint o, uint w) { o &= 31u; w &= 31u; if (w == 0u) return 0u; return (x >> o) & ((1u << w) - 1u); }
int bfe_i(uint x, uint o, uint w) { o &= 31u; w &= 31u; if (w == 0u) return 0; if (o + w >= 32u) return int(x) >> o; return int(x << (32u - o - w)) >> (32u - w); }
uint sbfe_u(uint x, uint o, uint w) { o &= 31u; if (w == 0u) return 0u; if (w >= 32u) return x >> o; return (x >> o) & ((1u << w) - 1u); }
int sbfe_i(uint x, uint o, uint w) { o &= 31u; if (w == 0u) return 0; if (o + w >= 32u) return int(x) >> o; return int(x << (32u - o - w)) >> (32u - w); }
uint64_t sbfe_u64(uint64_t x, uint o, uint w) { o &= 63u; if (w == 0u) return 0ull; if (w >= 64u) return x >> o; return (x >> o) & ((1ull << w) - 1ull); }
uint flbit(uint x) { return x == 0u ? 0xffffffffu : 31u - firstbithigh(x); }
uint flbit_i(int x) { return (x == 0 || x == -1) ? 0xffffffffu : 31u - firstbithigh(x); }
uint ffl64(uint lo, uint hi) { return lo != 0u ? firstbitlow(lo) : (hi != 0u ? 32u + firstbitlow(hi) : 0xffffffffu); }
uint cvt_u32(float f) { return (f != f || f <= 0.0f) ? 0u : (f >= 4294967296.0f ? 0xffffffffu : uint(f)); }
int cvt_i32(float f) { return f != f ? 0 : (f <= -2147483648.0f ? int(0x80000000u) : (f >= 2147483648.0f ? 0x7fffffff : int(f))); }
float fract_amd(float x) { return min(x - floor(x), asfloat(0x3f7fffffu)); }
float h2f(uint x) { return f16tof32(x & 0xffffu); }
uint f2h(float f) { return f32tof16(f) & 0xffffu; }
uint wqm32(uint x) { uint t = (x | (x >> 1) | (x >> 2) | (x >> 3)) & 0x11111111u; return t * 15u; }
uint perm_one(uint s0, uint s1, uint sel) {
    if (sel < 4u) return (s1 >> (sel * 8u)) & 0xffu;
    if (sel < 8u) return (s0 >> ((sel - 4u) * 8u)) & 0xffu;
    if (sel == 8u) return ((s1 >> 15) & 1u) * 0xffu;
    if (sel == 9u) return ((s1 >> 31) & 1u) * 0xffu;
    if (sel == 10u) return ((s0 >> 15) & 1u) * 0xffu;
    if (sel == 11u) return ((s0 >> 31) & 1u) * 0xffu;
    return sel == 12u ? 0u : 0xffu;
}
uint perm(uint s0, uint s1, uint s2) {
    return perm_one(s0, s1, s2 & 0xffu) | (perm_one(s0, s1, (s2 >> 8) & 0xffu) << 8) |
           (perm_one(s0, s1, (s2 >> 16) & 0xffu) << 16) | (perm_one(s0, s1, s2 >> 24) << 24);
}
uint cube_axis(float x, float y, float z) { float ax = abs(x), ay = abs(y), az = abs(z); return (az >= ax && az >= ay) ? 2u : (ay >= ax ? 1u : 0u); }
float cubeid(float x, float y, float z) { uint m = cube_axis(x, y, z); return m == 2u ? (z < 0.0f ? 5.0f : 4.0f) : (m == 1u ? (y < 0.0f ? 3.0f : 2.0f) : (x < 0.0f ? 1.0f : 0.0f)); }
float cubesc(float x, float y, float z) { uint m = cube_axis(x, y, z); return m == 2u ? (z < 0.0f ? -x : x) : (m == 1u ? x : (x < 0.0f ? z : -z)); }
float cubetc(float x, float y, float z) { uint m = cube_axis(x, y, z); return m == 2u ? -y : (m == 1u ? (y < 0.0f ? -z : z) : -y); }
float cubema(float x, float y, float z) { uint m = cube_axis(x, y, z); return 2.0f * (m == 2u ? z : (m == 1u ? y : x)); }
// Console cube coordinates: s and t in [1, 2] and a face id (+x -x +y -y +z -z).
float3 cube_dir(float s, float t, float face) {
    float u = s * 2.0f - 3.0f, v = t * 2.0f - 3.0f;
    uint f = uint(face) & 7u;
    if (f == 0u) return float3(1.0f, -v, -u);
    if (f == 1u) return float3(-1.0f, -v, u);
    if (f == 2u) return float3(u, 1.0f, v);
    if (f == 3u) return float3(u, -1.0f, -v);
    if (f == 4u) return float3(u, -v, 1.0f);
    return float3(-u, -v, -1.0f);
}
// DPP16 source lane for a row control, and whether it exists.
uint dpp_src(uint ctrl, uint l, out bool ok) {
    uint row = l & ~15u, i = l & 15u;
    ok = true;
    if (ctrl <= 0xffu) return (l & ~3u) | ((ctrl >> ((l & 3u) * 2u)) & 3u);
    if (ctrl >= 0x101u && ctrl <= 0x10fu) { uint s = i + (ctrl & 15u); ok = s < 16u; return row + (s & 15u); }
    if (ctrl >= 0x111u && ctrl <= 0x11fu) { uint n = ctrl & 15u; ok = i >= n; return row + ((i - n) & 15u); }
    if (ctrl >= 0x121u && ctrl <= 0x12fu) return row + ((i - (ctrl & 15u)) & 15u);
    if (ctrl == 0x140u) return row + (15u - i);
    if (ctrl == 0x141u) return (l & ~7u) + (7u - (l & 7u));
    if (ctrl >= 0x150u && ctrl <= 0x15fu) return row + (ctrl & 15u);
    if (ctrl >= 0x160u && ctrl <= 0x16fu) return row + (i ^ (ctrl & 15u));
    ok = false;
    return l;
}
// SDWA operand select: bytes 0-3, words 0-1, or the dword.
uint sdwa_sel(uint x, uint sel, bool sext) {
    if (sel < 4u) { uint b = (x >> (sel * 8u)) & 0xffu; return sext ? uint(int(b << 24) >> 24) : b; }
    if (sel < 6u) { uint w = (x >> ((sel - 4u) * 16u)) & 0xffffu; return sext ? uint(int(w << 16) >> 16) : w; }
    return x;
}
uint sdwa_dst(uint old, uint r, uint sel, uint unused) {
    if (sel >= 6u) return r;
    uint shift = sel < 4u ? sel * 8u : (sel - 4u) * 16u;
    uint width = sel < 4u ? 8u : 16u;
    uint m = ((1u << width) - 1u) << shift;
    uint v = (r << shift) & m;
    if (unused == 2u) return (old & ~m) | v;
    if (unused == 1u && ((r >> (width - 1u)) & 1u) != 0u) return v | ~(m | ((1u << shift) - 1u));
    return v;
}
)";

// D3D12 filter names by (min, mag, mip) linear bits.
constexpr const char* kFilters[8] = {
    "MIN_MAG_MIP_POINT",        "MIN_MAG_POINT_MIP_LINEAR",        "MIN_POINT_MAG_LINEAR_MIP_POINT",
    "MIN_POINT_MAG_MIP_LINEAR", "MIN_LINEAR_MAG_MIP_POINT",        "MIN_LINEAR_MAG_POINT_MIP_LINEAR",
    "MIN_MAG_LINEAR_MIP_POINT", "MIN_MAG_MIP_LINEAR"};
constexpr const char* kAddress[8] = {"WRAP", "MIRROR", "CLAMP", "MIRROR_ONCE", "CLAMP", "MIRROR_ONCE", "BORDER", "MIRROR_ONCE"};
constexpr const char* kCompare[8] = {"NEVER", "LESS", "EQUAL", "LESS_EQUAL", "GREATER", "NOT_EQUAL", "GREATER_EQUAL", "ALWAYS"};

// A console sampler descriptor (S#) as a root signature static sampler.
std::string static_sampler(const std::array<std::uint32_t, 4>& s, bool comparison, std::uint32_t reg) {
    const std::uint32_t mag = bits(s[2], 21, 20), min = bits(s[2], 23, 22), mip = bits(s[2], 27, 26);
    const bool aniso = mag >= 2 || min >= 2;
    const std::uint32_t reduction = bits(s[0], 30, 29);
    std::string filter = comparison ? "COMPARISON_" : reduction == 1 ? "MINIMUM_" : reduction == 2 ? "MAXIMUM_" : "";
    if (aniso) filter += "ANISOTROPIC";
    else filter += kFilters[((min & 1) << 2) | ((mag & 1) << 1) | (mip == 2 ? 1 : 0)];
    const float min_lod = static_cast<float>(bits(s[1], 11, 0)) / 256.0f;
    const float max_lod = static_cast<float>(bits(s[1], 23, 12)) / 256.0f;
    const auto bias_raw = static_cast<std::int32_t>(bits(s[2], 13, 0) << 18) >> 18;
    const float bias = static_cast<float>(bias_raw) / 256.0f;
    const std::uint32_t border = bits(s[3], 31, 30);
    const char* color = border == 2 ? "OPAQUE_WHITE" : border == 1 ? "OPAQUE_BLACK" : "TRANSPARENT_BLACK";
    return std::format(
        ", StaticSampler(s{}, space=1, filter=FILTER_{}, addressU=TEXTURE_ADDRESS_{}, addressV=TEXTURE_ADDRESS_{}, "
        "addressW=TEXTURE_ADDRESS_{}, mipLODBias={:.4f}, maxAnisotropy={}, comparisonFunc=COMPARISON_{}, "
        "borderColor=STATIC_BORDER_COLOR_{}, minLOD={:.4f}, maxLOD={:.4f})",
        reg, filter, kAddress[bits(s[0], 2, 0)], kAddress[bits(s[0], 5, 3)], kAddress[bits(s[0], 8, 6)], bias,
        1u << std::min<std::uint32_t>(bits(s[0], 11, 9), 4), comparison ? kCompare[bits(s[0], 14, 12)] : "NEVER", color,
        min_lod, max_lod);
}

// GFX10 unified buffer formats (MTBUF FORMAT, bits 25:19): component bit
// widths from the lowest bits up, and the numeric type ('u' unorm, 's'
// snorm, 'U' uint or uscaled, 'S' sint or sscaled, 'f' float).
struct BufferFormat {
    int bits[4];
    char type;
};
std::optional<BufferFormat> buffer_format(std::uint32_t f) {
    const auto pick = [](std::uint32_t i, const char* types) { return types[i]; };
    if (f >= 1 && f <= 6) return BufferFormat{{8, 0, 0, 0}, pick(f - 1, "usUSUS")};
    if (f >= 7 && f <= 13) return BufferFormat{{16, 0, 0, 0}, pick(f - 7, "usUSUSf")};
    if (f >= 14 && f <= 19) return BufferFormat{{8, 8, 0, 0}, pick(f - 14, "usUSUS")};
    if (f == 20 || f == 21 || f == 22) return BufferFormat{{32, 0, 0, 0}, pick(f - 20, "USf")};
    if (f >= 23 && f <= 29) return BufferFormat{{16, 16, 0, 0}, pick(f - 23, "usUSUSf")};
    if (f >= 37 && f <= 43) return BufferFormat{{11, 11, 10, 0}, pick(f - 37, "usUSUSf")};
    if (f >= 44 && f <= 49) return BufferFormat{{10, 10, 10, 2}, pick(f - 44, "usUSUS")};
    if (f >= 56 && f <= 61) return BufferFormat{{8, 8, 8, 8}, pick(f - 56, "usUSUS")};
    if (f >= 62 && f <= 64) return BufferFormat{{32, 32, 0, 0}, pick(f - 62, "USf")};
    if (f >= 65 && f <= 71) return BufferFormat{{16, 16, 16, 16}, pick(f - 65, "usUSUSf")};
    if (f >= 72 && f <= 74) return BufferFormat{{32, 32, 32, 0}, pick(f - 72, "USf")};
    if (f >= 75 && f <= 77) return BufferFormat{{32, 32, 32, 32}, pick(f - 75, "USf")};
    return std::nullopt;
}

class Emitter {
  public:
    Emitter(const ir::Program& p, const Program& meta, Output& out, const GraphicsInfo* graphics = nullptr)
        : p_(p), meta_(meta), out_(out), wave64_(p.wave64), tracer_(p, bind::user_sgprs(meta)), graphics_(graphics) {
        const std::string_view stage = meta.stage;
        stage_ = stage == "VS" ? 1 : stage == "PS" ? 2 : 0;
    }

    bool run();

  private:
    const ir::Program& p_;
    const Program& meta_;
    Output& out_;
    bool wave64_;
    bind::Tracer tracer_;
    std::string body_;
    std::map<std::uint32_t, std::vector<bind::Site>> sites_;
    std::map<std::array<std::uint32_t, 5>, std::uint32_t> samplers_;  // S# dwords + comparison -> register
    std::map<std::uint32_t, std::uint32_t> root_buffers_;            // user-data dword -> index
    std::uint32_t user_sgprs_ = 0;
    bool uses_lds_ = false;
    bool uses_code_ = false;
    const GraphicsInfo* graphics_ = nullptr;
    int stage_ = 0;  // 0 compute, 1 vertex, 2 pixel
    std::set<std::uint32_t> params_;               // vertex exports
    std::map<std::uint32_t, bool> attrs_;           // pixel attribute -> read flat (v_interp_mov only)
    std::uint32_t targets_ = 0;
    bool depth_ = false;
    bool exports();
    bool interpolate();
    std::string returned() const { return stage_ ? "return o;" : "return;"; }
    bool vgpr_array_ = false;  // M0-relative access: VGPRs live in an indexable array
    std::set<std::uint16_t> regs_;
    const Instruction* ins_ = nullptr;
    Name name_;

    // ---- control flow ---------------------------------------------------
    std::vector<std::string> block_code_, conditions_;
    std::string text_;
    int indent_ = 1;
    bool structure_too_deep_ = false;
    struct Frame {
        enum Kind { If, Loop, Block } kind;
        std::uint32_t label;  // loop header, or the block's follow node
        std::uint32_t id;
        bool crossed = false;  // a multi-level jump passes out through it
    };
    std::vector<Frame> frames_;
    std::uint32_t frame_ids_ = 0;
    std::vector<std::uint32_t> rpo_;
    std::vector<std::vector<std::uint32_t>> children_;
    std::vector<std::uint8_t> merge_, header_;

    void put(const std::string& text) {
        text_.append(static_cast<std::size_t>(std::min(indent_, 8)) * 2, ' ');
        text_ += text;
        text_ += '\n';
    }
    void put_block(std::uint32_t b) {
        const std::string& code = block_code_[b];
        for (std::size_t at = 0; at < code.size();) {
            const std::size_t end = code.find('\n', at);
            std::string_view text(code.data() + at, (end == std::string::npos ? code.size() : end) - at);
            at = end == std::string::npos ? code.size() : end + 1;
            while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
            put(std::string(text));
        }
    }
    bool structure();
    void dispatcher();
    void tree(std::uint32_t x);
    void within(std::uint32_t x, const std::vector<std::uint32_t>& merges, std::size_t next);
    void branch(std::uint32_t from, std::uint32_t to);
    void go(Frame::Kind kind, std::uint32_t label);
    void close(const Frame& frame);

    void line(const std::string& text) {
        body_ += "            ";
        body_ += text;
        body_ += '\n';
    }
    bool fail(std::string why) {
        if (out_.error.empty()) {
            out_.error = std::format("{}: {}", name_.empty() ? rdna2::encoding_name(ins_->encoding) : name_, why);
            out_.error_offset = ins_->offset;
        }
        return false;
    }
    std::string rc(std::uint32_t index) const { return std::format("RC({}u)", index); }
    // A typed local for a heap descriptor: DXC 1.9 crashes on casts of
    // ResourceDescriptorHeap[i] used in place, but takes typed assignments.
    std::uint32_t handles_ = 0;
    std::string handle(const std::string& type, const std::string& index, bool sampler = false) {
        const std::string name = std::format("h{}", handles_++);
        line(std::format("{} {} = {}[{}];", type, name, sampler ? "SamplerDescriptorHeap" : "ResourceDescriptorHeap", index));
        return name;
    }
    std::string active() const { return "active"; }

    // ---- operands -------------------------------------------------------
    std::optional<std::string> src(std::uint32_t code) {
        if (code <= 105) return std::format("s{}", code);
        switch (code) {
            case 106: return std::string("vcc_lo");
            case 107: return std::string("vcc_hi");
            case 124: return std::string("m0");
            case 125: return std::string("0u");
            case 126: return std::string("exec_lo");
            case 127: return std::string("exec_hi");
            case 251: return std::string("((vcc_lo | vcc_hi) == 0u ? 1u : 0u)");
            case 252: return std::string("((exec_lo | exec_hi) == 0u ? 1u : 0u)");
            case 253: return std::string("(scc ? 1u : 0u)");
            case 255: return hex(ins_->literal);
            default: break;
        }
        if (code >= 128 && code <= 192) return std::format("{}u", code - 128);
        if (code >= 193 && code <= 208) return hex(static_cast<std::uint32_t>(-static_cast<std::int32_t>(code - 192)));
        if (code >= 240 && code <= 248) return hex(kInlineFloats[code - 240]);
        if (code >= 256 && code < 512) return std::format("v{}", code - 256);
        fail(std::format("source operand {}", code));
        return std::nullopt;
    }
    // 64-bit source: register pairs, sign-extended inline integers, zero-extended literals.
    std::optional<std::string> src64(std::uint32_t code, bool f64 = false) {
        if (code <= 105 || code == 106 || code == 126) {
            const auto lo = src(code), hi = src(code + 1);
            return std::format("U64({}, {})", *lo, *hi);
        }
        if (code >= 256 && code < 511) return std::format("U64(v{}, v{})", code - 256, code - 255);
        if (code >= 128 && code <= 192) return std::format("{}ull", code - 128);
        if (code >= 193 && code <= 208) return std::format("U64({}, 0xffffffffu)", hex(static_cast<std::uint32_t>(-static_cast<std::int32_t>(code - 192))));
        if (code >= 240 && code <= 248) {
            if (!f64) return std::format("U64({}, 0u)", hex(kInlineFloats[code - 240]));
            static constexpr double kDoubles[] = {0.5, -0.5, 1.0, -1.0, 2.0, -2.0, 4.0, -4.0, 0.15915494309189535};
            const auto raw = std::bit_cast<std::uint64_t>(kDoubles[code - 240]);
            return std::format("U64({}, {})", hex(static_cast<std::uint32_t>(raw)), hex(static_cast<std::uint32_t>(raw >> 32)));
        }
        if (code == 255) return f64 ? std::format("U64(0u, {})", hex(ins_->literal)) : std::format("U64({}, 0u)", hex(ins_->literal));
        if (code == 125) return std::string("0ull");
        fail(std::format("64-bit source operand {}", code));
        return std::nullopt;
    }
    std::optional<std::string> sdst(std::uint32_t code) {
        if (code <= 105) return std::format("s{}", code);
        if (code == 106) return std::string("vcc_lo");
        if (code == 107) return std::string("vcc_hi");
        if (code == 124) return std::string("m0");
        if (code == 126) return std::string("exec_lo");
        if (code == 127) return std::string("exec_hi");
        if (code == 125) return std::string("sink");
        fail(std::format("scalar destination {}", code));
        return std::nullopt;
    }
    bool set_s64(std::uint32_t code, const std::string& value) {
        const auto lo = sdst(code), hi = sdst(code == 125 ? 125 : code + 1);
        if (!lo || !hi) return false;
        line(std::format("{{ uint64_t t = {}; {} = uint(t); {} = uint(t >> 32); }}", value, *lo, *hi));
        return true;
    }
    // A lane mask result (VCC, an SGPR pair, or EXEC) from a per-lane condition.
    bool set_mask(std::uint32_t code, const std::string& condition) {
        line(std::format("{{ uint4 b = WaveActiveBallot(active && ({}));", condition));
        const auto lo = sdst(code);
        if (!lo) return false;
        if (wave64_) {
            const auto hi = sdst(code == 125 ? 125 : code + 1);
            if (!hi) return false;
            line(std::format("  {} = b.x; {} = b.y; }}", *lo, *hi));
        } else {
            line(std::format("  {} = b.x; }}", *lo));
        }
        return true;
    }
    std::string mask_lo(std::uint32_t code) { return *src(code); }
    std::string mask_hi(std::uint32_t code) { return wave64_ ? *src(code + 1) : std::string("0u"); }
    std::string lane_of(std::uint32_t code) { return std::format("(lane_bit({}, {}, g_lane) != 0u)", mask_lo(code), mask_hi(code)); }

    // ---- lowering -------------------------------------------------------
    bool scalar();
    bool smem();
    bool valu();
    bool lds();
    bool buffer();
    bool image();
    bool global();
    bool instruction();

    const bind::Site* site(bind::Operand operand) const {
        const auto found = sites_.find(static_cast<std::uint32_t>(ins_ - p_.code.data()));
        if (found == sites_.end()) return nullptr;
        for (const auto& s : found->second)
            if (s.operand == operand) return &s;
        return nullptr;
    }
    std::uint32_t root_buffer(std::uint32_t user_dword) {
        const auto [it, added] = root_buffers_.emplace(user_dword, static_cast<std::uint32_t>(root_buffers_.size()));
        return it->second;
    }
    // Where an address computed from a scalar base points, as an HLSL load of `dwords`.
    std::optional<std::string> memory_load(const bind::Site& s, const std::string& address, std::uint32_t dwords);
    std::string desc_dword(std::uint32_t sgpr) { return std::format("s{}", sgpr); }
};

std::optional<std::string> Emitter::memory_load(const bind::Site& s, const std::string& address, std::uint32_t dwords) {
    const char* loads[] = {"", "Load", "Load2", "Load3", "Load4"};
    if (s.kind == bind::Kind::CodeData) {
        uses_code_ = true;
        std::string v = "uint4(";
        for (std::uint32_t k = 0; k < 4; ++k)
            v += k < dwords ? std::format("code_data(clamp((({}) >> 2) + {}u, CODE_BASE, CODE_LAST))", address, k) : "0u",
                v += k < 3 ? ", " : ")";
        return v;
    }
    if (s.kind == bind::Kind::RootAddress) {
        const RootParam* param = nullptr;
        for (const auto& p : meta_.layout)
            if (p.slot == s.slot && p.type == 1) param = &p;
        if (!param) {
            fail("root descriptor address without a layout entry");
            return std::nullopt;
        }
        const std::uint32_t k = root_buffer(param->user_data);
        const std::string h = handle("ByteAddressBuffer", rc(user_sgprs_ + 3 + k));
        std::string v = std::format("{}.{}(({}) - {})", h, loads[std::min<std::uint32_t>(dwords, 4)], address, rc(param->user_data));
        if (dwords == 1) return std::format("uint4({}, 0u, 0u, 0u)", v);
        if (dwords == 2) return std::format("uint4({}, 0u, 0u)", v);
        if (dwords == 3) return std::format("uint4({}, 0u)", v);
        return v;
    }
    fail(std::format("memory at {} ({})", bind::kind_name(s.kind), s.reason ? s.reason : "no reason"));
    return std::nullopt;
}

bool Emitter::scalar() {
    const Instruction& ins = *ins_;
    const Name n = name_;
    if (ins.encoding == Encoding::Sopp) {
        if (n == "s_barrier") return line("GroupMemoryBarrierWithGroupSync();"), true;
        if (starts(n, "s_cbranch") || n == "s_branch" || n == "s_endpgm" || n == "s_nop" || n == "s_waitcnt" ||
            n == "s_inst_prefetch" || n == "s_sendmsg" || n == "s_setprio" || n == "s_sleep" || n == "s_icache_inv" ||
            n == "s_clause" || n == "s_waitcnt_depctr" || n == "s_code_end" || n == "s_ttracedata")
            return true;
        return fail("program control");
    }
    if (ins.encoding == Encoding::Sopk) {
        const auto simm = static_cast<std::int32_t>(static_cast<std::int16_t>(ins.src0 & 0xffff));
        const auto d = sdst(ins.dst);
        if (!d) return false;
        if (n == "s_movk_i32") return line(std::format("{} = {};", *d, hex(static_cast<std::uint32_t>(simm)))), true;
        if (n == "s_cmovk_i32") return line(std::format("if (scc) {} = {};", *d, hex(static_cast<std::uint32_t>(simm)))), true;
        if (starts(n, "s_cmpk_")) {
            const bool sign = n.ends_with("_i32");
            const std::string a = sign ? std::format("int({})", *d) : *d;
            const std::string b = sign ? std::format("int({})", hex(static_cast<std::uint32_t>(simm))) : hex(ins.src0 & 0xffff);
            const Name op = n.substr(7, 2);
            const char* cmp = op == "eq" ? "==" : op == "lg" ? "!=" : op == "gt" ? ">" : op == "ge" ? ">=" : op == "lt" ? "<" : "<=";
            return line(std::format("scc = {} {} {};", a, cmp, b)), true;
        }
        if (n == "s_addk_i32")
            return line(std::format("{{ int a = int({0}), b = {1}; int r = a + b; scc = ((a >= 0) == (b >= 0)) && ((r >= 0) != (a >= 0)); {0} = uint(r); }}",
                                    *d, simm)),
                   true;
        if (n == "s_mulk_i32") return line(std::format("{0} = uint(int({0}) * {1});", *d, simm)), true;
        if (starts(n, "s_setreg_imm32") || starts(n, "s_waitcnt_")) return true;  // float mode bits: not modelled
        return fail("scalar immediate instruction");
    }
    if (ins.encoding == Encoding::Sopc) {
        const bool wide = n.ends_with("_u64");
        const auto a = wide ? src64(ins.src0) : src(ins.src0);
        const auto b = wide ? src64(ins.src1) : src(ins.src1);
        if (!a || !b) return false;
        if (starts(n, "s_bitcmp")) {
            const bool one = starts(n, "s_bitcmp1");
            if (n.ends_with("_b64"))
                return line(std::format("scc = ((({} >> ({} & 63u)) & 1ull) != 0ull) == {};", *src64(ins.src0), *b, one ? "true" : "false")), true;
            return line(std::format("scc = ((({} >> ({} & 31u)) & 1u) != 0u) == {};", *a, *b, one ? "true" : "false")), true;
        }
        const bool sign = n.ends_with("_i32");
        const Name op = n.substr(6, 2);
        const char* cmp = op == "eq" ? "==" : op == "lg" ? "!=" : op == "gt" ? ">" : op == "ge" ? ">=" : op == "lt" ? "<" : "<=";
        if (sign) return line(std::format("scc = int({}) {} int({});", *a, cmp, *b)), true;
        return line(std::format("scc = {} {} {};", *a, cmp, *b)), true;
    }
    if (ins.encoding == Encoding::Sop1) {
        if (n == "s_getpc_b64") return set_s64(ins.dst, std::format("{}ull", ins.offset + 4));
        if (n == "s_setpc_b64") return true;  // a long jump: the block exit
        const bool wide = n.ends_with("_b64") && !starts(n, "s_bcnt") && !starts(n, "s_ff") && !starts(n, "s_flbit") &&
                          !starts(n, "s_bitset");
        if (has(n, "saveexec") || has(n, "wrexec")) {
            const bool b64 = n.ends_with("_b64");
            const auto s = b64 ? src64(ins.src0) : src(ins.src0);
            if (!s) return false;
            const std::string exec = b64 ? "U64(exec_lo, exec_hi)" : "exec_lo";
            const std::string type = b64 ? "uint64_t" : "uint";
            std::string op;
            const Name base = n.substr(2, n.find(has(n, "saveexec") ? "_saveexec" : "_wrexec") - 2);
            if (base == "and") op = "s & e";
            else if (base == "or") op = "s | e";
            else if (base == "xor") op = "s ^ e";
            else if (base == "andn2") op = "s & ~e";
            else if (base == "orn2") op = "s | ~e";
            else if (base == "nand") op = "~(s & e)";
            else if (base == "nor") op = "~(s | e)";
            else if (base == "xnor") op = "~(s ^ e)";
            else if (base == "andn1") op = "~s & e";
            else if (base == "orn1") op = "~s | e";
            else return fail("exec mask operation");
            const bool write = has(n, "wrexec");  // D = the new EXEC rather than the old
            line(std::format("{{ {0} s = {1}; {0} e = {2}; {0} r = {3};", type, *s, exec, op));
            if (b64) {
                line("  exec_lo = uint(r); exec_hi = uint(r >> 32); scc = r != 0ull;");
                if (!set_s64(ins.dst, write ? "r" : "e")) return false;
            } else {
                line("  exec_lo = r; scc = r != 0u;");
                const auto d = sdst(ins.dst);
                if (!d) return false;
                line(std::format("  {} = {};", *d, write ? "r" : "e"));
            }
            line("}");
            return true;
        }
        if (wide) {
            const auto s = src64(ins.src0);
            if (!s) return false;
            if (n == "s_mov_b64") return set_s64(ins.dst, *s);
            if (n == "s_cmov_b64") {
                const auto d = src64(ins.dst);
                return set_s64(ins.dst, std::format("scc ? {} : {}", *s, *d));
            }
            if (n == "s_not_b64") return line(std::format("{{ uint64_t r = ~{}; scc = r != 0ull;", *s)), set_s64(ins.dst, "r") && (line("}"), true);
            if (n == "s_wqm_b64")
                return line(std::format("{{ uint64_t x = {}; uint64_t t = (x | (x >> 1) | (x >> 2) | (x >> 3)) & 0x1111111111111111ull; uint64_t r = t * 15ull; scc = r != 0ull;", *s)),
                       set_s64(ins.dst, "r") && (line("}"), true);
            if (n == "s_brev_b64") return set_s64(ins.dst, std::format("U64(reversebits(uint({0} >> 32)), reversebits(uint({0})))", *s));
            return fail("64-bit scalar operation");
        }
        const auto s = (starts(n, "s_bcnt") || starts(n, "s_ff") || starts(n, "s_flbit")) && n.ends_with("_b64")
                           ? std::optional<std::string>() : src(ins.src0);
        const auto d = sdst(ins.dst);
        if (!d) return false;
        if (n == "s_bcnt1_i32_b64") return line(std::format("{{ uint64_t x = {}; {} = countbits(uint(x)) + countbits(uint(x >> 32)); scc = {} != 0u; }}", *src64(ins.src0), *d, *d)), true;
        if (n == "s_bcnt0_i32_b64") return line(std::format("{{ uint64_t x = {}; {} = 64u - countbits(uint(x)) - countbits(uint(x >> 32)); scc = {} != 0u; }}", *src64(ins.src0), *d, *d)), true;
        if (n == "s_ff1_i32_b64") return line(std::format("{{ uint64_t x = {}; {} = ffl64(uint(x), uint(x >> 32)); }}", *src64(ins.src0), *d)), true;
        if (n == "s_flbit_i32_b64") return line(std::format("{{ uint64_t x = {}; uint h = uint(x >> 32); {} = h != 0u ? flbit(h) : (uint(x) != 0u ? 32u + flbit(uint(x)) : 0xffffffffu); }}", *src64(ins.src0), *d)), true;
        if (!s) return false;
        if (n == "s_mov_b32") return line(std::format("{} = {};", *d, *s)), true;
        if (n == "s_cmov_b32") return line(std::format("if (scc) {} = {};", *d, *s)), true;
        if (n == "s_not_b32") return line(std::format("{0} = ~{1}; scc = {0} != 0u;", *d, *s)), true;
        if (n == "s_wqm_b32") return line(std::format("{0} = wqm32({1}); scc = {0} != 0u;", *d, *s)), true;
        if (n == "s_brev_b32") return line(std::format("{} = reversebits({});", *d, *s)), true;
        if (n == "s_bcnt0_i32_b32") return line(std::format("{0} = 32u - countbits({1}); scc = {0} != 0u;", *d, *s)), true;
        if (n == "s_bcnt1_i32_b32") return line(std::format("{0} = countbits({1}); scc = {0} != 0u;", *d, *s)), true;
        if (n == "s_ff0_i32_b32") return line(std::format("{} = firstbitlow(~{});", *d, *s)), true;
        if (n == "s_ff1_i32_b32") return line(std::format("{} = firstbitlow({});", *d, *s)), true;
        if (n == "s_flbit_i32_b32") return line(std::format("{} = flbit({});", *d, *s)), true;
        if (n == "s_flbit_i32") return line(std::format("{} = flbit_i(int({}));", *d, *s)), true;
        if (n == "s_sext_i32_i8") return line(std::format("{} = uint(int({} << 24) >> 24);", *d, *s)), true;
        if (n == "s_sext_i32_i16") return line(std::format("{} = uint(int({} << 16) >> 16);", *d, *s)), true;
        if (n == "s_bitset0_b32") return line(std::format("{0} &= ~(1u << ({1} & 31u));", *d, *s)), true;
        if (n == "s_bitset1_b32") return line(std::format("{0} |= 1u << ({1} & 31u);", *d, *s)), true;
        if (n == "s_abs_i32") return line(std::format("{0} = uint(abs(int({1}))); scc = {0} != 0u;", *d, *s)), true;
        return fail("scalar operation");
    }
    // SOP2
    const bool wide = n.ends_with("_b64") || n.ends_with("_u64") || n.ends_with("_i64");
    if (wide) {
        const bool shift = starts(n, "s_lshl_b64") || starts(n, "s_lshr_b64") || starts(n, "s_ashr_i64") || starts(n, "s_bfe_");
        const auto a = starts(n, "s_bfm_b64") ? src(ins.src0) : src64(ins.src0);
        const auto b = shift || starts(n, "s_bfm_b64") ? src(ins.src1) : src64(ins.src1);
        if (!a || !b) return false;
        std::string r;
        bool sets_scc = true;
        if (n == "s_and_b64") r = std::format("{} & {}", *a, *b);
        else if (n == "s_or_b64") r = std::format("{} | {}", *a, *b);
        else if (n == "s_xor_b64") r = std::format("{} ^ {}", *a, *b);
        else if (n == "s_andn2_b64") r = std::format("{} & ~{}", *a, *b);
        else if (n == "s_orn2_b64") r = std::format("{} | ~{}", *a, *b);
        else if (n == "s_nand_b64") r = std::format("~({} & {})", *a, *b);
        else if (n == "s_nor_b64") r = std::format("~({} | {})", *a, *b);
        else if (n == "s_xnor_b64") r = std::format("~({} ^ {})", *a, *b);
        else if (n == "s_lshl_b64") r = std::format("{} << ({} & 63u)", *a, *b);
        else if (n == "s_lshr_b64") r = std::format("{} >> ({} & 63u)", *a, *b);
        else if (n == "s_ashr_i64") r = std::format("uint64_t(int64_t({}) >> ({} & 63u))", *a, *b);
        else if (n == "s_bfe_u64") r = std::format("sbfe_u64({}, {} & 63u, ({} >> 16) & 127u)", *a, *b, *b);
        else if (n == "s_bfm_b64") r = std::format("((1ull << ({} & 63u)) - 1ull) << ({} & 63u)", *a, *b), sets_scc = false;
        else if (n == "s_cselect_b64") r = std::format("scc ? {} : {}", *a, *b), sets_scc = false;
        else return fail("64-bit scalar operation");
        line(std::format("{{ uint64_t r = {};{}", r, sets_scc ? " scc = r != 0ull;" : ""));
        if (!set_s64(ins.dst, "r")) return false;
        line("}");
        return true;
    }
    const auto a = src(ins.src0), b = src(ins.src1);
    const auto d = sdst(ins.dst);
    if (!a || !b || !d) return false;
    const std::string A = *a, B = *b, D = *d;
    const auto logic = [&](const std::string& expr) { line(std::format("{0} = {1}; scc = {0} != 0u;", D, expr)); return true; };
    if (n == "s_add_u32") return line(std::format("{{ uint a = {}, b = {}; {} = a + b; scc = a + b < a; }}", A, B, D)), true;
    if (n == "s_sub_u32") return line(std::format("{{ uint a = {}, b = {}; {} = a - b; scc = b > a; }}", A, B, D)), true;
    if (n == "s_addc_u32") return line(std::format("{{ uint64_t r = uint64_t({}) + uint64_t({}) + (scc ? 1ull : 0ull); {} = uint(r); scc = (r >> 32) != 0ull; }}", A, B, D)), true;
    if (n == "s_subb_u32") return line(std::format("{{ uint64_t r = uint64_t({}) - uint64_t({}) - (scc ? 1ull : 0ull); {} = uint(r); scc = (r >> 32) != 0ull; }}", A, B, D)), true;
    if (n == "s_add_i32") return line(std::format("{{ int a = int({}), b = int({}); int r = a + b; scc = ((a >= 0) == (b >= 0)) && ((r >= 0) != (a >= 0)); {} = uint(r); }}", A, B, D)), true;
    if (n == "s_sub_i32") return line(std::format("{{ int a = int({}), b = int({}); int r = a - b; scc = ((a >= 0) != (b >= 0)) && ((r >= 0) != (a >= 0)); {} = uint(r); }}", A, B, D)), true;
    if (n == "s_min_i32") return line(std::format("{{ int a = int({}), b = int({}); scc = a < b; {} = uint(min(a, b)); }}", A, B, D)), true;
    if (n == "s_max_i32") return line(std::format("{{ int a = int({}), b = int({}); scc = a > b; {} = uint(max(a, b)); }}", A, B, D)), true;
    if (n == "s_min_u32") return line(std::format("{{ uint a = {}, b = {}; scc = a < b; {} = min(a, b); }}", A, B, D)), true;
    if (n == "s_max_u32") return line(std::format("{{ uint a = {}, b = {}; scc = a > b; {} = max(a, b); }}", A, B, D)), true;
    if (n == "s_cselect_b32") return line(std::format("{} = scc ? {} : {};", D, A, B)), true;
    if (n == "s_and_b32") return logic(std::format("{} & {}", A, B));
    if (n == "s_or_b32") return logic(std::format("{} | {}", A, B));
    if (n == "s_xor_b32") return logic(std::format("{} ^ {}", A, B));
    if (n == "s_andn2_b32") return logic(std::format("{} & ~{}", A, B));
    if (n == "s_orn2_b32") return logic(std::format("{} | ~{}", A, B));
    if (n == "s_nand_b32") return logic(std::format("~({} & {})", A, B));
    if (n == "s_nor_b32") return logic(std::format("~({} | {})", A, B));
    if (n == "s_xnor_b32") return logic(std::format("~({} ^ {})", A, B));
    if (n == "s_lshl_b32") return logic(std::format("{} << ({} & 31u)", A, B));
    if (n == "s_lshr_b32") return logic(std::format("{} >> ({} & 31u)", A, B));
    if (n == "s_ashr_i32") return logic(std::format("uint(int({}) >> ({} & 31u))", A, B));
    if (n == "s_bfe_u32") return logic(std::format("sbfe_u({}, {} & 31u, ({} >> 16) & 127u)", A, B, B));
    if (n == "s_bfe_i32") return logic(std::format("uint(sbfe_i({}, {} & 31u, ({} >> 16) & 127u))", A, B, B));
    if (n == "s_bfm_b32") return line(std::format("{} = ((1u << ({} & 31u)) - 1u) << ({} & 31u);", D, A, B)), true;
    if (n == "s_mul_i32") return line(std::format("{} = {} * {};", D, A, B)), true;
    if (n == "s_mul_hi_u32") return line(std::format("{} = uint((uint64_t({}) * uint64_t({})) >> 32);", D, A, B)), true;
    if (n == "s_mul_hi_i32") return line(std::format("{} = uint(uint64_t(int64_t(int({})) * int64_t(int({}))) >> 32);", D, A, B)), true;
    if (n == "s_absdiff_i32") return logic(std::format("uint(abs(int({}) - int({})))", A, B));
    if (starts(n, "s_lshl") && has(n, "_add_u32")) {
        const int k = n[6] - '0';
        return line(std::format("{{ uint64_t r = (uint64_t({}) << {}) + uint64_t({}); {} = uint(r); scc = (r >> 32) != 0ull; }}", A, k, B, D)), true;
    }
    if (n == "s_pack_ll_b32_b16") return line(std::format("{} = ({} & 0xffffu) | ({} << 16);", D, A, B)), true;
    if (n == "s_pack_lh_b32_b16") return line(std::format("{} = ({} & 0xffffu) | ({} & 0xffff0000u);", D, A, B)), true;
    if (n == "s_pack_hh_b32_b16") return line(std::format("{} = ({} >> 16) | ({} & 0xffff0000u);", D, A, B)), true;
    return fail("scalar operation");
}

bool Emitter::smem() {
    const Instruction& ins = *ins_;
    const Name n = name_;
    const std::uint32_t w1 = ins.words[1];
    const auto imm = static_cast<std::int32_t>(bits(w1, 20, 0) << 11) >> 11;
    const std::uint32_t soffset = bits(w1, 31, 25);
    const std::string offset = soffset == 125 ? hex(static_cast<std::uint32_t>(imm))
                                              : std::format("({} + {})", *src(soffset), hex(static_cast<std::uint32_t>(imm)));
    if (starts(n, "s_dcache_inv") || starts(n, "s_gl1_inv")) return true;
    if (starts(n, "s_memtime") || starts(n, "s_memrealtime")) return fail("timer read");
    std::uint32_t dwords = 1;
    if (const auto at = n.find("dwordx"); at != Name::npos) dwords = static_cast<std::uint32_t>(std::stoul(std::string(n.substr(at + 6))));
    const std::uint32_t base = ins.src0 * 2;
    std::string load;  // an expression yielding uint4 for dword group g
    const auto write_groups = [&](const std::function<std::optional<std::string>(std::uint32_t)>& group) {
        for (std::uint32_t g = 0; g * 4 < dwords; ++g) {
            const auto v = group(g);
            if (!v) return false;
            line(std::format("{{ uint4 t = {};", *v));
            for (std::uint32_t k = 0; k < 4 && g * 4 + k < dwords; ++k) {
                const auto d = sdst(ins.dst + g * 4 + k);
                if (!d) return false;
                line(std::format("  {} = t.{};", *d, "xyzw"[k]));
            }
            line("}");
        }
        return true;
    };
    const char* loads[] = {"", "Load", "Load2", "Load3", "Load4"};
    const auto widen = [](const std::string& v, std::uint32_t n4) {
        if (n4 == 1) return std::format("uint4({}, 0u, 0u, 0u)", v);
        if (n4 == 2) return std::format("uint4({}, 0u, 0u)", v);
        if (n4 == 3) return std::format("uint4({}, 0u)", v);
        return v;
    };
    if (starts(n, "s_buffer_load")) {
        // The buffer descriptor's dword0 is the heap index of a raw view.
        // dword3 is the view's start inside the raw view (alignment slack).
        const std::string buffer = handle("ByteAddressBuffer", std::format("s{}", base));
        return write_groups([&](std::uint32_t g) -> std::optional<std::string> {
            const std::uint32_t n4 = std::min<std::uint32_t>(4, dwords - g * 4);
            return widen(std::format("{}.{}(({}) + s{} + {}u)", buffer, loads[n4], offset, base + 3, g * 16), n4);
        });
    }
    if (!starts(n, "s_load")) return fail("scalar memory instruction");
    const auto address = std::format("(s{} + {})", base, offset);
    const bind::Site* fetch = site(bind::Operand::DescriptorFetch);
    if (fetch) {
        // Sampler tables and the sampler heap: a sampler's dword0 is its heap
        // index, computed from the address (16 bytes per console sampler).
        bool sampler = false;
        for (const auto& u : meta_.used)
            if (u.slot == fetch->slot && u.kind == 1) sampler = true;
        for (const auto& l : meta_.layout)
            if (l.slot == fetch->slot && l.type == 6) sampler = true;
        if (sampler) {
            for (std::uint32_t j = 0; j < dwords; ++j) {
                const auto d = sdst(ins.dst + j);
                if (!d) return false;
                line(j % 4 ? std::format("{} = 0u;", *d)
                           : std::format("{} = ({} + {}u - {}) >> 4;", *d, address, 4 * j, rc(user_sgprs_ + 2)));
            }
            return true;
        }
        const std::string memory = handle("ByteAddressBuffer", rc(user_sgprs_));
        return write_groups([&](std::uint32_t g) -> std::optional<std::string> {
            const std::uint32_t n4 = std::min<std::uint32_t>(4, dwords - g * 4);
            return widen(std::format("{}.{}({} - {} + {}u)", memory, loads[n4], address, rc(user_sgprs_ + 1), g * 16), n4);
        });
    }
    const bind::Site* pointer = site(bind::Operand::ScalarPointer);
    if (!pointer) return fail("scalar load without a resolved address");
    return write_groups([&](std::uint32_t g) -> std::optional<std::string> {
        return memory_load(*pointer, std::format("{} + {}u", address, g * 16), std::min<std::uint32_t>(4, dwords - g * 4));
    });
}

// Substitutes {0}..{9} in a pattern.
std::string fill(std::string_view pattern, const std::string (&args)[10]) {
    std::string out;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == '{' && i + 2 < pattern.size() && pattern[i + 2] == '}' && pattern[i + 1] >= '0' && pattern[i + 1] <= '9') {
            out += args[pattern[i + 1] - '0'];
            i += 2;
        } else {
            out += pattern[i];
        }
    }
    return out;
}

// Patterns: {0}-{2} float sources (modifiers applied), {3}-{5} uint sources,
// {6} the destination's old value (uint), {7} the literal constant (float), {8} uint literal.
const std::map<Name, Name> kFloat = {
    {"v_add_f32", "{0} + {1}"}, {"v_sub_f32", "{0} - {1}"}, {"v_subrev_f32", "{1} - {0}"}, {"v_mul_f32", "{0} * {1}"},
    {"v_mul_legacy_f32", "mul_legacy({0}, {1})"}, {"v_min_f32", "min({0}, {1})"}, {"v_max_f32", "max({0}, {1})"},
    {"v_min_legacy_f32", "min({0}, {1})"}, {"v_max_legacy_f32", "max({0}, {1})"},
    {"v_fmac_f32", "mad({0}, {1}, asfloat({6}))"}, {"v_mac_f32", "mad({0}, {1}, asfloat({6}))"},
    {"v_mac_legacy_f32", "mul_legacy({0}, {1}) + asfloat({6})"}, {"v_fmac_legacy_f32", "mul_legacy({0}, {1}) + asfloat({6})"},
    {"v_madak_f32", "{0} * {1} + {7}"}, {"v_madmk_f32", "{0} * {7} + {1}"}, {"v_fmaak_f32", "mad({0}, {1}, {7})"},
    {"v_fmamk_f32", "mad({0}, {7}, {1})"}, {"v_fma_f32", "mad({0}, {1}, {2})"}, {"v_mad_f32", "mad({0}, {1}, {2})"},
    {"v_mad_legacy_f32", "mul_legacy({0}, {1}) + {2}"}, {"v_fma_legacy_f32", "mul_legacy({0}, {1}) + {2}"},
    {"v_min3_f32", "min(min({0}, {1}), {2})"}, {"v_max3_f32", "max(max({0}, {1}), {2})"}, {"v_med3_f32", "med3f({0}, {1}, {2})"},
    {"v_cubeid_f32", "cubeid({0}, {1}, {2})"}, {"v_cubesc_f32", "cubesc({0}, {1}, {2})"}, {"v_cubetc_f32", "cubetc({0}, {1}, {2})"},
    {"v_cubema_f32", "cubema({0}, {1}, {2})"}, {"v_fract_f32", "fract_amd({0})"}, {"v_floor_f32", "floor({0})"},
    {"v_ceil_f32", "ceil({0})"}, {"v_trunc_f32", "trunc({0})"}, {"v_rndne_f32", "round({0})"}, {"v_exp_f32", "exp2({0})"},
    {"v_log_f32", "log2({0})"}, {"v_rcp_f32", "rcp({0})"}, {"v_rcp_iflag_f32", "rcp({0})"}, {"v_rsq_f32", "rsqrt({0})"},
    {"v_sqrt_f32", "sqrt({0})"}, {"v_sin_f32", "sin({0} * 6.28318548f)"}, {"v_cos_f32", "cos({0} * 6.28318548f)"},
    {"v_cvt_f32_i32", "float(asint({3}))"}, {"v_cvt_f32_u32", "float({3})"}, {"v_cvt_f32_ubyte0", "float({3} & 0xffu)"},
    {"v_cvt_f32_ubyte1", "float(({3} >> 8) & 0xffu)"}, {"v_cvt_f32_ubyte2", "float(({3} >> 16) & 0xffu)"},
    {"v_cvt_f32_ubyte3", "float({3} >> 24)"}, {"v_ldexp_f32", "ldexp({0}, float(asint({4})))"},
    {"v_exp_legacy_f32", "exp2({0})"}, {"v_log_legacy_f32", "log2({0})"}, {"v_rsq_clamp_f32", "min(rsqrt({0}), 3.40282347e38f)"},
};
const std::map<Name, Name> kUint = {
    {"v_mov_b32", "{3}"}, {"v_not_b32", "~{3}"}, {"v_bfrev_b32", "reversebits({3})"}, {"v_ffbh_u32", "flbit({3})"},
    {"v_ffbl_b32", "firstbitlow({3})"}, {"v_ffbh_i32", "flbit_i(int({3}))"}, {"v_cvt_i32_f32", "uint(cvt_i32({0}))"},
    {"v_cvt_u32_f32", "cvt_u32({0})"}, {"v_cvt_rpi_i32_f32", "uint(cvt_i32(floor({0} + 0.5f)))"},
    {"v_cvt_flr_i32_f32", "uint(cvt_i32(floor({0})))"}, {"v_add_nc_u32", "{3} + {4}"}, {"v_sub_nc_u32", "{3} - {4}"},
    {"v_subrev_nc_u32", "{4} - {3}"}, {"v_add_nc_i32", "{3} + {4}"}, {"v_sub_nc_i32", "{3} - {4}"},
    {"v_and_b32", "{3} & {4}"}, {"v_or_b32", "{3} | {4}"}, {"v_xor_b32", "{3} ^ {4}"}, {"v_xnor_b32", "~({3} ^ {4})"},
    {"v_lshlrev_b32", "{4} << ({3} & 31u)"}, {"v_lshrrev_b32", "{4} >> ({3} & 31u)"},
    {"v_ashrrev_i32", "uint(int({4}) >> ({3} & 31u))"}, {"v_min_i32", "uint(min(int({3}), int({4})))"},
    {"v_max_i32", "uint(max(int({3}), int({4})))"}, {"v_min_u32", "min({3}, {4})"}, {"v_max_u32", "max({3}, {4})"},
    {"v_mul_u32_u24", "({3} & 0xffffffu) * ({4} & 0xffffffu)"}, {"v_mul_i32_i24", "uint((int({3} << 8) >> 8) * (int({4} << 8) >> 8))"},
    {"v_mul_hi_u32_u24", "uint((uint64_t({3} & 0xffffffu) * uint64_t({4} & 0xffffffu)) >> 32)"},
    {"v_mul_hi_i32_i24", "uint(uint64_t(int64_t(int({3} << 8) >> 8) * int64_t(int({4} << 8) >> 8)) >> 32)"},
    {"v_mul_lo_u32", "{3} * {4}"}, {"v_mul_hi_u32", "uint((uint64_t({3}) * uint64_t({4})) >> 32)"},
    {"v_mul_hi_i32", "uint(uint64_t(int64_t(int({3})) * int64_t(int({4}))) >> 32)"},
    {"v_mad_u32_u24", "({3} & 0xffffffu) * ({4} & 0xffffffu) + {5}"},
    {"v_mad_i32_i24", "uint((int({3} << 8) >> 8) * (int({4} << 8) >> 8) + int({5}))"}, {"v_add3_u32", "{3} + {4} + {5}"},
    {"v_lshl_add_u32", "({3} << ({4} & 31u)) + {5}"}, {"v_add_lshl_u32", "({3} + {4}) << ({5} & 31u)"},
    {"v_lshl_or_b32", "({3} << ({4} & 31u)) | {5}"}, {"v_and_or_b32", "({3} & {4}) | {5}"}, {"v_or3_b32", "{3} | {4} | {5}"},
    {"v_xor3_b32", "{3} ^ {4} ^ {5}"}, {"v_xad_u32", "({3} ^ {4}) + {5}"}, {"v_bfe_u32", "bfe_u({3}, {4}, {5})"},
    {"v_bfe_i32", "uint(bfe_i({3}, {4}, {5}))"}, {"v_bfi_b32", "({3} & {4}) | (~{3} & {5})"},
    {"v_bfm_b32", "((1u << ({3} & 31u)) - 1u) << ({4} & 31u)"}, {"v_alignbit_b32", "uint(U64({4}, {3}) >> ({5} & 31u))"},
    {"v_alignbyte_b32", "uint(U64({4}, {3}) >> (8u * ({5} & 3u)))"}, {"v_perm_b32", "perm({3}, {4}, {5})"},
    {"v_bcnt_u32_b32", "countbits({3}) + {4}"}, {"v_med3_i32", "uint(med3i(int({3}), int({4}), int({5})))"},
    {"v_med3_u32", "med3u({3}, {4}, {5})"}, {"v_min3_u32", "min(min({3}, {4}), {5})"}, {"v_max3_u32", "max(max({3}, {4}), {5})"},
    {"v_min3_i32", "uint(min(min(int({3}), int({4})), int({5})))"}, {"v_max3_i32", "uint(max(max(int({3}), int({4})), int({5})))"},
    {"v_cvt_pk_u8_f32", "({5} & ~(0xffu << (8u * ({4} & 3u)))) | (min(cvt_u32(round({0})), 255u) << (8u * ({4} & 3u)))"},
    {"v_cvt_pkrtz_f16_f32", "f2h({0}) | (f2h({1}) << 16)"},
    {"v_cvt_pknorm_u16_f32", "uint(saturate({0}) * 65535.0f + 0.5f) | (uint(saturate({1}) * 65535.0f + 0.5f) << 16)"},
    {"v_cvt_pknorm_i16_f32", "(uint(int(round(clamp({0}, -1.0f, 1.0f) * 32767.0f))) & 0xffffu) | (uint(int(round(clamp({1}, -1.0f, 1.0f) * 32767.0f))) << 16)"},
    {"v_cvt_pk_u16_u32", "min({3}, 65535u) | (min({4}, 65535u) << 16)"},
    {"v_cvt_pk_i16_i32", "(uint(clamp(int({3}), -32768, 32767)) & 0xffffu) | (uint(clamp(int({4}), -32768, 32767)) << 16)"},
    {"v_sad_u32", "({3} > {4} ? {3} - {4} : {4} - {3}) + {5}"},
    {"v_mbcnt_lo_u32_b32", "countbits({3} & (g_lane < 32u ? ((1u << g_lane) - 1u) : 0xffffffffu)) + {4}"},
    {"v_mbcnt_hi_u32_b32", "countbits({3} & (g_lane < 32u ? 0u : ((1u << (g_lane - 32u)) - 1u))) + {4}"},
};
// Half-precision: {0}-{2} are the f16 sources widened to float; the result is narrowed.
const std::map<Name, Name> kHalf = {
    {"v_add_f16", "{0} + {1}"}, {"v_sub_f16", "{0} - {1}"}, {"v_subrev_f16", "{1} - {0}"}, {"v_mul_f16", "{0} * {1}"},
    {"v_min_f16", "min({0}, {1})"}, {"v_max_f16", "max({0}, {1})"}, {"v_fmac_f16", "mad({0}, {1}, h2f({6}))"},
    {"v_mac_f16", "mad({0}, {1}, h2f({6}))"}, {"v_fma_f16", "mad({0}, {1}, {2})"}, {"v_mad_f16", "mad({0}, {1}, {2})"},
    {"v_ldexp_f16", "ldexp({0}, float(asint({4} << 16) >> 16))"}, {"v_rcp_f16", "rcp({0})"}, {"v_rsq_f16", "rsqrt({0})"},
    {"v_sqrt_f16", "sqrt({0})"}, {"v_sin_f16", "sin({0} * 6.28318548f)"}, {"v_cos_f16", "cos({0} * 6.28318548f)"},
    {"v_exp_f16", "exp2({0})"}, {"v_log_f16", "log2({0})"}, {"v_trunc_f16", "trunc({0})"}, {"v_floor_f16", "floor({0})"},
    {"v_ceil_f16", "ceil({0})"}, {"v_rndne_f16", "round({0})"}, {"v_fract_f16", "frac({0})"},
    {"v_min3_f16", "min(min({0}, {1}), {2})"}, {"v_max3_f16", "max(max({0}, {1}), {2})"}, {"v_med3_f16", "med3f({0}, {1}, {2})"},
    {"v_fmaak_f16", "mad({0}, {1}, h2f({8}))"}, {"v_fmamk_f16", "mad({0}, h2f({8}), {1})"},
};
// 16-bit integers: {3}-{5} are the selected halves (zero-extended); the result's low 16 bits are kept.
const std::map<Name, Name> kShort = {
    {"v_add_nc_u16", "{3} + {4}"}, {"v_sub_nc_u16", "{3} - {4}"}, {"v_mul_lo_u16", "{3} * {4}"},
    {"v_add_nc_i16", "{3} + {4}"}, {"v_sub_nc_i16", "{3} - {4}"},
    {"v_lshlrev_b16", "{4} << ({3} & 15u)"}, {"v_lshrrev_b16", "{4} >> ({3} & 15u)"},
    {"v_ashrrev_i16", "uint((int({4} << 16) >> 16) >> ({3} & 15u))"}, {"v_max_u16", "max({3}, {4})"}, {"v_min_u16", "min({3}, {4})"},
    {"v_max_i16", "uint(max(int({3} << 16) >> 16, int({4} << 16) >> 16))"},
    {"v_min_i16", "uint(min(int({3} << 16) >> 16, int({4} << 16) >> 16))"},
};

bool Emitter::valu() {
    const Instruction& ins = *ins_;
    const Name n = name_;
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    if (n == "v_nop" || starts(n, "v_pipeflush") || starts(n, "v_clrexcp")) return true;
    const bool vop3 = ins.encoding == Encoding::Vop3, vop3p = ins.encoding == Encoding::Vop3p;
    const bool short_form = !vop3 && !vop3p;
    const bool dpp16 = short_form && ins.src0 == rdna2::kDpp16;
    const bool dpp8 = short_form && (ins.src0 == rdna2::kDpp8 || ins.src0 == rdna2::kDpp8 + 1);
    const bool sdwa = short_form && ins.src0 == rdna2::kSdwa;
    const bool vopc = ins.encoding == Encoding::Vopc || (vop3 && ins.opcode < 0x100);
    const bool vop3b = vop3 && (starts(n, "v_add_co_u32") || starts(n, "v_sub_co_u32") || starts(n, "v_subrev_co_u32") ||
                                has(n, "_co_ci_") || starts(n, "v_div_scale") || starts(n, "v_mad_u64") || starts(n, "v_mad_i64"));
    if (starts(n, "v_swaprel")) return fail("M0-relative VGPR swap");
    if (starts(n, "v_div_") || starts(n, "v_trig_preop") || starts(n, "v_interp")) return fail("vector operation");

    std::uint32_t codes[3] = {ins.src0, short_form ? 256 + ins.src1 : ins.src1, ins.src2};
    if (dpp16 || dpp8) codes[0] = 256 + bits(w1, 7, 0);
    if (sdwa) {
        codes[0] = bits(w1, 23, 23) ? bits(w1, 7, 0) : 256 + bits(w1, 7, 0);
        if (bits(w1, 31, 31)) codes[1] = ins.src1;  // S1: src1 is a scalar
    }
    // Modifiers.
    std::uint32_t abs = 0, neg = 0, opsel = 0, omod = 0;
    bool clamp = false;
    if (vop3) {
        if (!vop3b) abs = bits(w0, 10, 8), opsel = bits(w0, 14, 11);
        neg = bits(w1, 31, 29), omod = bits(w1, 28, 27), clamp = bits(w0, 15, 15);
    } else if (dpp16) {
        neg = bits(w1, 20, 20) | bits(w1, 22, 22) << 1, abs = bits(w1, 21, 21) | bits(w1, 23, 23) << 1;
    } else if (sdwa) {
        neg = bits(w1, 20, 20) | bits(w1, 28, 28) << 1, abs = bits(w1, 21, 21) | bits(w1, 29, 29) << 1;
        if (!vopc) clamp = bits(w1, 13, 13), omod = bits(w1, 15, 14);
    }

    line("{");
    std::string ok = "active";
    std::string raw[3];
    bool have[3] = {};
    const auto u = [&](int i) -> std::string {
        if (!have[i]) {
            const auto s = src(codes[i]);
            if (!s) return "0u";
            raw[i] = *s;
            if (i == 0 && (dpp16 || dpp8)) raw[i] = "x0";
            if (sdwa && i < 2) {
                const std::uint32_t sel = i == 0 ? bits(w1, 18, 16) : bits(w1, 26, 24);
                const bool sext = i == 0 ? bits(w1, 19, 19) : bits(w1, 27, 27);
                if (sel != 6) raw[i] = std::format("sdwa_sel({}, {}u, {})", raw[i], sel, sext ? "true" : "false");
            }
            have[i] = true;
        }
        return raw[i];
    };
    if (dpp16) {
        const std::uint32_t ctrl = bits(w1, 16, 8), row_mask = bits(w1, 31, 28), bank_mask = bits(w1, 27, 24);
        const bool bound = bits(w1, 19, 19), fetch_inactive = bits(w1, 18, 18);
        line(std::format("bool dpp_ok; uint dpp_lane = dpp_src({}u, g_lane, dpp_ok);", ctrl));
        if (!fetch_inactive) line("dpp_ok = dpp_ok && lane_bit(exec_lo, exec_hi, dpp_lane) != 0u;");
        line(std::format("uint x0 = WaveReadLaneAt(v{}, dpp_lane);", codes[0] - 256));
        if (bound) line("if (!dpp_ok) x0 = 0u;");
        else ok += " && dpp_ok";
        if (row_mask != 0xf || bank_mask != 0xf)
            ok += std::format(" && ((({}u >> (g_lane >> 4)) & 1u) != 0u) && ((({}u >> ((g_lane >> 2) & 3u)) & 1u) != 0u)", row_mask, bank_mask);
    }
    if (dpp8) {
        const std::uint32_t select = bits(w1, 31, 8);
        line(std::format("uint dpp_lane = (g_lane & ~7u) | (({}u >> ((g_lane & 7u) * 3u)) & 7u);", select));
        line(std::format("uint x0 = WaveReadLaneAt(v{}, dpp_lane);", codes[0] - 256));
        if (ins.src0 == rdna2::kDpp8) line("if (lane_bit(exec_lo, exec_hi, dpp_lane) == 0u) x0 = 0u;");
    }
    const auto modify = [&](int i, std::string value) {
        if (abs >> i & 1) value = std::format("abs({})", value);
        if (neg >> i & 1) value = std::format("(-{})", value);
        return value;
    };
    const auto f = [&](int i) { return modify(i, std::format("asfloat({})", u(i))); };
    const auto half = [&](int i, bool high) {
        return modify(i, high ? std::format("h2f({} >> 16)", u(i)) : std::format("h2f({})", u(i)));
    };
    const auto finish_float = [&](std::string value) {
        if (omod == 1) value = std::format("(2.0f * ({}))", value);
        if (omod == 2) value = std::format("(4.0f * ({}))", value);
        if (omod == 3) value = std::format("(0.5f * ({}))", value);
        if (clamp) value = std::format("saturate({})", value);
        return value;
    };
    const std::uint32_t d = ins.dst;
    const auto vwrite = [&](const std::string& value) {
        if (sdwa && !vopc) {
            line(std::format("v{0} = ({1}) ? sdwa_dst(v{0}, {2}, {3}u, {4}u) : v{0};", d, ok, value, bits(w1, 10, 8), bits(w1, 12, 11)));
        } else {
            line(std::format("v{0} = ({1}) ? ({2}) : v{0};", d, ok, value));
        }
        line("}");
        return true;
    };
    const auto write_half = [&](const std::string& value16) {
        const bool high = vop3 && (opsel >> 3 & 1);
        if (high) line(std::format("v{0} = ({1}) ? ((v{0} & 0xffffu) | (({2}) << 16)) : v{0};", d, ok, value16));
        else line(std::format("v{0} = ({1}) ? ((v{0} & 0xffff0000u) | (({2}) & 0xffffu)) : v{0};", d, ok, value16));
        line("}");
        return true;
    };
    const auto write64 = [&](const std::string& value) {
        line(std::format("{{ uint64_t t = {}; if ({}) {{ v{} = uint(t); v{} = uint(t >> 32); }} }}", value, ok, d, d + 1));
        line("}");
        return true;
    };
    std::string args[10];
    const auto prepare = [&](bool halves) {
        for (int i = 0; i < 3; ++i) {
            args[i] = halves ? half(i, opsel >> i & 1) : f(i);
            args[3 + i] = u(i);
        }
        args[6] = std::format("v{}", d);
        args[7] = std::format("asfloat({})", hex(ins.literal));
        args[8] = hex(ins.literal);
    };
    // Only touch the sources an operation reads: unused fields may hold anything.
    const int sources = [&] {
        if (ins.encoding == Encoding::Vop1 || (vop3 && ins.opcode >= 0x180 && ins.opcode < 0x200)) return 1;
        if (ins.encoding == Encoding::Vop2 || ins.encoding == Encoding::Vopc || vopc || (vop3 && ins.opcode < 0x140)) return 2;
        if (vop3 && rdna2::vop3_two_sources(ins)) return 2;
        return 3;
    }();
    const auto prepare_used = [&](bool halves) {
        for (int i = 0; i < 3; ++i) args[i] = args[3 + i] = "0u";
        for (int i = 0; i < sources; ++i) {
            args[i] = halves ? half(i, opsel >> i & 1) : f(i);
            args[3 + i] = u(i);
        }
        args[6] = std::format("v{}", d);
        args[7] = std::format("asfloat({})", hex(ins.literal));
        args[8] = hex(ins.literal);
    };
    (void)prepare;

    // ---- compares -------------------------------------------------------
    if (vopc) {
        const bool exec = starts(n, "v_cmpx_");
        const Name rest = n.substr(exec ? 7 : 6);  // "lt_f32", "class_f32"...
        const std::size_t cut = rest.rfind('_');
        const Name op = rest.substr(0, cut), type = rest.substr(cut + 1);
        std::string condition;
        if (op == "class") {
            if (type == "f16") condition = std::format("((({} >> fclass(asuint(h2f({}{})))) & 1u) != 0u)", u(1), u(0), opsel & 1 ? " >> 16" : "");
            else if (type != "f32") return fail("class compare type");
            else condition = std::format("((({} >> fclass({})) & 1u) != 0u)", u(1), u(0));
        } else {
            std::string a, b;
            const bool flt = type[0] == 'f';
            if (type == "f32") a = f(0), b = f(1);
            else if (type == "f16") a = half(0, opsel & 1), b = half(1, opsel >> 1 & 1);
            else if (type == "f64") {
                const auto x = src64(codes[0], true), y = src64(codes[1], true);
                if (!x || !y) return false;
                a = modify(0, std::format("asdouble(uint({0}), uint({0} >> 32))", *x)), b = modify(1, std::format("asdouble(uint({0}), uint({0} >> 32))", *y));
            } else if (type == "i32") a = std::format("int({})", u(0)), b = std::format("int({})", u(1));
            else if (type == "u32") a = u(0), b = u(1);
            else if (type == "i16") a = std::format("(int({} << 16) >> 16)", u(0)), b = std::format("(int({} << 16) >> 16)", u(1));
            else if (type == "u16") a = std::format("({} & 0xffffu)", u(0)), b = std::format("({} & 0xffffu)", u(1));
            else if (type == "i64" || type == "u64") {
                const auto x = src64(codes[0]), y = src64(codes[1]);
                if (!x || !y) return false;
                a = type == "i64" ? std::format("int64_t({})", *x) : *x;
                b = type == "i64" ? std::format("int64_t({})", *y) : *y;
            } else return fail("compare type");
            const std::string A = a, B = b;
            if (op == "f") condition = "false";
            else if (op == "t" || op == "tru") condition = "true";
            else if (op == "lt") condition = std::format("{} < {}", A, B);
            else if (op == "eq") condition = std::format("{} == {}", A, B);
            else if (op == "le") condition = std::format("{} <= {}", A, B);
            else if (op == "gt") condition = std::format("{} > {}", A, B);
            else if (op == "ge") condition = std::format("{} >= {}", A, B);
            else if (op == "ne" || (op == "lg" && !flt)) condition = std::format("{} != {}", A, B);
            else if (op == "lg") condition = std::format("({0} < {1} || {0} > {1})", A, B);
            else if (op == "o") condition = std::format("({0} == {0} && {1} == {1})", A, B);
            else if (op == "u") condition = std::format("({0} != {0} || {1} != {1})", A, B);
            else if (op == "nge") condition = std::format("!({} >= {})", A, B);
            else if (op == "nlg") condition = std::format("!({0} < {1} || {0} > {1})", A, B);
            else if (op == "ngt") condition = std::format("!({} > {})", A, B);
            else if (op == "nle") condition = std::format("!({} <= {})", A, B);
            else if (op == "neq") condition = std::format("!({} == {})", A, B);
            else if (op == "nlt") condition = std::format("!({} < {})", A, B);
            else return fail("compare operation");
        }
        if (ok != "active") condition = std::format("({}) && ({})", ok, condition);
        std::uint32_t target = 106;  // VCC
        if (exec) target = 126;
        else if (vop3) target = d;
        else if (sdwa && bits(w1, 15, 15)) target = bits(w1, 14, 8);
        if (!set_mask(target, condition)) return false;
        if (exec) line("active = lane_bit(exec_lo, exec_hi, g_lane) != 0u;");
        line("}");
        return true;
    }

    // ---- M0-relative VGPR moves ------------------------------------------
    // The program's VGPRs become the array vr[] (see run()); M0 offsets the
    // encoded register, clamped to the allocation.
    if (starts(n, "v_movrels_b32") || starts(n, "v_movreld_b32") || starts(n, "v_movrelsd_b32")) {
        if (codes[0] < 256) return fail("M0-relative move from a scalar");
        vgpr_array_ = true;
        const std::uint32_t from = codes[0] - 256, top = p_.vgprs ? p_.vgprs - 1u : 0u;
        const std::string source = starts(n, "v_movreld") ? std::format("v{}", from) : std::format("vr[min({}u + m0, {}u)]", from, top);
        if (starts(n, "v_movrels_b32")) return vwrite(source);
        line(std::format("uint x = {}; uint at = min({}u + m0, {}u);", source, d, top));
        line("vr[at] = active ? x : vr[at];");
        line("}");
        return true;
    }

    // ---- lane and cross-lane operations ---------------------------------
    if (n == "v_readfirstlane_b32") {
        const auto dst = sdst(d);
        if (!dst) return false;
        if (codes[0] < 256) return line(std::format("{} = {}; }}", *dst, u(0))), true;
        return line(std::format("{} = WaveReadLaneAt({}, exec_lo != 0u ? firstbitlow(exec_lo) : (exec_hi != 0u ? 32u + firstbitlow(exec_hi) : 0u)); }}", *dst, u(0))), true;
    }
    if (n == "v_readlane_b32") {
        const auto dst = sdst(d);
        if (!dst) return false;
        if (codes[0] < 256) return line(std::format("{} = {}; }}", *dst, u(0))), true;
        return line(std::format("{} = WaveReadLaneAt({}, {} & {}u); }}", *dst, u(0), u(1), wave64_ ? 63 : 31)), true;
    }
    if (n == "v_writelane_b32")
        return line(std::format("v{0} = g_lane == ({1} & {2}u) ? {3} : v{0}; }}", d, u(1), wave64_ ? 63 : 31, u(0))), true;
    if (n == "v_permlanex16_b32" || n == "v_permlane16_b32") {
        const bool fi = opsel & 1, bound = opsel >> 1 & 1;
        const bool cross = n == "v_permlanex16_b32";
        line(std::format("uint i = g_lane & 15u; uint sel = i < 8u ? (({} >> (4u * i)) & 15u) : (({} >> (4u * (i - 8u))) & 15u);", u(1), u(2)));
        line(std::format("uint from = ((g_lane & ~15u){}) + sel;", cross ? " ^ 16u" : ""));
        line(std::format("uint x = WaveReadLaneAt({}, from);", u(0)));
        line(std::format("bool valid = {};", fi ? "true" : "lane_bit(exec_lo, exec_hi, from) != 0u"));
        return vwrite(std::format("valid ? x : {}", bound ? "0u" : std::format("v{}", d)));
    }
    if (n == "v_swap_b32") {
        if (codes[0] < 256) return fail("v_swap_b32 from a scalar");
        line(std::format("uint a = v{}, b = v{};", d, codes[0] - 256));
        line(std::format("v{} = active ? b : a; v{} = active ? a : b; }}", d, codes[0] - 256));
        return true;
    }

    // ---- carries and selects --------------------------------------------
    if (n == "v_cndmask_b32") {
        const std::string mask = vop3 ? lane_of(codes[2]) : lane_of(106);
        const std::string a = (abs | neg) & 1 ? std::format("asuint({})", f(0)) : u(0);
        const std::string b = (abs | neg) & 2 ? std::format("asuint({})", f(1)) : u(1);
        return vwrite(std::format("{} ? {} : {}", mask, b, a));
    }
    if (starts(n, "v_add_co_u32") || starts(n, "v_sub_co_u32") || starts(n, "v_subrev_co_u32") || has(n, "_co_ci_")) {
        const bool ci = has(n, "_co_ci_");
        const std::string cin = ci ? std::format("({} ? 1ull : 0ull)", vop3 ? lane_of(codes[2]) : lane_of(106)) : "0ull";
        const std::string a = std::format("uint64_t({})", u(0)), b = std::format("uint64_t({})", u(1));
        std::string r, carry;
        if (starts(n, "v_add")) r = std::format("{} + {} + {}", a, b, cin), carry = "(r >> 32) != 0ull";
        else if (starts(n, "v_subrev")) r = std::format("{} - {} - {}", b, a, cin), carry = std::format("{} + {} > {}", a, cin, b);
        else r = std::format("{} - {} - {}", a, b, cin), carry = std::format("{} + {} > {}", b, cin, a);
        line(std::format("uint64_t r = {};", r));
        if (!set_mask(vop3 ? bits(w0, 14, 8) : 106, carry)) return false;
        return vwrite("uint(r)");
    }
    if (starts(n, "v_mad_u64_u32") || starts(n, "v_mad_i64_i32")) {
        const bool sign = starts(n, "v_mad_i64");
        const auto c = src64(codes[2]);
        if (!c) return false;
        if (sign) line(std::format("int64_t p = int64_t(int({})) * int64_t(int({})); uint64_t r = uint64_t(p) + {};", u(0), u(1), *c));
        else line(std::format("uint64_t r = uint64_t({}) * uint64_t({}) + {};", u(0), u(1), *c));
        if (!set_mask(bits(w0, 14, 8), sign ? "false" : std::format("r < {}", *c))) return false;
        return write64("r");
    }

    // ---- 64-bit ---------------------------------------------------------
    if (starts(n, "v_lshlrev_b64") || starts(n, "v_lshrrev_b64") || starts(n, "v_ashrrev_i64")) {
        const auto x = src64(codes[1]);
        if (!x) return false;
        if (starts(n, "v_lshl")) return write64(std::format("{} << ({} & 63u)", *x, u(0)));
        if (starts(n, "v_lshr")) return write64(std::format("{} >> ({} & 63u)", *x, u(0)));
        return write64(std::format("uint64_t(int64_t({}) >> ({} & 63u))", *x, u(0)));
    }
    if (n.ends_with("_f64") && !starts(n, "v_cvt_f32_f64")) {
        const auto dbl = [&](int i) -> std::string {
            const auto x = src64(codes[i], true);
            return x ? modify(i, std::format("asdouble(uint({0}), uint({0} >> 32))", *x)) : "0.0";
        };
        std::string r;
        if (n == "v_add_f64") r = std::format("{} + {}", dbl(0), dbl(1));
        else if (n == "v_mul_f64") r = std::format("{} * {}", dbl(0), dbl(1));
        else if (n == "v_min_f64") r = std::format("min({}, {})", dbl(0), dbl(1));
        else if (n == "v_max_f64") r = std::format("max({}, {})", dbl(0), dbl(1));
        else if (n == "v_fma_f64") r = std::format("fma({}, {}, {})", dbl(0), dbl(1), dbl(2));
        else if (n == "v_cvt_f64_f32") r = std::format("double({})", f(0));
        else if (n == "v_cvt_f64_i32") r = std::format("double(asint({}))", u(0));
        else if (n == "v_cvt_f64_u32") r = std::format("double({})", u(0));
        else return fail("double-precision operation");
        if (clamp) r = std::format("saturate({})", r);
        line(std::format("double r = {}; uint lo, hi; asuint(r, lo, hi);", r));
        return write64("U64(lo, hi)");
    }
    if (n == "v_cvt_f32_f64") {
        const auto x = src64(codes[0], true);
        if (!x) return false;
        return vwrite(std::format("asuint({})", finish_float(std::format("float({})", modify(0, std::format("asdouble(uint({0}), uint({0} >> 32))", *x))))));
    }
    if (starts(n, "v_cvt_i32_f64") || starts(n, "v_cvt_u32_f64")) {
        const auto x = src64(codes[0], true);
        if (!x) return false;
        const std::string v = modify(0, std::format("asdouble(uint({0}), uint({0} >> 32))", *x));
        return vwrite(starts(n, "v_cvt_i32") ? std::format("uint(int(clamp({}, -2147483648.0, 2147483647.0)))", v)
                                             : std::format("uint(clamp({}, 0.0, 4294967295.0))", v));
    }

    // ---- half and packed ------------------------------------------------
    if (n == "v_cvt_f16_f32") return prepare_used(false), write_half(std::format("f2h({})", finish_float(args[0])));
    if (n == "v_cvt_f32_f16") return vwrite(std::format("asuint({})", finish_float(half(0, opsel & 1))));
    if (n == "v_cvt_f16_u16") return write_half(std::format("f2h(float({} & 0xffffu))", u(0)));
    if (n == "v_cvt_f16_i16") return write_half(std::format("f2h(float(asint({} << 16) >> 16))", u(0)));
    if (n == "v_cvt_u16_f16") return write_half(std::format("min(cvt_u32({}), 65535u)", half(0, opsel & 1)));
    if (n == "v_cvt_i16_f16") return write_half(std::format("uint(clamp(cvt_i32({}), -32768, 32767))", half(0, opsel & 1)));
    if (n == "v_pack_b32_f16") {
        const auto part = [&](int i) {
            const bool high = opsel >> i & 1;
            if (!((abs | neg) >> i & 1)) return high ? std::format("({} >> 16)", u(i)) : std::format("({} & 0xffffu)", u(i));
            return std::format("f2h({})", half(i, high));
        };
        return vwrite(std::format("{} | ({} << 16)", part(0), part(1)));
    }
    if (const auto it = kHalf.find(n); it != kHalf.end()) {
        prepare_used(true);
        return write_half(std::format("f2h({})", finish_float(fill(it->second, args))));
    }
    if (const auto it = kShort.find(n); it != kShort.end()) {
        prepare_used(false);
        for (int i = 0; i < sources; ++i) args[3 + i] = std::format("({} & 0xffffu)", opsel >> i & 1 ? std::format("({} >> 16)", u(i)) : u(i));
        return write_half(fill(it->second, args));
    }
    if (vop3p) {
        const std::uint32_t sel_lo = bits(w0, 13, 11);
        const std::uint32_t sel_hi = bits(w1, 28, 27) | bits(w0, 14, 14) << 2;
        const std::uint32_t neg_lo = bits(w1, 31, 29), neg_hi = bits(w0, 10, 8);
        const bool vclamp = bits(w0, 15, 15);
        const bool mix = starts(n, "v_fma_mix");
        const int count = starts(n, "v_pk_fma") || starts(n, "v_pk_mad") || mix ? 3 : 2;
        const auto lane16 = [&](int i, bool high_result) {
            const bool high = (high_result ? sel_hi : sel_lo) >> i & 1;
            return high ? std::format("({} >> 16)", u(i)) : std::format("({} & 0xffffu)", u(i));
        };
        if (mix) {
            // Each source is an f32, or (op_sel_hi set) an f16 half picked by op_sel; neg_hi is abs.
            std::string s[3];
            for (int i = 0; i < 3; ++i) {
                std::string v = sel_hi >> i & 1 ? std::format("h2f({})", sel_lo >> i & 1 ? std::format("({} >> 16)", u(i)) : u(i))
                                                : std::format("asfloat({})", u(i));
                if (neg_hi >> i & 1) v = std::format("abs({})", v);
                if (neg_lo >> i & 1) v = std::format("(-{})", v);
                s[i] = v;
            }
            std::string r = std::format("mad({}, {}, {})", s[0], s[1], s[2]);
            if (vclamp) r = std::format("saturate({})", r);
            if (n == "v_fma_mix_f32") return vwrite(std::format("asuint({})", r));
            if (n == "v_fma_mixlo_f16") return line(std::format("v{0} = active ? ((v{0} & 0xffff0000u) | f2h({1})) : v{0}; }}", d, r)), true;
            if (n == "v_fma_mixhi_f16") return line(std::format("v{0} = active ? ((v{0} & 0xffffu) | (f2h({1}) << 16)) : v{0}; }}", d, r)), true;
            return fail("mixed-precision operation");
        }
        const Name op = n.substr(5);  // after "v_pk_"
        const auto one = [&](bool high_result) -> std::optional<std::string> {
            const std::uint32_t negs = high_result ? neg_hi : neg_lo;
            std::string h[3], i16[3];
            for (int i = 0; i < count; ++i) {
                h[i] = std::format("h2f({})", lane16(i, high_result));
                if (negs >> i & 1) h[i] = std::format("(-{})", h[i]);
                i16[i] = lane16(i, high_result);
            }
            std::string r;
            if (op == "add_f16") r = std::format("f2h({})", vclamp ? std::format("saturate({} + {})", h[0], h[1]) : std::format("{} + {}", h[0], h[1]));
            else if (op == "mul_f16") r = std::format("f2h({})", vclamp ? std::format("saturate({} * {})", h[0], h[1]) : std::format("{} * {}", h[0], h[1]));
            else if (op == "fma_f16") r = std::format("f2h({})", vclamp ? std::format("saturate(mad({}, {}, {}))", h[0], h[1], h[2]) : std::format("mad({}, {}, {})", h[0], h[1], h[2]));
            else if (op == "max_f16") r = std::format("f2h(max({}, {}))", h[0], h[1]);
            else if (op == "min_f16") r = std::format("f2h(min({}, {}))", h[0], h[1]);
            else if (op == "add_u16") r = std::format("(({} + {}) & 0xffffu)", i16[0], i16[1]);
            else if (op == "sub_u16") r = std::format("(({} - {}) & 0xffffu)", i16[0], i16[1]);
            else if (op == "mul_lo_u16") r = std::format("(({} * {}) & 0xffffu)", i16[0], i16[1]);
            else if (op == "lshlrev_b16") r = std::format("(({1} << ({0} & 15u)) & 0xffffu)", i16[0], i16[1]);
            else if (op == "lshrrev_b16") r = std::format("({1} >> ({0} & 15u))", i16[0], i16[1]);
            else if (op == "ashrrev_i16") r = std::format("(uint((int({1} << 16) >> 16) >> ({0} & 15u)) & 0xffffu)", i16[0], i16[1]);
            else if (op == "max_u16") r = std::format("max({}, {})", i16[0], i16[1]);
            else if (op == "min_u16") r = std::format("min({}, {})", i16[0], i16[1]);
            else if (op == "max_i16") r = std::format("(uint(max(int({} << 16) >> 16, int({} << 16) >> 16)) & 0xffffu)", i16[0], i16[1]);
            else if (op == "min_i16") r = std::format("(uint(min(int({} << 16) >> 16, int({} << 16) >> 16)) & 0xffffu)", i16[0], i16[1]);
            else {
                fail("packed operation");
                return std::nullopt;
            }
            return r;
        };
        const auto lo = one(false), hi = one(true);
        if (!lo || !hi) return false;
        return vwrite(std::format("{} | ({} << 16)", *lo, *hi));
    }

    // ---- 32-bit tables --------------------------------------------------
    if (const auto it = kFloat.find(n); it != kFloat.end()) {
        prepare_used(false);
        return vwrite(std::format("asuint({})", finish_float(fill(it->second, args))));
    }
    if (const auto it = kUint.find(n); it != kUint.end()) {
        prepare_used(false);
        std::string r = fill(it->second, args);
        if (clamp && (n == "v_add_nc_u32"))
            r = std::format("({3} + {4} < {3} ? 0xffffffffu : {3} + {4})", "", "", "", u(0), u(1));
        else if (clamp && (n == "v_sub_nc_u32"))
            r = std::format("({1} > {0} ? 0u : {0} - {1})", u(0), u(1));
        else if (clamp && !starts(n, "v_cvt"))
            return fail("integer clamp");
        return vwrite(r);
    }
    if (n == "v_cmp_class_f32") return fail("class");
    return fail("vector operation");
}

bool Emitter::lds() {
    const Instruction& ins = *ins_;
    const Name n = name_;
    const std::uint32_t w0 = ins.words[0];
    if (bits(w0, 17, 17)) return fail("GDS access");
    if (n == "ds_nop") return true;
    uses_lds_ = true;
    const std::uint32_t off0 = bits(w0, 7, 0), off1 = bits(w0, 15, 8), offset = off0 | off1 << 8;
    const std::string addr = std::format("v{}", ins.src0), d0 = std::format("v{}", ins.src1), d1 = std::format("v{}", ins.src2);
    const std::uint32_t dst = ins.dst;
    const std::string at = std::format("(({} + {}u) >> 2)", addr, offset);
    if (n == "ds_swizzle_b32") {
        std::string from;
        if (offset & 0x8000)
            from = std::format("(g_lane & ~3u) | (({}u >> ((g_lane & 3u) * 2u)) & 3u)", offset & 0xff);
        else
            from = std::format("(g_lane & 32u) | ((((g_lane & 31u) & {}u) | {}u) ^ {}u)", offset & 31, offset >> 5 & 31, offset >> 10 & 31);
        line(std::format("{{ uint from = {}; uint x = WaveReadLaneAt({}, from); if (lane_bit(exec_lo, exec_hi, from) == 0u) x = 0u;", from, addr));
        line(std::format("  v{0} = active ? x : v{0}; }}", dst));
        return true;
    }
    if (n == "ds_bpermute_b32") {
        // Within the caller's 32-lane half (RDNA2 ISA 10.4.4); an inactive source gives 0.
        line(std::format("{{ uint from = {}((({} + {}u) >> 2) & 31u); uint x = WaveReadLaneAt({}, from); if (lane_bit(exec_lo, exec_hi, from) == 0u) x = 0u;",
                         wave64_ ? "(g_lane & 32u) | " : "", addr, offset, d0));
        line(std::format("  v{0} = active ? x : v{0}; }}", dst));
        return true;
    }
    if (n == "ds_read_b32") return line(std::format("if (active) v{} = lds[{}];", dst, at)), true;
    if (n == "ds_read_b64") return line(std::format("if (active) {{ v{} = lds[{}]; v{} = lds[{} + 1u]; }}", dst, at, dst + 1, at)), true;
    if (n == "ds_read_b96" || n == "ds_read_b128") {
        const int count = n == "ds_read_b96" ? 3 : 4;
        std::string s = "if (active) { ";
        for (int k = 0; k < count; ++k) s += std::format("v{} = lds[{} + {}u]; ", dst + k, at, k);
        return line(s + "}"), true;
    }
    if (n == "ds_read2_b32" || n == "ds_read2st64_b32") {
        const std::uint32_t scale = n == "ds_read2_b32" ? 4 : 256;
        return line(std::format("if (active) {{ v{} = lds[({} + {}u) >> 2]; v{} = lds[({} + {}u) >> 2]; }}", dst, addr, off0 * scale, dst + 1, addr, off1 * scale)), true;
    }
    if (n == "ds_read2_b64" || n == "ds_read2st64_b64") {
        const std::uint32_t scale = n == "ds_read2_b64" ? 8 : 512;
        return line(std::format("if (active) {{ uint a = ({0} + {1}u) >> 2, b = ({0} + {2}u) >> 2; v{3} = lds[a]; v{4} = lds[a + 1u]; v{5} = lds[b]; v{6} = lds[b + 1u]; }}",
                                addr, off0 * scale, off1 * scale, dst, dst + 1, dst + 2, dst + 3)),
               true;
    }
    if (n == "ds_read_u16" || n == "ds_read_i16" || n == "ds_read_u8" || n == "ds_read_i8" || has(n, "_d16")) {
        const bool byte = has(n, "8");
        const bool sign = has(n, "_i16") || has(n, "_i8");
        const std::string value = byte ? std::format("((lds[{0}] >> ((({1} + {2}u) & 3u) * 8u)) & 0xffu)", at, addr, offset)
                                       : std::format("((lds[{0}] >> ((({1} + {2}u) & 2u) * 8u)) & 0xffffu)", at, addr, offset);
        const std::string ext = sign ? (byte ? std::format("uint(int({} << 24) >> 24)", value) : std::format("uint(int({} << 16) >> 16)", value)) : value;
        if (has(n, "_d16_hi")) return line(std::format("if (active) v{0} = (v{0} & 0xffffu) | (({1} & 0xffffu) << 16);", dst, ext)), true;
        if (has(n, "_d16")) return line(std::format("if (active) v{0} = (v{0} & 0xffff0000u) | ({1} & 0xffffu);", dst, ext)), true;
        return line(std::format("if (active) v{} = {};", dst, ext)), true;
    }
    if (n == "ds_write_b32") return line(std::format("if (active) lds[{}] = {};", at, d0)), true;
    if (n == "ds_write_b64") return line(std::format("if (active) {{ lds[{}] = {}; lds[{} + 1u] = v{}; }}", at, d0, at, ins.src1 + 1)), true;
    if (n == "ds_write_b96" || n == "ds_write_b128") {
        const int count = n == "ds_write_b96" ? 3 : 4;
        std::string s = "if (active) { ";
        for (int k = 0; k < count; ++k) s += std::format("lds[{} + {}u] = v{}; ", at, k, ins.src1 + k);
        return line(s + "}"), true;
    }
    if (n == "ds_write2_b32" || n == "ds_write2st64_b32") {
        const std::uint32_t scale = n == "ds_write2_b32" ? 4 : 256;
        return line(std::format("if (active) {{ lds[({} + {}u) >> 2] = {}; lds[({} + {}u) >> 2] = {}; }}", addr, off0 * scale, d0, addr, off1 * scale, d1)), true;
    }
    if (n == "ds_write2_b64" || n == "ds_write2st64_b64") {
        const std::uint32_t scale = n == "ds_write2_b64" ? 8 : 512;
        return line(std::format("if (active) {{ uint a = ({0} + {1}u) >> 2, b = ({0} + {2}u) >> 2; lds[a] = v{3}; lds[a + 1u] = v{4}; lds[b] = v{5}; lds[b + 1u] = v{6}; }}",
                                addr, off0 * scale, off1 * scale, ins.src1, ins.src1 + 1, ins.src2, ins.src2 + 1)),
               true;
    }
    if (n == "ds_write_b16" || n == "ds_write_b16_d16_hi" || n == "ds_write_b8" || n == "ds_write_b8_d16_hi") {
        const bool byte = has(n, "_b8");
        const std::string data = has(n, "d16_hi") ? std::format("({} >> 16)", d0) : d0;
        const std::string shift = byte ? std::format("((({} + {}u) & 3u) * 8u)", addr, offset) : std::format("((({} + {}u) & 2u) * 8u)", addr, offset);
        const char* mask = byte ? "0xffu" : "0xffffu";
        line(std::format("if (active) {{ uint sh = {}; InterlockedAnd(lds[{}], ~({} << sh)); InterlockedOr(lds[{}], ({} & {}) << sh); }}", shift, at, mask, at, data, mask));
        return true;
    }
    // Atomics. DS_CMPST: data0 is the comparand, data1 the new value.
    const bool ret = has(n, "_rtn_");
    const std::string base = std::string(ret ? n.substr(0, n.find("_rtn_")) : n.substr(0, n.rfind('_')));
    const std::string type = std::string(n.substr(n.rfind('_') + 1));
    if (type != "u32" && type != "i32" && type != "b32") return fail("LDS operation");
    const std::string out = ret ? std::format("v{}", dst) : "sink";
    std::string op;
    if (base == "ds_add") op = std::format("InterlockedAdd(lds[{}], {}, o);", at, d0);
    else if (base == "ds_sub") op = std::format("InterlockedAdd(lds[{}], 0u - {}, o);", at, d0);
    else if (base == "ds_and") op = std::format("InterlockedAnd(lds[{}], {}, o);", at, d0);
    else if (base == "ds_or") op = std::format("InterlockedOr(lds[{}], {}, o);", at, d0);
    else if (base == "ds_xor") op = std::format("InterlockedXor(lds[{}], {}, o);", at, d0);
    else if (base == "ds_min" && type == "u32") op = std::format("InterlockedMin(lds[{}], {}, o);", at, d0);
    else if (base == "ds_max" && type == "u32") op = std::format("InterlockedMax(lds[{}], {}, o);", at, d0);
    else if (base == "ds_wrxchg") op = std::format("InterlockedExchange(lds[{}], {}, o);", at, d0);
    else if (base == "ds_cmpst") op = std::format("InterlockedCompareExchange(lds[{}], {}, {}, o);", at, d0, d1);
    else if ((base == "ds_min" || base == "ds_max") && type == "i32")
        op = std::format("[allow_uav_condition] for (;;) {{ uint cur = lds[{0}]; uint want = uint({1}(int(cur), int({2}))); InterlockedCompareExchange(lds[{0}], cur, want, o); if (o == cur) break; }}",
                         at, base == "ds_min" ? "min" : "max", d0);
    else return fail("LDS atomic");
    line(std::format("if (active) {{ uint o; {} {} = o; }}", op, out));
    return true;
}

bool Emitter::buffer() {
    const Instruction& ins = *ins_;
    const Name n = name_;
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    if (starts(n, "buffer_gl")) return true;
    if (ins.encoding == Encoding::Mubuf && bits(w0, 16, 16)) return fail("buffer load to LDS");
    if (bits(w1, 23, 23)) return fail("texel fail enable");
    const bool offen = bits(w0, 12, 12), idxen = bits(w0, 13, 13);
    const std::uint32_t srsrc = ins.src1 * 4;
    const auto soff = src(bits(w1, 31, 24));
    if (!soff) return false;
    const std::string vindex = idxen ? std::format("v{}", ins.src0) : "0u";
    const std::string voffset = offen ? std::format("v{}", ins.src0 + (idxen ? 1 : 0)) : "0u";
    const std::string stride = std::format("((s{} >> 16) & 0x3fffu)", srsrc + 1);
    const std::string bytes = std::format("({} + {} + {}u)", voffset, *soff, bits(w0, 11, 0));
    const std::string slack = std::format("s{}", srsrc + 3);  // view start inside the raw view
    const std::string address = std::format("({} * {} + {} + {})", vindex, stride, bytes, slack);
    const std::uint32_t vdata = ins.dst;
    const bind::Site* s = site(bind::Operand::Resource);
    const bool uav_view = s && s->matched && s->resource_kind == 3;
    const char* loads[] = {"", "Load", "Load2", "Load3", "Load4"};
    const char* stores[] = {"", "Store", "Store2", "Store3", "Store4"};
    const auto write = [&](std::uint32_t count, const std::string& value) {
        std::string text = std::format("if (active) {{ uint4 t = {};", value);
        for (std::uint32_t k = 0; k < count; ++k) text += std::format(" v{} = t.{};", vdata + k, "xyzw"[k]);
        line(text + " }");
        return true;
    };
    const auto widen = [](const std::string& v, std::uint32_t count) {
        if (count == 1) return std::format("uint4({}, 0u, 0u, 0u)", v);
        if (count == 2) return std::format("uint4({}, 0u, 0u)", v);
        if (count == 3) return std::format("uint4({}, 0u)", v);
        return v;
    };
    const auto raw = [&] { return handle(uav_view ? "RWByteAddressBuffer" : "ByteAddressBuffer", std::format("s{}", srsrc)); };
    const auto raw_rw = [&] { return handle("RWByteAddressBuffer", std::format("s{}", srsrc)); };
    std::uint32_t count = 1;
    if (const auto at = n.find("dwordx"); at != Name::npos) count = n[at + 6] - '0';
    // tbuffer: the format is in the instruction; a raw load and an exact unpack
    // (vertex attributes come this way, with no typed view to match).
    if (ins.encoding == Encoding::Mtbuf && has(n, "_load_format_") && !has(n, "d16")) {
        const auto fmt = buffer_format(bits(w0, 25, 19));
        if (!fmt) return fail(std::format("buffer format {}", bits(w0, 25, 19)));
        int total = 0, comps = 0;
        for (int k = 0; k < 4; ++k) total += fmt->bits[k], comps += fmt->bits[k] ? 1 : 0;
        const int dwords = (total + 31) / 32;
        const std::uint32_t wanted = n.ends_with("xyzw") ? 4 : n.ends_with("xyz") ? 3 : n.ends_with("xy") ? 2 : 1;
        const std::string h = raw();
        line(std::format("{{ uint a = {}; uint4 r = {};", address,
                         dwords == 1 ? std::format("uint4({}.Load(a), 0u, 0u, 0u)", h)
                         : dwords == 2 ? std::format("uint4({}.Load2(a), 0u, 0u)", h)
                         : dwords == 3 ? std::format("uint4({}.Load3(a), 0u)", h)
                                       : std::format("{}.Load4(a)", h)));
        int shift = 0;
        std::string text = "  if (active) {";
        for (std::uint32_t k = 0; k < wanted; ++k) {
            std::string v;
            if (static_cast<int>(k) >= comps) {
                v = k == 3 ? (fmt->type == 'U' || fmt->type == 'S' ? "1u" : "asuint(1.0f)") : "0u";
            } else {
                const int b = fmt->bits[k];
                const std::string field = b == 32 ? std::format("r[{}]", shift / 32)
                                                  : std::format("((r[{}] >> {}u) & {:#x}u)", shift / 32, shift % 32, (1u << b) - 1);
                const std::uint32_t max = b == 32 ? 0xffffffffu : (1u << b) - 1;
                const std::uint32_t half = b == 32 ? 0x7fffffffu : (1u << (b - 1)) - 1;
                switch (fmt->type) {
                    case 'u': v = std::format("asuint(float({}) / {}.0f)", field, max); break;
                    case 's': v = std::format("asuint(max(float(int({} << {}u) >> {}u) / {}.0f, -1.0f))", field, 32 - b, 32 - b, half); break;
                    case 'U': v = field; break;
                    case 'S': v = b == 32 ? field : std::format("uint(int({} << {}u) >> {}u)", field, 32 - b, 32 - b); break;
                    default:
                        if (b == 32) v = field;
                        else if (b == 16) v = std::format("asuint(f16tof32({}))", field);
                        else v = std::format("asuint(f16tof32(({} << {}u) & 0x7fffu))", field, 15 - b + (b == 11 ? 0 : 0));
                        break;
                }
                shift += b;
            }
            text += std::format(" v{} = {};", vdata + k, v);
        }
        line(text + " } }");
        return true;
    }
    const bool format = has(n, "format");
    if (format) {
        // Typed view at the raw view's index + 1; elements by index (and byte offset over the stride).
        std::uint32_t comps = n.ends_with("xyzw") ? 4 : n.ends_with("xyz") ? 3 : n.ends_with("xy") ? 2 : 1;
        const bool d16 = has(n, "d16");
        const std::string element = std::format("({} + {} / max({}, 1u))", vindex, bytes, stride);
        if (has(n, "_load_")) {
            const std::string view = handle("Buffer<float4>", std::format("s{} + 1u", srsrc));
            line(std::format("{{ float4 f = {}[{}]; uint4 t = asuint(f);", view, element));
            if (d16) {
                const std::uint32_t regs = (comps + 1) / 2;
                std::string text = "  if (active) {";
                for (std::uint32_t k = 0; k < regs; ++k)
                    text += std::format(" v{} = f2h(f.{}) | ({} << 16);", vdata + k, "xyzw"[2 * k], 2 * k + 1 < comps ? std::format("f2h(f.{})", "xyzw"[2 * k + 1]) : "0u");
                line(text + " } }");
            } else {
                std::string text = "  if (active) {";
                for (std::uint32_t k = 0; k < comps; ++k) text += std::format(" v{} = t.{};", vdata + k, "xyzw"[k]);
                line(text + " } }");
            }
            return true;
        }
        if (has(n, "_store_")) {
            std::string value = "float4(";
            for (std::uint32_t k = 0; k < 4; ++k) {
                std::string c = "0.0f";
                if (k < comps) c = d16 ? std::format("h2f(v{}{})", vdata + k / 2, k % 2 ? " >> 16" : "") : std::format("asfloat(v{})", vdata + k);
                value += c + (k < 3 ? ", " : ")");
            }
            const std::string view = handle("RWBuffer<float4>", std::format("s{} + 1u", srsrc));
            line(std::format("if (active) {}[{}] = {};", view, element, value));
            return true;
        }
        return fail("typed buffer operation");
    }
    if (has(n, "_load_")) {
        if (has(n, "dword")) {
            const std::string h = raw();
            return write(count, widen(std::format("{}.{}({})", h, loads[count], address), count));
        }
        const bool byte = has(n, "byte");
        const bool sign = has(n, "sbyte") || has(n, "sshort");
        const std::string h = raw();
        line(std::format("{{ uint a = {}; uint x = {}.Load(a & ~3u) >> ((a & {}u) * 8u);", address, h, byte ? 3 : 2));
        std::string v = byte ? "(x & 0xffu)" : "(x & 0xffffu)";
        if (sign) v = byte ? "uint(int(x << 24) >> 24)" : "uint(int(x << 16) >> 16)";
        if (has(n, "d16_hi")) line(std::format("  if (active) v{0} = (v{0} & 0xffffu) | (({1} & 0xffffu) << 16); }}", vdata, v));
        else if (has(n, "d16")) line(std::format("  if (active) v{0} = (v{0} & 0xffff0000u) | ({1} & 0xffffu); }}", vdata, v));
        else line(std::format("  if (active) v{} = {}; }}", vdata, v));
        return true;
    }
    if (has(n, "_store_")) {
        if (has(n, "dword")) {
            std::string value = count == 1 ? std::format("v{}", vdata) : std::format("uint{}(", count);
            if (count > 1)
                for (std::uint32_t k = 0; k < count; ++k) value += std::format("v{}{}", vdata + k, k + 1 < count ? ", " : ")");
            const std::string h = raw_rw();
            return line(std::format("if (active) {}.{}({}, {});", h, stores[count], address, value)), true;
        }
        const bool byte = has(n, "byte");
        const std::string data = has(n, "d16_hi") ? std::format("(v{} >> 16)", vdata) : std::format("v{}", vdata);
        const std::string h = raw_rw();
        line(std::format("if (active) {{ uint a = {}; uint sh = (a & {}u) * 8u; uint o; {}.InterlockedAnd(a & ~3u, ~({} << sh), o); {}.InterlockedOr(a & ~3u, ({} & {}) << sh, o); }}",
                         address, byte ? 3 : 2, h, byte ? "0xffu" : "0xffffu", h, data, byte ? "0xffu" : "0xffffu"));
        return true;
    }
    if (has(n, "_atomic_")) {
        if (n.ends_with("_x2")) return fail("64-bit buffer atomic");
        const bool ret = bits(w0, 14, 14);
        const Name op = n.substr(14);  // after "buffer_atomic_"
        const std::string rw = raw_rw();
        std::string call;
        if (op == "add") call = std::format("{}.InterlockedAdd(a, v{}, o);", rw, vdata);
        else if (op == "sub") call = std::format("{}.InterlockedAdd(a, 0u - v{}, o);", rw, vdata);
        else if (op == "and") call = std::format("{}.InterlockedAnd(a, v{}, o);", rw, vdata);
        else if (op == "or") call = std::format("{}.InterlockedOr(a, v{}, o);", rw, vdata);
        else if (op == "xor") call = std::format("{}.InterlockedXor(a, v{}, o);", rw, vdata);
        else if (op == "umin") call = std::format("{}.InterlockedMin(a, v{}, o);", rw, vdata);
        else if (op == "umax") call = std::format("{}.InterlockedMax(a, v{}, o);", rw, vdata);
        else if (op == "smin") call = std::format("{{ int so; {}.InterlockedMin(a, int(v{}), so); o = uint(so); }}", rw, vdata);
        else if (op == "smax") call = std::format("{{ int so; {}.InterlockedMax(a, int(v{}), so); o = uint(so); }}", rw, vdata);
        else if (op == "swap") call = std::format("{}.InterlockedExchange(a, v{}, o);", rw, vdata);
        else if (op == "cmpswap") call = std::format("{}.InterlockedCompareExchange(a, v{}, v{}, o);", rw, vdata + 1, vdata);
        else return fail("buffer atomic");
        line(std::format("if (active) {{ uint a = {}; uint o; {}{} }}", address, call, ret ? std::format(" v{} = o;", vdata) : ""));
        return true;
    }
    return fail("buffer operation");
}

bool Emitter::image() {
    const Instruction& ins = *ins_;
    const Name n = name_;
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    if (has(n, "intersect_ray")) return fail("ray intersection");
    if (bits(w0, 16, 16) || bits(w0, 17, 17)) return fail("texel fail or LOD warning enable");
    const std::uint32_t dmask = bits(w0, 11, 8), dim = bits(w0, 5, 3), nsa = bits(w0, 2, 1);
    const bool d16 = bits(w1, 31, 31), glc = bits(w0, 13, 13);
    const std::uint16_t count = rdna2::image_address_count(ins);
    if (count == 0) return fail("image modifiers");
    std::vector<std::string> a;
    for (std::uint16_t i = 0; i < count; ++i) {
        std::uint32_t reg = ins.src0 + i;
        if (nsa && i > 0) reg = bits(ins.words[2 + (i - 1) / 4], 8 * ((i - 1) % 4) + 7, 8 * ((i - 1) % 4));
        a.push_back(std::format("v{}", reg));
    }
    // Logical arguments: A as uint, F as float. With A16, offsets and compare
    // values keep a dword each, bias takes a dword's low half, and gradients
    // (per derivative) and coordinates with LOD/clamp/mip pack two per dword.
    std::vector<std::string> A, F;
    if (!bits(w1, 30, 30)) {
        for (const auto& r : a) A.push_back(r), F.push_back(std::format("asfloat({})", r));
    } else {
        static constexpr int kCoordCount[] = {1, 2, 3, 3, 2, 3, 3, 4};
        static constexpr int kGradCount[] = {1, 2, 3, 2, 1, 2, 2, 2};
        std::size_t k = 0;
        const auto full = [&] { A.push_back(a[k]), F.push_back(std::format("asfloat({})", a[k])), ++k; };
        const auto halves = [&](int count) {
            for (int i = 0; i < count; ++i) {
                const std::string h = i % 2 ? std::format("({} >> 16)", a[k + i / 2]) : std::format("({} & 0xffffu)", a[k + i / 2]);
                A.push_back(h), F.push_back(std::format("h2f({})", h));
            }
            k += static_cast<std::size_t>((count + 1) / 2);
        };
        const Name nm = n;
        if (starts(nm, "image_sample") || starts(nm, "image_gather4")) {
            Name rest = nm.substr(starts(nm, "image_sample") ? 12 : 13);
            int packed = kCoordCount[bits(w0, 5, 3)], grads = 0;
            bool o = false, b = false, cmp = false;
            while (!rest.empty()) {
                if (rest[0] == '_') rest.remove_prefix(1);
                const std::size_t next = rest.find('_');
                const Name token = rest.substr(0, next);
                rest = next == Name::npos ? Name() : rest.substr(next);
                if (token == "o") o = true;
                else if (token == "b") b = true;
                else if (token == "c") cmp = true;
                else if (token == "d") grads = kGradCount[bits(w0, 5, 3)];
                else if (token == "l" || token == "cl") ++packed;
            }
            if (o) full();
            if (b) {
                const std::string h = std::format("({} & 0xffffu)", a[k]);
                A.push_back(h), F.push_back(std::format("h2f({})", h)), ++k;
            }
            if (cmp) full();
            if (grads) halves(grads), halves(grads);
            halves(packed);
        } else if (nm == "image_get_resinfo") {
            full();
        } else {
            halves(kCoordCount[bits(w0, 5, 3)] + (has(nm, "_mip") ? 1 : 0));
        }
        if (k > a.size()) return fail("A16 image argument count");
    }
    const std::uint32_t vdata = ins.dst;
    const std::string index = std::format("s{}", ins.src1 * 4);
    const bind::Site* rs = site(bind::Operand::Resource);
    static constexpr const char* kSrv[] = {"Texture1D<float4>", "Texture2D<float4>", "Texture3D<float4>", "TextureCube<float4>",
                                           "Texture1DArray<float4>", "Texture2DArray<float4>", "Texture2DMS<float4>", "Texture2DMSArray<float4>"};
    static constexpr const char* kUav[] = {"RWTexture1D<{}>", "RWTexture2D<{}>", "RWTexture3D<{}>", "RWTexture2DArray<{}>",
                                           "RWTexture1DArray<{}>", "RWTexture2DArray<{}>", "", ""};
    static constexpr int kCoords[] = {1, 2, 3, 3, 2, 3, 3, 4};
    const int coords = kCoords[dim];
    const auto write_components = [&](const std::string& value, bool all4) {
        std::string text = std::format("if (active) {{ float4 f = {}; uint4 t = asuint(f);", value);
        std::uint32_t reg = vdata;
        if (d16) {
            std::vector<char> comps;
            for (int k = 0; k < 4; ++k)
                if (all4 || (dmask >> k & 1)) comps.push_back("xyzw"[k]);
            for (std::size_t k = 0; k < comps.size(); k += 2)
                text += std::format(" v{} = f2h(f.{}) | ({} << 16);", reg++, comps[k], k + 1 < comps.size() ? std::format("f2h(f.{})", comps[k + 1]) : "0u");
        } else {
            for (int k = 0; k < 4; ++k)
                if (all4 || (dmask >> k & 1)) text += std::format(" v{} = t.{};", reg++, "xyzw"[k]);
        }
        line(text + " }");
        return true;
    };
    const auto sampler = [&](bool comparison) -> std::optional<std::string> {
        const bind::Site* ss = site(bind::Operand::Sampler);
        const char* type = comparison ? "SamplerComparisonState" : "SamplerState";
        if (ss && ss->kind == bind::Kind::Immediate) {
            std::array<std::uint32_t, 5> key = {ss->sources[0].constant, ss->sources[1].constant, ss->sources[2].constant,
                                                ss->sources[3].constant, comparison ? 1u : 0u};
            const auto [it, added] = samplers_.emplace(key, static_cast<std::uint32_t>(samplers_.size()));
            return std::format("smp{}", it->second);
        }
        return handle(type, std::format("s{}", ins.src2 * 4), true);
    };
    const bool sample = starts(n, "image_sample"), gather = starts(n, "image_gather4");
    if (sample || gather) {
        if (dim >= 6) return fail("sampling a multisampled image");
        Name rest = n.substr(sample ? 12 : 13);
        bool o = false, b = false, c = false, grad = false, l = false, lz = false, cl = false;
        while (!rest.empty()) {
            if (rest[0] == '_') rest.remove_prefix(1);
            const std::size_t next = rest.find('_');
            const Name token = rest.substr(0, next);
            rest = next == Name::npos ? Name() : rest.substr(next);
            if (token == "o") o = true;
            else if (token == "b") b = true;
            else if (token == "c") c = true;
            else if (token == "d") grad = true;
            else if (token == "cd") return fail("coarse derivatives");
            else if (token == "l") l = true;
            else if (token == "lz") lz = true;
            else if (token == "cl") cl = true;
        }
        std::size_t at = 0;
        std::string offset, bias, compare;
        if (o) {
            const bind::Source k = tracer_.trace(tracer_.read(static_cast<std::uint32_t>(ins_ - p_.code.data()), static_cast<ir::Reg>(rdna2::kVgpr0 + std::stoul(a[at].substr(1)))));
            if (k.origin != bind::Origin::Constant) return fail("texel offset that is not a constant");
            const auto field = [&](int shift) { return static_cast<int>(static_cast<std::int32_t>(k.constant >> shift << 26) >> 26); };
            offset = dim == 2 ? std::format("int3({}, {}, {})", field(0), field(8), field(16)) : (dim == 0 || dim == 4) ? std::format("{}", field(0)) : std::format("int2({}, {})", field(0), field(8));
            if (dim == 3) return fail("texel offset on a cube");
            ++at;
        }
        if (b) bias = F[at++];
        if (c) compare = F[at++];
        std::string ddx, ddy;
        if (grad) {
            static constexpr int kGrad[] = {1, 2, 3, 2, 1, 2, 2, 2};
            const int g = kGrad[dim];
            if (dim == 3) return fail("cube gradients");
            const auto vec = [&](std::size_t from) {
                if (g == 1) return F[from];
                std::string v = std::format("float{}(", g);
                for (int k = 0; k < g; ++k) v += std::format("{}{}", F[from + k], k + 1 < g ? ", " : ")");
                return v;
            };
            ddx = vec(at), ddy = vec(at + g);
            at += 2 * g;
        }
        std::string location;
        if (dim == 3) {
            location = std::format("cube_dir({}, {}, {})", F[at], F[at + 1], F[at + 2]);
        } else if (coords == 1) {
            location = F[at];
        } else {
            location = std::format("float{}(", coords);
            for (int k = 0; k < coords; ++k) location += std::format("{}{}", F[at + k], k + 1 < coords ? ", " : ")");
        }
        at += coords;
        const std::string lod = l ? F[at++] : "0.0f";
        const std::string clamp = cl ? F[at++] : "";
        const auto smp = sampler(c);
        if (!smp) return false;
        const std::string tex = handle(kSrv[dim], index);
        const std::string off = o ? ", " + offset : "";
        std::string call;
        if (gather) {
            if (std::popcount(dmask) != 1) return fail("gather with several channels");
            const char* channel = dmask == 1 ? "Red" : dmask == 2 ? "Green" : dmask == 4 ? "Blue" : "Alpha";
            if (dim == 0 || dim == 2 || dim == 4) return fail("gather on this dimension");
            // gather4_l takes mip 0: HLSL gathers have no level operand.
            if (c) call = std::format("{}.GatherCmp{}({}, {}, {}{})", tex, channel, *smp, location, compare, off);
            else call = std::format("{}.Gather{}({}, {}{})", tex, channel, *smp, location, off);
            return write_components(call, true);
        }
        if (c) {
            if (grad) return fail("compare with gradients");
            if (lz) call = std::format("{}.SampleCmpLevelZero({}, {}, {}{})", tex, *smp, location, compare, off);
            else if (l) call = std::format("{}.SampleCmpLevel({}, {}, {}, {}{})", tex, *smp, location, compare, lod, off);
            else if (b) call = std::format("{}.SampleCmpBias({}, {}, {}, {}{})", tex, *smp, location, compare, bias, off);
            else call = std::format("{}.SampleCmp({}, {}, {}{})", tex, *smp, location, compare, off);
            return write_components(std::format("float4({}, 0.0f, 0.0f, 0.0f)", call), false);
        }
        const std::string zero = dim == 2 ? "int3(0, 0, 0)" : (dim == 0 || dim == 4) ? "0" : "int2(0, 0)";
        if (lz) call = std::format("{}.SampleLevel({}, {}, 0.0f{})", tex, *smp, location, off);
        else if (l) call = std::format("{}.SampleLevel({}, {}, {}{})", tex, *smp, location, lod, off);
        else if (b) call = std::format("{}.SampleBias({}, {}, {}{}{})", tex, *smp, location, bias, cl ? ", " + (o ? offset : zero) : off, cl ? ", " + clamp : "");
        else if (grad) call = std::format("{}.SampleGrad({}, {}, {}, {}{}{})", tex, *smp, location, ddx, ddy, cl ? ", " + (o ? offset : zero) : off, cl ? ", " + clamp : "");
        else call = std::format("{}.Sample({}, {}{}{})", tex, *smp, location, cl ? ", " + (o ? offset : zero) : off, cl ? ", " + clamp : "");
        return write_components(call, false);
    }
    // Texel coordinates.
    const bool mip = has(n, "_mip");
    const auto ivec = [&](int k, std::size_t from) {
        if (k == 1) return std::format("int({})", A[from]);
        std::string v = std::format("int{}(", k);
        for (int i = 0; i < k; ++i) v += std::format("int({}){}", A[from + i], i + 1 < k ? ", " : ")");
        return v;
    };
    const auto uvec = [&](int k) {
        if (k == 1) return A[0];
        std::string v = std::format("uint{}(", k);
        for (int i = 0; i < k; ++i) v += std::format("{}{}", A[i], i + 1 < k ? ", " : ")");
        return v;
    };
    const int texel = dim == 6 ? 2 : dim == 7 ? 3 : coords;  // MSAA: the sample index follows
    if (n == "image_get_resinfo") {
        const bool rw = rs && rs->matched && rs->resource_kind == 3;
        if (dim >= 6) return fail("resinfo on a multisampled image");
        static constexpr const char* kDims[] = {"w, l", "w, h, l", "w, h, d, l", "w, h, l", "w, d, l", "w, h, d, l"};
        static constexpr const char* kRwDims[] = {"w", "w, h", "w, h, d", "w, h, d", "w, d", "w, h, d"};
        const std::string t = rw ? handle(std::vformat(kUav[dim], std::make_format_args("float4")), index) : handle(kSrv[dim], index);
        if (rw) line(std::format("{{ uint w = 1u, h = 1u, d = 1u, l = 1u; {}.GetDimensions({});", t, kRwDims[dim]));
        else line(std::format("{{ uint w = 1u, h = 1u, d = 1u, l = 1u; {}.GetDimensions({}, {});", t, A[0], kDims[dim]));
        std::string text = "  if (active) {";
        std::uint32_t reg = vdata;
        for (int k = 0; k < 4; ++k)
            if (dmask >> k & 1) text += std::format(" v{} = {};", reg++, "whdl"[k]);
        line(text + " } }");
        return true;
    }
    if (n == "image_load" || n == "image_load_mip") {
        const bool rw = rs && rs->matched && rs->resource_kind == 3;
        if (rw) {
            if (dim >= 6) return fail("UAV load of a multisampled image");
            const std::string t = handle(std::vformat(kUav[dim], std::make_format_args("float4")), index);
            return write_components(std::format("{}[{}]", t, uvec(texel)), false);
        }
        if (dim >= 6) {
            const std::string t = handle(kSrv[dim], index);
            return write_components(std::format("{}.Load({}, int({}))", t, ivec(texel, 0), A[texel]), false);
        }
        const char* type = dim == 3 ? "Texture2DArray<float4>" : kSrv[dim];
        const std::string level = mip ? std::format("int({})", A[texel]) : "0";
        const std::string t = handle(type, index);
        return write_components(std::format("{}.Load(int{}({}, {}))", t, texel + 1, ivec(texel, 0), level), false);
    }
    if (n == "image_store" || n == "image_store_mip") {
        if (dim >= 6) return fail("multisampled store");
        std::string value = "float4(";
        std::uint32_t reg = vdata;
        for (int k = 0; k < 4; ++k) {
            std::string c = "0.0f";
            if (dmask >> k & 1) c = d16 ? std::format("h2f(v{}{})", reg + (k / 2), k % 2 ? " >> 16" : "") : std::format("asfloat(v{})", reg++);
            value += c + (k < 3 ? ", " : ")");
        }
        const std::string t = handle(std::vformat(kUav[dim], std::make_format_args("float4")), index);
        line(std::format("if (active) {}[{}] = {};", t, uvec(texel), value));
        return true;
    }
    if (starts(n, "image_atomic_")) {
        if (dim >= 6) return fail("multisampled atomic");
        const Name op = n.substr(13);
        const std::string t = handle(std::vformat(kUav[dim], std::make_format_args("uint")), index);
        const std::string at = std::format("{}[{}]", t, uvec(texel));
        std::string call;
        if (op == "add") call = std::format("InterlockedAdd({}, v{}, o);", at, vdata);
        else if (op == "sub") call = std::format("InterlockedAdd({}, 0u - v{}, o);", at, vdata);
        else if (op == "and") call = std::format("InterlockedAnd({}, v{}, o);", at, vdata);
        else if (op == "or") call = std::format("InterlockedOr({}, v{}, o);", at, vdata);
        else if (op == "xor") call = std::format("InterlockedXor({}, v{}, o);", at, vdata);
        else if (op == "umin") call = std::format("InterlockedMin({}, v{}, o);", at, vdata);
        else if (op == "umax") call = std::format("InterlockedMax({}, v{}, o);", at, vdata);
        else if (op == "swap") call = std::format("InterlockedExchange({}, v{}, o);", at, vdata);
        else if (op == "cmpswap") call = std::format("InterlockedCompareExchange({}, v{}, v{}, o);", at, vdata + 1, vdata);
        else return fail("image atomic");
        line(std::format("if (active) {{ uint o; {}{} }}", call, glc ? std::format(" v{} = o;", vdata) : ""));
        return true;
    }
    return fail("image operation");
}

bool Emitter::global() {
    const Instruction& ins = *ins_;
    const Name n = name_;
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    const bind::Site* s = site(bind::Operand::GlobalPointer);
    if (!s) return fail("global access without a resolved address");
    const std::uint32_t saddr = bits(w1, 22, 16);
    const auto offset = static_cast<std::int32_t>(w0 << 20) >> 20;
    const std::string address = saddr != 125 ? std::format("(s{} + v{} + {})", saddr, ins.src0, hex(static_cast<std::uint32_t>(offset)))
                                             : std::format("(v{} + {})", ins.src0, hex(static_cast<std::uint32_t>(offset)));
    if (!has(n, "_load_")) return fail("global store or atomic");
    std::uint32_t count = 1;
    if (const auto at = n.find("dwordx"); at != Name::npos) count = n[at + 6] - '0';
    if (has(n, "dword")) {
        const auto v = memory_load(*s, address, count);
        if (!v) return false;
        std::string text = std::format("if (active) {{ uint4 t = {};", *v);
        for (std::uint32_t k = 0; k < count; ++k) text += std::format(" v{} = t.{};", ins.dst + k, "xyzw"[k]);
        line(text + " }");
        return true;
    }
    const bool byte = has(n, "byte");
    const auto v = memory_load(*s, std::format("({} & ~3u)", address), 1);
    if (!v) return false;
    std::string value = std::format("(({}.x >> (({} & {}u) * 8u)) & {})", *v, address, byte ? 3 : 2, byte ? "0xffu" : "0xffffu");
    if (has(n, "sbyte")) value = std::format("uint(int({} << 24) >> 24)", value);
    if (has(n, "sshort")) value = std::format("uint(int({} << 16) >> 16)", value);
    line(std::format("if (active) v{} = {};", ins.dst, value));
    return true;
}

bool Emitter::run() {
    if (stage_ == 0 && meta_.stage_data.size() < 0x34) {
        out_.error = "compute stage data is missing";
        return false;
    }
    if (stage_ && !graphics_) {
        out_.error = "graphics stage without pipeline information";
        return false;
    }
    const auto word = [&](std::size_t at) {
        std::uint32_t v = 0;
        if (at + 4 <= meta_.stage_data.size()) std::copy_n(meta_.stage_data.data() + at, 4, reinterpret_cast<std::uint8_t*>(&v));
        return v;
    };
    const std::uint32_t rsrc2 = stage_ ? 0 : word(0x24);
    Interface& face = out_.contract;
    face.wave_size = wave64_ ? 64 : 32;
    for (int i = 0; i < 3; ++i) face.threads[i] = stage_ ? 1 : std::max<std::uint32_t>(1, word(0x28 + 4 * i));
    face.lds_bytes = meta_.lds_bytes ? meta_.lds_bytes : bits(rsrc2, 23, 15) * 512;
    user_sgprs_ = face.user_sgprs = bind::user_sgprs(meta_);
    std::set<std::uint32_t> runtime_tables;
    for (const auto& s : bind::resolve(p_, meta_)) {
        if (s.operand == bind::Operand::DescriptorFetch && s.slot == 0xff) runtime_tables.insert(s.reg);
        sites_[s.inst].push_back(s);
    }
    face.runtime_tables.assign(runtime_tables.begin(), runtime_tables.end());
    // pc-relative data: from the lowest address any site names.
    std::uint32_t code_from = static_cast<std::uint32_t>(meta_.code.size());
    for (const auto& [inst, list] : sites_)
        for (const auto& s : list)
            if (s.kind == bind::Kind::CodeData) code_from = std::min(code_from, s.offset & ~3u);

    block_code_.assign(p_.blocks.size(), {});
    conditions_.assign(p_.blocks.size(), {});
    for (std::uint32_t b = 0; b < p_.blocks.size(); ++b) {
        const ir::Block& block = p_.blocks[b];
        body_.clear();
        for (std::uint32_t i = block.begin; i < block.end; ++i) {
            ins_ = &p_.code[i];
            const char* name = rdna2::mnemonic(ins_->encoding, ins_->opcode);
            name_ = name ? name : "";
            line(std::format("// {:#06x} {}", ins_->offset, name_));
            if (!instruction()) return false;
            for (const ir::Ref& w : p_.writes(i))
                if (w.reg == rdna2::kExec || w.reg == rdna2::kExec + 1) {
                    line("active = lane_bit(exec_lo, exec_hi, g_lane) != 0u;");
                    break;
                }
        }
        block_code_[b] = body_;
        if (block.exit == ir::Exit::Branch) {
            {
                const Name last = rdna2::mnemonic(p_.code[block.end - 1].encoding, p_.code[block.end - 1].opcode);
                std::string condition;
                if (last == "s_cbranch_scc0") condition = "!scc";
                else if (last == "s_cbranch_scc1") condition = "scc";
                else if (last == "s_cbranch_vccz") condition = "(vcc_lo | vcc_hi) == 0u";
                else if (last == "s_cbranch_vccnz") condition = "(vcc_lo | vcc_hi) != 0u";
                else if (last == "s_cbranch_execz") condition = "(exec_lo | exec_hi) == 0u";
                else if (last == "s_cbranch_execnz") condition = "(exec_lo | exec_hi) != 0u";
                else {
                    out_.error = std::format("branch {}", last);
                    return false;
                }
                conditions_[b] = condition;
            }
        }
    }
    const bool structured = structure();
    if (!structured) dispatcher();

    // Root constants: user data, descriptor memory (index, base), root buffers.
    face.root_buffers.resize(root_buffers_.size());
    for (const auto& [dword, k] : root_buffers_) face.root_buffers[k] = static_cast<std::uint8_t>(dword);
    const std::uint32_t constants = user_sgprs_ + 3 + static_cast<std::uint32_t>(root_buffers_.size());
    const std::uint32_t vec4s = (constants + 3) / 4;
    face.root_constants = vec4s * 4;
    if (face.root_constants > 60) {
        out_.error = std::format("{} root constants exceed the root signature", face.root_constants);
        return false;
    }
    std::string root = std::format("RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants={}, b0)",
                                   face.root_constants);
    face.immediate_samplers.resize(samplers_.size());
    face.immediate_compare.resize(samplers_.size());
    std::string sampler_decls;
    for (const auto& [key, reg] : samplers_) {
        face.immediate_samplers[reg] = {key[0], key[1], key[2], key[3]};
        face.immediate_compare[reg] = key[4] ? 1 : 0;
        root += static_sampler({key[0], key[1], key[2], key[3]}, key[4] != 0, reg);
        sampler_decls += std::format("{} smp{} : register(s{}, space1);\n", key[4] ? "SamplerComparisonState" : "SamplerState", reg, reg);
    }

    std::string& s = out_.source;
    s = "// Lowered from RDNA2 by xbox-compat.\n";
    s += "#define RC(i) rc[(i) >> 2][(i) & 3]\n";
    s += std::format("cbuffer Root : register(b0) {{ uint4 rc[{}]; }};\n", vec4s);
    s += kPrelude;
    s += "uint fclass(uint u) { uint e = (u >> 23) & 0xffu, m = u & 0x7fffffu; bool n = (u >> 31) != 0u;\n"
         "    if (e == 0xffu) return m != 0u ? ((m & 0x400000u) != 0u ? 1u : 0u) : (n ? 2u : 9u);\n"
         "    if (e == 0u) return m == 0u ? (n ? 5u : 6u) : (n ? 4u : 7u);\n"
         "    return n ? 3u : 8u; }\n";
    s += sampler_decls;
    if (uses_lds_) s += std::format("groupshared uint lds[{}];\n", std::max<std::uint32_t>(face.lds_bytes / 4, 1));
    if (uses_code_) {
        const std::uint32_t words = static_cast<std::uint32_t>((meta_.code.size() - code_from) / 4);
        if (words == 0 || words > 16384) {
            out_.error = std::format("pc-relative data of {} dwords", words);
            return false;
        }
        s += std::format("#define CODE_BASE {}u\n#define CODE_LAST ({}u + CODE_BASE)\nstatic const uint code_table[{}] = {{", code_from / 4, words - 1, words);
        for (std::uint32_t k = 0; k < words; ++k) {
            std::uint32_t v = 0;
            std::copy_n(meta_.code.data() + code_from + 4 * k, 4, reinterpret_cast<std::uint8_t*>(&v));
            s += std::format("{}0x{:x}u", k % 12 ? ", " : (k ? ",\n    " : "\n    "), v);
        }
        s += "};\n#define code_data(i) code_table[(i) - CODE_BASE]\n";
    }
    if (stage_ == 0) {
        s += std::format("[RootSignature(\"{}\")]\n[WaveSize({})]\n[numthreads({}, {}, {})]\n", root, face.wave_size, face.threads[0],
                         face.threads[1], face.threads[2]);
        s += "void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gindex : SV_GroupIndex) {\n";
    } else if (stage_ == 1) {
        face.params.assign(params_.begin(), params_.end());
        s += "struct VSOut {\n    float4 pos : SV_Position;\n";
        for (std::uint32_t n : params_) s += std::format("    float4 p{} : ATTR{};\n", n, n);
        s += "};\nVSOut main(uint vid : SV_VertexID, uint iid : SV_InstanceID) {\n    VSOut o = (VSOut)0;\n";
    } else {
        face.targets = targets_;
        face.writes_depth = depth_;
        // Inputs: the linked vertex shader's exports, in its order.
        s += "struct PSIn {\n    float4 pos : SV_Position;\n";
        for (std::uint32_t n : graphics_->linked_params) {
            const auto a = attrs_.find(n);
            s += std::format("    {}float4 a{} : ATTR{};\n", a != attrs_.end() && a->second ? "nointerpolation " : "", n, n);
        }
        s += "};\nstruct PSOut {\n";
        for (std::uint32_t t = 0; t < 8; ++t)
            if (targets_ >> t & 1) s += std::format("    float4 t{} : SV_Target{};\n", t, t);
        if (depth_) s += "    float depth : SV_Depth;\n";
        if (!targets_ && !depth_) s += "    float4 t0 : SV_Target0;\n";
        s += "};\nPSOut main(PSIn i, bool front : SV_IsFrontFace) {\n    PSOut o = (PSOut)0;\n";
    }
    s += "    g_lane = WaveGetLaneIndex();\n";
    s += "    uint vcc_lo = 0u, vcc_hi = 0u, m0 = 0u, exec_lo = 0u, exec_hi = 0u, sink = 0u;\n    bool scc = false;\n";
    for (std::uint32_t r = 0; r < 106; r += 16) {
        s += "    uint";
        for (std::uint32_t k = r; k < std::min<std::uint32_t>(r + 16, 106); ++k) s += std::format("{} s{} = 0u", k == r ? "" : ",", k);
        s += ";\n";
    }
    std::uint32_t vgprs = p_.vgprs;
    for (const ir::Ref& r : p_.refs)
        if (r.reg >= rdna2::kVgpr0) vgprs = std::max<std::uint32_t>(vgprs, r.reg - rdna2::kVgpr0 + 1u);
    if (vgpr_array_) {
        s += std::format("    uint vr[{}];\n    [unroll] for (uint i = 0u; i < {}u; ++i) vr[i] = 0u;\n", std::max<std::uint32_t>(p_.vgprs, 1),
                         std::max<std::uint32_t>(p_.vgprs, 1));
    } else {
        for (std::uint32_t r = 0; r < vgprs; r += 16) {
            s += "    uint";
            for (std::uint32_t k = r; k < std::min<std::uint32_t>(r + 16, vgprs); ++k) s += std::format("{} v{} = 0u", k == r ? "" : ",", k);
            s += ";\n";
        }
    }
    // What the hardware sets up: user data, workgroup ids, thread-group info, thread ids, EXEC.
    for (std::uint32_t i = 0; i < user_sgprs_; ++i) s += std::format("    s{} = RC({}u);\n", i, i);
    std::uint32_t next = user_sgprs_;
    for (int axis = 0; axis < 3; ++axis)
        if (rsrc2 >> (7 + axis) & 1) s += std::format("    s{} = gid.{};\n", next++, "xyz"[axis]);
    if (rsrc2 >> 10 & 1) {
        const std::uint32_t threads = face.threads[0] * face.threads[1] * face.threads[2];
        const std::uint32_t waves = (threads + face.wave_size - 1) / face.wave_size;
        s += std::format("    s{} = {}u | ((gindex / {}u) << 6);\n", next++, waves & 63, face.wave_size);
    }
    if (stage_ == 0) {
        const std::uint32_t tidig = bits(rsrc2, 12, 11);
        s += "    v0 = tid.x;\n";
        if (tidig >= 1 && p_.vgprs > 1) s += "    v1 = tid.y;\n";
        if (tidig >= 2 && p_.vgprs > 2) s += "    v2 = tid.z;\n";
    } else if (stage_ == 1) {
        s += "    v0 = vid;\n";
        if (p_.vgprs > 3) s += "    v3 = iid;\n";
    } else {
        // s[user] is the primitive mask (M0 for LDS interpolation): unused here.
        // VGPRs per SPI_PS_INPUT_ENA: barycentrics (interpolation reads the
        // input instead), position, face, ancillary, coverage, fixed-point position.
        static constexpr std::uint32_t kCounts[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
        std::uint32_t reg = 0;
        for (std::uint32_t bit = 0; bit < 16; ++bit) {
            if (!(graphics_->ps_input_ena >> bit & 1)) continue;
            std::string value;
            switch (bit) {
                case 8: value = "asuint(i.pos.x)"; break;
                case 9: value = "asuint(i.pos.y)"; break;
                case 10: value = "asuint(i.pos.z)"; break;
                case 11: value = "asuint(rcp(i.pos.w))"; break;
                case 12: value = "asuint(front ? 1.0f : -1.0f)"; break;
                case 14: value = "0xffffffffu"; break;
                case 15: value = "(uint(i.pos.x) & 0xffffu) | (uint(i.pos.y) << 16)"; break;
                default: break;
            }
            for (std::uint32_t k = 0; k < kCounts[bit]; ++k, ++reg)
                if (!value.empty() && reg < p_.vgprs) s += std::format("    v{} = {};\n", reg, value);
        }
    }
    s += std::format("    {{ uint4 b = WaveActiveBallot(true); exec_lo = b.x; exec_hi = {}; }}\n", wave64_ ? "b.y" : "0u");
    s += "    bool active = lane_bit(exec_lo, exec_hi, g_lane) != 0u;\n";
    s += "    uint jump = 0u;\n";
    s += text_;
    s += "}\n";
    if (vgpr_array_) {
        // Every named VGPR becomes an array element: v12 -> vr[12].
        std::string renamed;
        renamed.reserve(s.size() + s.size() / 8);
        for (std::size_t i = 0; i < s.size(); ++i) {
            const bool start = s[i] == 'v' && (i == 0 || !(std::isalnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '_'));
            std::size_t j = i + 1;
            while (start && j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
            const bool ends = j < s.size() ? !(std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_') : true;
            if (start && j > i + 1 && ends) {
                renamed += "vr[" + s.substr(i + 1, j - i - 1) + "]";
                i = j - 1;
            } else {
                renamed += s[i];
            }
        }
        s = std::move(renamed);
    }
    return true;
}

// The block-dispatch form: correct for any control flow, slow to compile.
void Emitter::dispatcher() {
    text_ = "    uint pc = 0u;\n    [loop] while (true) {\n        switch (pc) {\n";
    for (std::uint32_t b = 0; b < p_.blocks.size(); ++b) {
        const ir::Block& block = p_.blocks[b];
        text_ += std::format("        case {}u: {{\n", b);
        indent_ = 3;
        put_block(b);
        if (block.exit == ir::Exit::End) put(returned());
        else if (block.exit == ir::Exit::Branch) put(std::format("pc = ({}) ? {}u : {}u; break;", conditions_[b], block.succs[0], block.succs[1]));
        else put(std::format("pc = {}u; break;", block.succs[0]));
        text_ += "        }\n";
    }
    text_ += "        default: " + returned() + "\n        }\n    }\n";
}

// Structured control flow for a reducible graph (Ramsey, "Beyond Relooper",
// 2022): a node's code is followed by its exit; dominator-tree children that
// are merge points close nested blocks; loop headers open loops. HLSL has no
// labelled breaks, so a jump past the innermost construct sets `jump` and
// every construct it leaves checks it on the way out.
bool Emitter::structure() {
    const std::size_t n = p_.blocks.size();
    rpo_.assign(n, 0);
    {
        std::vector<std::uint32_t> order;
        std::vector<std::uint8_t> seen(n, 0);
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{0u, 0u}};
        seen[0] = 1;
        while (!stack.empty()) {
            auto& [b, next] = stack.back();
            if (next < p_.blocks[b].succs.size()) {
                const std::uint32_t s = p_.blocks[b].succs[next++];
                if (!seen[s]) seen[s] = 1, stack.push_back({s, 0});
                continue;
            }
            order.push_back(b);
            stack.pop_back();
        }
        std::reverse(order.begin(), order.end());
        for (std::uint32_t i = 0; i < order.size(); ++i) rpo_[order[i]] = i;
    }
    const auto dominates = [&](std::uint32_t a, std::uint32_t b) {
        for (;;) {
            if (a == b) return true;
            if (b == 0) return false;
            b = p_.blocks[b].idom;
        }
    };
    merge_.assign(n, 0);
    header_.assign(n, 0);
    children_.assign(n, {});
    for (std::uint32_t b = 0; b < n; ++b) {
        std::uint32_t forward = 0;
        for (std::uint32_t pred : p_.blocks[b].preds) {
            if (rpo_[pred] < rpo_[b]) ++forward;
            else if (!dominates(b, pred)) return false;  // irreducible
            else header_[b] = 1;
        }
        merge_[b] = forward >= 2;
        if (b != 0) children_[p_.blocks[b].idom].push_back(b);
    }
    text_.clear();
    indent_ = 1;
    frames_.clear();
    structure_too_deep_ = false;
    tree(0);
    return !structure_too_deep_;
}

void Emitter::tree(std::uint32_t x) {
    std::vector<std::uint32_t> merges;
    for (std::uint32_t c : children_[x])
        if (merge_[c]) merges.push_back(c);
    std::sort(merges.begin(), merges.end(), [&](std::uint32_t a, std::uint32_t b) { return rpo_[a] > rpo_[b]; });
    if (header_[x]) {
        put("[loop] while (true) {");
        frames_.push_back({Frame::Loop, x, ++frame_ids_});
        ++indent_;
        within(x, merges, 0);
        put("break;");
        --indent_;
        put("}");
        const Frame frame = frames_.back();
        frames_.pop_back();
        close(frame);
    } else {
        within(x, merges, 0);
    }
}

void Emitter::within(std::uint32_t x, const std::vector<std::uint32_t>& merges, std::size_t next) {
    // DXC's parser defaults to 256 levels. Leave room for expressions and
    // lowered instructions inside each block, and fall back to the dispatcher.
    if (indent_ >= 220) structure_too_deep_ = true;
    if (structure_too_deep_) return;
    if (next < merges.size()) {
        const std::uint32_t y = merges[next];
        put("do {");
        frames_.push_back({Frame::Block, y, ++frame_ids_});
        ++indent_;
        within(x, merges, next + 1);
        --indent_;
        put("} while (false);");
        const Frame frame = frames_.back();
        frames_.pop_back();
        close(frame);
        tree(y);
        return;
    }
    put_block(x);
    const ir::Block& block = p_.blocks[x];
    switch (block.exit) {
        case ir::Exit::End: put(returned()); break;
        case ir::Exit::Fall: case ir::Exit::Jump: branch(x, block.succs[0]); break;
        case ir::Exit::Branch:
            put(std::format("if ({}) {{", conditions_[x]));
            frames_.push_back({Frame::If, x, 0});
            ++indent_;
            branch(x, block.succs[0]);
            --indent_;
            put("} else {");
            ++indent_;
            branch(x, block.succs[1]);
            --indent_;
            put("}");
            frames_.pop_back();
            break;
    }
}

void Emitter::branch(std::uint32_t from, std::uint32_t to) {
    if (rpo_[to] <= rpo_[from]) return go(Frame::Loop, to);
    if (merge_[to]) return go(Frame::Block, to);
    tree(to);
}

void Emitter::go(Frame::Kind kind, std::uint32_t label) {
    std::size_t target = frames_.size();
    while (target-- > 0)
        if (frames_[target].kind == kind && frames_[target].label == label) break;
    std::size_t inner = frames_.size();
    while (inner-- > 0)
        if (frames_[inner].kind != Frame::If) break;
    if (inner == target) return put(kind == Frame::Loop ? "continue;" : "break;");
    for (std::size_t k = target + 1; k < frames_.size(); ++k)
        if (frames_[k].kind != Frame::If) frames_[k].crossed = true;
    put(std::format("jump = {}u; break;", frames_[target].id));
}

// After a construct a multi-level jump passed through: the next construct
// out takes the jump if it is the target, else the jump keeps going.
void Emitter::close(const Frame& frame) {
    if (!frame.crossed) return;
    std::size_t outer = frames_.size();
    while (outer-- > 0)
        if (frames_[outer].kind != Frame::If) break;
    const Frame& j = frames_[outer];
    put(std::format("if (jump != 0u) {{ if (jump == {}u) {{ jump = 0u; {} }} else break; }}", j.id, j.kind == Frame::Loop ? "continue;" : "break;"));
}

// Exports: POS0 and PARAMn from vertex shaders, MRT0-7 and MRTZ from pixel
// shaders. With COMPR two 16-bit values share a register (taken as fp16).
// A pixel lane inactive at the final (DONE) export is discarded.
bool Emitter::exports() {
    const Instruction& ins = *ins_;
    const std::uint32_t w0 = ins.words[0], w1 = ins.words[1];
    const std::uint32_t target = ins.opcode, enable = bits(w0, 3, 0);
    const bool compressed = bits(w0, 10, 10), done = bits(w0, 11, 11);
    const std::uint32_t sources[4] = {ins.src0, ins.src1, ins.src2, bits(w1, 31, 24)};
    const auto component = [&](int k) -> std::string {
        if (!(enable >> k & 1)) return k == 3 && target >= 12 && target <= 15 ? "1.0f" : "0.0f";
        if (compressed) return std::format("h2f(v{}{})", sources[k / 2], k % 2 ? " >> 16" : "");
        return std::format("asfloat(v{})", sources[k]);
    };
    const std::string value = std::format("float4({}, {}, {}, {})", component(0), component(1), component(2), component(3));
    if (stage_ == 1) {
        if (target == 12) line(std::format("if (active) o.pos = {};", value));
        else if (target >= 32 && target < 64) {
            params_.insert(target - 32);
            line(std::format("if (active) o.p{} = {};", target - 32, value));
        } else if (target < 12 || target > 15) {
            return fail(std::format("vertex export target {}", target));
        }
        return true;
    }
    if (target < 8) {
        targets_ |= 1u << target;
        line(std::format("if (active) o.t{} = {};", target, value));
    } else if (target == 8) {
        if (enable & 1) {
            depth_ = true;
            line(std::format("if (active) o.depth = asfloat(v{});", sources[0]));
        }
    } else if (target != 9) {
        return fail(std::format("pixel export target {}", target));
    }
    if (done) line("if (!active) discard;");
    return true;
}

// v_interp_p1/p2/mov: the input attribute's channel, already interpolated
// (p1 and p2 both leave the final value; mov is the flat P0 value).
bool Emitter::interpolate() {
    const Instruction& ins = *ins_;
    const std::uint32_t attr = bits(ins.words[0], 15, 10), chan = bits(ins.words[0], 9, 8);
    const bool flat = ins.opcode == 2;
    const auto [it, added] = attrs_.emplace(attr, flat);
    if (!flat) it->second = false;
    const auto& linked = graphics_->linked_params;
    if (std::find(linked.begin(), linked.end(), attr) == linked.end())
        line(std::format("if (active) v{} = 0u;  // attribute {} is not exported by the vertex shader", ins.dst, attr));
    else
        line(std::format("if (active) v{} = asuint(i.a{}.{});", ins.dst, attr, "xyzw"[chan]));
    return true;
}

bool Emitter::instruction() {
    switch (ins_->encoding) {
        case Encoding::Sop1: case Encoding::Sop2: case Encoding::Sopc: case Encoding::Sopk: case Encoding::Sopp:
            return scalar();
        case Encoding::Smem: return smem();
        case Encoding::Vop1: case Encoding::Vop2: case Encoding::Vopc: case Encoding::Vop3: case Encoding::Vop3p:
            return valu();
        case Encoding::Ds: return lds();
        case Encoding::Mubuf: case Encoding::Mtbuf: return buffer();
        case Encoding::Mimg: return image();
        case Encoding::Global: return global();
        case Encoding::Exp: return stage_ ? exports() : fail("export in a compute program");
        case Encoding::Vintrp: return stage_ == 2 ? interpolate() : fail("interpolation outside a pixel shader");
        default: return fail("encoding outside compute lowering");
    }
}

}  // namespace

bool lower_compute(const ir::Program& program, const Program& meta, Output& out) {
    out = Output{};
    Emitter emitter(program, meta, out);
    return emitter.run();
}

bool lower_graphics(const ir::Program& program, const Program& meta, const GraphicsInfo& info, Output& out) {
    out = Output{};
    Emitter emitter(program, meta, out, &info);
    return emitter.run();
}

}  // namespace xc::shader::hlsl
