//! Minimal x64 executable entered through the project's own loader.
//!
//! It links no runtime library and imports one host function by name, so the
//! loader can bind every import itself and call the entry point directly.

#![no_std]
#![no_main]

use core::{panic::PanicInfo, ptr};

#[link(name = "xbox_compat_probe_host", kind = "raw-dylib")]
unsafe extern "system" {
    fn xbox_compat_probe_mix(value: u32, marker: *const u8) -> u32;
}

static MARKER: [u8; 16] = *b"XC_ENTRY_PROBE1!";
// The linker emits a DIR64 fixup for this pointer. The entry point reads it at
// run time and passes it to the host, which checks it against the mapped base.
static POINTER: &[u8; 16] = &MARKER;

/// Loader contract: `extern "system" fn(seed: u32) -> u32`.
#[unsafe(no_mangle)]
pub extern "system" fn xbox_compat_probe_entry(seed: u32) -> u32 {
    // SAFETY: POINTER is an initialized static. The volatile read keeps the
    // relocated slot in use instead of folding it into a RIP-relative address.
    let marker = unsafe { ptr::read_volatile(&POINTER) }.as_ptr();
    // SAFETY: The loader binds this import to a host function with this ABI.
    let first = unsafe { xbox_compat_probe_mix(seed, marker) };
    // SAFETY: As above.
    let second = unsafe { xbox_compat_probe_mix(first, marker) };
    second ^ 0x5a5a_5a5a
}

#[panic_handler]
fn panic(_: &PanicInfo) -> ! {
    loop {}
}
