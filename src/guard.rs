//! Keeps the game's install folder read-only.
//!
//! The game learns its real path from `GetModuleFileName` and reads its data
//! there. On a console the package is read-only, so a game should never
//! write to it. These hooks enforce that here: opening for write, creating,
//! deleting, renaming or changing attributes of anything inside the install
//! folder fails with access denied, through both the Win32 and the CRT
//! entry points the game imports. Reads are untouched.

use crate::{
    loader::HostImport,
    process::{ansi, game_folder, real, set_last_error, wide},
};
use std::{collections::BTreeSet, ffi::c_void, sync::Mutex};

const FILE_1_0: &str = "api-ms-win-core-file-l1-1-0.dll";
const FILE_2_0: &str = "api-ms-win-core-file-l2-1-0.dll";
const CRT_STDIO: &str = "api-ms-win-crt-stdio-l1-1-0.dll";
const CRT_FILESYSTEM: &str = "api-ms-win-crt-filesystem-l1-1-0.dll";
const ERROR_ACCESS_DENIED: u32 = 5;
const EACCES: i32 = 13;
const INVALID_HANDLE_VALUE: *mut c_void = -1isize as *mut c_void;

// Access bits that write file data, metadata or security, or delete.
const GENERIC_WRITE: u32 = 0x4000_0000;
const GENERIC_ALL: u32 = 0x1000_0000;
const MAXIMUM_ALLOWED: u32 = 0x0200_0000;
const WRITE_ACCESS: u32 = GENERIC_WRITE
    | GENERIC_ALL
    | MAXIMUM_ALLOWED
    | 0x0000_0002 // FILE_WRITE_DATA
    | 0x0000_0004 // FILE_APPEND_DATA
    | 0x0000_0010 // FILE_WRITE_EA
    | 0x0000_0100 // FILE_WRITE_ATTRIBUTES
    | 0x0001_0000 // DELETE
    | 0x0004_0000 // WRITE_DAC
    | 0x0008_0000; // WRITE_OWNER
const CREATE_NEW: u32 = 1;
const CREATE_ALWAYS: u32 = 2;
const OPEN_ALWAYS: u32 = 4;
const TRUNCATE_EXISTING: u32 = 5;
const FILE_FLAG_DELETE_ON_CLOSE: u32 = 0x0400_0000;

static BLOCKED: Mutex<BTreeSet<String>> = Mutex::new(BTreeSet::new());

pub fn imports() -> Vec<HostImport> {
    let entry = |library, name, address: usize| HostImport {
        library,
        name,
        address,
    };
    vec![
        entry(FILE_1_0, "CreateFileW", create_file_w as *const () as usize),
        entry(
            FILE_1_0,
            "GetFileAttributesW",
            file_attributes_w as *const () as usize,
        ),
        entry(
            FILE_1_0,
            "GetFileAttributesA",
            file_attributes_a as *const () as usize,
        ),
        entry(
            FILE_1_0,
            "GetFileAttributesExW",
            file_attributes_ex_w as *const () as usize,
        ),
        entry(
            FILE_1_0,
            "FindFirstFileW",
            find_first_file_w as *const () as usize,
        ),
        entry(
            FILE_1_0,
            "CreateDirectoryW",
            create_directory_w as *const () as usize,
        ),
        entry(FILE_1_0, "DeleteFileW", delete_file_w as *const () as usize),
        entry(
            FILE_1_0,
            "RemoveDirectoryW",
            remove_directory_w as *const () as usize,
        ),
        entry(
            FILE_1_0,
            "SetFileAttributesW",
            set_file_attributes_w as *const () as usize,
        ),
        entry(
            FILE_2_0,
            "MoveFileExW",
            move_file_ex_w as *const () as usize,
        ),
        entry(CRT_STDIO, "fopen", fopen as *const () as usize),
        entry(CRT_STDIO, "_wfopen", wfopen as *const () as usize),
        entry(CRT_FILESYSTEM, "remove", remove as *const () as usize),
    ]
}

