# Xbox Series compatibility layer

The active implementation is the C++20 layer in `native/`. See
[`HANDOFF.txt`](HANDOFF.txt)
for the build and current GTA VI checkpoint. The Rust commands below apply
to the earlier reference implementation.

This independent Rust project targets Xbox Series X|S compatibility on Windows. It includes a read-only PE inspector, a Direct3D 12 host smoke test, and native x64 guest tests for timing and graphics.

```powershell
cargo run --locked -- inspect 'C:\path\to\game.exe' --symbols
cargo run --locked --release -- dx12-smoke
cargo run --locked --release -- guest-smoke
cargo run --locked --release -- guest-graphics-smoke
cargo run --locked --release -- loader-smoke
cargo run --locked --release -- game-dry-run 'C:\path\to\game.exe'
cargo run --locked --release -- import-xrefs 'C:\path\to\game.exe' xmem.dll
cargo test --locked
```

The inspector lists image sections, static imported libraries and, with `--symbols`, the named and ordinal imports. Delay-loaded and runtime imports are outside this report. The reader follows the [Microsoft PE specification](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format).

The smoke test submits offscreen 1080p clears using Microsoft's Rust bindings for Windows. It reports elapsed time from recording each clear through GPU completion, including the fence wait. This exercises device creation, command submission and synchronization. GTA VI gameplay performance requires its own measurement.

The performance target is 60 or more rendered frames per second without counting generated frames. At 60 FPS the frame budget is 16.67 ms. Once a game renders, record median and 95th-percentile frame time and over-budget frames for a fixed scene, resolution and preset. Include long runs to catch stalls that a short average can hide.

The guest smoke test loads the test DLL built from `fixtures/timing_guest.rs` with the Windows loader. The DLL uses a versioned function table to call the host's monotonic clock twice. The host checks the call count and guest status. Keep Cargo's build output in place when running this command, since it loads the DLL from that directory.

The graphics guest imports `xbox_compat_clear_rgba` from the companion fixture DLL. The host verifies the named import in the PE metadata, Windows binds it, and the companion DLL forwards the call to the same offscreen renderer used by `dx12-smoke`. Success means the GPU fence confirmed the clear completed.

The loader smoke test copies the headers and sections of a project-built x64 executable into freshly committed read-write pages, zero-fills the remaining image, then applies PE32+ DIR64 relocations for the mapped address. It verifies that a relocated pointer still reaches the expected marker. It also finds the address table slot for the probe's graphics import, checks the original named import, and writes and verifies the address of a project-owned host function. That executable is never entered.

The smoke test then runs `fixtures/entry_probe.rs`, a `no_std` x64 executable with no runtime library, one DIR64 relocation and one named import, `xbox_compat_probe_host.dll!xbox_compat_probe_mix`. The loader maps and relocates it, binds every import to host functions (any unresolved import is an error), then seals the pages: headers and read-only data become read-only, code becomes execute-read, and writable executable sections are rejected. It calls the entry point as `extern "system" fn(u32) -> u32` on the current thread. The probe calls the host twice with its relocated marker pointer. The host checks the call count, that the pointer equals the mapped marker address, and the returned value. Sealing registers the image's exception directory with `RtlAddFunctionTable`, so the Windows unwinder can walk mapped frames, and removes it when the image is dropped.

### Static TLS

Compiled x64 code finds its thread-local data at `gs:[0x58][_tls_index]`. Only the Windows loader can add a slot to that per-thread vector and keep it filled on every thread, so the host borrows one. `fixtures/tls_carrier.rs` is a small DLL with a 64 KiB TLS template. For each mapped image with a TLS directory, the host writes a copy of the carrier to `%TEMP%\xbox-compat-tls` with the image's relocated template in place of its own, loads it, and stores the carrier's index in the image's `_tls_index`. Windows then gives every existing and future thread a block initialized from that template and frees it at thread exit. The copy is unloaded and deleted when the image is dropped, and copies left by crashed runs are removed on the next run.

The carrier keeps one kernel32 import on purpose. The Windows loader only sets up TLS for a DLL on its import-snapping path, so a DLL with no imports gets no TLS index and `_tls_index` stays 0. That aliases the host executable's own TLS block.

Once enabled, the carrier's `DllMain` forwards thread attach and detach, and process detach at unload, to the image's TLS callbacks. Process attach is run by the host on the current thread before entry. `fixtures/tls_probe.rs` reaches its TLS the way MSVC code does and checks per-thread values on an existing thread and a new one, plus each callback reason. The smoke test and unit tests run it.

### Host imports and `xmem.dll`

`game-dry-run` binds imports in this order: host implementations, then Windows System32 exports, then a trap that aborts. `src/xmem.rs` implements all 12 `xmem.dll` imports GTA VI uses. The GDK xmem reference is behind the Xbox developer NDA and no GDK is installed, so each signature comes from GTA VI's own call sites. `import-xrefs` finds the code that reaches an import (through its address-table slot or a `jmp` thunk), and `dumpbin /disasm /range` shows the argument setup. The evidence is cited at each function. Two attribute fields are inferred from the values GTA VI passes and are marked `FILL`.

