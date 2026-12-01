# Console graphics pipelines (device slot 57)

Current native checkpoint (2026-12-01). The translated draw path records
title draws. Sampled present pixels are still black. `HANDOFF.txt` section 0
tracks the remaining image-descriptor work. The pipeline format notes below
describe the evidence from the original capture.

GTA VI builds almost all graphics pipelines through device slot 57,
`DeserializeGraphicsPipelineStateX(desc, iid, out)` (call site 0x142477578):
it loads pipelines the console driver serialized into the title's cache. A
failed call leaves `out` null and the title silently goes without that
pipeline, which is why nothing draws yet. Slot 86 (`CreatePipelineState`
streams) is used for only a handful of pipelines.

Dump: `[Debug] DumpPipelines=1` writes the first 256 descriptions to
`game-run\pipelines\<n>.bin` (33 description words, then each part as a u64
size and its bytes). `xbox-compat pipeline-dump <file>` disassembles the stages.

Reference: the VIctory family names the slot and the description's shape
(`victory-gpu/src/device.rs`, GPL-3.0, read only); it never builds these
pipelines ("the register block and input layout are not decoded"). Everything
below was checked against the dumps.

## Description (33 u64 words)

| word | content |
|---|---|
| 0 | root signature (`ID3D12RootSignature*`) |
| 1, 2 | register packet pointer, size (380, 388 or 396 bytes) |
| 3, 4 | pipeline metadata pointer, size |
| 5 + 4s .. 8 + 4s | stage s: code pointer, code size, metadata pointer, metadata size |

Stages in order PS, VS, GS, ES, HS, LS, FS. In the first 256 records: PS+VS 252,
VS only 4. No fetch shader stage: vertex shaders fetch their own vertices.

## Stage code and metadata

Code is raw RDNA2 (padded with `s_code_end`; header words are `v_nop`s with
literals, a hash). Metadata is the loose format (version 2: 0xc-byte head,
records from 0x10; version 3: 0x14 head, records from 0x38): u32 version, u32
size - head, u32 code dwords, then 32-byte records: 0x41 a used resource
(byte 4 kind, byte 5 root type, u32 8 table offset, u32 12 lower bound, byte
20 dwords, byte 21 user data, byte 22 slot), 0x42 not decoded, 0x43 end + hash.

## Pipeline metadata: the input layout

u32 0x38 is the byte size of the layout blob at 0x4c; 0x4c holds the element
count, then elements back to back, unaligned:

    u32 name length (with NUL), name bytes,
    u32 semantic index, u32 DXGI format, u32 input slot, u32 aligned byte offset,
    u32 input slot class, u32 instance step rate

e.g. POSITION R32G32B32_FLOAT @0, COLOR R8G8B8A8_UNORM @12, TEXCOORD ...

## Vertex fetch

The VS reads a vertex-buffer descriptor table through a 64-bit pointer in
user SGPRs 0-1 (`s_mov_b64 s[10:11], s[0:1]; s_bfe_u32 s11, s11, 8 bits;
s_load_dwordx4 s[8:11], s[10:11]`), adds s2 (base vertex) to v0, and loads
attributes with `buffer_load_dword*` / `tbuffer_load_format_*` idxen. Root
tables follow at user data 8.

## Register packet (388 bytes) — fields identified so far

| offset | register | evidence |
|---|---|---|
| 0x038 / 0x04c | SPI_SHADER_PGM_RSRC1 (two stages) | VGPR/SGPR granules, FLOAT_MODE 0xc0, DX10_CLAMP |
| 0x03c / 0x050 | SPI_SHADER_PGM_RSRC2 | USER_SGPR (bits 5:1) matches the PS prim-mask SGPR copied to M0 |
| 0x058 | SPI_PS_INPUT_ENA (likely) | 0x2 PERSP_CENTER, 0x8002 + POS_FIXED_PT |
| 0x07c | CB_COLOR_CONTROL | 0x00cc0010: normal mode, ROP copy |
| 0x0b8 | DB_DEPTH_CONTROL (likely) | ZFUNC/stencil func fields |
| 0x0bc | DB_STENCIL_CONTROL (likely) | |
| 0x0c0 / 0x0c4 | DB_STENCILREFMASK / _BF | 0x0100ff00: mask ff, opval 1 |
| 0x0d0-0x0ec | CB_BLEND0..7_CONTROL | 0xe5040504 = SRC_ALPHA / INV_SRC_ALPHA, enabled; 0x80000000 disabled |
| 0x100-0x11c | SX_MRT0..7_BLEND_OPT | 0x06000600 for disabled blending |

Not yet placed: rasterizer (cull, fill, depth bias), CB target mask, export
formats (SPI_SHADER_COL_FORMAT / Z_FORMAT), PS input mapping (SPI_PS_INPUT_CNTL),
VS output config, primitive topology.