/// Full path of `path`, resolved against the current directory.
fn full_path(path: &[u16]) -> Option<Vec<u16>> {
    type GetFullPathNameWFn =
        unsafe extern "system" fn(*const u16, u32, *mut u16, *mut *mut u16) -> u32;
    let get = real!("kernel32.dll", "GetFullPathNameW", GetFullPathNameWFn);
    let mut input = path.to_vec();
    input.push(0);
    let mut out = vec![0u16; 1024];
    loop {
        // SAFETY: Both buffers are sized as passed.
        let len = unsafe {
            get(
                input.as_ptr(),
                out.len() as u32,
                out.as_mut_ptr(),
                std::ptr::null_mut(),
            )
        } as usize;
        if len == 0 {
            return None;
        }
        if len < out.len() {
            out.truncate(len);
            return Some(out);
        }
        out.resize(len, 0);
    }
}

fn lower(text: &[u16]) -> String {
    String::from_utf16_lossy(text).to_lowercase()
}

/// True if `path` names the install folder or something inside it.
fn inside_game_folder(path: &[u16]) -> bool {
    let Some(folder) = game_folder() else {
        return false;
    };
    let Some(full) = full_path(path) else {
        return false;
    };
    let (folder, full) = (lower(&folder), lower(&full));
    full == folder
        || full
            .strip_prefix(&folder)
            .is_some_and(|rest| rest.starts_with('\\'))
}

/// Whether XBOX_COMPAT_TRACE_FILES is set: then every path the game opens,
/// queries or searches is printed with whether it succeeded.
fn tracing() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("XBOX_COMPAT_TRACE_FILES").is_some())
}

/// # Safety
/// `path` must be null or NUL-terminated.
unsafe fn trace(operation: &str, path: *const u16, ok: bool) {
    if tracing() {
        // SAFETY: The caller's contract.
        let text = unsafe { wide(path) }.unwrap_or_default();
        let result = if ok { "ok" } else { "failed" };
        eprintln!(
            "File: {operation} {} -> {result}",
            String::from_utf16_lossy(&text)
        );
    }
}

const INVALID_FILE_ATTRIBUTES: u32 = u32::MAX;

unsafe extern "system" fn file_attributes_w(path: *const u16) -> u32 {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    type F = unsafe extern "system" fn(*const u16) -> u32;
    // SAFETY: Same argument as the caller's.
    let attributes = unsafe { real!("kernel32.dll", "GetFileAttributesW", F)(path) };
    // SAFETY: Windows contract.
    unsafe { trace("attributes", path, attributes != INVALID_FILE_ATTRIBUTES) };
    attributes
}

unsafe extern "system" fn file_attributes_a(path: *const u8) -> u32 {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    if let Some(translated) = unsafe { ansi(path) }.and_then(|p| crate::paths::translate(&p)) {
        // SAFETY: A NUL-terminated wide path.
        return unsafe { file_attributes_w(translated.as_ptr()) };
    }
    type F = unsafe extern "system" fn(*const u8) -> u32;
    // SAFETY: Same argument as the caller's.
    let attributes = unsafe { real!("kernel32.dll", "GetFileAttributesA", F)(path) };
    if tracing() {
        // SAFETY: Windows contract.
        let mut text = unsafe { ansi(path) }.unwrap_or_default();
        text.push(0);
        // SAFETY: NUL-terminated copy.
        unsafe {
            trace(
                "attributes",
                text.as_ptr(),
                attributes != INVALID_FILE_ATTRIBUTES,
            )
        };
    }
    attributes
}

unsafe extern "system" fn file_attributes_ex_w(
    path: *const u16,
    level: u32,
    info: *mut c_void,
) -> i32 {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    type F = unsafe extern "system" fn(*const u16, u32, *mut c_void) -> i32;
    // SAFETY: Same arguments as the caller's.
    let ok = unsafe { real!("kernel32.dll", "GetFileAttributesExW", F)(path, level, info) };
    // SAFETY: Windows contract.
    unsafe { trace("attributes", path, ok != 0) };
    ok
}

unsafe extern "system" fn find_first_file_w(path: *const u16, data: *mut c_void) -> *mut c_void {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    type F = unsafe extern "system" fn(*const u16, *mut c_void) -> *mut c_void;
    // SAFETY: Same arguments as the caller's.
    let handle = unsafe { real!("kernel32.dll", "FindFirstFileW", F)(path, data) };
    // SAFETY: Windows contract.
    unsafe { trace("search", path, handle != INVALID_HANDLE_VALUE) };
    handle
}

