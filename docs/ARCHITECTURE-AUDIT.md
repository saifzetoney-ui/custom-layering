# Architecture audit: spec vs. workspace vs. references

Date: 2026-11-30. Step 1 of the "next-generation architecture" spec: audit first, write code after.

## References

| repo | what it is | license | how it may be used |
|---|---|---|---|
| `saifzetoney-ui/cool_fox` (main) | VIctory fork: same `victory-*` crate layout, 238 `.rs` files, GTA VI residency/FPS-unlock/CBV tweaks | GPL-3.0 | reference only |
| `PastiiJay/klbf-lab` (v26.11.17, released 2026-11-29) | VIctory fork: `victory-*` crates, `VICTORY_*` switches alongside `KLBF_*` ones, launcher, benchmark | GPL-3.0 | reference only |
| `my-compatibility-layer/` (local) | VIctory itself | — | reference only |

Both references are VIctory derivatives. HANDOFF §1 requires this layer to stay independent of VIctory. GPL-3.0 also means copying code would make this project a derivative work. So:

- read them for **behavior and ABI evidence**: struct sizes, symbol names, what the title does at runtime
- re-derive every fact from GTA VI's own call sites before implementing it, and cite the site
- record a reference in a doc comment wherever it pointed us somewhere ("seen in klbf-lab `dxr.rs`, confirmed at 0x…")

Neither reference was cloned. Trees, release notes and the local VIctory checkout were inspected. The release zips (7.8 MB each) were not downloaded.

### What the shader lifter took from where

| piece | source | license | form |
|---|---|---|---|
| `native/src/shader/rdna2_opcodes.inc` (GFX10 opcode names) | Mesa `src/amd/compiler/aco_opcodes.py`, tag mesa-22.3.0, GFX10 column, as tabulated in VIctory's `gfx10/opcodes.rs` | MIT (Valve notice carried in the file) | data, regenerated into our own table format |
| FSSM record layout: root layout / used-resource entries, VS input table, `COMPUTE_PGM_RSRC2` at stage data +0x24 | format notes in VIctory `victory-shader/src/native.rs` | facts about the console format | re-implemented in `native/src/core/shader.cpp`, checked against all 3,744 dumped GTA VI parts |
| instruction encodings, operand rules, `opm`/`seg` bits | AMD "RDNA 2 Instruction Set Architecture" reference | public spec | `native/src/shader/rdna2.cpp`, `operands.cpp` |
| SSA construction | Cytron et al. (dominance frontiers) and Cooper/Harvey/Kennedy (dominators) | published algorithms | `native/src/shader/ir.cpp` |

No VIctory code was copied. Its IR design (one SSA instruction per machine instruction, implicit SCC/EXEC/M0 operands, exec-masked writes reading the old value) shaped ours, which is written independently in C++.

## Facts that change the spec

1. **There is no pre-baked BVH to decode.** The title links `XboxBvhBuilder.dll` and calls `BuildRaytracingAccelerationStructureBatched2X` with standard `D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC` / `D3D12_RAYTRACING_GEOMETRY_DESC` elements (sizes 48/56). This layer already binds 4 of its 7 exports (`src/d3d12x.rs:59`). VIctory's `dxr.rs` agrees. Native DXR therefore means **forwarding builder calls to `BuildRaytracingAccelerationStructure` on PC**, with geometry addresses translated and compacted-size postbuild queries answered. It does not mean parsing Xbox BVH blobs, which are device-specific anyway. `PREFER_FAST_TRACE` is a per-build flag we can set when forwarding.
2. **The title is already native x86-64.** LLVM has no "lifted CPU code" to optimize. It belongs only in shader codegen: DXIL *is* LLVM bitcode. VIctory's `victory-shader/emit/bitcode` writes DXIL bitcode directly, with no LLVM dependency.
3. **oneTBB can't parallelize the title's simulation.** The title owns its job system and threads. Only layer-owned work parallelizes: shader lifting, texture untiling, PSO compilation.
4. **`Evict`/`MakeResident` work on whole heaps or resources, not mips.** The "clamp Mip 0 → Mip 1" policy needs either tiled resources (`UpdateTileMappings`) or a smaller substitute texture with a re-pointed SRV `MostDetailedMip`.
5. **The 30 FPS cap is a call we already intercept.** Device slot 78 receives `(NULL, 33333 µs, period 3)` (`src/d3d12x.rs:714`). Uncapping is a policy at that slot plus present pacing. The present path already uses `FLIP_DISCARD` (`src/present.rs:87`). `ALLOW_TEARING` is not set yet.
6. **No title draw has rendered yet.** The latest run presents the 4K startup frame, then stops at command-list slot 48. Budgets, barrier batching, descriptor reuse and profiling all need a rendering frame to measure. Before that point they are blind optimizations.

