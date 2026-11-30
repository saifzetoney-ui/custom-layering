#[path = "../src/graphics_abi.rs"]
mod graphics_abi;

use graphics_abi::Clear;
use std::ffi::c_void;

#[link(name = "xbox_compat_graphics_imports", kind = "raw-dylib")]
unsafe extern "system" {
    fn xbox_compat_clear_rgba(context: *mut c_void, clear: Clear, rgba: u32) -> u32;
}

static MARKER: [u8; 16] = *b"XC_RVA_PROBE_v1!";
static POINTER: &[u8; 16] = &MARKER;

fn main() {
    // Keep the pointer in the PE so the linker emits a DIR64 fixup for it.
    std::hint::black_box(&POINTER);
    // Taking the function address keeps its named import in the executable.
    std::hint::black_box(xbox_compat_clear_rgba as *const ());
}
