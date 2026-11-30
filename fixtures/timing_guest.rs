#[path = "../src/guest_abi.rs"]
mod guest_abi;

use guest_abi::{HostServicesV1, ABI_VERSION};

/// Returns zero if the host clock is callable and monotonic.
///
/// # Safety
///
/// With ABI version 1, services and its callback context must remain valid until
/// this function returns.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn xbox_compat_timing_guest(
    version: u32,
    services: *const HostServicesV1,
) -> u32 {
    if version != ABI_VERSION || services.is_null() {
        return 1;
    }
    // SAFETY: The caller supplies a valid version 1 table and context.
    let services = unsafe { &*services };
    let first = unsafe { (services.monotonic_nanos)(services.context) };
    let second = unsafe { (services.monotonic_nanos)(services.context) };
    if second < first {
        2
    } else {
        0
    }
}
