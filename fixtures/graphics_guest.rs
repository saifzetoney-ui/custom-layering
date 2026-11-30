#[path = "../src/graphics_abi.rs"]
mod graphics_abi;

use graphics_abi::Clear;
use std::ffi::c_void;

#[link(name = "xbox_compat_graphics_imports", kind = "raw-dylib")]
unsafe extern "system" {
    fn xbox_compat_clear_rgba(context: *mut c_void, clear: Clear, rgba: u32) -> u32;
}

/// # Safety
/// The callback and its context must remain valid until this function returns.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn xbox_compat_graphics_guest(
    context: *mut c_void,
    clear: Clear,
) -> u32 {
    // SAFETY: The host provides the callback and live context.
    unsafe { xbox_compat_clear_rgba(context, clear, 0x4080_c0ff) }
}
