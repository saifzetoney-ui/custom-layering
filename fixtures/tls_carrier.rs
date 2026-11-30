//! TLS carrier DLL for manually mapped images.
//!
//! The Windows loader gives this DLL a TLS index and keeps a per-thread block
//! for it on every thread, including threads that already exist when it loads.
//! The host writes a mapped image's TLS template over `TEMPLATE` in a copy of
//! this file before loading it, then points the image's `_tls_index` at this
//! DLL's index. Compiled code in the image then reaches its own TLS data
//! through `gs:[0x58]` exactly as it would under the system loader.
//!
//! `DllMain` forwards thread attach and detach to a host callback so the host
//! can run the image's TLS callbacks on each thread.

#![no_std]

use core::{
    ffi::c_void,
    panic::PanicInfo,
    ptr,
    sync::atomic::{AtomicPtr, AtomicU32, Ordering},
};

/// Bytes reserved for the image's template plus zero fill.
pub const RESERVE: usize = 64 * 1024;

#[repr(C)]
pub struct TlsDirectory {
    start: *const u8,
    end: *const u8,
    index: *mut u32,
    callbacks: *const c_void,
    zero_fill: u32,
    characteristics: u32,
}

// SAFETY: The directory is read-only data the loader reads.
unsafe impl Sync for TlsDirectory {}

// Non-zero so the reserve stays in file-backed data the host can patch.
#[unsafe(link_section = ".tls$B")]
static mut TEMPLATE: [u8; RESERVE] = [0xcc; RESERVE];

#[unsafe(no_mangle)]
static _tls_index: AtomicU32 = AtomicU32::new(0);

// The linker points the PE TLS directory at this symbol.
#[unsafe(no_mangle)]
#[unsafe(link_section = ".rdata$T")]
pub static _tls_used: TlsDirectory = TlsDirectory {
    start: &raw const TEMPLATE as *const u8,
    end: (&raw const TEMPLATE as *const u8).wrapping_add(RESERVE),
    index: _tls_index.as_ptr(),
    callbacks: ptr::null(),
    zero_fill: 0,
    characteristics: 0,
};

// The Windows loader only sets up TLS for a DLL on its import-snapping path.
// With no imports at all, the directory is ignored and `_tls_index` stays 0,
// which aliases the host executable's own TLS block. One kernel32 import
// keeps the carrier on that path.
#[link(name = "kernel32", kind = "raw-dylib")]
unsafe extern "system" {
    fn GetCurrentThreadId() -> u32;
}

/// Current thread id. Exported to keep the kernel32 import.
#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_carrier_thread() -> u32 {
    // SAFETY: No preconditions.
    unsafe { GetCurrentThreadId() }
}

type Notify = unsafe extern "system" fn(context: *mut c_void, reason: u32);

static NOTIFY: AtomicPtr<c_void> = AtomicPtr::new(ptr::null_mut());
static CONTEXT: AtomicPtr<c_void> = AtomicPtr::new(ptr::null_mut());

/// TLS index the Windows loader assigned to this DLL.
#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_carrier_index() -> u32 {
    _tls_index.load(Ordering::Acquire)
}

/// Size of the template reserve, so the host can check its patch.
#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_carrier_reserve() -> usize {
    RESERVE
}

/// Address of the template in this loaded module. The game-run launcher
/// loads the carrier unpatched so it gets TLS index 0, and the host then
/// writes the game's template here, before any game thread starts.
#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_carrier_template() -> *mut u8 {
    &raw mut TEMPLATE as *mut u8
}

/// Installs or clears (null `notify`) the host thread callback.
#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_carrier_set_notify(notify: *mut c_void, context: *mut c_void) {
    NOTIFY.store(ptr::null_mut(), Ordering::SeqCst);
    CONTEXT.store(context, Ordering::SeqCst);
    NOTIFY.store(notify, Ordering::SeqCst);
}

#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_carrier_main(
    _module: *mut c_void,
    reason: u32,
    _reserved: *mut c_void,
) -> i32 {
    let notify = NOTIFY.load(Ordering::SeqCst);
    if !notify.is_null() {
        // SAFETY: The host installed a function with the Notify ABI and keeps
        // the context alive until after it unloads this DLL.
        unsafe {
            let notify: Notify = core::mem::transmute(notify);
            notify(CONTEXT.load(Ordering::SeqCst), reason);
        }
    }
    1
}

#[panic_handler]
fn panic(_: &PanicInfo) -> ! {
    loop {}
}
