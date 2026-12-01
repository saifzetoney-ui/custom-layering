# Optimization roadmap (C++ layer, `native/`)

Status of the 25 requested optimizations, 2026-11-30. "Gated" means the
item needs gameplay frames to build or measure, and gameplay is blocked on
shader translation (item 1). Toggles live in `native/xbox_compat.ini`.

| # | Item | Status |
|---|---|---|
| 1 | AOT RDNA2→DXIL lifter | **In progress: front half done.** Measured on all 3,744 programs the title creates (`xbox-compat shader-stats`). (1) The RDNA2 decoder walks 100% of them, 10.4M instructions, 463 distinct opcodes. (2) Register operands are described for every opcode used. (3) The SSA lift (pruned, verified) covers 100%, including long jumps and the VS fetch-shader call. (4) Binding resolution maps 98.8% of 1.0M descriptor/address operands to root slots, table registers, heaps, immediate samplers or code data. Next: control-flow structuring, then DXIL emission, compute first. |
| 2 | Memory-mapped PSO cache with versioning | Builds on 1 (cache key = Xbox program hash + driver/adapter version). |
| 3 | Wave32/Wave64 adaptation | Part of 1. Programs already carry their wave size (FSSM flag 32). |
| 4 | Async PSO prewarming | Builds on 1–2. |
| 5 | D3D12MA | Not on this machine; vendoring it needs the owner's OK to download. The host-owned heaps that would use it come after gameplay. |
| 6 | VRAM budget (85%) | Gated. Needs real streaming load to tune. |
| 7 | LRU residency + mip-0 clamp | Gated. Note: Evict/MakeResident work on whole resources/heaps, so a mip clamp means a smaller substitute texture or tiled residency. |
| 8 | Persistent upload rings | Gated (the upload paths come with texture streaming). |
| 9 | Async copy queue | Gated. The title already creates copy-capable queues; the layer forwards them. |
| 10 | ReBAR / GPU_UPLOAD heaps | Gated; candidate replacement for the xmem-section imports (see the leak note below). |
| 11 | Dirty-page uploads, readback removal | Gated. |
| 12 | Enhanced barriers | **Partly done**: list slot 146 forwards the title's own enhanced barrier groups natively. |
| 13 | Barrier coalescing | **Partly done**: slot 26 collapses duplicate transitions from slices of one parent. Full batching to the next draw comes once gameplay shows the hot paths. |
| 14 | Descriptor table hashing | Gated. |
| 15 | GPU de-swizzle / BCPack | After 1 (needs compute shaders through the same pipeline path). |
| 16 | Async compute overlap | The title creates its compute queues (slot 48 device / Xbox flag 0x2) and they're forwarded; overlap tuning is gated. |
| 17 | WaitOnAddress / SRWLOCK | Gated on profiling. The layer's waits are already user-mode polling or fences. |
| 18 | Physical-core pinning | Gated on profiling. |
| 19 | Lock-free recording, no hot-path allocations | Gated. Recording is per-list mutex today; per-submit allocations listed in the audit. |
| 20 | PGO + LTO, oneTBB | LTO is a CMake switch away and is safe to enable now. PGO needs a gameplay training run. oneTBB isn't on this machine. |
| 21 | RT→DXR | The title builds acceleration structures at runtime through XboxBvhBuilder, so there's no pre-baked BVH to decode. Its builder imports are ported; batched-build forwarding comes with gameplay. |
| 22 | 30 FPS cap removal | **Toggle done**: `[Present] FrameRateLimit` overrides slot 78's interval. Default off until delta-time behaviour can be verified in gameplay. |
| 23 | FLIP_DISCARD + waitable + tearing | **Done**: `AllowTearing`, `WaitableSwapChain` (latency 1). |
| 24 | DirectSR / FSR / DLSS / XeSS | After gameplay. The title's FidelityFX loader imports are the hook point. |
| 25 | Profiling + toggles | **Toggles done** (`xbox_compat.ini` + `XBOX_COMPAT_<KEY>` overrides, logged at start). PIX/DRED markers come with the first measurable frame. |

## Commit leak (found while doing this)

Importing CPU memory as a D3D12 heap leaves the imported size committed
after the process exits on the owner's machine (RX 9070 XT, Windows 11
26300), whatever the import API or cleanup. The layer now imports only each
buffer's own bytes through a private view of the section
(`[Memory] ImportWholeSection=0`), instead of the whole 2.2 GiB pool. That
should cut the per-run loss from ~2.3 GiB to about the buffers' size (~0.2 GiB
at startup). Not measured in a game run yet.
