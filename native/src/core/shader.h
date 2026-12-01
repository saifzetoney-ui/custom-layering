// Read-only inspection of shader containers before PC pipeline creation.
// Port of src/shader.rs. PC container layout:
// https://llvm.org/docs/DirectX/DXContainer.html
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace xc::shader {

struct Pc {};
// An Xbox DXIL part: XDAT-indexed native code (or NOBC bitcode).
struct Xbox {
    std::span<const std::uint8_t> dxil;
};
struct Invalid {
    const char* reason;
};
using Classified = std::variant<Pc, Xbox, Invalid>;

Classified classify(std::span<const std::uint8_t> bytes);

// Where a root parameter (or one range of a table) arrives: FSSM root layout
// table entry, 20 bytes.
struct RootParam {
    std::uint32_t type;           // 0 constants, 1 descriptor (64-bit address), 3 table (32-bit address),
                                  // 4 immediate sampler, 5 resource heap, 6 sampler heap,
                                  // 7 root view by index (loose metadata: an index into a runtime table)
    std::uint32_t table_offset;   // of the range within its table, in dwords
    std::uint32_t sgprs;          // user SGPRs from user_data on
    std::uint32_t base_register;  // b/t/u/s number of the first descriptor
    std::uint8_t user_data;       // first user-data dword (the SGPR, for VS/PS/CS)
    std::uint8_t slot;            // root parameter index
    bool operator==(const RootParam&) const = default;
};
// A descriptor range the program reads: FSSM used-resource table entry, 20 bytes.
struct UsedResource {
    std::uint8_t kind;            // 0 SRV, 1 sampler, 2 CBV, 3 UAV
    std::uint8_t root;            // RootParam::type of its parameter
    std::uint32_t table_offset;   // in dwords
    std::uint32_t lower_bound;    // shader register of the first descriptor read
    std::uint32_t stride;         // dwords between descriptors
    std::uint8_t dwords;          // descriptor size (4 or 8)
    std::uint8_t user_data;
    std::uint8_t slot;
    bool operator==(const UsedResource&) const = default;
};

struct Program {
    const char* stage;
    std::uint32_t wave_size;
    std::vector<std::uint8_t> code;
    std::uint16_t vgprs = 256;  // VGPRs allocated (record +0x50 bits 0-9)
    // Stage data after the 0x54-byte FSSM record (inputs, outputs, registers).
    std::vector<std::uint8_t> stage_data;
    std::vector<RootParam> layout;
    std::vector<UsedResource> used;
    std::uint32_t lds_bytes = 0;  // record +0x4c
    // Graphics stages from pipeline descriptions: the user SGPR count
    // (SPI_SHADER_PGM_RSRC2.USER_SGPR), which the root layout alone does not give.
    std::uint32_t user_sgprs_hint = 0;
    bool operator==(const Program&) const = default;

    // Lowers a straight-line, constant-colour RDNA2 pixel program to HLSL.
    // Other programs are refused before any HLSL is generated: returns false
    // with the reason in `out`.
    bool constant_pixel_hlsl(std::string& out) const;
};

// Root layout and used resources from loose stage metadata (the parts of
// DeserializeGraphicsPipelineStateX descriptions): version 2 (0xc-byte head,
// records from 0x10) or 3 (0x14, records from 0x38), 32-byte records: 0x41 a
// used resource, 0x42 skipped, 0x43 the end. Returns null or the reason.
const char* loose_metadata(std::span<const std::uint8_t> meta, Program& program);

// The parts of a DeserializeGraphicsPipelineStateX description
// (docs/GRAPHICS-PIPELINES.md): the driver's register packet, the pipeline
// metadata (input layout), and per stage (PS VS GS ES HS LS FS) code and metadata.
struct GraphicsParts {
    std::span<const std::uint8_t> packet, metadata;
    std::span<const std::uint8_t> code[7], meta[7];
};
inline constexpr int kStagePs = 0, kStageVs = 1;

// A vertex (kStageVs) or pixel (kStagePs) stage as a Program: code up to its
// metadata's dword count, wave size from the code, root layout and used
// resources from the loose metadata, user SGPRs and VGPRs from the packet's
// SPI_SHADER_PGM_RSRC1/2 (PS at 0x038/0x03c, VS at 0x04c/0x050). Null or the reason.
const char* description_stage(const GraphicsParts& parts, int stage, Program& out);
// SPI_PS_INPUT_ENA from the packet (0x058).
std::uint32_t description_ps_input_ena(const GraphicsParts& parts);

// A vertex shader input the fetch shader loads: channel k of the attribute
// at signature row `row` lands in VGPR `vgpr` + k, for the channels in `mask`.
struct VsInput {
    std::uint8_t usage, row, mask, vgpr;
};
// The VS input table (stage data +0x24, 5-byte entries, count at +0xc4), or
// nullopt when the stage data is short or the count implausible.
std::optional<std::vector<VsInput>> vs_inputs(const Program& program);

// Native code spans in the XDAT/XBCH/FSSM version seen in the first vertex
// and pixel PSOs. Compressed chunks are inflated. Returns null on success.
const char* native_programs(std::span<const std::uint8_t> dxil, std::vector<Program>& out);

// RDNA2 decode of a constant MRT0 export: returns null and the four colour
// words, or the reason.
std::string constant_pixel_export(std::span<const std::uint8_t> code, std::uint32_t (&color)[4]);

std::uint32_t adler32(std::span<const std::uint8_t> data);

}  // namespace xc::shader
