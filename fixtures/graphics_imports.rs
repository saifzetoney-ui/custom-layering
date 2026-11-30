#[path = "../src/graphics_abi.rs"]
mod graphics_abi;

use graphics_abi::Clear;
use std::ffi::c_void;

/// # Safety
/// The caller must provide a valid callback and live context for the call.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn xbox_compat_clear_rgba(
    context: *mut c_void,
    clear: Clear,
    rgba: u32,
) -> u32 {
    // SAFETY: The fixture caller supplies both the callback and its context.
    unsafe { clear(context, rgba) }
}
