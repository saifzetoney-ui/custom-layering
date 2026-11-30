//! x64 executable with static TLS and a TLS callback, entered by the loader.
//!
//! It reaches its TLS block the way MSVC code does: `gs:[0x58]` is the
//! thread's TLS vector, indexed by `_tls_index`, and a variable sits at its
//! offset from the template start. The callback marks threads it saw attach
//! and counts process attach and thread detach.

#![no_std]
#![no_main]

use core::{
    arch::asm,
    ffi::c_void,
    panic::PanicInfo,
    ptr,
    sync::atomic::{AtomicU32, Ordering},
};

#[repr(C)]
struct ProbeTls {
    counter: u32,
    attached: u32,
}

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

type TlsCallback = unsafe extern "system" fn(*mut c_void, u32, *mut c_void);

pub const COUNTER_START: u32 = 0x1000;

#[unsafe(link_section = ".tls$B")]
static mut TEMPLATE: ProbeTls = ProbeTls {
    counter: COUNTER_START,
    attached: 0,
};

#[unsafe(no_mangle)]
static _tls_index: AtomicU32 = AtomicU32::new(0);

static CALLBACKS: [Option<TlsCallback>; 2] = [Some(on_tls), None];

#[unsafe(no_mangle)]
#[unsafe(link_section = ".rdata$T")]
static _tls_used: TlsDirectory = TlsDirectory {
    start: &raw const TEMPLATE as *const u8,
    end: (&raw const TEMPLATE as *const u8).wrapping_add(size_of::<ProbeTls>()),
    index: _tls_index.as_ptr(),
    callbacks: CALLBACKS.as_ptr(),
    zero_fill: 0,
    characteristics: 0,
};

static PROCESS_ATTACHES: AtomicU32 = AtomicU32::new(0);
static THREAD_DETACHES: AtomicU32 = AtomicU32::new(0);

/// This thread's copy of the template, found the way compiled code finds it.
fn this_thread() -> *mut ProbeTls {
    let vector: *const *mut u8;
    // SAFETY: gs:[0x58] is TEB.ThreadLocalStoragePointer on x64 Windows.
    unsafe {
        asm!("mov {}, gs:[0x58]", out(reg) vector, options(nostack, readonly, preserves_flags));
    }
    let index = _tls_index.load(Ordering::Relaxed) as usize;
    let offset = (&raw const TEMPLATE as usize) - (_tls_used.start as usize);
    // SAFETY: The loader stored a block for this image's index on every thread.
    unsafe { (*vector.add(index)).add(offset).cast() }
}

unsafe extern "system" fn on_tls(_module: *mut c_void, reason: u32, _reserved: *mut c_void) {
    match reason {
        1 => {
            PROCESS_ATTACHES.fetch_add(1, Ordering::SeqCst);
        }
        // SAFETY: Thread attach runs on the new thread after its block exists.
        2 => unsafe { ptr::write_volatile(&raw mut (*this_thread()).attached, 1) },
        3 => {
            THREAD_DETACHES.fetch_add(1, Ordering::SeqCst);
        }
        _ => {}
    }
}

/// Loader contract: `extern "system" fn(op: u32) -> u32`.
/// 0 increments and returns this thread's counter, 1 returns whether this
/// thread saw a thread-attach callback, 2 and 3 return the process-attach
/// and thread-detach counts.
#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_tls_probe_entry(op: u32) -> u32 {
    let tls = this_thread();
    // SAFETY: `tls` is this thread's live block.
    unsafe {
        match op {
            0 => {
                let next = ptr::read_volatile(&raw const (*tls).counter) + 1;
                ptr::write_volatile(&raw mut (*tls).counter, next);
                next
            }
            1 => ptr::read_volatile(&raw const (*tls).attached),
            2 => PROCESS_ATTACHES.load(Ordering::SeqCst),
            3 => THREAD_DETACHES.load(Ordering::SeqCst),
            _ => u32::MAX,
        }
    }
}

#[panic_handler]
fn panic(_: &PanicInfo) -> ! {
    loop {}
}
