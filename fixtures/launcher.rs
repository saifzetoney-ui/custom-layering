//! Game-run launcher: the host executable whose TLS slot the game takes.
//!
//! MSVC compiles EXE code to read its TLS through slot 0 of the thread's TLS
//! vector without loading `_tls_index`, so a game image only works if it
//! owns index 0. Windows gives index 0 to the executable's own TLS (and,
//! when the executable has none, to KERNELBASE.dll on current builds), so
//! this launcher carries the game's TLS itself. It has a TLS directory with
//! a 64 KiB template and no other TLS. The Rust layer, loaded afterwards,
//! writes the game's template over that reserve before any game thread
//! starts, and points the game's `_tls_index` at 0. The launcher's TLS
//! callback forwards thread attach and detach to the layer, which runs the
//! game's TLS callbacks.
//!
//! Paths come from environment variables set by `xbox-compat game-run`:
//! XBOX_COMPAT_LAYER, XBOX_COMPAT_GAME and XBOX_COMPAT_RUN_DIR.

#![no_std]
#![no_main]

use core::{
    ffi::c_void,
    panic::PanicInfo,
    ptr,
    sync::atomic::{AtomicPtr, AtomicU32, Ordering},
};

type Handle = *mut c_void;
type TlsCallback = unsafe extern "system" fn(*mut c_void, u32, *mut c_void);
type Notify = unsafe extern "system" fn(*mut c_void, u32);
type SetNotify = unsafe extern "system" fn(*mut c_void, *mut c_void);
type Launch = unsafe extern "system" fn(*const SlotZero, *const u16, *const u16) -> u32;

/// What the layer needs to put the game's TLS in slot 0. The layout is
/// shared with `SlotZero` in `src/tls.rs`.
#[repr(C)]
pub struct SlotZero {
    index: u32,
    reserve: usize,
    template: *mut u8,
    set_notify: SetNotify,
}

#[link(name = "kernel32", kind = "raw-dylib")]
unsafe extern "system" {
    fn GetEnvironmentVariableW(name: *const u16, buffer: *mut u16, size: u32) -> u32;
    fn LoadLibraryW(path: *const u16) -> Handle;
    fn GetProcAddress(module: Handle, name: *const u8) -> *const c_void;
    fn GetStdHandle(which: u32) -> Handle;
    fn WriteFile(file: Handle, data: *const u8, len: u32, written: *mut u32, overlapped: *mut c_void) -> i32;
    fn ExitProcess(code: u32) -> !;
}

const STD_ERROR_HANDLE: u32 = -12i32 as u32;
const PATH: usize = 1024;
/// Exit codes for launcher failures, distinct from game and trap codes.
const FAILED: u32 = 0xC0DE_0100;

// ---- TLS: the slot the game takes ---------------------------------------

/// Bytes reserved for the game's template plus zero fill.
const RESERVE: usize = 64 * 1024;

#[repr(C)]
struct TlsDirectory {
    start: *const u8,
    end: *const u8,
    index: *mut u32,
    callbacks: *const Option<TlsCallback>,
    zero_fill: u32,
    characteristics: u32,
}

// SAFETY: The directory is read-only data the loader reads.
unsafe impl Sync for TlsDirectory {}

#[unsafe(link_section = ".tls$B")]
static mut TEMPLATE: [u8; RESERVE] = [0; RESERVE];

#[unsafe(no_mangle)]
static _tls_index: AtomicU32 = AtomicU32::new(0);

static CALLBACKS: [Option<TlsCallback>; 2] = [Some(on_tls), None];

// The linker points the PE TLS directory at this symbol.
#[unsafe(no_mangle)]
#[unsafe(link_section = ".rdata$T")]
static _tls_used: TlsDirectory = TlsDirectory {
    start: &raw const TEMPLATE as *const u8,
    end: (&raw const TEMPLATE as *const u8).wrapping_add(RESERVE),
    index: _tls_index.as_ptr(),
    callbacks: CALLBACKS.as_ptr(),
    zero_fill: 0,
    characteristics: 0,
};

static NOTIFY: AtomicPtr<c_void> = AtomicPtr::new(ptr::null_mut());
static CONTEXT: AtomicPtr<c_void> = AtomicPtr::new(ptr::null_mut());

