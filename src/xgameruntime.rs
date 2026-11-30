//! Host Gaming Runtime: what the game reaches as `xgameruntime.dll`.
//!
//! The GDK's `XGameRuntimeInitialize` loads `xgameruntime.dll` from System32
//! (site 0x1455e2a52 in GTA VI) and takes six exports by name. Each GDK API
//! (161 stubs in GTA VI, each calling the wrapper at 0x1455de048) then calls
//! `QueryApiImpl(&guid, &guid, &object)` for a COM-style object, calls one
//! method on it (vtable +0x18 onward) and releases it (+0x10). A
//! `REGDB_E_CLASSNOTREG` result becomes "API not supported" (0x89240107) in
//! the game.
//!
//! `src/process.rs` maps that load to the layer DLL, which exports these
//! functions under the runtime's names. APIs the host does not implement
//! yet are logged once with their GUID and the calling stub, and refused.

use crate::com::{self, Object};
use std::{
    collections::BTreeSet,
    ffi::c_void,
    sync::{Mutex, OnceLock},
};

const S_OK: i32 = 0;
const E_POINTER: i32 = 0x8000_4003_u32 as i32;
const REGDB_E_CLASSNOTREG: i32 = 0x8004_0154_u32 as i32;
/// HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER).
const E_NOT_SUFFICIENT_BUFFER: i32 = 0x8007_007A_u32 as i32;
/// Slots in each API object's vtable; unused ones are named traps.
const API_SLOTS: usize = 8;

#[repr(C)]
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub struct Guid {
    data1: u32,
    data2: u16,
    data3: u16,
    data4: [u8; 8],
}

impl std::fmt::Display for Guid {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let d = &self.data4;
        write!(
            f,
            "{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
            self.data1, self.data2, self.data3, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]
        )
    }
}

static MISSING: Mutex<BTreeSet<Guid>> = Mutex::new(BTreeSet::new());

const fn guid(data1: u32, data2: u16, data3: u16, data4: [u8; 8]) -> Guid {
    Guid {
        data1,
        data2,
        data3,
        data4,
    }
}

/// A runtime API the host implements: its GUID and how to make its object.
struct Api {
    guid: Guid,
    create: fn() -> *mut c_void,
}

const APIS: &[Api] = &[Api {
    guid: PERSISTENT_LOCAL_STORAGE_PATH,
    create: persistent_local_storage_object,
}];

/// `HRESULT QueryApiImpl(const GUID* api, const GUID* iid, void** object)`:
/// the stubs pass the same GUID twice (site 0x1455dca78).
///
/// # Safety
/// Pointers must follow that contract.
#[unsafe(no_mangle)]
#[allow(non_snake_case)]
pub unsafe extern "system" fn QueryApiImpl(
    api: *const Guid,
    iid: *const Guid,
    object: *mut *mut c_void,
) -> i32 {
    if api.is_null() || object.is_null() {
        return E_POINTER;
    }
    // SAFETY: The caller passes valid pointers.
    unsafe { *object = std::ptr::null_mut() };
    // SAFETY: As above.
    let (api, iid) = unsafe { (*api, if iid.is_null() { *api } else { *iid }) };
    if let Some(known) = APIS.iter().find(|known| known.guid == api) {
        // SAFETY: `object` is writable.
        unsafe { *object = (known.create)() };
        return S_OK;
    }
    if MISSING
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .insert(api)
    {
        // Skip the game's shared wrapper; the next frames are the API stub
        // and its caller.
        let callers = crate::crash::callers(1, 2);
        let iid = if iid == api {
            String::new()
        } else {
            format!(" (iid {iid})")
        };
        eprintln!(
            "XGameRuntime: API {{{api}}}{iid} not implemented; called from {}",
            callers.join(" <- ")
        );
    }
    REGDB_E_CLASSNOTREG
}

// ---- Persistent local storage path -------------------------------------------

/// GTA VI's stub at 0x1455e09a0 queries this API and calls slot 4
/// (`+0x20`) with (0x100, 256-byte char buffer, null) from 0x1428cb05a, then
/// formats `"%ssettings/"` with the result (0x1422367c9), so the call is
/// `HRESULT (size_t size, char* path, size_t* used)` returning a writable
/// root with a trailing separator. That is the shape of the GDK's
/// `XPersistentLocalStorageGetPath`. The host serves
/// `game-run\PersistentLocalStorage\`, outside the install folder.
const PERSISTENT_LOCAL_STORAGE_PATH: Guid = guid(
    0xf4fa_f4d4,
    0x2d04,
    0x4fce,
    [0xb3, 0xe0, 0x47, 0x4a, 0x71, 0x3a, 0x3e, 0x84],
);

