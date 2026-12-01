// Lowering of a lifted RDNA2 compute program to HLSL (Shader Model 6.6),
// compiled to DXIL by DXC.
//
// The lowering runs the console program as written, one HLSL thread per
// lane, with the console's wave size forced by [WaveSize]. All console
// control flow is wave-uniform (scalar branches on SCC, VCC and EXEC), so
// every lane walks the same block sequence; EXEC is an explicit lane mask
// that gates vector writes, memory accesses and cross-lane reads. Lane masks
// (VCC, EXEC, v_cmp results) come from WaveActiveBallot.
//
// Resources are bindless. The runtime contract, for the root signature the
// program carries:
//
//   root constants b0 space0, in dwords:
//     [0, user_sgprs)        the user data the console loads into SGPRs
//     user_sgprs + 0         heap index of a raw view of descriptor memory
//     user_sgprs + 1         the 32-bit address user data uses for byte 0 of descriptor memory
//     user_sgprs + 2         the 32-bit address user data uses for sampler heap index 0
//                            (16 bytes per sampler: index = (address - base) / 16)
//     user_sgprs + 3 + k     heap index of a raw view of root buffer k, whose
//                            address is user-data dword root_buffers[k]
//   static samplers s0.. space1: Interface::immediate_samplers, decoded into
//     the root signature string.
//
//   descriptor memory mirrors the console descriptor heaps, holding one
//   descriptor per console slot, written by the runtime:
//     resource (8 dwords): dword0 heap index of its view (buffers: a raw view,
//                          a typed view at index + 1), dword1 bits 29:16 the
//                          buffer stride, dword2 the buffer's size in bytes,
//                          dword3 the byte offset of the view's start inside
//                          its raw view (raw views start 16-byte aligned)
//   samplers are not in descriptor memory: a sampler table address gives the
//   sampler heap index directly.
//
// s_getpc_b64 gives the byte offset of the next instruction in the program
// (high dword 0), so pc-relative reads index the program's own words.
#pragma once

#include "core/shader.h"
#include "shader/ir.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace xc::shader::hlsl {

struct Interface {
    std::uint32_t wave_size = 64;
    std::uint32_t threads[3] = {1, 1, 1};
    std::uint32_t lds_bytes = 0;
    std::uint32_t user_sgprs = 0;
    std::uint32_t root_constants = 0;
    std::vector<std::uint8_t> root_buffers;  // user-data dword of each root buffer's address
    std::vector<std::array<std::uint32_t, 4>> immediate_samplers;
    std::vector<std::uint8_t> immediate_compare;  // per immediate sampler: a comparison sampler
    // Graphics stages.
    std::vector<std::uint32_t> params;  // vertex: exported parameters (ATTRn), in order
    // Graphics: user-data dwords holding runtime tables (32-bit descriptor
    // memory addresses): the vertex-buffer descriptors, the root view array.
    std::vector<std::uint32_t> runtime_tables;
    std::uint32_t targets = 0;          // pixel: render targets written (bit per MRT)
    bool writes_depth = false;          // pixel: exports depth
};

struct Output {
    std::string source;
    Interface contract;
    std::string error;  // why the program cannot be lowered
    std::uint32_t error_offset = 0;
};

bool lower_compute(const ir::Program& program, const Program& meta, Output& out);

// Vertex and pixel shaders of console graphics pipelines (DeserializeGraphics-
// PipelineStateX). Same contract as compute, per stage, without the root
// signature attribute: the layer builds one root signature for the pipeline,
// with each stage's root constants at b0 visible to that stage only.
//   vertex: SV_VertexID in v0, SV_InstanceID in v3; exports POS0 as
//           SV_Position and PARAMn as ATTRn (float4 bits)
//   pixel:  VGPRs laid out by SPI_PS_INPUT_ENA; v_interp reads ATTRn of the
//           input; inputs are the linked vertex shader's exports
struct GraphicsInfo {
    std::uint32_t ps_input_ena = 0;
    std::vector<std::uint32_t> linked_params;  // pixel: the vertex shader's exports
};
bool lower_graphics(const ir::Program& program, const Program& meta, const GraphicsInfo& info, Output& out);

}  // namespace xc::shader::hlsl
