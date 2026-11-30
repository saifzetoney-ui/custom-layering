//! Host implementation of Xbox DirectStorage (`XCRDAPI.dll`).
//!
//! GTA VI gets its factory from `DStorageGetFactory(&IID_IDStorageFactoryX,
//! &factory)` with IID 62959d11-d45f-4884-a0a3-f7862ea243ae (site
//! 0x141d8e4f0), which is not PC DirectStorage's IID. The Xbox interfaces
//! are not public, so every slot here comes from GTA VI's call sites, and
//! unknown slots are named traps (`src/com.rs`).
//!
//! IDStorageFactoryX slots seen so far:
//! - 4 (`+0x20`) OpenFile(const WCHAR* path, REFIID, void**): the game first
//!   checks the path with GetFileAttributesW (sites 0x1428c8c1e, 0x1428c9d54)
//! - 5 (`+0x28`) CreateStatusArray(UINT32 capacity, PCSTR name, REFIID,
//!   void**) (site 0x1428c9522)
//! - 8 (`+0x40`) staging buffer size, called with 0x2000000 (site 0x141d8e515)
//! - 10 (`+0x50`) CreateQueue(const DESC*, REFIID, void**) (site 0x1428c95c7)

use crate::{
    com::{self, Object},
    loader::HostImport,
    process::real,
};
use std::{
    ffi::c_void,
    sync::{
        atomic::{AtomicU32, AtomicUsize, Ordering},
        OnceLock,
    },
};

const LIBRARY: &str = "XCRDAPI.dll";
const FACTORY_SLOTS: usize = 16;
const FILE_SLOTS: usize = 8;
const STATUS_SLOTS: usize = 8;
const QUEUE_SLOTS: usize = 16;
/// Paths printed per run; the rest are only counted.
const LOGGED_OPENS: usize = 3;

pub fn imports() -> Vec<HostImport> {
    vec![HostImport {
        library: LIBRARY,
        name: "DStorageGetFactory",
        address: get_factory as *const () as usize,
    }]
}

// ---- Factory ----------------------------------------------------------------

struct Factory {
    staging: AtomicU32,
}

fn factory_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| {
        com::vtable::<Factory>(
            "IDStorageFactoryX",
            FACTORY_SLOTS,
            &[
                (4, open_file as *const () as usize),
                (5, create_status_array as *const () as usize),
                (8, set_staging_buffer_size as *const () as usize),
                (10, create_queue as *const () as usize),
            ],
        )
    })
}

/// `HRESULT DStorageGetFactory(REFIID, void**)`. One factory per process,
/// as on the console; each call adds a reference.
unsafe extern "system" fn get_factory(_iid: *const c_void, out: *mut *mut c_void) -> i32 {
    static FACTORY: OnceLock<usize> = OnceLock::new();
    if out.is_null() {
        return com::E_POINTER;
    }
    let factory = *FACTORY.get_or_init(|| {
        let value = Factory {
            staging: AtomicU32::new(0),
        };
        Object::create(factory_vtable(), value) as usize
    }) as *mut c_void;
    // SAFETY: `factory` is a live Factory object and `out` is writable.
    unsafe {
        com::add_ref::<Factory>(factory);
        *out = factory;
    }
    com::S_OK
}

/// Slot 8: GTA VI sets 32 MiB. The host reads straight into the
/// destination, so the size is only recorded.
unsafe extern "system" fn set_staging_buffer_size(this: *mut c_void, size: u32) -> i32 {
    // SAFETY: Called on a Factory object.
    unsafe { Object::<Factory>::get(this) }
        .value
        .staging
        .store(size, Ordering::Relaxed);
    com::S_OK
}

// ---- Files ------------------------------------------------------------------

pub struct File {
    handle: AtomicUsize,
}

impl Drop for File {
    fn drop(&mut self) {
        close(self.handle.swap(usize::MAX, Ordering::AcqRel));
    }
}

fn close(handle: usize) {
    type CloseHandleFn = unsafe extern "system" fn(*mut c_void) -> i32;
    if handle != usize::MAX {
        let close = real!("kernel32.dll", "CloseHandle", CloseHandleFn);
        // SAFETY: The handle came from CreateFileW and is closed once.
        unsafe { close(handle as *mut c_void) };
    }
}

fn file_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| com::vtable::<File>("IDStorageFileX", FILE_SLOTS, &[]))
}