## Language and toolchain

The spec says C++20 + CMake + Agility SDK + D3D12MA + oneTBB + LLVM. On this machine:

| need | status |
|---|---|
| CMake | present (`C:\Program Files\CMake`) |
| MSVC 14.44 + SDK 10.0.26100 | present |
| vcpkg / Agility SDK / D3D12MA / oneTBB / LLVM | **absent**, and builds are offline |
| Rust crates | offline cache only: `windows` 0.62.2, `rayon` 1.12 cached (not in `Cargo.lock`) |

A C++ rewrite would throw away every verified piece: loader, TLS slot-0 launcher, xmem placeholders, about 60 mapped COM slots, the shader front end, 39 tests. It would also block on dependencies that can't be fetched offline. **Recommendation: keep Rust.** Pull in C++ only where a library clearly wins and is available, for example D3D12MA through a small `extern "C"` shim built by `cc` once its sources are vendored. Each spec item maps onto Rust equivalents with no loss: rayon instead of oneTBB, `WaitOnAddress`/`SRWLOCK` through `windows`, an XXH3-class hash written in-tree or `std` hashing, and PIX markers through `PIXEvent` encoding or `ID3D12GraphicsCommandList::BeginEvent`.

## Subsystem decisions

| subsystem | current state | decision |
|---|---|---|
| PE loader, TLS, traps, crash, guard | verified | **keep** |
| xmem physical emulation | works; **leaks ~2.3 GiB commit per run past process exit** | **refactor**: find the leak first (blocks repeatable runs) |
| COM/D3D12 device + list translation | ~60 slots, now stops at list slot 48 | **keep**, continue slot by slot |
| CBV/SRV mapping | unaligned CBVs (16-byte Xbox offsets) now null | **refactor** with shader binding model (raw-buffer loads for unaligned CBs) |
| Shader translation | XDAT/FSSM parse, HLSL subset (v_mov/exp/endpgm/nop) | **replace** HLSL text lowering with a typed IR → DXIL path. AOT cache keyed by program hash, memory-mapped, written atomically |
| PSO cache | none | **new**, alongside the IR. Lock-free reads, append-only file |
| Present | FLIP_DISCARD, frame pacing from slot 78/79 | **refactor**: `ALLOW_TEARING` when supported, uncap policy at slot 78, render-scale target |
| Upscaling / FG | `amd_fidelityfx_loader_xbox.dll` imports trapped | **new**: map the title's FidelityFX calls to FSR on PC, then a common interface for DLSS/XeSS. Generated frames don't count toward the 60 |
| DXR | builder exports partly bound | **new**: forward batched builds per fact 1 |
| Memory residency | xmem sections, D3D12 placed buffers over them | **refactor** after rendering: CPU-only pages stay in sections, GPU-only resources move to DEFAULT heaps, budget poll with a configurable ceiling (85% default) |
| Copy/streaming | DirectStorage queue + zlib, unverified | **refactor**: dedicated COPY queue, persistent upload ring with fence retirement |
| Submission | waits for GPU on every submit (correctness baseline) | **refactor**: fence-based lifetime, then barrier coalescing and descriptor reuse, each measured |
| GFX10 untiling / BCPack | not started | **new**: CPU reference decoder with known-answer tests first, compute port second |
| Sync / core pinning | std `Mutex` | measure first. Adopt `SRWLOCK`/`WaitOnAddress`/affinity only where profiles show contention |
| Profiling | none | **new**: `XBOX_COMPAT_MARKERS` feature: PIX-compatible `BeginEvent`/`EndEvent` on lists/queues, ITT/NVTX behind the same macro if their headers get vendored |
| Config | env vars | **new**: `config.ini` next to the layer with the spec's keys. Env vars override it. First-launch preset from adapter VRAM and core count |

## Order of work

1. Commit leak (otherwise every run costs 2.3 GiB until reboot).
2. List slot 48 onward until a title draw is submitted.
3. Shader IR → DXIL + PSO cache. Nothing renders correctly without it.
4. Fence-based submission (removes the per-submit GPU wait), uncap at slot 78, `ALLOW_TEARING`.
5. First FPS measurement on a repeatable scene. Then budget/residency, copy queue, barrier/descriptor work, ordered by what PIX shows.
6. DXR forwarding, FSR mapping, then DLSS/XeSS behind the same interface.

The per-frame hot paths (`ExecuteCommandLists`, `Present`, `Draw*`, `Dispatch`, barrier flush) get a no-allocation rule from step 4 on. Recording state already uses reusable `Vec`s; the remaining per-submit allocations (`ListRecording::new` on reset, segment vectors) move to pooled storage.
