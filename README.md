# Xbox Series compatibility layer

This independent Rust project targets Xbox Series X|S compatibility on Windows. It includes a read-only PE inspector, a Direct3D 12 host smoke test, and a native x64 guest smoke test.

```powershell
cargo run --locked -- inspect 'C:\path\to\game.exe' --symbols
cargo run --locked --release -- dx12-smoke
cargo run --locked --release -- guest-smoke
cargo test --locked
```

The inspector lists image sections, static imported libraries and, with `--symbols`, the named and ordinal imports. Delay-loaded and runtime imports are outside this report. The reader follows the [Microsoft PE specification](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format).

The smoke test submits offscreen 1080p clears using Microsoft's Rust bindings for Windows. It reports elapsed time from recording each clear through GPU completion, including the fence wait. This exercises device creation, command submission and synchronization. GTA VI gameplay performance requires its own measurement.

The performance target is 60 or more rendered frames per second without counting generated frames. At 60 FPS the frame budget is 16.67 ms. Once a game renders, record median and 95th-percentile frame time and over-budget frames for a fixed scene, resolution and preset. Include long runs to catch stalls that a short average can hide.

The guest smoke test loads the test DLL built from `fixtures/timing_guest.rs` with the Windows loader. The DLL uses a versioned function table to call the host's monotonic clock twice. The host checks the call count and guest status. Keep Cargo's build output in place when running this command, since it loads the DLL from that directory.

The next milestone is to bind named imports for a controlled PE fixture, then connect a graphics call from the guest to the Direct3D 12 host. Running GTA VI still requires Xbox executable startup, service implementations, and graphics and shader translation. Keep game assets outside the source folder. Record the origin and license of any code incorporated from other projects.