/// Records and reports a blocked write once per path.
fn blocked(operation: &str, path: &[u16]) {
    let path = String::from_utf16_lossy(path);
    let mut seen = BLOCKED.lock().unwrap_or_else(|p| p.into_inner());
    if seen.insert(path.clone()) {
        eprintln!("Guard: blocked {operation} in the game folder: {path}");
    }
}

/// Denies the call if `path` is inside the install folder.
///
/// # Safety
/// `path` must be null or NUL-terminated.
unsafe fn deny_w(operation: &str, path: *const u16) -> bool {
    // SAFETY: The caller's contract.
    match unsafe { wide(path) } {
        Some(path) if inside_game_folder(&path) => {
            blocked(operation, &path);
            set_last_error(ERROR_ACCESS_DENIED);
            true
        }
        _ => false,
    }
}

unsafe extern "system" fn create_file_w(
    path: *const u16,
    access: u32,
    share: u32,
    security: *mut c_void,
    disposition: u32,
    flags: u32,
    template: *mut c_void,
) -> *mut c_void {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    let writes = access & WRITE_ACCESS != 0
        || matches!(
            disposition,
            CREATE_NEW | CREATE_ALWAYS | OPEN_ALWAYS | TRUNCATE_EXISTING
        )
        || flags & FILE_FLAG_DELETE_ON_CLOSE != 0;
    // SAFETY: Windows contract: `path` is NUL-terminated.
    if writes && unsafe { deny_w("open for write", path) } {
        return INVALID_HANDLE_VALUE;
    }
    type CreateFileWFn = unsafe extern "system" fn(
        *const u16,
        u32,
        u32,
        *mut c_void,
        u32,
        u32,
        *mut c_void,
    ) -> *mut c_void;
    let create = real!("kernel32.dll", "CreateFileW", CreateFileWFn);
    // SAFETY: Same arguments as the caller's.
    let handle = unsafe { create(path, access, share, security, disposition, flags, template) };
    // SAFETY: Windows contract: `path` is NUL-terminated.
    unsafe { trace("open", path, handle != INVALID_HANDLE_VALUE) };
    handle
}

unsafe extern "system" fn create_directory_w(path: *const u16, security: *mut c_void) -> i32 {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    // SAFETY: Windows contract.
    if unsafe { deny_w("create directory", path) } {
        return 0;
    }
    type F = unsafe extern "system" fn(*const u16, *mut c_void) -> i32;
    // SAFETY: Same arguments as the caller's.
    unsafe { real!("kernel32.dll", "CreateDirectoryW", F)(path, security) }
}

unsafe extern "system" fn delete_file_w(path: *const u16) -> i32 {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    // SAFETY: Windows contract.
    if unsafe { deny_w("delete", path) } {
        return 0;
    }
    type F = unsafe extern "system" fn(*const u16) -> i32;
    // SAFETY: Same argument as the caller's.
    unsafe { real!("kernel32.dll", "DeleteFileW", F)(path) }
}

unsafe extern "system" fn remove_directory_w(path: *const u16) -> i32 {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    // SAFETY: Windows contract.
    if unsafe { deny_w("remove directory", path) } {
        return 0;
    }
    type F = unsafe extern "system" fn(*const u16) -> i32;
    // SAFETY: Same argument as the caller's.
    unsafe { real!("kernel32.dll", "RemoveDirectoryW", F)(path) }
}

unsafe extern "system" fn set_file_attributes_w(path: *const u16, attributes: u32) -> i32 {
    // SAFETY: Windows contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    // SAFETY: Windows contract.
    if unsafe { deny_w("change attributes", path) } {
        return 0;
    }
    type F = unsafe extern "system" fn(*const u16, u32) -> i32;
    // SAFETY: Same arguments as the caller's.
    unsafe { real!("kernel32.dll", "SetFileAttributesW", F)(path, attributes) }
}

unsafe extern "system" fn move_file_ex_w(from: *const u16, to: *const u16, flags: u32) -> i32 {
    // SAFETY: Windows contract: both are null or NUL-terminated.
    let (_from, from) = unsafe { crate::paths::translate_ptr(from) };
    // SAFETY: As above.
    let (_to, to) = unsafe { crate::paths::translate_ptr(to) };
    // SAFETY: Windows contract: both are null or NUL-terminated.
    if unsafe { deny_w("move from", from) || deny_w("move to", to) } {
        return 0;
    }
    type F = unsafe extern "system" fn(*const u16, *const u16, u32) -> i32;
    // SAFETY: Same arguments as the caller's.
    unsafe { real!("kernel32.dll", "MoveFileExW", F)(from, to, flags) }
}

