use std::ffi::c_void;

// Color is packed as RRGGBBAA. Status zero means the clear completed.
pub type Clear = unsafe extern "system" fn(*mut c_void, u32) -> u32;
