//! Versioned interface shared by the host and the project-owned test guest.

use std::ffi::c_void;

pub const ABI_VERSION: u32 = 1;

#[repr(C)]
pub struct HostServicesV1 {
    pub context: *mut c_void,
    pub monotonic_nanos: unsafe extern "system" fn(*mut c_void) -> u64,
}