/// Installs or clears (null `notify`) the layer's thread callback.
unsafe extern "system" fn set_notify(notify: *mut c_void, context: *mut c_void) {
    NOTIFY.store(ptr::null_mut(), Ordering::SeqCst);
    CONTEXT.store(context, Ordering::SeqCst);
    NOTIFY.store(notify, Ordering::SeqCst);
}

unsafe extern "system" fn on_tls(_module: *mut c_void, reason: u32, _reserved: *mut c_void) {
    let notify = NOTIFY.load(Ordering::SeqCst);
    if !notify.is_null() {
        // SAFETY: The layer installed a function with the Notify ABI and
        // keeps its context alive for the life of the process.
        unsafe {
            let notify: Notify = core::mem::transmute(notify);
            notify(CONTEXT.load(Ordering::SeqCst), reason);
        }
    }
}

// ---- Startup ---------------------------------------------------------------

macro_rules! wide {
    ($s:literal) => {{
        const S: &str = $s;
        const N: usize = S.len() + 1;
        const W: [u16; N] = {
            let bytes = S.as_bytes();
            let mut out = [0u16; N];
            let mut i = 0;
            while i < bytes.len() {
                out[i] = bytes[i] as u16;
                i += 1;
            }
            out
        };
        W
    }};
}

fn fail(message: &[u8], code: u32) -> ! {
    // SAFETY: Writing a byte slice to the process's stderr handle.
    unsafe {
        let mut written = 0;
        let err = GetStdHandle(STD_ERROR_HANDLE);
        WriteFile(err, message.as_ptr(), message.len() as u32, &mut written, ptr::null_mut());
        ExitProcess(code)
    }
}

// Statics rather than locals: a 6 KiB stack frame would need __chkstk and
// memset, which this runtime-free executable does not link.
static mut LAYER_PATH: [u16; PATH] = [0; PATH];
static mut GAME_PATH: [u16; PATH] = [0; PATH];
static mut RUN_DIR: [u16; PATH] = [0; PATH];

fn variable(name: &[u16], buffer: &mut [u16; PATH], missing: &[u8]) {
    // SAFETY: `name` is NUL-terminated and the buffer holds PATH units.
    let len = unsafe { GetEnvironmentVariableW(name.as_ptr(), buffer.as_mut_ptr(), PATH as u32) };
    if len == 0 || len as usize >= PATH {
        fail(missing, FAILED + 1);
    }
}

#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_launcher_main() -> u32 {
    // SAFETY: Only this function, on the one launcher thread, touches them.
    let (layer_path, game_path, run_dir) = unsafe {
        (&mut *&raw mut LAYER_PATH, &mut *&raw mut GAME_PATH, &mut *&raw mut RUN_DIR)
    };
    variable(&wide!("XBOX_COMPAT_LAYER"), layer_path, b"Launcher: XBOX_COMPAT_LAYER is not set\n");
    variable(&wide!("XBOX_COMPAT_GAME"), game_path, b"Launcher: XBOX_COMPAT_GAME is not set\n");
    variable(&wide!("XBOX_COMPAT_RUN_DIR"), run_dir, b"Launcher: XBOX_COMPAT_RUN_DIR is not set\n");
    if _tls_index.load(Ordering::SeqCst) != 0 {
        fail(b"Launcher: Windows did not give the launcher TLS index 0\n", FAILED + 4);
    }
    let slot_zero = SlotZero {
        index: 0,
        reserve: RESERVE,
        template: &raw mut TEMPLATE as *mut u8,
        set_notify,
    };

    // SAFETY: Each path is NUL-terminated by GetEnvironmentVariableW, and
    // the export has the signature declared above.
    unsafe {
        let layer = LoadLibraryW(layer_path.as_ptr());
        if layer.is_null() {
            fail(b"Launcher: the layer DLL did not load\n", FAILED + 5);
        }
        let launch = GetProcAddress(layer, b"xbox_compat_launch\0".as_ptr());
        if launch.is_null() {
            fail(b"Launcher: the layer DLL has no xbox_compat_launch export\n", FAILED + 6);
        }
        let launch: Launch = core::mem::transmute(launch);
        ExitProcess(launch(&slot_zero, game_path.as_ptr(), run_dir.as_ptr()))
    }
}

#[panic_handler]
fn panic(_: &PanicInfo) -> ! {
    fail(b"Launcher: panic\n", FAILED)
}
