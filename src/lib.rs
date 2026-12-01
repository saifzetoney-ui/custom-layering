//! Xbox Series compatibility layer: PE loading, TLS, host imports and
//! the Direct3D 12 host. `src/main.rs` builds the command-line tools on it,
//! and the same code builds as `xbox_compat_layer.dll` for the game-run
//! launcher.

#[cfg(all(windows, target_arch = "x86_64"))]
mod com;
#[cfg(all(windows, target_arch = "x86_64"))]
mod crash;
#[cfg(all(windows, target_arch = "x86_64"))]
mod d3d12x;
#[cfg(all(windows, target_arch = "x86_64"))]
mod dstorage;
#[cfg(all(windows, target_arch = "x86_64"))]
mod graphics_abi;
#[cfg(all(windows, target_arch = "x86_64"))]
mod guard;
#[cfg(all(windows, target_arch = "x86_64"))]
pub mod guest;
#[cfg(all(windows, target_arch = "x86_64"))]
mod guest_abi;
#[cfg(all(windows, target_arch = "x86_64"))]
pub mod loader;
#[cfg(all(windows, target_arch = "x86_64"))]
mod paths;
pub mod pe;
#[cfg(all(windows, target_arch = "x86_64"))]
mod present;
#[cfg(all(windows, target_arch = "x86_64"))]
mod process;
#[cfg(windows)]
pub mod render;
#[cfg(all(windows, target_arch = "x86_64"))]
mod shader;
#[cfg(all(windows, target_arch = "x86_64"))]
mod tls;
#[cfg(all(windows, target_arch = "x86_64"))]
mod traps;
#[cfg(all(windows, target_arch = "x86_64"))]
mod xgameruntime;
#[cfg(all(windows, target_arch = "x86_64"))]
mod xmem;
pub mod xrefs;

/// Entry point the game-run launcher calls, passing its own index-0 TLS.
/// `game` and `run_dir` are NUL-terminated UTF-16 paths. Returns the game's
/// exit code, or 0xC0DE02xx if the layer could not start it.
///
/// # Safety
/// `slot_zero` must describe the launcher's TLS, and both paths must be
/// valid NUL-terminated strings.
#[cfg(all(windows, target_arch = "x86_64"))]
#[unsafe(no_mangle)]
pub unsafe extern "system" fn xbox_compat_launch(
    slot_zero: *const tls::SlotZero,
    game: *const u16,
    run_dir: *const u16,
) -> u32 {
    use std::{ffi::OsString, os::windows::ffi::OsStringExt, path::PathBuf};
    let path = |text: *const u16| {
        // SAFETY: The caller passes a NUL-terminated string.
        let len = (0..).take_while(|&i| unsafe { *text.add(i) } != 0).count();
        // SAFETY: `len` units precede the terminator.
        PathBuf::from(OsString::from_wide(unsafe {
            std::slice::from_raw_parts(text, len)
        }))
    };
    let (game, run_dir) = (path(game), path(run_dir));
    // SAFETY: The launcher passes a valid description of its TLS.
    tls::offer_slot_zero(unsafe { *slot_zero });
    match std::panic::catch_unwind(|| loader::run(&game, &run_dir)) {
        Ok(Ok(code)) => code,
        Ok(Err(err)) => {
            eprintln!("Game run failed: {err}");
            0xC0DE_0200
        }
        Err(_) => 0xC0DE_0201,
    }
}