- `XMemAlloc` and `XMemFree`, plus the `Default` variants, use the host heap, or aligned virtual memory when the attributes ask for 64 KiB pages or alignment above 4 KiB. Blocks are zeroed.
- `XMemVirtualAlloc` passes plain reservations and commits to `VirtualAlloc`. It drops `MEM_LARGE_PAGES` and the GPU protection bits above the low byte. `MEM_RESERVE | MEM_PHYSICAL` reserves one placeholder for the whole range. A 64 KiB slot is split off when a page is mapped into it and merged back when it is unmapped, so GTA VI's 24 GiB reservation costs one Windows region until it is used.
- Physical pages are 64 KiB slices of pagefile-backed sections. Page numbers are multiples of 16 below 2^25, matching how GTA VI packs them. `XMemMapPhysicalPages` and `XMemMapPhysicalPagesScatter` map pages into placeholders with `MapViewOfFile3`. A page can be mapped at more than one address, and a zero entry or null array unmaps. The game's `VirtualFree` import goes to the host first, so it can release a physical reservation in one call.
- `XMemGetWorkingSetStatistics` reports the Series X title memory limit and bytes allocated through xmem. `XMemIsToolsMemAvailable` and `XMemTransferMemory` report no tools memory, as on a retail console.

### Game dry run

`game-dry-run <executable>` runs the pipeline on a game executable without calling any of its code. It maps and relocates the file, carries its TLS template in a carrier, binds imports as above, seals the pages and registers the unwind table. Neither the TLS callbacks nor the entry point run. Only System32 and API-set names are searched, so DLLs shipped beside the game are never loaded. A resolved import only means Windows exports a function with that name. Its behavior can still differ from the Xbox version.

For GTA VI the dry run reports 13 host imports, 477 from System32 and 97 still unresolved across 10 libraries. `d3d12_xs.dll` and the media, audio and networking libraries remain.

### Game run

`game-run <executable>` starts `fixtures/launcher.rs` in a new process and waits for it. MSVC compiles EXE code to read its TLS through slot 0 of the thread's TLS vector without loading `_tls_index`; GTA VI has about 8,700 such reads. Windows gives index 0 to the executable's own TLS, or to `KERNELBASE.dll` when the executable has none. So the launcher has a TLS directory with a 64 KiB template and nothing else. It loads `xbox_compat_layer.dll`, the Rust layer built as a DLL, whose own TLS gets a later index. The layer maps the game, writes the game's template over the launcher's reserve in memory and sets the game's `_tls_index` to 0. The launcher's TLS callback forwards thread attach and detach to the game's callbacks. The main game thread is sized from the PE header's stack reserve. The working directory is `game-run` beside the host executable.

Diagnostics for a run:

- Each unresolved import, and each COM method slot the host has not mapped, is a named trap. When called it prints `library!name` or `Interface::slot N` and the caller, as an image RVA and a preferred-base address for `dumpbin /disasm /range`, then ends the process.
- A vectored exception handler prints faults with registers and a stack walk. A one-byte `int 3` in the image is how the game's asserts break into a debugger, so it is logged once per address and stepped over. Set `XBOX_COMPAT_STOP_ON_ASSERT` to stop on asserts instead.
- `XBOX_COMPAT_TRACE_FILES` prints every path the game opens, queries or searches. `XBOX_COMPAT_TRACE_XMEM` prints reservations, physical allocations and mappings.
- Refused `QueryInterface` calls and unimplemented runtime APIs are logged once with their GUID and caller.

What the host provides beyond `xmem.dll`:

- **Process identity** (`src/process.rs`): `GetModuleHandle(NULL)` returns the game image, and `GetModuleFileName(NULL)` returns its real path.
- **Package drive** (`src/paths.rs`): `G:\`, the console's package mount, maps to the install folder for every file hook and for DirectStorage. GTA VI mounts its 13 `.rpf` archives from there.
- **Read-only install folder** (`src/guard.rs`): every write, create, delete, rename or attribute change inside the install folder fails with access denied, through both the Win32 and CRT entry points the game imports.
- **Gaming Runtime** (`src/xgameruntime.rs`): the game loads `xgameruntime.dll` from System32. The layer DLL answers that load and exports the runtime's entry points (`QueryApiImpl`, `InitializeApiImplEx2`, …). One API is implemented so far: the persistent local storage path (`game-run\PersistentLocalStorage\`), from which the game reads its settings. Others are refused, and the game tolerates that so far.
- **DirectStorage** (`src/dstorage.rs`): `DStorageGetFactory` with the factory slots seen so far (OpenFile, CreateStatusArray, staging size, CreateQueue). Requests are not mapped yet.
- **Direct3D 12** (`src/d3d12x.rs`): `D3D12XboxCreateDevice` creates a PC Direct3D 12 device under an Xbox-shaped object. Mapped so far are device slots 7–37, which match PC numbering, and Xbox slots 48 (queues), 73 (command lists) and 78/79 (frame interval and frame events). There are also fences, allocators, list Close/Reset, and a DXGI bridge to the real adapter and display modes. Xbox-only queue flags and GPU register writes are dropped and logged.

The latest GTA VI run gets through device and queue creation, display enumeration and frame pacing setup. It then sets up its descriptor memory: it reserves a placeholder, splits it with `VirtualFree`, replaces the pieces with physical reservations, maps pages and calls device slot 133 (`+0x428`). Slot 133 takes a GPU virtual address (the mapped pages), a `D3D12_RESOURCE_DESC` for a buffer, a state, a clear value, an IID and an out pointer, the shape of a placed-resource call at a raw address. Xbox titles write raw GPU descriptors into such memory, which PC Direct3D 12 cannot read directly. Bridging that, and shader translation, are the next graphics steps.

The game reads its device type from `HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM\ConsoleMode` (0x60 Series S, 0x64 Series X, 0x68 devkit). The value is missing on a PC, so it currently reports itself as device type 1, PC. Keep game assets outside the source folder. Record the origin and license of any code incorporated from other projects.