/// Slot 4: opens the file for shared reading.
unsafe extern "system" fn open_file(
    _this: *mut c_void,
    path: *const u16,
    _iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    type CreateFileWFn = unsafe extern "system" fn(
        *const u16,
        u32,
        u32,
        *mut c_void,
        u32,
        u32,
        *mut c_void,
    ) -> *mut c_void;
    type GetLastErrorFn = unsafe extern "system" fn() -> u32;
    const GENERIC_READ: u32 = 0x8000_0000;
    const SHARE_READ_DELETE: u32 = 0x1 | 0x4;
    const OPEN_EXISTING: u32 = 3;
    const FILE_ATTRIBUTE_NORMAL: u32 = 0x80;
    static OPENED: AtomicUsize = AtomicUsize::new(0);

    if path.is_null() || out.is_null() {
        return com::E_POINTER;
    }
    // SAFETY: `out` is writable.
    unsafe { *out = std::ptr::null_mut() };
    // SAFETY: `path` is NUL-terminated (DirectStorage contract).
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    let create = real!("kernel32.dll", "CreateFileW", CreateFileWFn);
    // SAFETY: `path` is NUL-terminated (DirectStorage contract).
    let handle = unsafe {
        create(
            path,
            GENERIC_READ,
            SHARE_READ_DELETE,
            std::ptr::null_mut(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            std::ptr::null_mut(),
        )
    };
    if handle as isize == -1 {
        let error = real!("kernel32.dll", "GetLastError", GetLastErrorFn);
        // SAFETY: No preconditions.
        return com::from_win32(unsafe { error() });
    }
    let count = OPENED.fetch_add(1, Ordering::Relaxed);
    if count < LOGGED_OPENS {
        // SAFETY: As above.
        let text = unsafe { crate::process::wide(path) }.unwrap_or_default();
        eprintln!("DirectStorage: opened {}", String::from_utf16_lossy(&text));
    }
    let file = File {
        handle: AtomicUsize::new(handle as usize),
    };
    // SAFETY: `out` is writable.
    unsafe { *out = Object::create(file_vtable(), file) };
    com::S_OK
}

// ---- Status arrays ----------------------------------------------------------

pub struct StatusArray {
    #[expect(
        dead_code,
        reason = "used once the status slots are mapped from call sites"
    )]
    capacity: u32,
}

fn status_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| com::vtable::<StatusArray>("IDStorageStatusArrayX", STATUS_SLOTS, &[]))
}

/// Slot 5.
unsafe extern "system" fn create_status_array(
    _this: *mut c_void,
    capacity: u32,
    _name: *const u8,
    _iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return com::E_POINTER;
    }
    let array = StatusArray { capacity };
    // SAFETY: `out` is writable.
    unsafe { *out = Object::create(status_vtable(), array) };
    com::S_OK
}

// ---- Queues -----------------------------------------------------------------

/// Bytes of the queue description GTA VI fills: +0x00 u64, +0x08 u16
/// capacity, +0x0a i8 priority, +0x10 name, +0x18 u64 (1) (site 0x1428c95ad).
const QUEUE_DESC_SIZE: usize = 0x20;

pub struct Queue {
    #[expect(
        dead_code,
        reason = "used once the queue slots are mapped from call sites"
    )]
    desc: [u8; QUEUE_DESC_SIZE],
}

fn queue_vtable() -> &'static [usize] {
    static TABLE: OnceLock<&'static [usize]> = OnceLock::new();
    TABLE.get_or_init(|| com::vtable::<Queue>("IDStorageQueueX", QUEUE_SLOTS, &[]))
}

/// Slot 10.
unsafe extern "system" fn create_queue(
    _this: *mut c_void,
    desc: *const u8,
    _iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if desc.is_null() || out.is_null() {
        return com::E_POINTER;
    }
    let mut copy = [0; QUEUE_DESC_SIZE];
    // SAFETY: The caller's description is QUEUE_DESC_SIZE bytes.
    unsafe { std::ptr::copy_nonoverlapping(desc, copy.as_mut_ptr(), QUEUE_DESC_SIZE) };
    let capacity = u16::from_le_bytes([copy[8], copy[9]]);
    eprintln!(
        "DirectStorage: queue created (capacity {capacity}, priority {})",
        copy[10] as i8
    );
    // SAFETY: `out` is writable.
    unsafe { *out = Object::create(queue_vtable(), Queue { desc: copy }) };
    com::S_OK
}

#[cfg(test)]
mod tests {
    use super::*;

    type OpenFileFn =
        unsafe extern "system" fn(*mut c_void, *const u16, *const c_void, *mut *mut c_void) -> i32;
    type ReleaseFn = unsafe extern "system" fn(*mut c_void) -> u32;

    fn method<F: Copy>(object: *mut c_void, slot: usize) -> F {
        // SAFETY: Every host object starts with its vtable pointer.
        let vtable = unsafe { *object.cast::<*const usize>() };
        // SAFETY: The slot is inside the vtable.
        crate::process::function(unsafe { *vtable.add(slot) })
    }

    #[test]
    fn opens_files_through_the_factory_and_reports_missing_ones() {
        let mut factory = std::ptr::null_mut();
        // SAFETY: Host calls with the DirectStorage contract.
        unsafe {
            assert_eq!(get_factory(std::ptr::null(), &mut factory), com::S_OK);
            let open: OpenFileFn = method(factory, 4);
            let path: Vec<u16> = env!("CARGO_MANIFEST_DIR")
                .encode_utf16()
                .chain("\\Cargo.toml\0".encode_utf16())
                .collect();
            let mut file = std::ptr::null_mut();
            assert_eq!(
                open(factory, path.as_ptr(), std::ptr::null(), &mut file),
                com::S_OK
            );
            assert!(!file.is_null());
            let release: ReleaseFn = method(file, 2);
            assert_eq!(release(file), 0);

            let missing: Vec<u16> = "Z:\\no\\such\\file\0".encode_utf16().collect();
            let result = open(factory, missing.as_ptr(), std::ptr::null(), &mut file);
            assert!(result < 0);
            assert!(file.is_null());
            let release: ReleaseFn = method(factory, 2);
            release(factory);
        }
    }
}
