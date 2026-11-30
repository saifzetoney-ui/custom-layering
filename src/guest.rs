//! Runs the timing guest built from this project's source using the Windows loader.

use crate::guest_abi::{HostServicesV1, ABI_VERSION};
use std::{ffi::c_void, mem, os::windows::ffi::OsStrExt, path::Path, time::Instant};
use windows::{
    core::{s, PCWSTR},
    Win32::{
        Foundation::{FreeLibrary, HMODULE},
        System::LibraryLoader::{GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_SEARCH_SYSTEM32},
    },
};

type Entry = unsafe extern "system" fn(u32, *const HostServicesV1) -> u32;
const FIXTURE: &str = concat!(env!("OUT_DIR"), "/xbox_compat_timing_guest.dll");

struct Module(HMODULE);

impl Drop for Module {
    fn drop(&mut self) {
        // SAFETY: This guard owns one reference obtained from LoadLibraryExW.
        let _ = unsafe { FreeLibrary(self.0) };
    }
}

struct Clock {
    start: Instant,
    calls: u32,
}

unsafe extern "system" fn monotonic_nanos(context: *mut c_void) -> u64 {
    // SAFETY: Our guest invokes the callback synchronously on the calling
    // thread, with the context passed in its services table.
    let clock = unsafe { &mut *context.cast::<Clock>() };
    clock.calls = clock.calls.saturating_add(1);
    clock.start.elapsed().as_nanos().min(u64::MAX as u128) as u64
}

pub fn smoke() -> Result<(), String> {
    let path = Path::new(FIXTURE)
        .canonicalize()
        .map_err(|err| format!("locating the Cargo-built timing guest: {err}"))?;
    let wide: Vec<_> = path.as_os_str().encode_wide().chain([0]).collect();
    // SAFETY: Only our Cargo-built fixture is loaded. The path is absolute,
    // NUL terminated, and dependency lookup is restricted to System32.
    let module = Module(unsafe {
        LoadLibraryExW(PCWSTR(wide.as_ptr()), None, LOAD_LIBRARY_SEARCH_SYSTEM32)
            .map_err(|err| format!("loading the timing guest: {err}"))?
    });
    // SAFETY: The module is live and the export name is NUL terminated.
    let address =
        unsafe { GetProcAddress(module.0, s!("xbox_compat_timing_guest")) }.ok_or_else(|| {
            format!(
                "resolving the guest entry: {}",
                windows::core::Error::from_thread()
            )
        })?;
    // SAFETY: This is the export compiled from fixtures/timing_guest.rs.
    let entry = unsafe { mem::transmute::<unsafe extern "system" fn() -> isize, Entry>(address) };
    let mut clock = Clock {
        start: Instant::now(),
        calls: 0,
    };
    let services = HostServicesV1 {
        context: std::ptr::from_mut(&mut clock).cast(),
        monotonic_nanos,
    };
    // SAFETY: The module, service table, and context remain live throughout
    // the synchronous call. The fixture retains no pointers.
    let status = unsafe { entry(ABI_VERSION, &services) };
    if status != 0 || clock.calls != 2 {
        return Err(format!(
            "guest returned {status} after {} clock calls",
            clock.calls
        ));
    }
    println!("Windows x64 guest loaded and returned successfully");
    println!("Host monotonic clock: {} successful calls", clock.calls);
    Ok(())
}