// ---- CRT --------------------------------------------------------------------

fn set_errno(code: i32) {
    type ErrnoFn = unsafe extern "C" fn() -> *mut i32;
    let errno = real!("ucrtbase.dll", "_errno", ErrnoFn);
    // SAFETY: _errno returns this thread's errno slot.
    unsafe { *errno() = code };
}

/// True for fopen modes that write, append or create. Only the part before
/// a `,` (such as `, ccs=UTF-8`) is the mode.
fn writes(mode: &[u16]) -> bool {
    mode.iter()
        .take_while(|&&c| c != u16::from(b','))
        .any(|&c| matches!(char::from_u32(u32::from(c)), Some('w' | 'a' | '+')))
}

unsafe extern "C" fn fopen(path: *const u8, mode: *const u8) -> *mut c_void {
    // SAFETY: CRT contract: both are NUL-terminated.
    if let Some(translated) = unsafe { ansi(path) }.and_then(|p| crate::paths::translate(&p)) {
        // SAFETY: As above.
        let mut mode = unsafe { ansi(mode) }.unwrap_or_default();
        mode.push(0);
        // SAFETY: Both are NUL-terminated wide strings.
        return unsafe { wfopen(translated.as_ptr(), mode.as_ptr()) };
    }
    // SAFETY: CRT contract: both are NUL-terminated.
    let (wide_path, wide_mode) = unsafe { (ansi(path), ansi(mode)) };
    if let (Some(p), Some(m)) = (wide_path, wide_mode) {
        if writes(&m) && inside_game_folder(&p) {
            blocked("open for write", &p);
            set_errno(EACCES);
            return std::ptr::null_mut();
        }
    }
    type F = unsafe extern "C" fn(*const u8, *const u8) -> *mut c_void;
    // SAFETY: Same arguments as the caller's.
    unsafe { real!("ucrtbase.dll", "fopen", F)(path, mode) }
}

unsafe extern "C" fn wfopen(path: *const u16, mode: *const u16) -> *mut c_void {
    // SAFETY: CRT contract: `path` is null or NUL-terminated.
    let (_translated, path) = unsafe { crate::paths::translate_ptr(path) };
    // SAFETY: CRT contract: both are NUL-terminated.
    let (wide_path, wide_mode) = unsafe { (wide(path), wide(mode)) };
    if let (Some(p), Some(m)) = (wide_path, wide_mode) {
        if writes(&m) && inside_game_folder(&p) {
            blocked("open for write", &p);
            set_errno(EACCES);
            return std::ptr::null_mut();
        }
    }
    type F = unsafe extern "C" fn(*const u16, *const u16) -> *mut c_void;
    // SAFETY: Same arguments as the caller's.
    unsafe { real!("ucrtbase.dll", "_wfopen", F)(path, mode) }
}

unsafe extern "C" fn remove(path: *const u8) -> i32 {
    // SAFETY: CRT contract: NUL-terminated.
    if let Some(translated) = unsafe { ansi(path) }.and_then(|p| crate::paths::translate(&p)) {
        // The package is read-only, so a translated path is always inside
        // the install folder.
        blocked("delete", &translated[..translated.len() - 1]);
        set_errno(EACCES);
        return -1;
    }
    // SAFETY: CRT contract: NUL-terminated.
    if let Some(p) = unsafe { ansi(path) } {
        if inside_game_folder(&p) {
            blocked("delete", &p);
            set_errno(EACCES);
            return -1;
        }
    }
    type F = unsafe extern "C" fn(*const u8) -> i32;
    // SAFETY: Same argument as the caller's.
    unsafe { real!("ucrtbase.dll", "remove", F)(path) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn treats_write_modes_as_writes() {
        let w = |s: &str| s.encode_utf16().collect::<Vec<_>>();
        assert!(writes(&w("wb")));
        assert!(writes(&w("a")));
        assert!(writes(&w("r+b")));
        assert!(!writes(&w("rb")));
        assert!(!writes(&w("rt, ccs=UTF-8")));
        assert!(!writes(&w("r, ccs=UNICODE")));
    }
}