fn persistent_local_storage_object() -> *mut c_void {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    let table = TABLE.get_or_init(|| {
        com::vtable::<()>(
            "XPersistentLocalStorage",
            API_SLOTS,
            &[(4, persistent_local_storage_path as *const () as usize)],
        )
    });
    Object::create(table, ())
}

/// The storage root as a narrow string with a trailing backslash, created
/// on first use.
fn persistent_local_storage_root() -> Option<&'static [u8]> {
    static ROOT: OnceLock<Option<Vec<u8>>> = OnceLock::new();
    ROOT.get_or_init(|| {
        let root = crate::process::run_dir()?.join("PersistentLocalStorage");
        std::fs::create_dir_all(&root).ok()?;
        let mut text = root.to_str()?.as_bytes().to_vec();
        text.push(b'\\');
        eprintln!(
            "XGameRuntime: persistent local storage at {}",
            root.display()
        );
        Some(text)
    })
    .as_deref()
}

unsafe extern "system" fn persistent_local_storage_path(
    _this: *mut c_void,
    size: usize,
    path: *mut u8,
    used: *mut usize,
) -> i32 {
    let Some(root) = persistent_local_storage_root() else {
        return com::from_win32(3); // ERROR_PATH_NOT_FOUND
    };
    let needed = root.len() + 1;
    if !used.is_null() {
        // SAFETY: The caller's out pointer is writable.
        unsafe { *used = needed };
    }
    if path.is_null() || size < needed {
        return E_NOT_SUFFICIENT_BUFFER;
    }
    // SAFETY: The caller's buffer holds `size` bytes.
    unsafe {
        std::ptr::copy_nonoverlapping(root.as_ptr(), path, root.len());
        *path.add(root.len()) = 0;
    }
    S_OK
}

/// Version handshake. GTA VI calls the Ex2 form with two packed version
/// words, flags and an options pointer (site 0x1455e2cc5); a failure is
/// fatal to its startup. The host accepts every version.
#[unsafe(no_mangle)]
#[allow(non_snake_case)]
pub extern "system" fn InitializeApiImplEx2(
    version: u64,
    config: u64,
    flags: u64,
    _options: *const c_void,
) -> i32 {
    eprintln!(
        "XGameRuntime: initialized (version 0x{version:x}, config 0x{config:x}, flags 0x{flags:x})"
    );
    S_OK
}

/// Older handshake forms, for runtimes the game would fall back to.
#[unsafe(no_mangle)]
#[allow(non_snake_case)]
pub extern "system" fn InitializeApiImplEx(version: u64, config: u64, flags: u64) -> i32 {
    InitializeApiImplEx2(version, config, flags, std::ptr::null())
}

#[unsafe(no_mangle)]
#[allow(non_snake_case)]
pub extern "system" fn InitializeApiImpl(version: u64, config: u64) -> i32 {
    InitializeApiImplEx2(version, config, 0, std::ptr::null())
}

#[unsafe(no_mangle)]
#[allow(non_snake_case)]
pub extern "system" fn UninitializeApiImpl() {}

/// `XErrorReport(HRESULT, const char* message)`: the runtime's error log.
///
/// # Safety
/// `message` must be null or NUL-terminated.
#[unsafe(no_mangle)]
#[allow(non_snake_case)]
pub unsafe extern "system" fn XErrorReport(result: i32, message: *const u8) {
    let text = if message.is_null() {
        String::new()
    } else {
        // SAFETY: The caller passes a NUL-terminated string.
        unsafe { std::ffi::CStr::from_ptr(message.cast()) }
            .to_string_lossy()
            .into_owned()
    };
    // Frame 0 is the game's query wrapper; 1 is the API stub; 2 its caller.
    let callers = crate::crash::callers(1, 2);
    eprintln!(
        "XGameRuntime: error 0x{:08x}: {text} (from {})",
        result as u32,
        callers.join(" <- ")
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn refuses_unknown_apis_and_formats_guids() {
        let guid = Guid {
            data1: 0x1234_5678,
            data2: 0x9abc,
            data3: 0xdef0,
            data4: [1, 2, 3, 4, 5, 6, 7, 8],
        };
        assert_eq!(guid.to_string(), "12345678-9abc-def0-0102-030405060708");
        let mut object = std::ptr::dangling_mut::<c_void>();
        // SAFETY: Valid pointers.
        let result = unsafe { QueryApiImpl(&guid, &guid, &mut object) };
        assert_eq!(result, REGDB_E_CLASSNOTREG);
        assert!(object.is_null());
        // SAFETY: Null object pointer is reported, not dereferenced.
        assert_eq!(
            unsafe { QueryApiImpl(&guid, &guid, std::ptr::null_mut()) },
            E_POINTER
        );
    }
}
